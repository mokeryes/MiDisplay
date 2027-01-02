import SwiftUI
import AppKit
import Combine
import IOKit
import UniformTypeIdentifiers

@MainActor
final class AppState: ObservableObject {
    static weak var current: AppState?

    enum PanelMonitorSelection: Hashable {
        case smart(UUID)
        case external(CGDirectDisplayID)
        case builtin(CGDirectDisplayID)
    }

    enum MediaKeyTargetController {
        case smart(MonitorController, displayId: CGDirectDisplayID?)
        case external(ExternalDisplayController, displayId: CGDirectDisplayID)
        case peerSmartRelay(groupId: String, peerDisplayKey: String, localDisplayId: CGDirectDisplayID, monitorName: String)
    }

    struct TrustedPeerSlot: Codable, Equatable, Identifiable {
        let peerHostId: String
        var peerHostName: String
        var peerOs: String
        var lastKnownIP: String?
        var lastConnectedAtMs: Int64

        var id: String { peerHostId }
    }

    private static let trustedPeerSlotsKey = "MiDisplay.trustedPeerSlots.v1"
    private static let audioVolumeRoutingModeKey = "MiDisplay.audioVolumeRoutingMode.v1"
    private static let localSeamWarpEnabledKey = "MiDisplay.localSeamWarpEnabled.v1"

    @Published var controllers: [MonitorController] = []
    @Published var externalControllers: [ExternalDisplayController] = []
    @Published var selectedPanelMonitor: PanelMonitorSelection?
    @Published var selectedMonitorId: UUID? {
        didSet {
            Config.selectedMonitorId = selectedMonitorId
        }
    }

    @Published var discoveredBleMonitors: [DiscoveredBleMonitor] = []
    @Published var bleCentralStatus: BleStatus = .waiting
    @Published var isScanningBle = false
    @Published var discoveredAdbDevices: [String] = []
    @Published var isScanningLan = false
    @Published var lanDiscoveredAddresses: [String] = []
    @Published var systemDisplays: [SystemDisplayInfo] = []
    @Published var displayPowerError: String?
    @Published private(set) var topologyRebuildPhase: TopologyRebuildPhase = .idle
    @Published private(set) var isPreparingTopologyRebuild = false

    enum BleRepairState: Equatable {
        case repairing(step: String)
        case succeeded(deviceId: String)
        case failed(String)
    }
    @Published var bleRepairStates: [UUID: BleRepairState] = [:]

    @Published var showDockIcon: Bool {
        didSet {
            guard showDockIcon != oldValue else { return }
            Config.showDockIcon = showDockIcon
            applyDockPolicy()
        }
    }

    @Published var captureVolumeKeys: Bool {
        didSet {
            guard captureVolumeKeys != oldValue else { return }
            Config.captureVolumeKeys = captureVolumeKeys
            applyVolumeKeyCaptureSetting(promptIfNeeded: captureVolumeKeys)
        }
    }

    @Published var captureBrightnessKeys: Bool {
        didSet {
            guard captureBrightnessKeys != oldValue else { return }
            Config.captureBrightnessKeys = captureBrightnessKeys
            applyVolumeKeyCaptureSetting(promptIfNeeded: captureBrightnessKeys)
        }
    }

    @Published var volumeKeyTarget: VolumeKeyTarget {
        didSet {
            guard volumeKeyTarget != oldValue else { return }
            Config.volumeKeyTarget = volumeKeyTarget
        }
    }

    @Published var brightnessKeyTarget: VolumeKeyTarget {
        didSet {
            guard brightnessKeyTarget != oldValue else { return }
            Config.brightnessKeyTarget = brightnessKeyTarget
        }
    }

    @Published var showMonitorVolumeOsd: Bool {
        didSet {
            guard showMonitorVolumeOsd != oldValue else { return }
            Config.showMonitorVolumeOsd = showMonitorVolumeOsd
        }
    }

    @Published var showScreenHudOverlay: Bool {
        didSet {
            guard showScreenHudOverlay != oldValue else { return }
            Config.showScreenHudOverlay = showScreenHudOverlay
        }
    }

    @Published var showPictureControlsInPanel: Bool {
        didSet {
            guard showPictureControlsInPanel != oldValue else { return }
            Config.showPictureControlsInPanel = showPictureControlsInPanel
        }
    }

    @Published var showDisplayPowerInPanel: Bool {
        didSet {
            guard showDisplayPowerInPanel != oldValue else { return }
            Config.showDisplayPowerInPanel = showDisplayPowerInPanel
        }
    }

    @Published var showTopologyRebuildInPanel: Bool {
        didSet {
            guard showTopologyRebuildInPanel != oldValue else { return }
            Config.showTopologyRebuildInPanel = showTopologyRebuildInPanel
        }
    }

    @Published var showAudioMixerInPanel: Bool {
        didSet {
            guard showAudioMixerInPanel != oldValue else { return }
            Config.showAudioMixerInPanel = showAudioMixerInPanel
        }
    }

    /// 异机分屏自动软断开拓扑：始终默认静默开启（不再暴露 UI 开关）
    private let offHostAutoDisconnectEnabled = true

    @Published var debugLoggingEnabled: Bool {
        didSet {
            guard debugLoggingEnabled != oldValue else { return }
            Config.debugLoggingEnabled = debugLoggingEnabled
            AppLogger.shared.isDebugEnabled = debugLoggingEnabled
            AppLogger.shared.info("详细调试日志已\(debugLoggingEnabled ? "开启" : "关闭")", category: .app)
        }
    }
    @Published var logSizeDescription: String = ""
    @Published var diagnosticLogNotice: String?
    @Published var diagnosticLogNoticeIsError = false
    private var diagnosticNoticeClearWorkItem: DispatchWorkItem?
    let isHeadlessDaemon: Bool
    let disableLanBind: Bool
    let configDirURL: URL?
    let uiPromptDelegate: EngineUiPromptDelegate

    @Published private(set) var trustedPeerSlots: [TrustedPeerSlot] = []
    @Published private(set) var builtinBrightnessByDisplayId: [CGDirectDisplayID: Int] = [:]
    @Published private(set) var activeAudioOutput: AudioOutputDeviceInfo?
    @Published var audioVolumeRoutingMode: AudioVolumeRoutingMode {
        didSet {
            guard audioVolumeRoutingMode != oldValue else { return }
            UserDefaults.standard.set(audioVolumeRoutingMode.rawValue, forKey: Self.audioVolumeRoutingModeKey)
            AppLogger.shared.info("智能音频输出路由策略已切换为: \(audioVolumeRoutingMode.rawValue)", category: .hotkey)
        }
    }
    @Published var localSeamWarpEnabled: Bool {
        didSet {
            guard localSeamWarpEnabled != oldValue else { return }
            UserDefaults.standard.set(localSeamWarpEnabled, forKey: Self.localSeamWarpEnabledKey)
            localSeamWarpEngine.isEnabled = localSeamWarpEnabled
            localSeamWarpEngine.resetTracking()
            reconcileLocalSeamWarpMonitor()
            AppLogger.shared.info("按物理尺寸跨屏已\(localSeamWarpEnabled ? "开启" : "关闭")", category: .peer)
        }
    }
    @Published private(set) var isLocalSeamWarpRecommended: Bool = false
    @Published var syncInputSwitchInPanel: Bool {
        didSet {
            guard syncInputSwitchInPanel != oldValue else { return }
            inputHotkeyStore.syncInputSwitchInPanel = syncInputSwitchInPanel
        }
    }

    @Published var accessibilityGranted = false
    @Published var volumeTapActive = false
    @Published var permissionSnapshot: SystemPermissionSnapshot

    @Published var launchAtLoginStatus: LaunchAtLoginStatus
    @Published var launchAtLoginError: String?

    enum UpdateUIState: Equatable {
        case idle
        case checking
        case upToDate(current: String)
        case available(
            version: String,
            downloadURL: URL,
            checksumURL: URL?,
            assetName: String?,
            releasePageURL: URL
        )
        case downloading(version: String, progress: Double)
        case verifying(version: String)
        case installing(version: String)
        case failed(message: String, fallbackURL: URL?)
    }
    @Published var updateState: UpdateUIState = .idle
    @Published var updateCertChangeDetected: Bool = false
    private var activeUpdateDownloader: AppUpdateDownloader?
    private var lastAvailableUpdate: (
        version: String,
        downloadURL: URL,
        checksumURL: URL?,
        assetName: String?,
        releasePageURL: URL
    )?

    let bleManager = BleManager()
    let displayManager = SystemDisplayManager()
    let permissionManager = PermissionManager()
    @Published var peerLink: PeerLinkController
    let clipboardSync: ClipboardSyncController
    let softKvm: SoftKvmController
    let screenCalibration: ScreenCalibrationController
    let audioMixer: AudioMixerCoordinator

    var kvmCrossingActive: Bool {
        softKvm.isCrossingActive
    }

    var kvmCursorLockedOnPeer: Bool {
        softKvm.isCursorLockedOnPeer
    }

    var kvmLockedPeerName: String {
        softKvm.lockedPeerDisplayName
    }

    var kvmActiveFocusHostName: String {
        softKvm.activeFocusHostDisplayName
    }

    var kvmToggleHotkey: SoftKvmToggleHotkeyConfig {
        get { softKvm.toggleHotkey }
        set { softKvm.toggleHotkey = newValue }
    }

    var kvmMousePollingHz: Int {
        softKvm.effectiveMousePollingHz
    }

    func toggleKvmCrossing() {
        softKvm.toggleCrossingModeFromUI()
    }

    func toggleKvmCursorLock() {
        softKvm.toggleCursorLock()
    }

    func reclaimKvmCursor() {
        softKvm.reclaimCursorFromUI()
    }
    private var peerLinkCancellable: AnyCancellable?
    private var peerLayoutSeamCancellable: AnyCancellable?
    private var clipboardSyncCancellable: AnyCancellable?
    private var softKvmCancellable: AnyCancellable?
    private var screenCalibrationCancellable: AnyCancellable?
    private var audioMixerCancellable: AnyCancellable?
    let inputHotkeyStore = InputHotkeyStore()
    private let volumeKeyInterceptor = VolumeKeyInterceptor()
    private let audioOutputMonitor = SystemAudioOutputMonitor()
    private var localSeamWarpEngine = LocalSeamWarpEngine(isEnabled: false)
    private var localSeamGlobalMouseMonitor: Any?
    private var localSeamLocalMouseMonitor: Any?
    private var localNetworkRecoveryGate = LocalNetworkAdbRecoveryGate()
    /// GPUI 宿主注入的界面导航、通知与优雅退出回调（替代旧版 SwiftUI 窗口控制器）
    var onOpenControlCenterPage: ((Int) -> Void)?
    var onDismissQuickPanel: (() -> Void)?
    var onRequestGracefulQuit: (() -> Void)?
    var onPrepareForAppUpdateSwap: (() -> PreUpdateModeSnapshot)?
    var onCancelAppUpdateSwap: (() -> Void)?
    var onNotifyUser: ((Int, String, String, Int) -> Void)?
    var gpuiPerfTelemetrySummaryProvider: (() -> String)?
    private(set) var isForwardingSubcontrollerChange: Bool = false

    private struct PendingDdcRelayContext {
        let requestId: String
        let revision: UInt64
        let groupId: String
        let displayIdsToDisable: [CGDirectDisplayID]
        let localDisplayKeysForAnchor: [String]
        let targetIsLocal: Bool
        let requestedInputCode: UInt16
        let previousConfig: PhysicalTopologyConfig
        let displayLabel: String
        let timeoutWorkItem: DispatchWorkItem
    }
    private struct PendingLocalDdcSwitchContext {
        let token: UUID
        let revision: UInt64
        let groupId: String
        let displayIdsToDisable: [CGDirectDisplayID]
        let localDisplayKeysForAnchor: [String]
        let targetIsLocal: Bool
        let requestedInputCode: UInt16
        let isStandardInputVcp: Bool
        let previousConfig: PhysicalTopologyConfig
        let displayLabel: String
    }
    private var pendingDdcRelayContexts: [String: PendingDdcRelayContext] = [:]
    private var pendingLocalDdcSwitches: [UUID: PendingLocalDdcSwitchContext] = [:]
    private var peerBrightnessSyncWorkItem: DispatchWorkItem?
    private var remoteBuiltinBrightnessAccelerator = VolumeStepAccelerator()
    private var relaySmartBrightnessAccelerator = VolumeStepAccelerator()
    private var activeRemoteBrightnessForwardDirection: Int?
    private var activePeerSmartRelayTarget: (groupId: String, peerDisplayKey: String, localDisplayId: CGDirectDisplayID)?
    private let deferStartupServices: Bool
    private var hasStartedDeferredServices = false
    private var hasLoadedMonitors = false

    private var isOnboardingVisible = false
    private var isSettingsVisible = false
    private var permissionPollTimer: Timer?
    private var activeObserver: NSObjectProtocol?
    private var screenParamsObserver: NSObjectProtocol?
    private var workspaceWakeObservers: [NSObjectProtocol] = []
    private var clamshellNotificationPort: IONotificationPortRef?
    private var clamshellNotifier: io_object_t = 0
    private var headlessRecoveryTask: Task<Void, Never>?
    private var headlessRecoveryCooldownRetryTask: Task<Void, Never>?
    private var delayedDisconnectRecheckTask: Task<Void, Never>?
    private var headlessRecoveryGeneration: Int = 0
    private var headlessRecoveryCooldownUntil: Date?
    private var headlessRecoveryCooldownSignature: String?
    private var lastDisplaySnapshotSummary: String = ""
    private var lastObservedClamshellClosed: Bool?
    private var topologyRebuildTask: Task<Void, Never>?
    private var topologyResetTask: Task<Void, Never>?
    private var topologyRebuildGeneration: Int = 0
    private var localSwitchWakeTasks: [UUID: Task<Void, Never>] = [:]
    private var localSwitchWakeGenerations: [UUID: UInt64] = [:]
    private final class DdcRelayTargetSnapshotBox: @unchecked Sendable {
        private let lock = NSLock()
        private var eligibleDisplayKeys: Set<String> = []

        func replace(with keys: Set<String>) {
            lock.lock()
            eligibleDisplayKeys = keys
            lock.unlock()
        }

        func contains(_ displayKey: String) -> Bool {
            lock.lock()
            let hit = eligibleDisplayKeys.contains(displayKey)
            lock.unlock()
            return hit
        }
    }

    private let ddcRelayTargetSnapshot = DdcRelayTargetSnapshotBox()
    private weak var wiredSynergyBridge: RustSynergyBridge?
    private var offHostDisconnectState = OffHostDisconnectState()
    private var rustAutoDisconnectedMonitorIds: Set<UUID> = []
    private var offHostDisconnectWakeupWorkItem: DispatchWorkItem?
    private var isEvaluatingOffHostDisconnect = false
    private var hasPendingOffHostReevaluation = false
    private var lastPeerVisibleOwnershipSignature: String?
    private var lastAudioSmartDisplaysSignature: String = ""
    private var lastAudioExternalDisplaysSignature: String = ""

    init(
        deferStartupServices: Bool = false,
        isHeadlessDaemon: Bool = false,
        disableLanBind: Bool = false,
        configDirURL: URL? = nil,
        uiPromptDelegate: EngineUiPromptDelegate? = nil
    ) {
        self.deferStartupServices = deferStartupServices
        self.isHeadlessDaemon = isHeadlessDaemon
        self.disableLanBind = disableLanBind
        self.configDirURL = configDirURL
        let resolvedPromptDelegate = uiPromptDelegate ?? (
            isHeadlessDaemon ? HeadlessEngineUiPromptDelegate() : AppKitEngineUiPromptDelegate()
        )
        self.uiPromptDelegate = resolvedPromptDelegate
        if configDirURL == nil {
            // 首次从旧版 com.wuhan.monitorswitch 升级至 com.midisplay.app 时无损迁入全部已有配置与快捷键
            Config.migrateLegacyDomainIfNeeded()
            // 首次启动预设键盘音量/亮度键接管偏好为开启（已有用户显式偏好绝不覆盖）
            PermissionManager.applyDefaultMediaKeyPreferencesIfUnset()
        }

        self.showDockIcon = Config.showDockIcon
        self.captureVolumeKeys = Config.captureVolumeKeys
        self.captureBrightnessKeys = Config.captureBrightnessKeys
        self.volumeKeyTarget = Config.volumeKeyTarget
        self.brightnessKeyTarget = Config.brightnessKeyTarget
        self.showMonitorVolumeOsd = Config.showMonitorVolumeOsd
        self.showScreenHudOverlay = Config.showScreenHudOverlay
        self.showPictureControlsInPanel = Config.showPictureControlsInPanel
        self.showDisplayPowerInPanel = Config.showDisplayPowerInPanel
        self.showTopologyRebuildInPanel = Config.showTopologyRebuildInPanel
        self.showAudioMixerInPanel = Config.showAudioMixerInPanel
        let initialDebugLogging = Config.debugLoggingEnabled
        self.debugLoggingEnabled = initialDebugLogging
        AppLogger.shared.isDebugEnabled = initialDebugLogging
        self.lastObservedClamshellClosed = SystemDisplayManager.isClamshellClosed()
        self.syncInputSwitchInPanel = self.inputHotkeyStore.syncInputSwitchInPanel
        let savedAudioMode = UserDefaults.standard.string(forKey: Self.audioVolumeRoutingModeKey)
            .flatMap(AudioVolumeRoutingMode.init(rawValue:)) ?? .followActiveOutputDevice
        self.audioVolumeRoutingMode = savedAudioMode
        let savedSeamWarp = UserDefaults.standard.bool(forKey: Self.localSeamWarpEnabledKey)
        self.localSeamWarpEnabled = savedSeamWarp
        self.localSeamWarpEngine = LocalSeamWarpEngine(isEnabled: savedSeamWarp)
        self.activeAudioOutput = audioOutputMonitor.currentOutput
        let initialAX = VolumeKeyInterceptor.isAccessibilityTrusted(prompt: false)
        self.accessibilityGranted = initialAX
        self.permissionSnapshot = SystemPermissionSnapshot(
            localNetwork: .checking,
            bluetooth: bleManager.authorizationState,
            accessibility: initialAX
        )
        self.launchAtLoginStatus = deferStartupServices ? .notRegistered : LaunchAtLogin.currentStatus()
        let peerIdentityStore: PeerIdentityStore
        if let configDirURL {
            let identityURL = configDirURL.appendingPathComponent("peer_identity.json", isDirectory: false)
            let workspaceURL = configDirURL.appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false)
            peerIdentityStore = PeerIdentityStore(
                storageURL: identityURL,
                workspaceStore: DisplayWorkspaceStore(storageURL: workspaceURL)
            )
        } else {
            peerIdentityStore = PeerIdentityStore()
        }
        let peerLinkController = PeerLinkController(
            identityStore: peerIdentityStore,
            disableLanBind: disableLanBind
        )
        peerLinkController.shouldPresentInteractivePanelsProvider = { [weak resolvedPromptDelegate] in
            resolvedPromptDelegate?.shouldPresentInteractiveOverlayPanels() ?? false
        }
        let softKvmController = SoftKvmController(peerLink: peerLinkController)
        self.peerLink = peerLinkController
        self.clipboardSync = ClipboardSyncController(
            peerLink: peerLinkController,
            uiPromptDelegate: resolvedPromptDelegate
        )
        self.softKvm = softKvmController
        self.screenCalibration = ScreenCalibrationController(peerLink: peerLinkController, softKvm: softKvmController)
        let audioMixerCoordinator = AudioMixerCoordinator(
            peerLink: peerLinkController,
            audioOutputMonitor: audioOutputMonitor,
            disableLanBind: disableLanBind
        )
        self.audioMixer = audioMixerCoordinator
        self.trustedPeerSlots = Self.loadTrustedPeerSlots()
        Self.current = self

        audioMixerCoordinator.smartControllersProvider = { [weak self] in
            self?.controllers ?? []
        }
        audioMixerCoordinator.externalControllersProvider = { [weak self] in
            self?.externalControllers ?? []
        }
        audioMixerCoordinator.systemDisplaysProvider = { [weak self] in
            self?.systemDisplays ?? []
        }
        audioMixerCoordinator.cursorDisplayIdProvider = { [weak self] in
            self?.displayIdUnderMouse()
        }
        self.audioMixerCancellable = audioMixerCoordinator.objectWillChange.sink { [weak self] _ in
            self?.forwardSubcontrollerObjectWillChange()
        }

        // 上次崩溃或被强杀时若遗留了软关闭的屏幕，启动即恢复
        displayManager.restoreTrackedDisabled()

        wireBleManager()
        wirePermissionManager()
        wireAudioOutputMonitor()
        wireVolumeKeyInterceptor()
        wirePeerLink()

        activeObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didBecomeActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                let shouldReprobeLan = self.isOnboardingVisible || !self.controllers.isEmpty
                self.refreshSystemPermissions(reprobeLocalNetwork: shouldReprobeLan)
                self.refreshVolumeKeyCapture()
                self.softKvm.refreshAccessibilityStatus()
                self.refreshSystemDisplays()
                self.refreshLaunchAtLoginStatus()
            }
        }

        screenParamsObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshSystemDisplays(fromOsDisplayChange: true)
            }
        }
        registerDisplayReconfigurationCallback()
        registerWorkspaceWakeObservers()
        registerClamshellStateObserver()
        refreshSystemDisplays()

        let loaded = (configDirURL == nil) ? Config.loadMonitors() : []
        for profile in loaded {
            let controller = makeController(for: profile)
            controllers.append(controller)
        }
        // 启动即把已映射到智能屏的配置固化为 UUID 身份（旧版仅含 DisplayID 的配置在此无损升级）
        syncLinkedDisplayIdentities()
        hasLoadedMonitors = true
        syncExternalDisplayControllers()

        if let saved = Config.selectedMonitorId, controllers.contains(where: { $0.id == saved }) {
            selectedMonitorId = saved
        } else {
            selectedMonitorId = controllers.first?.id
        }
        reconcilePanelSelection()

        for controller in controllers {
            controller.start()
        }
        if !deferStartupServices {
            hasStartedDeferredServices = true
            refreshLogSize()
            peerLink.start()
            audioMixer.start()
        }
        syncTrustedPeerSlotsFromPeerLink()
        syncPeerLinkTopology()
        peerLink.scheduleColdStartCustodyProjectionIfNeeded(reason: "cold_start")

        // 冷启动零弹窗被动快照（仅读取类属性与非提示状态，严禁触发三连系统权限弹窗）
        permissionManager.refreshPassiveAuthorizationState()
        permissionSnapshot = permissionManager.snapshot
        accessibilityGranted = permissionManager.snapshot.accessibility

        applyVolumeKeyCaptureSetting(promptIfNeeded: false)
        updatePermissionPollingState()
        applyDockPolicy()
    }

    var selectedController: MonitorController? {
        if let selectedMonitorId,
           let match = controllers.first(where: { $0.id == selectedMonitorId }) {
            return match
        }
        return controllers.first
    }

    var builtinNativeDisplays: [SystemDisplayInfo] {
        guard BuiltinDisplayServicesDriver.shared.isAvailable else { return [] }
        return systemDisplays.filter {
            $0.isBuiltin && $0.isActive && BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay($0)
        }
    }

    var allPanelSelections: [PanelMonitorSelection] {
        controllers.map { .smart($0.id) }
            + externalControllers.map { .external($0.displayId) }
            + builtinNativeDisplays.map { .builtin($0.id) }
    }

    var activePanelSelection: PanelMonitorSelection? {
        if let selectedPanelMonitor {
            switch selectedPanelMonitor {
            case .smart(let id) where controllers.contains(where: { $0.id == id }):
                return .smart(id)
            case .external(let displayId) where externalControllers.contains(where: { $0.displayId == displayId }):
                return .external(displayId)
            case .builtin(let displayId) where builtinNativeDisplays.contains(where: { $0.id == displayId }):
                return .builtin(displayId)
            default:
                break
            }
        }
        if let smart = selectedController {
            return .smart(smart.id)
        }
        if let ext = externalControllers.first {
            return .external(ext.displayId)
        }
        if let builtin = builtinNativeDisplays.first {
            return .builtin(builtin.id)
        }
        return nil
    }

    func refreshBuiltinDisplayBrightness() {
        guard BuiltinDisplayServicesDriver.shared.isAvailable else {
            if !builtinBrightnessByDisplayId.isEmpty {
                builtinBrightnessByDisplayId.removeAll()
            }
            return
        }
        var next: [CGDirectDisplayID: Int] = [:]
        for display in builtinNativeDisplays {
            if let pct = BuiltinDisplayServicesDriver.shared.readBrightnessPercent(for: display.id) {
                next[display.id] = pct
            } else if let cached = builtinBrightnessByDisplayId[display.id] {
                next[display.id] = cached
            }
        }
        if next != builtinBrightnessByDisplayId {
            builtinBrightnessByDisplayId = next
        }
    }

    func builtinBrightnessPercent(for displayId: CGDirectDisplayID) -> Int {
        if let cached = builtinBrightnessByDisplayId[displayId] {
            return cached
        }
        if let live = BuiltinDisplayServicesDriver.shared.readBrightnessPercent(for: displayId) {
            builtinBrightnessByDisplayId[displayId] = live
            return live
        }
        return 50
    }

    func setBuiltinDisplayBrightness(_ percent: Int, for displayId: CGDirectDisplayID) {
        let clamped = min(max(percent, 0), 100)
        if BuiltinDisplayServicesDriver.shared.writeBrightnessPercent(clamped, for: displayId) {
            builtinBrightnessByDisplayId[displayId] = clamped
            schedulePeerTopologyBrightnessSync()
        }
    }

    func schedulePeerTopologyBrightnessSync() {
        peerBrightnessSyncWorkItem?.cancel()
        let item = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.peerBrightnessSyncWorkItem = nil
                self.syncPeerLinkTopology(fromOsDisplayChange: false)
            }
        }
        peerBrightnessSyncWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25, execute: item)
    }

    func persistAnchoredVcp60IfNeeded(for display: SystemDisplayInfo, inputCode: UInt16) {
        guard !display.isBuiltin, !display.isSmartMonitor, inputCode != 0 else { return }
        var saved = DdcSettingsStore.shared.settings(for: display)
        let changed = (saved.lastAnchoredLocalInputCode != inputCode)
        if changed {
            saved.lastAnchoredLocalInputCode = inputCode
            DdcSettingsStore.shared.save(saved)
        }
        if let ext = externalController(forDisplayId: display.id),
           ext.settings.lastAnchoredLocalInputCode != inputCode {
            ext.settings.lastAnchoredLocalInputCode = inputCode
        }
        if changed {
            syncPeerLinkTopology(fromOsDisplayChange: false)
        }
    }

    /// 参与「全屏同步切源」的可切源外接显示器数量（在线智能屏 + 支持 VCP 0x60 切源的 DDC 活跃外接屏）
    var switchableDisplayCount: Int {
        let smartCount = controllers.count
        let ddcSwitchableCount = externalControllers.filter {
            $0.display.isActive && $0.backendKind == .ddc && $0.capabilities.supportsInputSwitch
        }.count
        return smartCount + ddcSwitchableCount
    }

    var canSyncSwitchAllDisplays: Bool {
        switchableDisplayCount >= 2
    }

    var selectedExternalController: ExternalDisplayController? {
        if case .external(let displayId) = activePanelSelection {
            return externalController(forDisplayId: displayId)
        }
        return nil
    }

    func externalController(forDisplayId displayId: CGDirectDisplayID) -> ExternalDisplayController? {
        externalControllers.first(where: { $0.displayId == displayId })
    }

    func externalController(forId id: UUID) -> ExternalDisplayController? {
        externalControllers.first(where: { $0.id == id })
    }

    func selectPanelMonitor(_ selection: PanelMonitorSelection) {
        selectedPanelMonitor = selection
        if case .smart(let id) = selection {
            selectedMonitorId = id
        }
        objectWillChange.send()
    }

    private func reconcilePanelSelection() {
        selectedPanelMonitor = activePanelSelection
    }

    private func syncExternalDisplayControllers() {
        guard hasLoadedMonitors else { return }
        let externalDisplays = systemDisplays.filter {
            $0.isPhysicalExternal && (!$0.isSmartMonitor || resolvedMonitor(for: $0.id) == nil) && ($0.isActive || $0.isOnline)
        }
        var existingByDisplayId = Dictionary(uniqueKeysWithValues: externalControllers.map { ($0.displayId, $0) })
        var existingByKey = Dictionary(uniqueKeysWithValues: externalControllers.map { ($0.displayKey, $0) })
        var nextControllers: [ExternalDisplayController] = []
        var retainedIds = Set<UUID>()

        for display in externalDisplays {
            if let existing = existingByDisplayId.removeValue(forKey: display.id) {
                existingByKey.removeValue(forKey: existing.displayKey)
                existing.updateDisplay(display)
                nextControllers.append(existing)
                retainedIds.insert(existing.id)
            } else if let byKey = existingByKey.removeValue(forKey: display.stableSettingsKey) {
                existingByDisplayId.removeValue(forKey: byKey.displayId)
                byKey.updateDisplay(display)
                nextControllers.append(byKey)
                retainedIds.insert(byKey.id)
            } else {
                let created = ExternalDisplayController(display: display)
                created.onStateChange = { [weak self] in
                    self?.updateDdcRelaySnapshot()
                    self?.objectWillChange.send()
                    self?.syncPeerLinkTopology()
                    self?.refreshAudioDisplaysBindingIfChanged()
                }
                if !deferStartupServices || hasStartedDeferredServices {
                    created.startProbe(force: false)
                }
                nextControllers.append(created)
                retainedIds.insert(created.id)
            }
        }

        for stale in externalControllers where !retainedIds.contains(stale.id) {
            stale.stop()
        }

        let idsChanged = externalControllers.map(\.id) != nextControllers.map(\.id)
            || externalControllers.map(\.displayId) != nextControllers.map(\.displayId)
        if idsChanged || externalControllers.count != nextControllers.count {
            externalControllers = nextControllers
        }
        updateDdcRelaySnapshot()
        reconcilePanelSelection()
    }

    private func updateDdcRelaySnapshot() {
        let keys = Set(
            externalControllers
                .filter { $0.display.isActive && $0.canExecuteRelayInputSwitch }
                .map(\.displayKey)
        )
        ddcRelayTargetSnapshot.replace(with: keys)
    }

    private func resolveMediaKeyTarget(for policy: VolumeKeyTarget) -> MonitorController? {
        if case .smart(let controller, _) = resolveUnifiedMediaKeyTarget(for: policy, isVolumeKey: false) {
            return controller
        }
        return nil
    }

    private func buildSmartCursorBindings() -> [DisplayCursorResolver.MonitorBinding] {
        controllers.map {
            DisplayCursorResolver.MonitorBinding(
                monitorId: $0.id,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online,
                displayName: $0.profile.displayName,
                linkedDisplayUUID: $0.profile.linkedDisplayUUID,
                manualDisplayOverride: $0.profile.manualDisplayOverride == true
            )
        }
    }

    func resolveUnifiedMediaKeyTarget(for policy: VolumeKeyTarget, isVolumeKey: Bool) -> MediaKeyTargetController? {
        let target: MediaKeyTargetController? = {
            switch policy {
            case .cursor:
                guard let displayId = displayIdUnderMouse() else {
                    return nil
                }
                let bindings = buildSmartCursorBindings()
                if !isVolumeKey {
                    let shouldPassBuiltinOrApple: Bool = {
                        if let disp = systemDisplays.first(where: { $0.id == displayId }),
                           BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: disp) {
                            return true
                        }
                        return BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: displayId)
                    }()
                    let controllableExternalIds = Set(
                        externalControllers
                            .filter(\.canHandleBrightnessKey)
                            .map(\.displayId)
                    )
                    let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
                    let resolvedTopo = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
                    switch PhysicalTopologyEngine.routeCursorBrightnessKey(
                        isPooledRemoteFocus: softKvm.liveStateMachineState.isPooledRemoteFocus,
                        peerConnected: peerLink.isConnected,
                        cursorDisplayId: displayId,
                        displays: systemDisplays,
                        localHostId: peerLink.localHostId,
                        smartBindings: bindings,
                        controllableExternalDisplayIds: controllableExternalIds,
                        shouldPassThroughBuiltinOrAppleNative: shouldPassBuiltinOrApple,
                        resolvedTopology: resolvedTopo,
                        peerTopology: peerLink.peerTopology
                    ) {
                    case .passThrough, .remoteKvmForward:
                        return nil
                    case .localSmart(let id, let targetDisplayId):
                        guard let smart = controllers.first(where: { $0.id == id && $0.online }) else { return nil }
                        return .smart(smart, displayId: targetDisplayId)
                    case .localExternal(let targetDisplayId):
                        guard let ext = externalController(forDisplayId: targetDisplayId),
                              ext.canHandleBrightnessKey else { return nil }
                        return .external(ext, displayId: targetDisplayId)
                    case .peerSmartRelay(let groupId, let peerDisplayKey, let localDisplayId, let monitorName):
                        return .peerSmartRelay(
                            groupId: groupId,
                            peerDisplayKey: peerDisplayKey,
                            localDisplayId: localDisplayId,
                            monitorName: monitorName
                        )
                    }
                }

                // 音量键 .cursor 路由：同样严禁跨屏乱跳回退到其他在线屏
                switch DisplayCursorResolver.classifyScreen(
                    atDisplayId: displayId,
                    displays: systemDisplays,
                    monitors: bindings
                ) {
                case .builtin:
                    return nil
                case .smartMonitor(let id):
                    guard let smart = controllers.first(where: { $0.id == id && $0.online }),
                          smart.canHandleVolumeKey else { return nil }
                    return .smart(smart, displayId: displayId)
                case .ordinaryExternal, .offlineOrUnboundSmartMonitor, .unknown:
                    if CGDisplayIsBuiltin(displayId) != 0 {
                        return nil
                    }
                    guard let ext = externalController(forDisplayId: displayId),
                          ext.canHandleVolumeKey else { return nil }
                    return .external(ext, displayId: displayId)
                }
            case .selected:
                switch activePanelSelection {
                case .smart(let id):
                    guard let controller = controllers.first(where: { $0.id == id && $0.online }) else { return nil }
                    if isVolumeKey && !controller.canHandleVolumeKey { return nil }
                    return .smart(controller, displayId: hudDisplayId(for: controller, policy: policy))
                case .external(let displayId):
                    guard let ext = externalController(forDisplayId: displayId) else { return nil }
                    if isVolumeKey {
                        return ext.canHandleVolumeKey ? .external(ext, displayId: ext.displayId) : nil
                    }
                    if BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: ext.display) {
                        return nil
                    }
                    return ext.canHandleBrightnessKey ? .external(ext, displayId: ext.displayId) : nil
                case .builtin, nil:
                    return nil
                }
            case .monitor(let id):
                if let bound = controllers.first(where: { $0.id == id }) {
                    guard bound.online else { return nil }
                    if isVolumeKey && !bound.canHandleVolumeKey { return nil }
                    return .smart(bound, displayId: hudDisplayId(for: bound, policy: policy))
                }
                if let ext = externalController(forId: id) {
                    if isVolumeKey {
                        return ext.canHandleVolumeKey ? .external(ext, displayId: ext.displayId) : nil
                    }
                    if BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: ext.display) {
                        return nil
                    }
                    return ext.canHandleBrightnessKey ? .external(ext, displayId: ext.displayId) : nil
                }
                guard let selected = selectedController, selected.online else { return nil }
                if isVolumeKey && !selected.canHandleVolumeKey { return nil }
                return .smart(selected, displayId: hudDisplayId(for: selected, policy: policy))
            }
        }()

        guard let target else { return nil }
        if isVolumeKey {
            let allowedByAudioPolicy = audioOutputMonitor.shouldCaptureExternalMonitorVolume(
                mode: audioVolumeRoutingMode,
                cursorOnExternalMonitor: true,
                monitorSupportsVolume: true
            )
            if !allowedByAudioPolicy {
                return nil
            }
        }
        return target
    }

    private func hudDisplayId(for controller: MonitorController, policy: VolumeKeyTarget) -> CGDirectDisplayID? {
        if let linked = displayIdentityMapping.displayIdByMonitorId[controller.id] {
            return linked
        }
        if policy == .cursor {
            return displayIdUnderMouse()
        }
        return nil
    }

    func resolvedVolumeKeyTarget() -> MonitorController? {
        resolveMediaKeyTarget(for: volumeKeyTarget)
    }

    func resolvedBrightnessKeyTarget() -> MonitorController? {
        resolveMediaKeyTarget(for: brightnessKeyTarget)
    }

    /// 汇总所有已配置显示器上报的物理输入源并集；若全部尚未上报或为空，默认回退 `[29, 23, 24]`（剔除幽灵 USB-C 30）
    var unionSupportedInputSourceIds: Set<Int> {
        var union = Set<Int>()
        for controller in controllers {
            if let inputs = controller.supportedInputs, !inputs.isEmpty {
                union.formUnion(inputs)
            }
        }
        return union.isEmpty ? Set(SourceItem.defaultPhysicalIds) : union
    }

    var selectedMonitorIsPortrait: Bool {
        guard let selected = selectedController,
              let displayId = displayIdentityMapping.displayIdByMonitorId[selected.id],
              let display = systemDisplays.first(where: { $0.id == displayId }) else {
            return false
        }
        return !display.isBuiltin && display.isPortrait
    }

    var menuBarVisualState: MenuBarVisualState {
        let hasSmart = !controllers.isEmpty && controllers.contains(where: { $0.profile.hasAnyTransport })
        let hasExternal = externalControllers.contains(where: \.online)
        if !hasSmart {
            return hasExternal ? .online : .unconfigured
        }
        let onlineCount = controllers.filter(\.online).count
        if onlineCount == controllers.count {
            return .online
        }
        if onlineCount > 0 || hasExternal {
            return .partial
        }
        if controllers.allSatisfy({ $0.profile.hasAdb && !$0.profile.hasBluetooth && $0.adbMissing }) {
            return .adbMissing
        }
        return .offline
    }

    // MARK: - 多显示器增删改选

    func selectMonitor(_ id: UUID) {
        guard controllers.contains(where: { $0.id == id }) else { return }
        selectedMonitorId = id
        selectedPanelMonitor = .smart(id)
        objectWillChange.send()
    }

    @discardableResult
    func addMonitor(_ profile: MonitorProfile) -> MonitorController {
        let controller = makeController(for: profile)
        controllers.append(controller)
        selectedMonitorId = profile.id
        selectedPanelMonitor = .smart(profile.id)
        Config.onboardingCompleted = true
        persistMonitors()
        syncExternalDisplayControllers()
        controller.start()
        objectWillChange.send()
        return controller
    }

    func updateMonitor(_ profile: MonitorProfile) {
        guard let controller = controllers.first(where: { $0.id == profile.id }) else {
            addMonitor(profile)
            return
        }
        controller.updateProfile(profile)
        Config.onboardingCompleted = true
        persistMonitors()
        syncExternalDisplayControllers()
        syncPeerLinkTopology()
        evaluateOffHostDisconnect()
        objectWillChange.send()
    }

    /// 通用建档/更新辅助方法：若 `id` 命中现有显示器则原地修改并走 `updateMonitor` 持久化；
    /// 若未命中则新建 `MonitorProfile` 应用 `mutate` 后走 `addMonitor` 持久化并返回新建档案。
    @discardableResult
    func upsertMonitorProfile(
        id: UUID?,
        defaultName: String = "",
        mutate: (inout MonitorProfile) -> Void
    ) -> MonitorProfile {
        if let id, let existing = controllers.first(where: { $0.id == id }) {
            var updated = existing.profile
            mutate(&updated)
            updateMonitor(updated)
            return updated
        }
        var created = MonitorProfile(
            id: id ?? UUID(),
            name: defaultName
        )
        mutate(&created)
        addMonitor(created)
        return created
    }

    func removeMonitor(id: UUID) {
        guard let idx = controllers.firstIndex(where: { $0.id == id }) else { return }
        let removed = controllers.remove(at: idx)
        removed.stop()
        bleRepairStates.removeValue(forKey: id)
        if selectedMonitorId == id {
            selectedMonitorId = controllers.first?.id
        }
        reconcilePanelSelection()
        if case .monitor(let boundId) = volumeKeyTarget, boundId == id {
            volumeKeyTarget = .cursor
        }
        if case .monitor(let boundId) = brightnessKeyTarget, boundId == id {
            brightnessKeyTarget = .cursor
        }
        persistMonitors()
        syncExternalDisplayControllers()
        evaluateOffHostDisconnect()
        objectWillChange.send()
    }

    func refreshAll() {
        refreshSystemDisplays()
        refreshBuiltinDisplayBrightness()
        for controller in controllers {
            controller.refresh()
        }
        for ext in externalControllers {
            ext.refresh()
        }
    }

    /// 菜单栏面板打开时：立即打破 BLE 退避并对离线控制器发起非阻塞状态探测
    func onPanelOpened() {
        refreshBuiltinDisplayBrightness()
        bleManager.reconnectAllIfNeeded()
        for controller in controllers where !controller.online {
            controller.probeIfOffline()
        }
    }

    /// 菜单栏面板关闭/失焦时：幂等复位全部控制器的滑块拖动锁，防止状态同步被永久冻结
    func onPanelClosed() {
        for controller in controllers {
            controller.cancelActiveDrags()
        }
        for ext in externalControllers {
            ext.cancelActiveDrags()
        }
    }

    // MARK: - 本机屏幕独立开关（外接屏 + 内置屏）

    var displayPowerSupported: Bool {
        displayManager.isSupported
    }

    var hasDisabledSystemDisplay: Bool {
        systemDisplays.contains { !$0.isActive }
    }

    /// 是否存在由本应用软关闭、且当前仍处于关闭状态的本机屏幕
    var hasTrackedDisabledSystemDisplay: Bool {
        systemDisplays.contains { !$0.isActive && displayManager.isTrackedDisabled($0.id) }
    }

    func refreshSystemDisplays(fromOsDisplayChange: Bool = false) {
        reloadSystemDisplaysSnapshot()
        evaluateHeadlessDisplayRecovery()
        syncLinkedDisplayIdentities()
        syncExternalDisplayControllers()
        refreshBuiltinDisplayBrightness()
        AlphaDimmingOverlayManager.shared.syncOverlayFrames()
        for controller in controllers {
            controller.reconcilePortHost()
        }
        evaluateOffHostDisconnect()
        refreshAudioDisplaysBindingIfChanged(force: true)
        syncPeerLinkTopology(fromOsDisplayChange: fromOsDisplayChange)
    }

    private func refreshAudioDisplaysBindingIfChanged(force: Bool = false) {
        let smartSig = controllers.map { ctrl -> String in
            let linked = ctrl.resolveLinkedDisplayId?().map(String.init) ?? "none"
            let linkedInfo = ctrl.resolveLinkedSmartDisplay?()
            let linkedKey = linkedInfo?.stableSettingsKey ?? "none"
            let linkedActive = linkedInfo?.isActive ?? false
            return "\(ctrl.id.uuidString)|\(linked)|\(linkedKey)|\(linkedActive)|\(ctrl.isAutoSoftDisconnected)|\(ctrl.online)|\(ctrl.hasKnownVolume)|\(ctrl.profile.displayName)"
        }.joined(separator: ";")
        let extSig = externalControllers.map { ext -> String in
            return "\(ext.id.uuidString)|\(ext.displayKey)|\(ext.display.isActive)|\(ext.display.isOnline)|\(ext.online)|\(ext.backendKind.rawValue)|\(ext.capabilities.supportsVolume)|\(ext.displayName)"
        }.joined(separator: ";")
        let sysExtSig = systemDisplays.filter(\.isPhysicalExternal).map { d -> String in
            return "\(d.stableSettingsKey)|\(d.id)|\(d.isActive)|\(d.isOnline)|\(d.transportFamily?.rawValue ?? "")|\(d.manufactureWeek ?? 0)|\(d.manufactureYear ?? 0)"
        }.joined(separator: ";")
        let combinedExtSig = extSig + "#" + sysExtSig
        guard force || smartSig != lastAudioSmartDisplaysSignature || combinedExtSig != lastAudioExternalDisplaysSignature else {
            return
        }
        lastAudioSmartDisplaysSignature = smartSig
        lastAudioExternalDisplaysSignature = combinedExtSig
        audioMixer.refreshDisplaysBinding()
    }

    // MARK: - 双机 Peer Link 拓扑同步与双向 DDC 切源中继

    private func forwardSubcontrollerObjectWillChange() {
        let prev = isForwardingSubcontrollerChange
        isForwardingSubcontrollerChange = true
        objectWillChange.send()
        isForwardingSubcontrollerChange = prev
    }

    private func wirePeerLink() {
        peerLinkCancellable = peerLink.objectWillChange.sink { [weak self] _ in
            self?.forwardSubcontrollerObjectWillChange()
        }
        peerLayoutSeamCancellable = peerLink.$unifiedLayout
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                self?.syncLocalSeamWarpLayout()
            }
        clipboardSyncCancellable = clipboardSync.objectWillChange.sink { [weak self] _ in
            self?.forwardSubcontrollerObjectWillChange()
        }
        softKvmCancellable = softKvm.objectWillChange.sink { [weak self] _ in
            self?.forwardSubcontrollerObjectWillChange()
        }
        screenCalibrationCancellable = screenCalibration.objectWillChange.sink { [weak self] _ in
            self?.objectWillChange.send()
        }
        screenCalibration.onRefreshLocalDisplays = { [weak self] in
            self?.refreshSystemDisplays(fromOsDisplayChange: false)
        }
        softKvm.smartMonitorPortLeasesProvider = { [weak self] in
            guard let self else { return [] }
            return self.controllers.compactMap { ctrl -> [PortHostLease]? in
                guard !ctrl.portHosts.isEmpty else { return nil }
                return ctrl.portHosts.map { port, os in
                    PortHostLease(port: port, os: os, hostId: os == .mac ? Config.hostId : nil)
                }
            }
        }
        softKvm.dragTokenAuthorizer = { [weak self] candidate in
            self?.clipboardSync.authorizeOutboundDragToken(candidate: candidate) ?? ""
        }
        softKvm.dragTokenRevoker = { [weak self] token in
            self?.clipboardSync.revokeOutboundDragToken(token)
        }
        softKvm.onControlledSessionEnded = { [weak self] in
            self?.clipboardSync.clearInboundDragSession()
        }
        softKvm.onReverseInboundDropCommit = { [weak self] session, dropPoint in
            self?.clipboardSync.commitReverseInboundDragDrop(session, at: dropPoint)
        }
        clipboardSync.onInboundDragOverlayChanged = { [weak self] state in
            self?.softKvm.setInboundRemoteDragOverlay(state)
        }
        clipboardSync.onInboundRemoteDragTerminated = { [weak self] reason in
            self?.softKvm.finishInboundRemoteFileDragSession(reason: reason)
        }
        clipboardSync.currentDropCursorProvider = { [weak self] in
            self?.softKvm.currentDropTargetCGPoint ?? CGEvent(source: nil)?.location ?? .zero
        }
        clipboardSync.kvmStateProvider = { [weak self] in
            self?.softKvm.liveStateMachineState ?? .locked
        }
        clipboardSync.kvmActiveSessionIdProvider = { [weak self] in
            self?.softKvm.activeSessionId
        }
        clipboardSync.isReverseInboundDragEligibleProvider = { [weak self] in
            self?.softKvm.isReverseInboundDragEligible ?? false
        }
        clipboardSync.onReverseDragSyncReceived = { [weak self] payload in
            self?.softKvm.handleIncomingReverseDragSync(payload)
        }
        softKvm.shouldPassThroughCrossedBrightnessFunctionKeys = { [weak self] in
            guard let self else { return false }
            return self.captureBrightnessKeys && self.volumeKeyInterceptor.isRunning && self.peerLink.isConnected
        }
        peerLink.pairedSmartMonitorIdsProvider = { [weak self] in
            guard let self else { return [] }
            return Set(self.controllers.filter(\.online).compactMap {
                Config.normalizeDeviceId($0.profile.bluetooth.deviceId)
            })
        }
        peerLink.pairedSmartLocalDisplayKeysProvider = { [weak self] in
            guard let self else { return [] }
            let mapping = self.displayIdentityMapping.displayIdByMonitorId
            var keys = Set<String>()
            for controller in self.controllers where controller.online {
                if let disp = self.resolvedSystemDisplay(for: controller) {
                    keys.insert(disp.stableSettingsKey.lowercased())
                } else if let did = mapping[controller.id],
                          let disp = self.systemDisplays.first(where: { $0.id == did }) {
                    keys.insert(disp.stableSettingsKey.lowercased())
                }
                if let uuid = controller.profile.linkedDisplayUUID, !uuid.isEmpty {
                    keys.insert(uuid.lowercased())
                }
            }
            return keys
        }
        peerLink.onIncomingDdcRelayRequest = { [weak self] request in
            guard let self else {
                return DdcRelayAck(requestId: request.requestId, ok: false, error: "app_state_unavailable")
            }
            return self.handleIncomingDdcRelayRequest(request)
        }
        peerLink.onIncomingDdcRelayRequestAsync = { [weak self] request, completion in
            guard let self else {
                completion(DdcRelayAck(requestId: request.requestId, ok: false, error: "app_state_unavailable"))
                return
            }
            self.handleIncomingDdcRelayRequestAsync(request, completion: completion)
        }
        peerLink.onIncomingDdcRelayAck = { [weak self] ack in
            self?.handleIncomingDdcRelayAck(ack)
        }
        peerLink.onIncomingDisplayBrightnessStep = { [weak self] step in
            self?.handleIncomingDisplayBrightnessStep(step)
        }
        peerLink.onIncomingDisplayBrightnessHud = { [weak self] hud in
            self?.handleIncomingDisplayBrightnessHud(hud)
        }
        peerLink.onApplyLocalDisplayOrigins = { [weak self] origins, configureOption in
            guard let self else { return false }
            return self.displayManager.applyDisplayOrigins(origins, configureOption: configureOption)
        }
        peerLink.onApplyLocalDisplayRotation = { [weak self] displayId, degrees in
            guard let self else { return false }
            return self.displayManager.setDisplayRotation(displayId, degrees: degrees)
        }
        peerLink.onRestoreLocalDisplayMode = { [weak self] req in
            guard let self else { return false }
            return self.displayManager.restoreDisplayMode(
                req.displayId,
                targetLogicalWidth: req.targetLogicalWidth,
                targetLogicalHeight: req.targetLogicalHeight,
                targetPixelWidth: req.targetPixelWidth,
                targetPixelHeight: req.targetPixelHeight,
                preferHiDPI: req.preferHiDPI,
                targetRefreshRateHz: req.targetRefreshRateHz,
                effectiveRotationDegrees: req.effectiveRotationDegrees,
                configureOption: req.configureOption
            )
        }
        peerLink.onRestoreLocalDisplayModeDetailed = { [weak self] req in
            guard let self else {
                return DisplayModeRestoreResult(
                    succeeded: false,
                    refreshRateDegraded: false,
                    appliedConfigureOption: req.configureOption,
                    chosenRefreshRateHz: nil,
                    targetRefreshRateHz: req.targetRefreshRateHz
                )
            }
            return self.displayManager.restoreDisplayModeDetailed(
                req.displayId,
                targetLogicalWidth: req.targetLogicalWidth,
                targetLogicalHeight: req.targetLogicalHeight,
                targetPixelWidth: req.targetPixelWidth,
                targetPixelHeight: req.targetPixelHeight,
                preferHiDPI: req.preferHiDPI,
                targetRefreshRateHz: req.targetRefreshRateHz,
                effectiveRotationDegrees: req.effectiveRotationDegrees,
                configureOption: req.configureOption
            )
        }
        peerLink.onCheckDisplayOrientationModeReady = { [weak self] displayId, targetRot in
            guard let self else { return false }
            let liveRot = SystemDisplayInfo.normalizeRotation(CGDisplayRotation(displayId))
            guard liveRot == PeerRememberedOrigin.normalizeRotationDegrees(targetRot) else {
                return false
            }
            let wantPortrait = PeerRememberedOrigin.isPortraitRotation(targetRot)
            return self.displayManager.hasAvailableModeWithOrientation(displayId, portrait: wantPortrait)
        }
        peerLink.onBuildModeCustodyHint = { [weak self] display in
            guard let self else {
                return DisplayModeCustody(
                    logicalWidth: display.width > 0 ? display.width : nil,
                    logicalHeight: display.height > 0 ? display.height : nil,
                    pixelWidth: display.nativePixelWidth > 0 ? display.nativePixelWidth : nil,
                    pixelHeight: display.nativePixelHeight > 0 ? display.nativePixelHeight : nil,
                    preferHiDPI: display.isCurrentModeHiDPI,
                    refreshRateHz: display.refreshRateHz
                )
            }
            return self.displayManager.buildModeCustodyHint(for: display)
        }
        peerLink.onRefreshSystemDisplaysSnapshot = { [weak self] in
            guard let self else { return [] }
            self.reloadSystemDisplaysSnapshot()
            return self.systemDisplays
        }
        peerLink.onPeerTopologyOrLinkChanged = { [weak self] in
            guard let self else { return }
            self.syncTrustedPeerSlotsFromPeerLink()
            for controller in self.controllers {
                controller.reconcilePortHost()
            }
            self.evaluateOffHostDisconnect()
        }
        peerLink.localRebuildBusy = { [weak self] in
            guard let self else { return true }
            return self.screenCalibration.isActive || self.isPreparingTopologyRebuild
                || self.topologyRebuildPhase.isRunning || self.topologyRebuildTask != nil
        }
        peerLink.hasLocalOnlineSmartController = { [weak self] localKeys in
            guard let self else { return false }
            return self.findSmartMonitorController(matchingDisplayKeys: localKeys)?.online == true
        }
        peerLink.onWakeLocalDisplayForRemoteSwitch = { [weak self] displayKey in
            guard let self else { return }
            guard let disp = self.systemDisplays.first(where: {
                $0.stableSettingsKey.caseInsensitiveCompare(displayKey) == .orderedSame
            }) else { return }
            if self.displayManager.isTrackedDisabled(disp.id) || !disp.isActive {
                self.peerLink.suppressOsLayoutPush(for: 6.0)
                self.setSystemDisplayEnabled(disp.id, enabled: true, syncTopologyActivePort: false)
            }
        }
        peerLink.onPhysicalTopologyActivePortChanged = { [weak self] config, prevConfig, changedGroups, targetStandaloneEndpointKey, isLocalInitiated, manualMarkOnly in
            guard let self else { return .denied }
            return self.reconcilePhysicalTopologyActivePorts(
                config: config,
                previousConfig: prevConfig,
                changedGroups: changedGroups,
                targetStandaloneEndpointKey: targetStandaloneEndpointKey,
                isLocalInitiated: isLocalInitiated,
                manualMarkOnly: manualMarkOnly
            )
        }

        // Phase 3: 将 SoftKvmController 持有的唯一 RustSynergyBridge 共享注入 PeerLink 与校准控制器，并支持运行时切换热重连/解绑
        softKvm.onSynergyBridgeChanged = { [weak self] bridge in
            self?.wireSynergyBridgeAcrossControllers(bridge)
        }
        wireSynergyBridgeAcrossControllers(
            softKvm.kvmEngineBackend == .rustCoreV3 ? softKvm.rustSynergyBridge : nil
        )
    }

    private func wireSynergyBridgeAcrossControllers(_ bridge: RustSynergyBridge?) {
        if wiredSynergyBridge !== bridge {
            wiredSynergyBridge?.ddcExecute = nil
        }
        wiredSynergyBridge = bridge
        if let bridge {
            updateDdcRelaySnapshot()
            let snapshotBox = ddcRelayTargetSnapshot
            bridge.ddcExecute = { [weak self] displayKey, vcpCode, value in
                guard let self, vcpCode == DdcVcpCode.inputSource else { return -1 }
                if Thread.isMainThread {
                    return MainActor.assumeIsolated {
                        guard let ext = self.externalControllers.first(where: { $0.displayKey == displayKey }) else {
                            return -1
                        }
                        return ext.executeRelayInputSwitch(to: value) ? 0 : -1
                    }
                }
                // 严禁在此调用 DispatchQueue.main.sync（会与 RustSynergyBridge.lock 形成 AB-BA 死锁）
                guard snapshotBox.contains(displayKey) else {
                    return -1
                }
                DispatchQueue.main.async { [weak self] in
                    MainActor.assumeIsolated {
                        guard let self,
                              let ext = self.externalControllers.first(where: { $0.displayKey == displayKey }) else {
                            return
                        }
                        _ = ext.executeRelayInputSwitch(to: value)
                    }
                }
                return 0
            }
        }
        peerLink.wireSynergyBridge(bridge)
        screenCalibration.synergyBridge = bridge
    }

    func evaluatePortHostViaRust(
        monitorId: String,
        input: PortHostAttributionEngine.Input
    ) -> PortHostAttributionEngine.Output? {
        guard softKvm.kvmEngineBackend == .rustCoreV3,
              let bridge = softKvm.rustSynergyBridge else {
            return nil
        }
        let rustTransport: RustLinkedTransport
        switch input.linkedTransport {
        case .none:
            rustTransport = .disconnected
        case .connected(let family):
            switch family {
            case .hdmi: rustTransport = .connected(.hdmi)
            case .dp: rustTransport = .connected(.dp)
            case nil: rustTransport = .connected(nil)
            }
        }
        let rustLeases: [RustPortHostLease] = input.rawLeases.compactMap { lease in
            let os: RustConnectedHostOs = (lease.os == .mac) ? .mac : .win
            return RustPortHostLease(
                port: UInt16(clamping: lease.port),
                os: os,
                hostId: lease.hostId,
                uptimeSec: lease.uptimeSec.map { UInt64(max($0, 0)) }
            )
        }
        let pluggedPorts = input.pluggedPorts.map { Array($0).sorted().map { UInt16(clamping: $0) } }
        let supportedPorts = input.supportedPorts.map { Array($0).sorted().map { UInt16(clamping: $0) } }
        guard let resp = bridge.portHostEvalDecoded(
            monitorId: monitorId,
            localHostId: input.localHostId,
            localOs: input.localOS == .mac ? .mac : .win,
            linkedTransport: rustTransport,
            currentSource: input.currentSource.map { UInt16(clamping: $0) },
            lockedLocalPort: input.lockedLocalPort.map { UInt16(clamping: $0) },
            rawLeases: rustLeases,
            pluggedPorts: pluggedPorts,
            supportedPorts: supportedPorts,
            allowDpToHdmiFallback: input.allowDpToHdmiFallback
        ) else {
            return nil
        }
        let mappedAction: PortHostAttributionEngine.Action
        switch resp.action {
        case .none:
            mappedAction = .none
        case .claim(let source):
            mappedAction = .claim(source: Int(source))
        case .clear:
            mappedAction = .clear
        }
        var mappedHosts: [Int: ConnectedHostOS] = [:]
        mappedHosts.reserveCapacity(resp.portHosts.count)
        for (port, os) in resp.portHosts {
            mappedHosts[Int(port)] = (os == .mac) ? .mac : .win
        }
        return PortHostAttributionEngine.Output(
            lockedLocalPort: resp.lockedLocalPort.map(Int.init),
            action: mappedAction,
            lockChanged: resp.lockChanged,
            portHosts: mappedHosts
        )
    }

    // MARK: - 多信任设备快速切换槽

    private static func loadTrustedPeerSlots() -> [TrustedPeerSlot] {
        guard let data = UserDefaults.standard.data(forKey: trustedPeerSlotsKey),
              let decoded = try? JSONDecoder().decode([TrustedPeerSlot].self, from: data) else {
            return []
        }
        return decoded
    }

    private func persistTrustedPeerSlots() {
        if trustedPeerSlots.isEmpty {
            UserDefaults.standard.removeObject(forKey: Self.trustedPeerSlotsKey)
            return
        }
        if let data = try? JSONEncoder().encode(trustedPeerSlots) {
            UserDefaults.standard.set(data, forKey: Self.trustedPeerSlotsKey)
        }
    }

    func syncTrustedPeerSlotsFromPeerLink() {
        guard let paired = peerLink.pairedPeer else { return }
        let liveIP = peerLink.linkDiagnostics.remoteIP
            ?? peerLink.pairedDiscoveredHost?.activeEndpoint.ip
        let nowMs = Int64(Date().timeIntervalSince1970 * 1000)
        if let idx = trustedPeerSlots.firstIndex(where: { $0.peerHostId == paired.peerHostId }) {
            var updated = trustedPeerSlots[idx]
            updated.peerHostName = paired.peerHostName.isEmpty ? updated.peerHostName : paired.peerHostName
            updated.peerOs = paired.peerOs
            if let liveIP, !liveIP.isEmpty {
                updated.lastKnownIP = liveIP
            }
            if peerLink.isConnected {
                updated.lastConnectedAtMs = nowMs
            }
            if updated != trustedPeerSlots[idx] {
                trustedPeerSlots[idx] = updated
                persistTrustedPeerSlots()
            }
        } else {
            let slot = TrustedPeerSlot(
                peerHostId: paired.peerHostId,
                peerHostName: paired.peerHostName.isEmpty ? "已信任设备" : paired.peerHostName,
                peerOs: paired.peerOs,
                lastKnownIP: liveIP,
                lastConnectedAtMs: max(paired.pairedAtMs, nowMs)
            )
            trustedPeerSlots.insert(slot, at: 0)
            persistTrustedPeerSlots()
        }
    }

    func connectToTrustedPeerSlot(_ slot: TrustedPeerSlot) {
        if let current = peerLink.pairedPeer, current.peerHostId == slot.peerHostId {
            if !peerLink.isConnected {
                peerLink.reconnectNow()
            }
            return
        }
        if peerLink.pairedPeer != nil {
            syncTrustedPeerSlotsFromPeerLink()
            peerLink.unpair()
        }
        if let discovered = peerLink.discoveredHosts.first(where: { $0.hostId == slot.peerHostId }) {
            peerLink.connect(to: discovered)
            return
        }
        if let ip = slot.lastKnownIP, !ip.isEmpty, LanScanner.isValidHostIP(ip) {
            peerLink.connectToManualIP(ip)
            return
        }
        peerLink.scanNow()
    }

    func disconnectActivePeerKeepingSlot() {
        syncTrustedPeerSlotsFromPeerLink()
        peerLink.unpair()
    }

    func removeTrustedPeerSlot(_ slot: TrustedPeerSlot) {
        forgetPeer(hostId: slot.peerHostId)
    }

    func forgetPeer(hostId: String) {
        trustedPeerSlots.removeAll { $0.peerHostId == hostId }
        persistTrustedPeerSlots()
        if peerLink.pairedPeer?.peerHostId == hostId {
            peerLink.unpair()
        }
    }

    /// 判断某台智能屏是否在在线 PeerLink 的对端拓扑中存在同 `smartMonitorId` 且 `isActive == true` 的活跃屏
    private func isMonitorConfirmedActiveOnPeer(_ controller: MonitorController) -> Bool {
        guard peerLink.isConnected,
              let peerTopology = peerLink.peerTopology,
              let localSmartMonitorId = Config.normalizeDeviceId(controller.profile.bluetooth.deviceId) else {
            return false
        }
        return peerTopology.displays.contains { display in
            guard display.isActive,
                  let peerSmartId = Config.normalizeDeviceId(display.smartMonitorId) else {
                return false
            }
            return peerSmartId == localSmartMonitorId
        }
    }

    private func offHostLogContext(for controller: MonitorController?, peerConfirmed: Bool) -> String {
        guard let controller else {
            return "(online=false, ble=false, adb=false, src=-, lockedPort=-, peerConfirmed=\(peerConfirmed))"
        }
        let srcText = controller.currentSource.map(String.init) ?? "-"
        let lockedText = controller.lockedLocalPort.map(String.init) ?? "-"
        return "(online=\(controller.online), ble=\(controller.bluetoothHealth.online), adb=\(controller.adbHealth.online), src=\(srcText), lockedPort=\(lockedText), peerConfirmed=\(peerConfirmed))"
    }

    private func isDisplayActiveOnLocalInPhysicalTopology(displayId: CGDirectDisplayID?) -> Bool {
        guard let displayId,
              let disp = systemDisplays.first(where: { $0.id == displayId }) else {
            return false
        }
        let displayKey = disp.stableSettingsKey
        guard !PeerLayoutEngine.isInvalidDisplayKey(displayKey) else { return false }
        let localHostId = peerLink.localHostId
        guard !localHostId.isEmpty else { return false }
        let expectedEndpoint = PhysicalTopologyConfig.endpointKey(hostId: localHostId, displayKey: displayKey)
        for group in peerLink.physicalTopology.mergedGroups {
            let matchesGroup = group.endpointKeys.contains { raw in
                raw.caseInsensitiveCompare(expectedEndpoint) == .orderedSame
            } || group.ports.contains { port in
                port.endpointKey?.caseInsensitiveCompare(expectedEndpoint) == .orderedSame
            }
            guard matchesGroup else { continue }
            guard let activePortId = group.activePortId,
                  let activePort = group.ports.first(where: { $0.portId == activePortId }) else {
                return false
            }
            return activePort.hostId == localHostId
        }
        return false
    }

    private func makeOffHostMonitorSnapshot(
        for controller: MonitorController,
        displayId: CGDirectDisplayID?
    ) -> OffHostMonitorSnapshot {
        let isLinkedPhysicallyActive = displayId.flatMap { did in
            systemDisplays.first(where: { $0.id == did })?.isActive
        } ?? false
        return OffHostMonitorSnapshot(
            monitorId: controller.id,
            linkedDisplayId: displayId,
            isOnline: controller.online,
            currentSource: controller.currentSource,
            switchingTargetSource: controller.switchingTargetSource,
            lockedLocalPort: controller.lockedLocalPort,
            pinnedLocalPort: controller.autoSoftDisconnectPin?.localPort,
            peerConfirmedActiveOnPeer: isMonitorConfirmedActiveOnPeer(controller),
            isPhysicalTopologyActiveOnLocal: isDisplayActiveOnLocalInPhysicalTopology(displayId: displayId),
            isLinkedDisplayPhysicallyActive: isLinkedPhysicallyActive
        )
    }

    private func buildPeerSmartMonitorBindings() -> [PeerSmartMonitorBinding] {
        let mapping = displayIdentityMapping.displayIdByMonitorId
        let now = ProcessInfo.processInfo.systemUptime
        var bindings: [PeerSmartMonitorBinding] = []
        bindings.reserveCapacity(controllers.count)
        for controller in controllers {
            guard let displayId = mapping[controller.id] else { continue }
            let smartMonitorId = Config.normalizeDeviceId(controller.profile.bluetooth.deviceId)
            let snapshot = makeOffHostMonitorSnapshot(for: controller, displayId: displayId)
            let isVisiblyOnOtherHost = rustAutoDisconnectedMonitorIds.contains(controller.id)
                || OffHostDisconnectPolicy.isVisiblyOnOtherHost(
                    for: snapshot,
                    in: offHostDisconnectState,
                    now: now
                )
            bindings.append(PeerSmartMonitorBinding(
                displayId: displayId,
                smartMonitorId: smartMonitorId,
                isVisiblyOnOtherHost: isVisiblyOnOtherHost,
                displayName: controller.profile.displayName,
                isOnline: controller.online,
                brightnessPercent: controller.online ? Int(controller.backlight.rounded()) : nil
            ))
        }
        return bindings
    }

    private func buildPeerSmartPortClaims() -> [PeerSmartPortClaim] {
        let mapping = displayIdentityMapping.displayIdByMonitorId
        var claims: [PeerSmartPortClaim] = []
        claims.reserveCapacity(controllers.count)
        for controller in controllers {
            guard let smartMonitorId = Config.normalizeDeviceId(controller.profile.bluetooth.deviceId),
                  let localPort = controller.effectiveLocalPort,
                  BleProtocol.isValidPortHostSource(localPort),
                  mapping[controller.id] != nil || controller.isAutoSoftDisconnected else {
                continue
            }
            claims.append(PeerSmartPortClaim(
                smartMonitorId: smartMonitorId,
                port: localPort,
                hostOs: "mac",
                softDisconnected: controller.isAutoSoftDisconnected
            ))
        }
        return PeerSmartPortClaim.sanitizedAndSorted(claims) ?? []
    }

    private func buildPeerVisibleOwnershipSignature() -> String {
        let mapping = displayIdentityMapping.displayIdByMonitorId
        let now = ProcessInfo.processInfo.systemUptime
        let visibilitySig = controllers
            .sorted { $0.id.uuidString < $1.id.uuidString }
            .map { controller in
                let displayId = mapping[controller.id]
                let snapshot = makeOffHostMonitorSnapshot(for: controller, displayId: displayId)
                let isVisiblyOnOtherHost = rustAutoDisconnectedMonitorIds.contains(controller.id)
                    || OffHostDisconnectPolicy.isVisiblyOnOtherHost(
                        for: snapshot,
                        in: offHostDisconnectState,
                        now: now
                    )
                return "\(controller.id.uuidString):\(displayId ?? 0):\(isVisiblyOnOtherHost ? 1 : 0)"
            }
            .joined(separator: "|")
        let claimsSig = buildPeerSmartPortClaims()
            .map { "\($0.smartMonitorId):\($0.port):\($0.hostOs):\($0.softDisconnected ? 1 : 0)" }
            .joined(separator: ",")
        return "\(visibilitySig)#\(claimsSig)"
    }

    func syncPeerLinkTopology(fromOsDisplayChange: Bool = false) {
        peerLink.updateLocalTopology(
            systemDisplays: systemDisplays,
            externalControllers: externalControllers,
            smartMonitorBindings: buildPeerSmartMonitorBindings(),
            smartPortClaims: buildPeerSmartPortClaims(),
            builtinBrightnessByDisplayId: builtinBrightnessByDisplayId,
            fromOsDisplayChange: fromOsDisplayChange
        )
        syncLocalSeamWarpLayout()
    }

    // MARK: - 智能音频输出路由（SystemAudioOutputMonitor）

    private func wireAudioOutputMonitor() {
        activeAudioOutput = audioOutputMonitor.currentOutput
        audioOutputMonitor.onChange = { [weak self] info in
            Task { @MainActor [weak self] in
                self?.activeAudioOutput = info
            }
        }
        audioOutputMonitor.start()
    }

    // MARK: - 本地异构 PPI 接缝重映射（LocalSeamWarpEngine）

    func syncLocalSeamWarpLayout() {
        localSeamWarpEngine.isEnabled = localSeamWarpEnabled
        if let layout = peerLink.unifiedLayout, let localTopo = peerLink.localTopology {
            localSeamWarpEngine.updateLayout(layout, localTopology: localTopo)
            if softKvm.kvmEngineBackend == .rustCoreV3, let bridge = softKvm.rustSynergyBridge {
                peerLink.syncTopologyToRustBridge()
                if let rustSummary = bridge.summaryDecoded() {
                    isLocalSeamWarpRecommended = rustSummary.recommendedLocalWarp
                } else {
                    isLocalSeamWarpRecommended = LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(
                        displays: layout.displays,
                        localHostId: localTopo.hostId,
                        threshold: LocalSeamWarpEngine.defaultPpiRecommendationThreshold
                    )
                }
            } else {
                isLocalSeamWarpRecommended = LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(
                    displays: layout.displays,
                    localHostId: localTopo.hostId,
                    threshold: LocalSeamWarpEngine.defaultPpiRecommendationThreshold
                )
            }
        } else if let localTopo = peerLink.localTopology {
            localSeamWarpEngine.updateDisplays([], localHostId: localTopo.hostId)
            isLocalSeamWarpRecommended = LocalSeamWarpEngine.shouldRecommendLocalSeamWarp(
                displays: localTopo.displays,
                threshold: LocalSeamWarpEngine.defaultPpiRecommendationThreshold
            )
        } else {
            localSeamWarpEngine.updateDisplays([], localHostId: peerLink.localHostId)
            isLocalSeamWarpRecommended = false
        }
        reconcileLocalSeamWarpMonitor()
    }

    private func reconcileLocalSeamWarpMonitor() {
        let shouldRun = localSeamWarpEnabled && !localSeamWarpEngine.intraHostSeams.isEmpty
        if shouldRun {
            startLocalSeamWarpMonitorIfNeeded()
        } else {
            stopLocalSeamWarpMonitor()
            localSeamWarpEngine.resetTracking()
        }
    }

    private func startLocalSeamWarpMonitorIfNeeded() {
        let mask: NSEvent.EventTypeMask = [.mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged]
        if localSeamGlobalMouseMonitor == nil {
            localSeamGlobalMouseMonitor = NSEvent.addGlobalMonitorForEvents(matching: mask) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.handleLocalSeamCursorMove()
                }
            }
        }
        if localSeamLocalMouseMonitor == nil {
            localSeamLocalMouseMonitor = NSEvent.addLocalMonitorForEvents(matching: mask) { [weak self] event in
                self?.handleLocalSeamCursorMove()
                return event
            }
        }
    }

    private func stopLocalSeamWarpMonitor() {
        if let monitor = localSeamGlobalMouseMonitor {
            NSEvent.removeMonitor(monitor)
            localSeamGlobalMouseMonitor = nil
        }
        if let monitor = localSeamLocalMouseMonitor {
            NSEvent.removeMonitor(monitor)
            localSeamLocalMouseMonitor = nil
        }
    }

    private func handleLocalSeamCursorMove() {
        guard localSeamWarpEnabled, !localSeamWarpEngine.intraHostSeams.isEmpty else { return }
        let kvmState = softKvm.liveStateMachineState
        guard let cgPoint = CGEvent(source: nil)?.location else { return }
        let hittingCrossSeam = softKvm.isCursorHittingCrossDeviceSeam(cgPoint)
        let isSuppressed = screenCalibration.isActive
            || softKvm.isPeerLeaseHoldingLocalCursor
            || LocalSeamWarpEngine.isSuppressed(by: kvmState, isHittingCrossDeviceSeam: hittingCrossSeam)
        let nowMs = Int64(DispatchTime.now().uptimeNanoseconds / 1_000_000)
        if softKvm.kvmEngineBackend == .rustCoreV3, let bridge = softKvm.rustSynergyBridge {
            let gate = RustSoftKvmSuppressionGate(
                crossedToPeer: kvmState.isCrossedToPeer || screenCalibration.isActive,
                controlledByPeer: kvmState.isControlledByPeer || softKvm.isPeerLeaseHoldingLocalCursor,
                hittingCrossDeviceSeam: hittingCrossSeam
            )
            if let resp = bridge.localSeamWarpDecoded(
                point: RustScreenPoint(x: Double(cgPoint.x), y: Double(cgPoint.y)),
                nowMs: nowMs,
                gate: gate
            ) {
                if isSuppressed {
                    localSeamWarpEngine.resetTracking()
                    return
                }
                if let warp = resp.warp {
                    CGWarpMouseCursorPosition(CGPoint(x: warp.warpedPoint.x, y: warp.warpedPoint.y))
                }
                return
            }
        }
        if isSuppressed {
            localSeamWarpEngine.resetTracking()
            return
        }
        if let warp = localSeamWarpEngine.processCursorMove(
            to: cgPoint,
            nowMs: nowMs,
            softKvmState: kvmState,
            isHittingCrossDeviceSeam: hittingCrossSeam
        ) {
            CGWarpMouseCursorPosition(warp.warpedPoint)
        }
    }

    // MARK: - 手动对角线英寸物理尺寸校准

    func manualDiagonalInches(forDisplayKey displayKey: String) -> Double? {
        peerLink.identityStore.manualDiagonalInches[displayKey]
    }

    func setManualDiagonalInches(_ inches: Double?, forDisplayKey displayKey: String) {
        let normalized: Double?
        if let inches, inches.isFinite, inches >= 5.0, inches <= 200.0 {
            normalized = (inches * 10.0).rounded() / 10.0
        } else {
            normalized = nil
        }
        peerLink.identityStore.setManualDiagonalInches(normalized, forDisplayKey: displayKey)
        refreshSystemDisplays(fromOsDisplayChange: false)
        objectWillChange.send()
    }

    private func applyManualDiagonalOverrides(to displays: [SystemDisplayInfo]) -> [SystemDisplayInfo] {
        let overrides = peerLink.identityStore.manualDiagonalInches
        guard !overrides.isEmpty else { return displays }
        return displays.map { d in
            guard let inches = overrides[d.stableSettingsKey],
                  inches.isFinite, inches > 0 else {
                return d
            }
            let refW: Double
            let refH: Double
            if d.width > 0 && d.height > 0 {
                refW = Double(d.width)
                refH = Double(d.height)
            } else if d.bounds.width > 0 && d.bounds.height > 0 {
                refW = Double(d.bounds.width)
                refH = Double(d.bounds.height)
            } else {
                refW = 16.0
                refH = 9.0
            }
            let diagonalMm = inches * 25.4
            let aspect = max(refW, 1.0) / max(refH, 1.0)
            let hMm = diagonalMm / sqrt(aspect * aspect + 1.0)
            let wMm = hMm * aspect
            return SystemDisplayInfo(
                id: d.id,
                name: d.name,
                isBuiltin: d.isBuiltin,
                isActive: d.isActive,
                isOnline: d.isOnline,
                isMain: d.isMain,
                width: d.width,
                height: d.height,
                rotationDegrees: d.rotationDegrees,
                refreshRateHz: d.refreshRateHz,
                bounds: d.bounds,
                isVirtual: d.isVirtual,
                isAirPlay: d.isAirPlay,
                vendorId: d.vendorId,
                modelId: d.modelId,
                serialNumber: d.serialNumber,
                displayUUID: d.displayUUID,
                transportFamily: d.transportFamily,
                isConfirmedDpDownstream: d.isConfirmedDpDownstream,
                widthMm: wMm,
                heightMm: hMm
            )
        }
    }

    // MARK: - 脱敏兼容性诊断报告（DiagnosticReportBuilder）

    func buildSanitizedCompatibilityReportMarkdown() -> String {
        var displayEntries: [DiagnosticDisplayReportEntry] = []
        var knownSerials: [String] = []
        displayEntries.reserveCapacity(systemDisplays.count)

        for display in systemDisplays {
            if display.serialNumber != 0 {
                knownSerials.append(String(format: "%08X", display.serialNumber))
                knownSerials.append(String(display.serialNumber))
            }
            let vendorCode = DiagnosticReportBuilder.edidVendorCode(fromVendorId: display.vendorId)
            let edrValue = AlphaDimmingOverlayManager.maximumEdrComponentValue(for: display.id)
            let hdrState: DiagnosticHdrState = edrValue > AlphaDimmingPolicy.edrActiveThreshold ? .edrActive : .sdr

            let tier: DiagnosticControlTier
            var vcpCodes: [UInt8] = []
            var noteParts: [String] = []
            let modelName: String

            if display.isBuiltin {
                tier = .tier0
                modelName = display.name
            } else if display.isSmartMonitor {
                tier = .tier1
                modelName = display.name
                noteParts.append("SmartMonitor")
            } else if let ext = externalController(forDisplayId: display.id) {
                switch ext.controlTier {
                case .builtinDisplayServices: tier = .tier0
                case .smartMonitor: tier = .tier1
                case .hardwareDdc: tier = .tier2
                case .softwareGamma: tier = .tier3
                case .alphaOverlay: tier = .tier4
                }
                modelName = ext.capabilities.modelName ?? display.name
                if ext.capabilities.supportsBrightness { vcpCodes.append(DdcVcpCode.luminance) }
                if ext.capabilities.supportsContrast { vcpCodes.append(DdcVcpCode.contrast) }
                if ext.capabilities.supportsInputSwitch { vcpCodes.append(DdcVcpCode.inputSource) }
                if ext.capabilities.supportsVolume { vcpCodes.append(DdcVcpCode.audioVolume) }
                if ext.capabilities.supportsMuteVcp { vcpCodes.append(DdcVcpCode.audioMute) }
                if ext.capabilities.isBlindWriteBrightness {
                    noteParts.append("BlindWriteBrightness")
                }
                if !ext.alphaOverlayTriggerReasons.isEmpty {
                    noteParts.append("AlphaOverlay:" + ext.alphaOverlayTriggerReasons.map(\.rawValue).joined(separator: ","))
                }
            } else {
                tier = DiagnosticControlTier.from(backendKind: nil, isBuiltin: display.isBuiltin)
                modelName = display.name
            }

            displayEntries.append(DiagnosticDisplayReportEntry(
                edidVendorCode: vendorCode,
                modelName: modelName,
                resolutionWidth: display.width,
                resolutionHeight: display.height,
                physicalWidthMm: display.orientedWidthMm,
                physicalHeightMm: display.orientedHeightMm,
                controlTier: tier,
                supportedVcpCodes: vcpCodes,
                hdrState: hdrState,
                capabilitiesNote: noteParts.isEmpty ? nil : noteParts.joined(separator: "; ")
            ))
        }

        let audioCategory = DiagnosticAudioOutputCategory.classify(
            transportHint: activeAudioOutput?.transport.rawValue,
            rawDeviceName: activeAudioOutput?.name
        )
        let audioPolicyText = audioVolumeRoutingMode == .followActiveOutputDevice
            ? "FollowActiveOutputDevice"
            : "AlwaysControlCursorMonitor"

        var context = DiagnosticSanitizationContext.currentProcess
        context.knownSerialNumbers = knownSerials
        if let rawAudioName = activeAudioOutput?.name, !rawAudioName.isEmpty {
            context.rawAudioDeviceNames = [rawAudioName]
        }

        let input = DiagnosticReportInput(
            appVersion: currentAppVersion,
            osPlatform: "macOS",
            osVersion: ProcessInfo.processInfo.operatingSystemVersionString,
            displays: displayEntries,
            defaultAudioOutputCategory: audioCategory,
            audioRoutingPolicy: audioPolicyText,
            localSeamWarpEnabled: localSeamWarpEnabled,
            localSeamWarpRecommended: isLocalSeamWarpRecommended
        )
        return DiagnosticReportBuilder.buildReport(from: input, context: context).markdown
    }

    @discardableResult
    func copySanitizedCompatibilityReportToPasteboard() -> String {
        let markdown = buildSanitizedCompatibilityReportMarkdown()
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(markdown, forType: .string)
        AppLogger.shared.info("已复制脱敏兼容性诊断报告至剪贴板", category: .app)
        return markdown
    }

    private enum IncomingDdcRelayTargetResolution {
        case matched(ExternalDisplayController)
        case failed(DdcRelayAck)
    }

    private func resolveIncomingDdcRelayTarget(_ request: DdcRelayRequest) -> IncomingDdcRelayTargetResolution {
        guard request.vcpCode == DdcVcpCode.inputSource else {
            return .failed(DdcRelayAck(requestId: request.requestId, ok: false, error: "unsupported_vcp"))
        }
        let localActive: [LocalDdcMonitorIdentity] = externalControllers.map { ext in
            LocalDdcMonitorIdentity(
                displayKey: ext.displayKey,
                displayName: ext.displayName,
                pnpId: ext.display.pnpHardwareId,
                serialNumber: ext.display.serialNumber,
                isCurrentlyActiveLocally: ext.display.isActive,
                anchoredLocalVcp60: ext.anchoredLocalInputCode ?? ext.settings.lastAnchoredLocalInputCode
            )
        }
        guard let matched = PeerDdcMatcher.matchIncomingRelayTarget(
            request: request,
            localActiveMonitors: localActive
        ),
        let controller = externalControllers.first(where: { $0.displayKey == matched.displayKey }) else {
            return .failed(DdcRelayAck(requestId: request.requestId, ok: false, error: "display_not_found"))
        }
        guard !controller.display.isSmartMonitor else {
            return .failed(DdcRelayAck(
                requestId: request.requestId,
                ok: false,
                error: "ddc_unsupported",
                matchedDisplayKey: controller.displayKey
            ))
        }
        guard controller.canExecuteRelayInputSwitch else {
            return .failed(DdcRelayAck(
                requestId: request.requestId,
                ok: false,
                error: controller.isProbing ? "ddc_write_unavailable" : "ddc_unsupported",
                matchedDisplayKey: controller.displayKey
            ))
        }
        return .matched(controller)
    }

    private func handleIncomingDdcRelayRequestAsync(
        _ request: DdcRelayRequest,
        completion: @escaping (DdcRelayAck) -> Void
    ) {
        executeIncomingDdcRelay(request, allowRetry: true, completion: completion)
    }

    private func executeIncomingDdcRelay(
        _ request: DdcRelayRequest,
        allowRetry: Bool,
        completion: @escaping (DdcRelayAck) -> Void
    ) {
        switch resolveIncomingDdcRelayTarget(request) {
        case .failed(let failAck):
            if allowRetry && (failAck.error == "display_not_found" || failAck.error == "ddc_write_unavailable") {
                // 若刚收到 0x11 唤醒该屏幕处于 350ms 过渡期，刷新一次系统屏并在短延迟后重试一次
                refreshSystemDisplays()
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
                    guard let self else {
                        completion(failAck)
                        return
                    }
                    self.refreshSystemDisplays()
                    self.executeIncomingDdcRelay(request, allowRetry: false, completion: completion)
                }
                return
            }
            completion(failAck)

        case .matched(let controller):
            let displayKey = controller.displayKey
            let displayId = controller.displayId
            let spec = DdcInputPortSpec(value: request.targetInputCode)
            let enqueued = controller.executeRelayInputSwitch(to: spec) { [weak self] ok in
                Task { @MainActor [weak self] in
                    let ack = DdcRelayAck(
                        requestId: request.requestId,
                        ok: ok,
                        error: ok ? nil : "ddc_write_failed",
                        matchedDisplayKey: displayKey,
                        appliedInputCode: ok ? request.targetInputCode : nil
                    )
                    completion(ack)
                    if ok {
                        self?.softDisconnectAfterIncomingDdcRelayIfAttributedToPeer(
                            displayId: displayId,
                            displayKey: displayKey
                        )
                    }
                }
            }
            if !enqueued {
                let failAck = DdcRelayAck(
                    requestId: request.requestId,
                    ok: false,
                    error: "ddc_write_unavailable",
                    matchedDisplayKey: displayKey
                )
                if allowRetry {
                    refreshSystemDisplays()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
                        guard let self else {
                            completion(failAck)
                            return
                        }
                        self.refreshSystemDisplays()
                        self.executeIncomingDdcRelay(request, allowRetry: false, completion: completion)
                    }
                    return
                }
                completion(failAck)
            }
        }
    }

    private func softDisconnectAfterIncomingDdcRelayIfAttributedToPeer(
        displayId: CGDirectDisplayID,
        displayKey: String
    ) {
        let currentTopology = peerLink.physicalTopology
        guard !currentTopology.manualAttributionOnly else {
            AppLogger.shared.info(
                "PhysicalTopology 0x12 完成后处于 manualAttributionOnly，跳过本机 OS 软断开 (displayId=\(displayId))",
                category: .displayPower
            )
            return
        }
        let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let expectedLocalEp = PhysicalTopologyConfig.endpointKey(hostId: peerLink.localHostId, displayKey: displayKey)
        guard let mon = resolved.monitors.first(where: { m in
            if let lk = m.localDisplayKey, lk.caseInsensitiveCompare(displayKey) == .orderedSame {
                return true
            }
            return m.endpointKeys.contains { $0.caseInsensitiveCompare(expectedLocalEp) == .orderedSame }
        }), mon.merged else {
            return
        }

        // 结合 resolved.activeOnLocal 与权威配置中的 activePortId 归属（防止对端刚唤醒但 0x10 尚未抵达的过渡窗误判 activeOnLocal == true）
        let attributedToPeer: Bool = {
            if let group = currentTopology.mergedGroups.first(where: { g in
                g.groupId == mon.groupId
                    || g.endpointKeys.contains { $0.caseInsensitiveCompare(expectedLocalEp) == .orderedSame }
            }),
               let activePortId = group.activePortId {
                if let activeHostId = group.ports.first(where: { $0.portId == activePortId })?.hostId
                    ?? mon.ports.first(where: { $0.portId == activePortId })?.hostId,
                   !activeHostId.isEmpty {
                    return activeHostId != peerLink.localHostId
                }
            }
            return !mon.activeOnLocal
        }()

        guard attributedToPeer else {
            AppLogger.shared.info(
                "PhysicalTopology 0x12 完成后当前屏仍归属本机，跳过 OS 软断开 (displayId=\(displayId), mon=\(mon.name))",
                category: .displayPower
            )
            return
        }

        guard DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) else {
            AppLogger.shared.info(
                "PhysicalTopology 0x12 完成后关闭 displayId=\(displayId) 将使本机无活跃物理屏，底层静默跳过 0-屏 CGS 禁用",
                category: .displayPower
            )
            return
        }

        peerLink.suppressOsLayoutPush(for: 3.0)
        setSystemDisplayEnabled(displayId, enabled: false, syncTopologyActivePort: false)
        refreshSystemDisplays()
        AppLogger.shared.info(
            "PhysicalTopology 0x12 I2C 写入并回发 0x13(ok: true) 后，已安全执行本机 OS 软断开 (displayId=\(displayId), mon=\(mon.name))",
            category: .displayPower
        )
    }

    private func handleIncomingDdcRelayRequest(_ request: DdcRelayRequest) -> DdcRelayAck {
        switch resolveIncomingDdcRelayTarget(request) {
        case .failed(let failAck):
            return failAck
        case .matched(let controller):
            let ok = controller.executeRelayInputSwitch(to: request.targetInputCode)
            return DdcRelayAck(
                requestId: request.requestId,
                ok: ok,
                error: ok ? nil : "ddc_write_unavailable",
                matchedDisplayKey: controller.displayKey,
                appliedInputCode: ok ? request.targetInputCode : nil
            )
        }
    }

    private func handleLocalDdcSwitchCompleted(token: UUID, ok: Bool) {
        guard let ctx = pendingLocalDdcSwitches.removeValue(forKey: token) else {
            return
        }
        guard peerLink.physicalTopology.revision == ctx.revision else {
            AppLogger.shared.info(
                "PhysicalTopology 丢弃过期本机 DDC 切源回调 (token=\(token.uuidString.prefix(8)), pendingRev=\(ctx.revision), currentRev=\(peerLink.physicalTopology.revision))",
                category: .peer
            )
            return
        }
        if ok {
            if ctx.targetIsLocal, ctx.isStandardInputVcp, ctx.requestedInputCode != 0 {
                for localKey in ctx.localDisplayKeysForAnchor {
                    if let disp = systemDisplays.first(where: {
                        $0.stableSettingsKey.caseInsensitiveCompare(localKey) == .orderedSame
                    }) {
                        persistAnchoredVcp60IfNeeded(for: disp, inputCode: ctx.requestedInputCode)
                    }
                }
            }
            guard !peerLink.physicalTopology.manualAttributionOnly else {
                return
            }
            var disabledAny = false
            for displayId in ctx.displayIdsToDisable {
                if disabledAny {
                    refreshSystemDisplays()
                }
                guard DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) else {
                    AppLogger.shared.info(
                        "PhysicalTopology 本机 DDC I2C 写入成功，但关闭 displayId=\(displayId) 将使本机无活跃物理屏，底层静默跳过 0-屏 CGS 禁用",
                        category: .displayPower
                    )
                    continue
                }
                peerLink.suppressOsLayoutPush(for: 3.0)
                setSystemDisplayEnabled(displayId, enabled: false, syncTopologyActivePort: false)
                disabledAny = true
            }
            if disabledAny {
                refreshSystemDisplays()
            }
        } else {
            let rolledBack = PhysicalTopologyEngine.rollbackFailedActivation(
                previous: ctx.previousConfig,
                failed: peerLink.physicalTopology,
                localHostId: peerLink.localHostId,
                nowMs: peerLink.canonicalNowMs()
            )
            peerLink.commitRollbackPhysicalTopology(rolledBack)
            AppLogger.shared.warning(
                "PhysicalTopology 本机 DDC 切源 I2C 写入失败，已回滚 activePortId (group=\(ctx.groupId), rev \(ctx.revision)->\(rolledBack.revision))",
                category: .peer
            )
            onNotifyUser?(2, "信号源切换失败", "\(ctx.displayLabel)：DDC/CI 硬件写入失败，请确认显示器已开启 DDC/CI", 1)
        }
    }

    private func handleIncomingDdcRelayAck(_ ack: DdcRelayAck) {
        guard let ctx = pendingDdcRelayContexts.removeValue(forKey: ack.requestId) else {
            return
        }
        ctx.timeoutWorkItem.cancel()
        guard peerLink.physicalTopology.revision == ctx.revision else {
            AppLogger.shared.info(
                "PhysicalTopology 丢弃过期 0x13 DdcRelayAck (reqId=\(ack.requestId), pendingRev=\(ctx.revision), currentRev=\(peerLink.physicalTopology.revision))",
                category: .peer
            )
            return
        }
        if ack.ok {
            if ctx.targetIsLocal {
                let confirmedCode = ack.appliedInputCode ?? ctx.requestedInputCode
                if confirmedCode != 0 {
                    for localKey in ctx.localDisplayKeysForAnchor {
                        if let disp = systemDisplays.first(where: {
                            $0.stableSettingsKey.caseInsensitiveCompare(localKey) == .orderedSame
                        }) {
                            persistAnchoredVcp60IfNeeded(for: disp, inputCode: confirmedCode)
                        }
                    }
                }
            }
            var disabledAny = false
            for displayId in ctx.displayIdsToDisable {
                if disabledAny {
                    refreshSystemDisplays()
                }
                guard DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) else {
                    AppLogger.shared.info(
                        "PhysicalTopology 0x13 ACK 成功，但关闭 displayId=\(displayId) 将使本机无活跃物理屏，底层静默跳过 0-屏 CGS 禁用",
                        category: .displayPower
                    )
                    continue
                }
                peerLink.suppressOsLayoutPush(for: 3.0)
                setSystemDisplayEnabled(displayId, enabled: false, syncTopologyActivePort: false)
                disabledAny = true
            }
            if disabledAny {
                refreshSystemDisplays()
            }
        } else {
            let reason = Self.localizedDdcRelayError(ack.error)
            rollbackPendingDdcRelayContext(ctx, reason: reason)
        }
    }

    private func rollbackPendingDdcRelayContext(_ ctx: PendingDdcRelayContext, reason: String) {
        guard peerLink.physicalTopology.revision == ctx.revision else { return }
        let rolledBack = PhysicalTopologyEngine.rollbackFailedActivation(
            previous: ctx.previousConfig,
            failed: peerLink.physicalTopology,
            localHostId: peerLink.localHostId,
            nowMs: peerLink.canonicalNowMs()
        )
        peerLink.commitRollbackPhysicalTopology(rolledBack)
        AppLogger.shared.warning(
            "PhysicalTopology DDC 中继失败，已回滚 activePortId (reqId=\(ctx.requestId), group=\(ctx.groupId), rev \(ctx.revision)->\(rolledBack.revision), reason=\(reason))",
            category: .peer
        )
        onNotifyUser?(2, "信号源切换失败", "\(ctx.displayLabel)：\(reason)", 1)
    }

    private static func localizedDdcRelayError(_ error: String?) -> String {
        switch error {
        case "ddc_unsupported":
            return "对端显示器未开启 DDC/CI"
        case "display_not_found":
            return "对端未找到对应活跃显示器"
        case "ddc_write_unavailable":
            return "对端 DDC 写入通道不可用"
        case "ddc_write_failed":
            return "对端 DDC 硬件写入失败"
        case "timeout":
            return "对端 DDC 切源响应超时"
        default:
            return error ?? "请确认显示器已开启 DDC/CI"
        }
    }

    /// 切换非智能外接屏输入源（`UInt16` 便捷重载，自动匹配自定义 16-bit / 0xF4 端口规格）。
    func switchExternalDisplayInput(_ controller: ExternalDisplayController, to code: UInt16) {
        let spec: DdcInputPortSpec
        if let match = controller.inputOptions.first(where: { $0.code == code && $0.vcpOpcode == DdcVcpCode.inputSource }) {
            spec = match.spec
        } else if let match = controller.inputOptions.first(where: { $0.code == code }) {
            spec = match.spec
        } else {
            spec = DdcInputPortSpec(value: code)
        }
        switchExternalDisplayInput(controller, to: spec)
    }

    /// 切换非智能外接屏输入源（完整 `DdcInputPortSpec`，支持 16-bit 高位码与 LG `0xF4`）：
    /// 本机活跃 DDC 优先直写；若本机切离/休眠且对端在线匹配该屏，自动通过 Peer Link Control 接力切源。
    func switchExternalDisplayInput(_ controller: ExternalDisplayController, to spec: DdcInputPortSpec) {
        let peerMatch = peerLink.peerMatch(forDisplayKey: controller.displayKey)
        if controller.display.isActive, controller.switchInputSource(to: spec) {
            if let peerMatch, spec.isStandardInputVcp, peerMatch.peerAnchoredVcp60 == spec.value {
                let leavesLocalZero = willSwitchingDisplaysLeaveLocalZeroActive([controller.display.id])
                softKvm.notifyInputSourceSwitchedToPeer(
                    targetDisplayKey: peerMatch.peerDisplay.displayKey,
                    forceIfLocalZeroDisplay: leavesLocalZero
                )
            }
            return
        }
        if let peerMatch,
           peerMatch.peerDisplay.isActive,
           PhysicalTopologyEngine.canSendDdcRelayRequest(
               localIsSmartMonitor: controller.display.isSmartMonitor,
               peerDisplay: peerMatch.peerDisplay,
               peerOnline: peerLink.isConnected
           ) {
            peerLink.requestPeerDdcSwitch(
                pnpId: controller.display.pnpHardwareId,
                serialNumber: controller.display.serialNumber,
                targetDisplayKey: peerMatch.peerDisplay.displayKey,
                targetInputCode: spec.value,
                displayLabel: controller.displayName
            )
        }
    }

    /// 将标准 MCCS VCP 0x60 端口码映射为智能显示器 `InputSource`（用于全屏同步切源跨 Tier 联动）
    private static func mappedSmartInputSource(for spec: DdcInputPortSpec) -> InputSource? {
        guard spec.isStandardInputVcp else { return nil }
        switch spec.value {
        case 0x0F, 0x10: return .dp
        case 0x11: return .hdmi1
        case 0x12: return .hdmi2
        case 0x1B, 0x19, 0x1A, 0xD0: return .usbc
        default: return nil
        }
    }

    private static func mappedStandardDdcCodes(for source: InputSource) -> [UInt16] {
        switch source {
        case .dp: return [0x0F, 0x10]
        case .hdmi1: return [0x11]
        case .hdmi2: return [0x12]
        case .usbc: return [0x1B, 0x19, 0x1A, 0xD0]
        }
    }

    /// 全屏同步切源（由非智能 DDC 外接屏发起）：联动切换所有其他活跃 DDC 屏与在线智能屏
    func syncSwitchAllDisplays(initiatedBy controller: ExternalDisplayController, to spec: DdcInputPortSpec) {
        switchExternalDisplayInput(controller, to: spec)
        var switchedNames: [String] = [controller.displayName]

        for other in externalControllers where other.id != controller.id {
            guard other.display.isActive, other.backendKind == .ddc, other.capabilities.supportsInputSwitch else { continue }
            if let exact = other.inputOptions.first(where: { $0.spec == spec }) {
                switchExternalDisplayInput(other, to: exact.spec)
                switchedNames.append(other.displayName)
            } else if let byCode = other.inputOptions.first(where: { $0.code == spec.value }) {
                switchExternalDisplayInput(other, to: byCode.spec)
                switchedNames.append(other.displayName)
            }
        }

        if let smartSource = Self.mappedSmartInputSource(for: spec) {
            for smart in controllers where smart.online {
                cancelLocalSwitchWakeTask(for: smart.id)
                if isTargetPortOwnedByLocal(smartSource.sourceId, on: smart) {
                    ensureMonitorUnsoftDisconnectedForLocalSwitch(smart)
                    smart.switchSource(smartSource.sourceId) { [weak self] ok in
                        guard let self, ok else { return }
                        self.scheduleLocalSwitchWakeMonitor(for: smart, sourceId: smartSource.sourceId)
                    }
                } else {
                    smart.switchSource(smartSource.sourceId)
                }
                switchedNames.append(resolvedMonitorName(for: smart))
            }
        }

        if switchedNames.count >= 2 {
            let label = controller.inputOptions.first(where: { $0.spec == spec })?.label ?? spec.displayCodeString
            InputSwitchHUD.shared.show(
                symbolName: "display.2",
                title: "全屏同步切换至 \(label) · \(switchedNames.count) 台",
                subtitle: switchedNames.joined(separator: " + "),
                isOnline: true,
                targetDisplayId: controller.displayId
            )
        }
    }

    func pullBackDdcMonitorFromPeer(_ match: PeerMatchedDdcMonitor) {
        let localDisp = systemDisplays.first {
            $0.stableSettingsKey.caseInsensitiveCompare(match.local.displayKey) == .orderedSame
        }
        guard PhysicalTopologyEngine.canSendDdcRelayRequest(
            localIsSmartMonitor: localDisp?.isSmartMonitor ?? false,
            peerDisplay: match.peerDisplay,
            peerOnline: peerLink.isConnected
        ) else {
            return
        }
        peerLink.pullBackMonitorToLocal(match)
    }

    /// 凡是已映射到带 UUID 的智能物理屏的配置，立即固化 `linkedDisplayUUID / linkedVendorId / linkedModelId / linkedDisplayId`。
    /// 此后按 UUID 精确匹配；物理未连接（UUID 在线列表中不存在）的显示器不再回退到其他屏幕。
    private func syncLinkedDisplayIdentities() {
        let mapping = displayIdentityMapping
        var changed = false
        for controller in controllers {
            guard let displayId = mapping.displayIdByMonitorId[controller.id],
                  let display = systemDisplays.first(where: { $0.id == displayId }),
                  display.isSmartMonitor,
                  let uuid = display.displayUUID, !uuid.isEmpty else { continue }
            let profile = controller.profile
            if profile.linkedDisplayUUID == uuid,
               profile.linkedDisplayId == display.id,
               profile.linkedVendorId == display.vendorId,
               profile.linkedModelId == display.modelId {
                continue
            }
            var updated = profile
            updated.bindDisplayIdentity(to: display)
            controller.updateProfile(updated)
            changed = true
        }
        if changed {
            persistMonitors()
            objectWillChange.send()
        }
    }

    private func reloadSystemDisplaysSnapshot() {
        var names: [CGDirectDisplayID: String] = [:]
        for screen in NSScreen.screens {
            if let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber {
                names[num.uint32Value] = screen.localizedName
            }
        }
        let rawDisplays = displayManager.listDisplays(screenNames: names)
        systemDisplays = applyManualDiagonalOverrides(to: rawDisplays)
        let summary = displayManager.diagnosticSnapshotSummary(displays: systemDisplays)
        if summary != lastDisplaySnapshotSummary {
            lastDisplaySnapshotSummary = summary
            AppLogger.shared.info("显示拓扑变更: \(summary)", category: .displayPower)
        }
    }

    /// 防全黑自动恢复调度：当无任何活跃物理外接屏且未合盖、未处于手动拓扑重建窗口时，按 5 轮退避恢复内置屏/物理屏
    private func evaluateHeadlessDisplayRecovery() {
        let clamshellClosed = SystemDisplayManager.isClamshellClosed()
        let knownBuiltinIds = displayManager.knownBuiltinDisplayIds
        let shouldRecover = DisplayPowerPolicy.shouldAutoRecoverHeadless(
            displays: systemDisplays,
            isTopologyRebuildBusy: isTopologyRebuildBusy,
            isClamshellClosed: clamshellClosed,
            knownBuiltinIds: knownBuiltinIds
        )
        guard shouldRecover else {
            if headlessRecoveryTask != nil {
                let reason: String
                if isTopologyRebuildBusy {
                    reason = "手动拓扑重建中"
                } else if clamshellClosed {
                    reason = "合盖状态"
                } else {
                    reason = "已有活跃物理显示器或无需恢复"
                }
                AppLogger.shared.info("取消内置屏自动恢复调度（原因: \(reason)）", category: .displayPower)
            }
            headlessRecoveryGeneration &+= 1
            headlessRecoveryTask?.cancel()
            headlessRecoveryTask = nil
            headlessRecoveryCooldownRetryTask?.cancel()
            headlessRecoveryCooldownRetryTask = nil
            headlessRecoveryCooldownUntil = nil
            headlessRecoveryCooldownSignature = nil
            return
        }
        guard headlessRecoveryTask == nil else { return }

        let currentSnapshotSummary = displayManager.diagnosticSnapshotSummary(displays: systemDisplays)
        if let cooldownUntil = headlessRecoveryCooldownUntil,
           let cooldownSignature = headlessRecoveryCooldownSignature {
            if Date() < cooldownUntil && currentSnapshotSummary == cooldownSignature {
                return
            }
            headlessRecoveryCooldownRetryTask?.cancel()
            headlessRecoveryCooldownRetryTask = nil
            headlessRecoveryCooldownUntil = nil
            headlessRecoveryCooldownSignature = nil
        }

        headlessRecoveryCooldownRetryTask?.cancel()
        headlessRecoveryCooldownRetryTask = nil

        AppLogger.shared.warning(
            "检测到无活跃物理外接屏，启动内置屏自动恢复调度: \(currentSnapshotSummary)",
            category: .displayPower
        )

        headlessRecoveryGeneration &+= 1
        let generation = headlessRecoveryGeneration
        let attemptDelaysNs: [UInt64] = [
            200_000_000,
            450_000_000,
            900_000_000,
            1_500_000_000,
            2_500_000_000,
        ]
        headlessRecoveryTask = Task { @MainActor [weak self] in
            defer {
                if let self, self.headlessRecoveryGeneration == generation {
                    self.headlessRecoveryTask = nil
                }
            }

            for (index, delayNs) in attemptDelaysNs.enumerated() {
                try? await Task.sleep(nanoseconds: delayNs)
                guard let self, !Task.isCancelled else { return }

                self.reloadSystemDisplaysSnapshot()
                let nowClamshellClosed = SystemDisplayManager.isClamshellClosed()
                let stillNeedsRecovery = DisplayPowerPolicy.shouldAutoRecoverHeadless(
                    displays: self.systemDisplays,
                    isTopologyRebuildBusy: self.isTopologyRebuildBusy,
                    isClamshellClosed: nowClamshellClosed,
                    knownBuiltinIds: self.displayManager.knownBuiltinDisplayIds
                )
                guard stillNeedsRecovery else {
                    AppLogger.shared.info(
                        "防全黑自动恢复第 \(index + 1)/\(attemptDelaysNs.count) 轮前已不再需要恢复（clamshell=\(nowClamshellClosed ? "closed" : "open"), topologyBusy=\(self.isTopologyRebuildBusy)）",
                        category: .displayPower
                    )
                    return
                }

                // 前 2 轮仅使用 .forSession；第 3 轮起允许 .permanently 覆盖外部工具写入的持久禁用标记
                let allowPermanent = index >= 2
                let report = await self.displayManager.performHeadlessRecovery(
                    currentDisplays: self.systemDisplays,
                    allowPermanentBuiltinFallback: allowPermanent
                )
                let attemptsSummary = report.attempts.map { attempt in
                    "id=\(attempt.displayId)(builtin=\(attempt.isBuiltin ? 1 : 0),scope=\(attempt.scopeLabel),cfg=\(attempt.configureStatus),commit=\(attempt.commitStatus),activeAfter=\(attempt.isActiveAfterCommit ? 1 : 0))"
                }.joined(separator: "; ")
                AppLogger.shared.info(
                    "防全黑自动恢复尝试 \(index + 1)/\(attemptDelaysNs.count): allowPermanent=\(allowPermanent) targets=\(report.targets) activated=\(report.activatedDisplayId.map(String.init) ?? "nil") attempts=[\(attemptsSummary)]",
                    category: .displayPower
                )

                self.reloadSystemDisplaysSnapshot()
                let postClamshellClosed = SystemDisplayManager.isClamshellClosed()
                let stillPendingAfterAttempt = DisplayPowerPolicy.shouldAutoRecoverHeadless(
                    displays: self.systemDisplays,
                    isTopologyRebuildBusy: self.isTopologyRebuildBusy,
                    isClamshellClosed: postClamshellClosed,
                    knownBuiltinIds: self.displayManager.knownBuiltinDisplayIds
                )
                if report.succeeded || !stillPendingAfterAttempt {
                    AppLogger.shared.info(
                        "防全黑自动恢复成功（第 \(index + 1)/\(attemptDelaysNs.count) 轮, activated=\(report.activatedDisplayId.map(String.init) ?? "none")）: \(self.displayManager.diagnosticSnapshotSummary(displays: self.systemDisplays))",
                        category: .displayPower
                    )
                    return
                }
                guard !Task.isCancelled else { return }
            }

            if let self, !Task.isCancelled {
                let exhaustedSummary = self.displayManager.diagnosticSnapshotSummary(displays: self.systemDisplays)
                self.lastDisplaySnapshotSummary = exhaustedSummary
                self.headlessRecoveryCooldownUntil = Date().addingTimeInterval(60)
                self.headlessRecoveryCooldownSignature = exhaustedSummary
                AppLogger.shared.error(
                    "防全黑自动恢复 5 轮退避后仍未生效，进入 60s 同拓扑熔断冷却（到期将自动复查）: \(exhaustedSummary)",
                    category: .displayPower
                )
                self.scheduleHeadlessCooldownExpiryRecheck()
            }
        }
    }

    private func scheduleHeadlessCooldownExpiryRecheck() {
        headlessRecoveryCooldownRetryTask?.cancel()
        headlessRecoveryCooldownRetryTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 60_500_000_000)
            guard let self, !Task.isCancelled else { return }
            self.headlessRecoveryCooldownRetryTask = nil
            self.headlessRecoveryCooldownUntil = nil
            self.headlessRecoveryCooldownSignature = nil
            AppLogger.shared.info("防全黑自动恢复 60s 熔断冷却到期，触发重检", category: .displayPower)
            self.refreshSystemDisplays()
        }
    }

    private func scheduleDelayedDisconnectRecheck() {
        delayedDisconnectRecheckTask?.cancel()
        delayedDisconnectRecheckTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 550_000_000)
            guard let self, !Task.isCancelled else { return }
            self.delayedDisconnectRecheckTask = nil
            self.refreshSystemDisplays()
        }
    }

    func canDisableSystemDisplay(_ displayId: CGDirectDisplayID) -> Bool {
        if DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) {
            return true
        }
        let hasPeerActive = (peerLink.peerTopology?.activeDisplayCount ?? 0) >= 1
        let isSwitchableOrMerged: Bool = {
            guard let disp = systemDisplays.first(where: { $0.id == displayId }) else { return false }
            let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
            let resolved = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
            return resolved.monitors.contains { mon in
                guard let lk = mon.localDisplayKey,
                      lk.caseInsensitiveCompare(disp.stableSettingsKey) == .orderedSame else {
                    return false
                }
                return mon.merged || mon.hardwareSwitchKind != .none
            }
        }()
        return PhysicalTopologyEngine.canDisableSystemDisplayForPowerControl(
            displayId: displayId,
            among: systemDisplays,
            peerConnected: peerLink.isConnected,
            hasCrossHostDisplayOrSwitch: hasPeerActive || isSwitchableOrMerged
        )
    }

    func setSystemDisplayEnabled(
        _ displayId: CGDirectDisplayID,
        enabled: Bool,
        syncTopologyActivePort: Bool = true
    ) {
        displayPowerError = nil
        AppLogger.shared.info("用户操作屏幕开关: displayId=\(displayId) enabled=\(enabled)", category: .displayPower)
        if !enabled && !canDisableSystemDisplay(displayId) {
            displayPowerError = "至少需保留一台开启的显示器"
            AppLogger.shared.warning("拒绝关闭屏幕 displayId=\(displayId)：至少需保留一台开启的物理显示器", category: .displayPower)
            return
        }
        let targetController = resolvedMonitor(for: displayId)
        let displayKeyBefore = systemDisplays.first(where: { $0.id == displayId })?.stableSettingsKey
        if !enabled && !DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) {
            // 互联在线下关闭本机最后 1 块活跃物理屏：底层静默跳过会引发 0-屏错误的 CGSConfigureDisplayEnabled(false)
            AppLogger.shared.info(
                "互联在线下关闭最后 1 块活跃物理屏 displayId=\(displayId)，底层静默跳过 0-屏 CGS 禁用",
                category: .displayPower
            )
            if syncTopologyActivePort,
               let key = displayKeyBefore, !key.isEmpty, key != "0000:0000:00000000" {
                peerLink.noteManualLocalDisplayPowerChanged(displayKey: key, enabled: false)
            }
            return
        }
        let ok = displayManager.setDisplayEnabled(displayId, enabled: enabled, currentDisplays: systemDisplays)
        var deferredManualToggleSync = false
        if ok {
            if enabled {
                if let targetController {
                    let effSrc = targetController.switchingTargetSource ?? targetController.currentSource
                    let effPort = targetController.effectiveLocalPort
                    rustAutoDisconnectedMonitorIds.remove(targetController.id)
                    offHostDisconnectState.noteUserManualEnable(
                        monitorId: targetController.id,
                        effectiveSource: effSrc,
                        effectiveLocalPort: effPort
                    )
                    if softKvm.kvmEngineBackend == .rustCoreV3 {
                        softKvm.rustSynergyBridge?.offHostNoteManualOverride(
                            monitorId: targetController.id.uuidString,
                            displayId: displayId,
                            enabled: true,
                            effectiveSource: effSrc.map { UInt16(clamping: $0) },
                            effectiveLocalPort: effPort.map { UInt16(clamping: $0) }
                        )
                    }
                    targetController.autoSoftDisconnectPin = nil
                    targetController.reconcilePortHost()
                } else {
                    offHostDisconnectState.noteUserManualEnableByDisplayId(displayId)
                    if softKvm.kvmEngineBackend == .rustCoreV3 {
                        softKvm.rustSynergyBridge?.offHostNoteManualOverride(
                            monitorId: nil,
                            displayId: displayId,
                            enabled: true
                        )
                    }
                }
            } else if let targetController {
                rustAutoDisconnectedMonitorIds.remove(targetController.id)
                offHostDisconnectState.noteUserManualDisable(monitorId: targetController.id)
                if softKvm.kvmEngineBackend == .rustCoreV3 {
                    softKvm.rustSynergyBridge?.offHostNoteManualOverride(
                        monitorId: targetController.id.uuidString,
                        displayId: displayId,
                        enabled: false
                    )
                }
                targetController.autoSoftDisconnectPin = nil
            }
            if syncTopologyActivePort {
                let isValidKey: (String?) -> Bool = { key in
                    guard let key, !key.isEmpty, key != "0000:0000:00000000" else { return false }
                    return true
                }
                var resolvedKey = displayKeyBefore
                if !isValidKey(resolvedKey),
                   let linked = targetController?.profile.linkedDisplayUUID,
                   isValidKey(linked) {
                    resolvedKey = linked
                }
                if !isValidKey(resolvedKey), enabled {
                    let liveKey = displayManager.listDisplays().first(where: { $0.id == displayId })?.stableSettingsKey
                    if isValidKey(liveKey) {
                        resolvedKey = liveKey
                    }
                }
                if let key = resolvedKey, isValidKey(key) {
                    peerLink.noteManualLocalDisplayPowerChanged(displayKey: key, enabled: enabled)
                } else if enabled {
                    deferredManualToggleSync = true
                }
            }
        } else {
            displayPowerError = enabled ? "无法开启该显示器（请确认物理连接或是否处于合盖状态）" : "无法关闭该显示器"
            AppLogger.shared.warning("屏幕开关执行失败: displayId=\(displayId) enabled=\(enabled)", category: .displayPower)
        }
        // 给 WindowServer 短暂重组时间后再刷新拓扑状态
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
            guard let self else { return }
            self.refreshSystemDisplays()
            var triggeredViaManualToggle = false
            if deferredManualToggleSync,
               let key = self.systemDisplays.first(where: { $0.id == displayId })?.stableSettingsKey,
               !key.isEmpty,
               key != "0000:0000:00000000" {
                self.peerLink.noteManualLocalDisplayPowerChanged(displayKey: key, enabled: true)
                triggeredViaManualToggle = true
            }
            if ok && enabled && !triggeredViaManualToggle {
                self.peerLink.scheduleSoftReconnectCustodyPipeline()
            }
        }
    }

    // MARK: - Pillar C: Inspector 显示器直控（旋转 / 分辨率与 HiDPI / 刷新率）

    /// Inspector 直接修改外接活跃物理屏旋转角度（0/90/180/270）：
    /// 权威更新 `canonicalOrigins`（含同 `mergedGroup` 兄弟物理方向与宽高转置）、广播 `0x11` 并异步跑完 Stage 1–3 托管流水线。
    @discardableResult
    func setDisplayRotationFromInspector(
        displayId: CGDirectDisplayID,
        degrees: Int,
        completion: ((Bool) -> Void)? = nil
    ) -> Bool {
        guard [0, 90, 180, 270].contains(degrees),
              let display = systemDisplays.first(where: { $0.id == displayId }),
              display.isPhysical,
              !display.isBuiltin,
              display.isActive,
              display.isOnline,
              !displayManager.isTrackedDisabled(displayId),
              displayManager.canRotateDisplay(displayId) else {
            return false
        }

        return peerLink.commitInspectorDisplayRotation(display: display, degrees: degrees) { [weak self] ok in
            self?.refreshSystemDisplays()
            completion?(ok)
        }
    }

    /// Inspector 直接修改本机活跃物理屏分辨率与 HiDPI 模式（`packedModeId = ((w & 0x7FFF) << 16) | ((h & 0x7FFF) << 1) | (hidpi ? 1 : 0)`）：
    /// 保持当前刷新率（若不可用则自动选同桶最高可用 Hz），以 `.permanently` 写回并权威持久化 + 广播 `0x11`。
    @discardableResult
    func setDisplayModeFromInspector(
        displayId: CGDirectDisplayID,
        packedModeId: UInt32
    ) -> Bool {
        let unpacked = DisplayModeOptionSnapshot.unpackId(packedModeId)
        guard unpacked.width > 0, unpacked.height > 0,
              let display = systemDisplays.first(where: { $0.id == displayId }),
              display.isPhysical,
              display.isActive,
              display.isOnline,
              !displayManager.isTrackedDisabled(displayId) else {
            return false
        }

        peerLink.suppressOsLayoutPush(for: 3.5)
        let ok = displayManager.restoreDisplayMode(
            displayId,
            targetLogicalWidth: unpacked.width,
            targetLogicalHeight: unpacked.height,
            preferHiDPI: unpacked.hidpi,
            targetRefreshRateHz: display.refreshRateHz,
            effectiveRotationDegrees: display.normalizedRotation,
            configureOption: .permanently
        )
        guard ok else { return false }

        reloadSystemDisplaysSnapshot()
        let updated = systemDisplays.first(where: { $0.id == displayId }) ?? display
        let custody = DisplayModeCustody(
            logicalWidth: unpacked.width,
            logicalHeight: unpacked.height,
            pixelWidth: updated.nativePixelWidth > 0 ? updated.nativePixelWidth : nil,
            pixelHeight: updated.nativePixelHeight > 0 ? updated.nativePixelHeight : nil,
            preferHiDPI: unpacked.hidpi,
            refreshRateHz: updated.refreshRateHz ?? display.refreshRateHz,
            nativePixelWidth: updated.panelMaxPixelWidth,
            nativePixelHeight: updated.panelMaxPixelHeight
        )
        peerLink.commitInspectorDisplayModeCustody(
            displayKey: updated.stableSettingsKey,
            updatedSystemDisplays: systemDisplays,
            modeCustody: custody,
            reprojectOriginsIfMultiDisplay: true
        )
        return true
    }

    /// Inspector 直接修改本机活跃物理屏刷新率（保持当前逻辑分辨率与 HiDPI 状态）：
    /// 以 `.permanently` 写回并权威持久化 + 广播 `0x11`。
    @discardableResult
    func setDisplayRefreshRateFromInspector(
        displayId: CGDirectDisplayID,
        hz: Int
    ) -> Bool {
        guard hz > 0,
              let display = systemDisplays.first(where: { $0.id == displayId }),
              display.isPhysical,
              display.isActive,
              display.isOnline,
              !displayManager.isTrackedDisabled(displayId) else {
            return false
        }

        let liveMode = CGDisplayCopyDisplayMode(displayId)
        let curW = liveMode?.width ?? ((display.bounds.width > 0) ? Int(display.bounds.width.rounded()) : display.width)
        let curH = liveMode?.height ?? ((display.bounds.height > 0) ? Int(display.bounds.height.rounded()) : display.height)
        guard curW > 0, curH > 0 else { return false }
        let curIsHiDPI: Bool = {
            if let m = liveMode {
                return m.pixelWidth >= m.width * 2 && m.pixelHeight >= m.height * 2
            }
            return display.isCurrentModeHiDPI
        }()

        peerLink.suppressOsLayoutPush(for: 3.5)
        let ok = displayManager.restoreDisplayMode(
            displayId,
            targetLogicalWidth: curW,
            targetLogicalHeight: curH,
            preferHiDPI: curIsHiDPI,
            targetRefreshRateHz: hz,
            effectiveRotationDegrees: display.normalizedRotation,
            configureOption: .permanently
        )
        guard ok else { return false }

        reloadSystemDisplaysSnapshot()
        let updated = systemDisplays.first(where: { $0.id == displayId }) ?? display
        let custody = DisplayModeCustody(
            logicalWidth: curW,
            logicalHeight: curH,
            pixelWidth: updated.nativePixelWidth > 0 ? updated.nativePixelWidth : nil,
            pixelHeight: updated.nativePixelHeight > 0 ? updated.nativePixelHeight : nil,
            preferHiDPI: curIsHiDPI,
            refreshRateHz: updated.refreshRateHz ?? hz,
            nativePixelWidth: updated.panelMaxPixelWidth,
            nativePixelHeight: updated.panelMaxPixelHeight
        )
        peerLink.commitInspectorDisplayModeCustody(
            displayKey: updated.stableSettingsKey,
            updatedSystemDisplays: systemDisplays,
            modeCustody: custody,
            reprojectOriginsIfMultiDisplay: false
        )
        return true
    }

    private enum HardwareSwitchDispatchResult {
        case notAttempted
        case switchedLocally
        case pendingLocalDdcWrite(
            token: UUID,
            groupId: String,
            localDisplayKeys: [String],
            targetIsLocal: Bool,
            requestedInputCode: UInt16,
            isStandardInputVcp: Bool,
            displayLabel: String
        )
        case pendingPeerDdcRelay(
            requestId: String,
            groupId: String,
            localDisplayKeys: [String],
            targetIsLocal: Bool,
            requestedInputCode: UInt16,
            displayLabel: String
        )
    }

    func reconcilePhysicalTopologyActivePorts(
        config: PhysicalTopologyConfig,
        previousConfig: PhysicalTopologyConfig,
        changedGroups: [PhysicalMergedGroup],
        targetStandaloneEndpointKey: String?,
        isLocalInitiated: Bool,
        manualMarkOnly: Bool = false
    ) -> PhysicalTopologyActivateOutcome {
        let effectiveManualMarkOnly = manualMarkOnly || config.manualAttributionOnly
        let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolvedTopo = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)

        var switchedGroupIds = Set<String>()
        var pendingLocalDdcByGroupId: [String: (
            token: UUID,
            localDisplayKeys: [String],
            targetIsLocal: Bool,
            requestedInputCode: UInt16,
            isStandardInputVcp: Bool,
            displayLabel: String
        )] = [:]
        var pendingRelaysByGroupId: [String: (
            requestId: String,
            localDisplayKeys: [String],
            targetIsLocal: Bool,
            requestedInputCode: UInt16,
            displayLabel: String
        )] = [:]
        var hardwareSwitchedAny = false
        let prevPeerReturnGrace = offHostDisconnectState.peerReturnToLocalByMonitorId

        if !effectiveManualMarkOnly {
            for group in changedGroups {
                switch attemptHardwareSwitchForMergedGroup(group, isLocalInitiated: isLocalInitiated) {
                case .switchedLocally:
                    switchedGroupIds.insert(group.groupId)
                    hardwareSwitchedAny = true
                case .pendingLocalDdcWrite(let token, let gid, let localKeys, let targetIsLocal, let code, let isStdVcp, let label):
                    pendingLocalDdcByGroupId[gid] = (token, localKeys, targetIsLocal, code, isStdVcp, label)
                case .pendingPeerDdcRelay(let reqId, let gid, let localKeys, let targetIsLocal, let code, let label):
                    pendingRelaysByGroupId[gid] = (reqId, localKeys, targetIsLocal, code, label)
                case .notAttempted:
                    break
                }
            }
            if changedGroups.isEmpty, let standaloneEp = targetStandaloneEndpointKey {
                switch attemptHardwareSwitchForStandaloneEndpoint(
                    standaloneEp,
                    config: config,
                    isLocalInitiated: isLocalInitiated
                ) {
                case .switchedLocally:
                    hardwareSwitchedAny = true
                case .pendingLocalDdcWrite(let token, let gid, let localKeys, let targetIsLocal, let code, let isStdVcp, let label):
                    pendingLocalDdcByGroupId[gid] = (token, localKeys, targetIsLocal, code, isStdVcp, label)
                case .pendingPeerDdcRelay(let reqId, let gid, let localKeys, let targetIsLocal, let code, let label):
                    pendingRelaysByGroupId[gid] = (reqId, localKeys, targetIsLocal, code, label)
                case .notAttempted:
                    break
                }
            }
        }

        let actions = PhysicalTopologyEngine.computeActivePortOsActions(
            changedMergedGroups: changedGroups,
            targetStandaloneEndpointKey: targetStandaloneEndpointKey,
            localHostId: peerLink.localHostId,
            localDisplays: systemDisplays,
            isTrackedDisabled: { [weak self] id in
                self?.displayManager.isTrackedDisabled(id) ?? false
            }
        )

        // 先为本机每个 displayKey 建立其所属 changedGroup 索引
        var groupByLowerLocalKey: [String: PhysicalMergedGroup] = [:]
        for group in changedGroups {
            for k in localDisplayKeys(in: group) {
                groupByLowerLocalKey[k.lowercased()] = group
            }
        }

        var deferredDisableIdsByGroupId: [String: [CGDirectDisplayID]] = [:]
        var blockedByAntiHeadless = false
        var performedAny = false

        if !effectiveManualMarkOnly && (hardwareSwitchedAny || !pendingLocalDdcByGroupId.isEmpty || !pendingRelaysByGroupId.isEmpty) {
            peerLink.suppressOsLayoutPush(for: 6.0)
        }

        for action in actions {
            switch action {
            case .enable(let displayId, _):
                peerLink.suppressOsLayoutPush(for: 6.0)
                setSystemDisplayEnabled(displayId, enabled: true, syncTopologyActivePort: false)
                performedAny = true

            case .disable(let displayId, let displayKey):
                if effectiveManualMarkOnly {
                    AppLogger.shared.info(
                        "PhysicalTopology 纯手动归属校正 (value=2 / manualAttributionOnly)，跳过 OS 软断开 displayId=\(displayId)",
                        category: .displayPower
                    )
                    continue
                }

                let group = groupByLowerLocalKey[displayKey.lowercased()]
                if let gid = group?.groupId,
                   pendingRelaysByGroupId[gid] != nil || pendingLocalDdcByGroupId[gid] != nil {
                    // 等待对端 0x13 DdcRelayAck 或本机 DDC I2C 异步写入完成后再决定是否执行本机软断开
                    deferredDisableIdsByGroupId[gid, default: []].append(displayId)
                    continue
                }

                let groupHardwareSwitched: Bool = {
                    if let gid = group?.groupId {
                        return switchedGroupIds.contains(gid)
                    }
                    return hardwareSwitchedAny
                }()
                let switchKind: HardwareSwitchKind = {
                    if let gid = group?.groupId,
                       let mon = resolvedTopo.monitors.first(where: { $0.groupId == gid || $0.stableKey == "grp:\(gid)" }) {
                        return mon.hardwareSwitchKind
                    }
                    if let mon = resolvedTopo.monitors.first(where: {
                        $0.localDisplayKey?.caseInsensitiveCompare(displayKey) == .orderedSame
                    }) {
                        return mon.hardwareSwitchKind
                    }
                    return .none
                }()

                // 绝对红线：hardwareSwitched == false 且无硬件切源通道，或远端 0x11 下的非 Smart DDC 屏，严禁调用 OS 软断开！
                guard PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(
                    hardwareSwitched: groupHardwareSwitched,
                    isLocalInitiated: isLocalInitiated,
                    hardwareSwitchKind: switchKind,
                    manualMarkOnly: effectiveManualMarkOnly
                ) else {
                    AppLogger.shared.info(
                        "PhysicalTopology 拦截 OS 软断开 (displayId=\(displayId), hardwareSwitched=\(groupHardwareSwitched), localInitiated=\(isLocalInitiated), switchKind=\(switchKind.rawValue))",
                        category: .displayPower
                    )
                    continue
                }

                if performedAny {
                    refreshSystemDisplays()
                }
                // 切源导致最后 1 块活跃物理屏需断开时：底层静默跳过 0-屏 CGS API，不报错、不回滚
                guard DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays) else {
                    blockedByAntiHeadless = true
                    AppLogger.shared.info(
                        "PhysicalTopology activePortId (rev=\(config.revision)) 切源至对端涉及本机最后 1 块活跃屏 displayId=\(displayId)，底层静默跳过 0-屏 CGS 禁用并保持切源归属转移",
                        category: .displayPower
                    )
                    continue
                }
                peerLink.suppressOsLayoutPush(for: 6.0)
                setSystemDisplayEnabled(displayId, enabled: false, syncTopologyActivePort: false)
                performedAny = true
            }
        }

        // 登记异步本机 DDC I2C 写入完成门控上下文（I2C 成功后才补执行 OS 软断开，失败回滚 activePortId）
        for (gid, localDdc) in pendingLocalDdcByGroupId {
            let disableIds = deferredDisableIdsByGroupId[gid] ?? []
            let ctx = PendingLocalDdcSwitchContext(
                token: localDdc.token,
                revision: config.revision,
                groupId: gid,
                displayIdsToDisable: disableIds,
                localDisplayKeysForAnchor: localDdc.localDisplayKeys,
                targetIsLocal: localDdc.targetIsLocal,
                requestedInputCode: localDdc.requestedInputCode,
                isStandardInputVcp: localDdc.isStandardInputVcp,
                previousConfig: previousConfig,
                displayLabel: localDdc.displayLabel
            )
            pendingLocalDdcSwitches[localDdc.token] = ctx
        }

        // 登记异步 0x13 DdcRelayAck 等待上下文与 3.0s 超时回滚任务
        for (gid, relay) in pendingRelaysByGroupId {
            let disableIds = deferredDisableIdsByGroupId[gid] ?? []
            let reqId = relay.requestId
            let timeoutItem = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self,
                          let expired = self.pendingDdcRelayContexts.removeValue(forKey: reqId) else {
                        return
                    }
                    self.rollbackPendingDdcRelayContext(expired, reason: Self.localizedDdcRelayError("timeout"))
                }
            }
            let ctx = PendingDdcRelayContext(
                requestId: reqId,
                revision: config.revision,
                groupId: gid,
                displayIdsToDisable: disableIds,
                localDisplayKeysForAnchor: relay.localDisplayKeys,
                targetIsLocal: relay.targetIsLocal,
                requestedInputCode: relay.requestedInputCode,
                previousConfig: previousConfig,
                displayLabel: relay.displayLabel,
                timeoutWorkItem: timeoutItem
            )
            pendingDdcRelayContexts[reqId] = ctx
            DispatchQueue.main.asyncAfter(deadline: .now() + 3.0, execute: timeoutItem)
        }

        let peerReturnGraceChanged = (offHostDisconnectState.peerReturnToLocalByMonitorId != prevPeerReturnGrace)
        if performedAny {
            refreshSystemDisplays()
        } else if peerReturnGraceChanged {
            lastPeerVisibleOwnershipSignature = buildPeerVisibleOwnershipSignature()
            syncPeerLinkTopology(fromOsDisplayChange: false)
            evaluateOffHostDisconnect()
        }
        return PhysicalTopologyEngine.evaluateActivationOutcome(
            hardwareSwitched: hardwareSwitchedAny,
            blockedByAntiHeadless: blockedByAntiHeadless,
            isLocalInitiated: isLocalInitiated
        )
    }

    private func localDisplayKeys(in group: PhysicalMergedGroup) -> [String] {
        let localHostId = peerLink.localHostId
        var seen = Set<String>()
        var keys: [String] = []
        let allEndpoints = group.endpointKeys + group.ports.compactMap(\.endpointKey)
        for ep in allEndpoints {
            guard let parsed = PhysicalTopologyConfig.parseEndpointKey(ep),
                  parsed.hostId == localHostId else { continue }
            let lowered = parsed.displayKey.lowercased()
            if seen.insert(lowered).inserted {
                keys.append(parsed.displayKey)
            }
        }
        return keys
    }

    private func findSmartMonitorController(matchingDisplayKeys localKeys: [String]) -> MonitorController? {
        guard !localKeys.isEmpty else { return nil }
        let loweredSet = Set(localKeys.map { $0.lowercased() })
        let mapping = displayIdentityMapping.displayIdByMonitorId
        for controller in controllers {
            if let disp = resolvedSystemDisplay(for: controller),
               loweredSet.contains(disp.stableSettingsKey.lowercased()) {
                return controller
            }
            if let did = mapping[controller.id],
               let disp = systemDisplays.first(where: { $0.id == did }),
               loweredSet.contains(disp.stableSettingsKey.lowercased()) {
                return controller
            }
            if let uuid = controller.profile.linkedDisplayUUID,
               loweredSet.contains(uuid.lowercased()) {
                return controller
            }
        }
        return nil
    }

    private func findExternalDdcController(matchingDisplayKeys localKeys: [String]) -> ExternalDisplayController? {
        guard !localKeys.isEmpty else { return nil }
        let loweredSet = Set(localKeys.map { $0.lowercased() })
        return externalControllers.first { ext in
            !ext.display.isSmartMonitor
                && loweredSet.contains(ext.displayKey.lowercased())
                && ext.backendKind == .ddc
                && ext.capabilities.supportsInputSwitch
        }
    }

    private func peerDescriptor(in group: PhysicalMergedGroup) -> PeerDisplayDescriptor? {
        guard let peerTopo = peerLink.peerTopology else { return nil }
        let peerEps = (group.endpointKeys + group.ports.compactMap(\.endpointKey))
            .compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
            .filter { $0.hostId != peerLink.localHostId }
        for ep in peerEps {
            if let desc = peerTopo.displays.first(where: {
                $0.displayKey.caseInsensitiveCompare(ep.displayKey) == .orderedSame
            }) {
                return desc
            }
        }
        return nil
    }

    private func attemptHardwareSwitchForMergedGroup(
        _ group: PhysicalMergedGroup,
        isLocalInitiated: Bool
    ) -> HardwareSwitchDispatchResult {
        guard let activePortId = group.activePortId,
              let targetPort = group.ports.first(where: { $0.portId == activePortId }) else {
            return .notAttempted
        }
        let localKeys = localDisplayKeys(in: group)
        guard !localKeys.isEmpty else { return .notAttempted }
        let targetIsLocal = (targetPort.hostId == peerLink.localHostId)

        // Tier 1: 已配对且在线的智能屏（BLE / ADB 硬件切源）
        if let smart = findSmartMonitorController(matchingDisplayKeys: localKeys), smart.online {
            // 收到对端 0x11 时，若对端已持有在线智能直控通道，跳过重复 BLE/ADB 下发，仅执行本机 OS 软断开/恢复
            if !isLocalInitiated,
               let peerDesc = peerDescriptor(in: group),
               let peerTopo = peerLink.peerTopology {
                let peerClaimedIds = Set((peerTopo.smartPortClaims ?? []).compactMap { Config.normalizeDeviceId($0.smartMonitorId) })
                let smartId = Config.normalizeDeviceId(smart.profile.bluetooth.deviceId)
                let peerSmartId = Config.normalizeDeviceId(peerDesc.smartMonitorId)
                let peerOwnsControl = (smartId != nil && peerClaimedIds.contains(smartId!))
                    || (peerSmartId != nil && peerClaimedIds.contains(peerSmartId!))
                    || peerLink.handoff.panels.contains(where: {
                        $0.online && !$0.displayKey.isEmpty
                            && $0.displayKey.caseInsensitiveCompare(peerDesc.displayKey) == .orderedSame
                    })
                if peerOwnsControl {
                    if targetIsLocal {
                        cancelLocalSwitchWakeTask(for: smart.id)
                        ensureMonitorUnsoftDisconnectedForLocalSwitch(smart)
                        let expectedLocalPort = smart.effectiveLocalPort ?? smart.lockedLocalPort
                        let now = ProcessInfo.processInfo.systemUptime
                        offHostDisconnectState.notePeerInitiatedReturnToLocal(
                            monitorId: smart.id,
                            expectedLocalPort: expectedLocalPort,
                            staleSourceAtReturn: smart.currentSource,
                            now: now
                        )
                        smart.refresh()
                        AppLogger.shared.info(
                            "PhysicalTopology Tier 1 收到对端 0x11 切回本机，对端已持有智能屏直控通道：解除软断开、登记回切宽限并主动刷新信号源 [\(smart.profile.displayName)] (expectedLocalPort=\(expectedLocalPort.map(String.init) ?? "-"), staleSource=\(smart.currentSource.map(String.init) ?? "-"))",
                            category: .peer
                        )
                        return .switchedLocally
                    } else {
                        offHostDisconnectState.clearPeerInitiatedReturnToLocal(monitorId: smart.id)
                        AppLogger.shared.info(
                            "PhysicalTopology Tier 1 收到对端 0x11 切至对端，对端已持有智能屏直控通道：清除回切宽限并跳过重复硬件下发 [\(smart.profile.displayName)]",
                            category: .peer
                        )
                        return .switchedLocally
                    }
                }
            }
            let peerPortIds = smart.portHosts.filter { $0.value == .win }.map(\.key)
            if let targetSource = PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                portKind: targetPort.kind,
                label: targetPort.label,
                supportedSourceIds: smart.supportedInputs.map(Set.init),
                localPortSourceId: smart.effectiveLocalPort ?? smart.lockedLocalPort,
                peerPortSourceIds: peerPortIds,
                targetIsLocal: targetIsLocal
            ) {
                cancelLocalSwitchWakeTask(for: smart.id)
                if targetIsLocal {
                    ensureMonitorUnsoftDisconnectedForLocalSwitch(smart)
                    smart.switchSource(targetSource.sourceId) { [weak self] ok in
                        guard let self, ok else { return }
                        self.scheduleLocalSwitchWakeMonitor(for: smart, sourceId: targetSource.sourceId)
                    }
                } else {
                    offHostDisconnectState.clearPeerInitiatedReturnToLocal(monitorId: smart.id)
                    smart.switchSource(targetSource.sourceId)
                }
                AppLogger.shared.info(
                    "PhysicalTopology Tier 1 智能屏硬件切源: [\(smart.profile.displayName)] -> \(targetSource.displayName) (port=\(targetPort.label), localInitiated=\(isLocalInitiated))",
                    category: .peer
                )
                return .switchedLocally
            }
        }

        let localDisp = systemDisplays.first { disp in
            localKeys.contains { $0.caseInsensitiveCompare(disp.stableSettingsKey) == .orderedSame }
        }
        let peerMatch = localKeys.compactMap { peerLink.peerMatch(forDisplayKey: $0) }.first
        let peerDesc = peerMatch?.peerDisplay ?? peerDescriptor(in: group)

        // 严禁对未配对白名单智能显示器发送本地 DDC 或跨机 0x12 中继
        if localDisp?.isSmartMonitor == true || peerDesc?.isSmartMonitor == true {
            return .notAttempted
        }

        // 接收对端 0x11（!isLocalInitiated）时，绝不在 0x11 中抢先对非智能 DDC 屏执行本地 DDC 写或软断开，
        // 必须保持活跃以接收紧随其后的 0x12 DdcRelayRequest，待 I2C 完成后再由 0x12 闭环处理软断开。
        guard isLocalInitiated else {
            AppLogger.shared.info(
                "PhysicalTopology 对端发起 0x11，普通 DDC 屏不抢跑本地写与软断开，等待 0x12 接力 (display=\(localDisp?.name ?? localKeys.first ?? "unknown"))",
                category: .peer
            )
            return .notAttempted
        }

        // Tier 2: DDC/CI VCP 0x60 本机直发（异步等待 I2C 完成后再软断开）或 Peer 中继切源
        let ext = findExternalDdcController(matchingDisplayKeys: localKeys)
        let spec = PhysicalTopologyHardwareSwitchMapper.resolveDdcInputSpec(
            portKind: targetPort.kind,
            label: targetPort.label,
            availableOptions: ext?.inputOptions ?? [],
            targetIsLocal: targetIsLocal,
            anchoredLocalCode: ext?.anchoredLocalInputCode ?? ext?.settings.lastAnchoredLocalInputCode ?? peerMatch?.local.anchoredLocalVcp60,
            peerAnchoredCode: peerMatch?.peerAnchoredVcp60 ?? (peerDesc?.anchoredVcp60 != 0 ? peerDesc?.anchoredVcp60 : nil)
        )

        if let ext, ext.display.isActive, let spec {
            let token = UUID()
            if ext.switchInputSource(to: spec, completion: { [weak self] ok in
                Task { @MainActor [weak self] in
                    self?.handleLocalDdcSwitchCompleted(token: token, ok: ok)
                }
            }) {
                AppLogger.shared.info(
                    "PhysicalTopology Tier 2a DDC 本机直发切源已入队等待 I2C 完成: [\(ext.displayName)] -> \(spec.displayCodeString) (port=\(targetPort.label), token=\(token.uuidString.prefix(8)))",
                    category: .peer
                )
                return .pendingLocalDdcWrite(
                    token: token,
                    groupId: group.groupId,
                    localDisplayKeys: localKeys,
                    targetIsLocal: targetIsLocal,
                    requestedInputCode: spec.value,
                    isStandardInputVcp: spec.isStandardInputVcp,
                    displayLabel: ext.displayName
                )
            }
        }
        if PhysicalTopologyEngine.canSendDdcRelayRequest(
            localIsSmartMonitor: localDisp?.isSmartMonitor ?? false,
            peerDisplay: peerDesc,
            peerOnline: peerLink.isConnected
        ) {
            if targetIsLocal,
               let peerMatch,
               let localAnchored = peerMatch.local.anchoredLocalVcp60,
               localAnchored != 0 {
                if let reqId = peerLink.pullBackMonitorToLocalWithRequestId(peerMatch) {
                    AppLogger.shared.info(
                        "PhysicalTopology Tier 2 DDC Peer 接力拉回本机 (等待 0x13 ACK): [\(peerMatch.local.displayName)] -> 0x\(String(format: "%02X", localAnchored))",
                        category: .peer
                    )
                    return .pendingPeerDdcRelay(
                        requestId: reqId,
                        groupId: group.groupId,
                        localDisplayKeys: localKeys,
                        targetIsLocal: true,
                        requestedInputCode: localAnchored,
                        displayLabel: peerMatch.local.displayName
                    )
                }
            } else if let spec, spec.value != 0 {
                let peerEpDisplayKey = peerDesc?.displayKey ?? ""
                let pnpId = peerMatch?.local.pnpId ?? ext?.display.pnpHardwareId ?? localDisp?.pnpHardwareId ?? ""
                let serial = peerMatch?.local.serialNumber ?? ext?.display.serialNumber ?? localDisp?.serialNumber ?? 0
                let label = ext?.displayName ?? peerMatch?.local.displayName ?? localDisp?.name ?? "外接显示器"
                if !pnpId.isEmpty || !peerEpDisplayKey.isEmpty {
                    if let reqId = peerLink.sendPeerDdcRelayRequest(
                        pnpId: pnpId,
                        serialNumber: serial,
                        targetDisplayKey: peerEpDisplayKey,
                        targetInputCode: spec.value,
                        displayLabel: label
                    ) {
                        AppLogger.shared.info(
                            "PhysicalTopology Tier 2 DDC Peer 接力切源 (等待 0x13 ACK): [\(label)] -> \(spec.displayCodeString) (port=\(targetPort.label))",
                            category: .peer
                        )
                        return .pendingPeerDdcRelay(
                            requestId: reqId,
                            groupId: group.groupId,
                            localDisplayKeys: localKeys,
                            targetIsLocal: targetIsLocal,
                            requestedInputCode: spec.value,
                            displayLabel: label
                        )
                    }
                }
            }
        }

        return .notAttempted
    }

    private func attemptHardwareSwitchForStandaloneEndpoint(
        _ endpointKey: String,
        config: PhysicalTopologyConfig,
        isLocalInitiated: Bool
    ) -> HardwareSwitchDispatchResult {
        guard let parsed = PhysicalTopologyConfig.parseEndpointKey(endpointKey),
              parsed.hostId == peerLink.localHostId else {
            return .notAttempted
        }
        let localKeys = [parsed.displayKey]
        let override = config.standaloneOverrides.first(where: { $0.endpointKey == endpointKey })
        let targetPort = override?.activePortId.flatMap { aid in
            override?.ports.first(where: { $0.portId == aid })
        } ?? override?.ports.first(where: { $0.endpointKey == endpointKey })

        if let smart = findSmartMonitorController(matchingDisplayKeys: localKeys), smart.online {
            let targetSource: InputSource?
            if let targetPort {
                targetSource = PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                    portKind: targetPort.kind,
                    label: targetPort.label,
                    supportedSourceIds: smart.supportedInputs.map(Set.init),
                    localPortSourceId: smart.effectiveLocalPort ?? smart.lockedLocalPort,
                    targetIsLocal: true
                )
            } else if let localPortId = smart.effectiveLocalPort ?? smart.lockedLocalPort {
                targetSource = InputSource.from(sourceId: localPortId)
            } else {
                targetSource = nil
            }
            if let targetSource {
                cancelLocalSwitchWakeTask(for: smart.id)
                ensureMonitorUnsoftDisconnectedForLocalSwitch(smart)
                smart.switchSource(targetSource.sourceId) { [weak self] ok in
                    guard let self, ok else { return }
                    self.scheduleLocalSwitchWakeMonitor(for: smart, sourceId: targetSource.sourceId)
                }
                return .switchedLocally
            }
        }

        let localDisp = systemDisplays.first {
            $0.stableSettingsKey.caseInsensitiveCompare(parsed.displayKey) == .orderedSame
        }
        if isLocalInitiated,
           let peerMatch = peerLink.peerMatch(forDisplayKey: parsed.displayKey),
           PhysicalTopologyEngine.canSendDdcRelayRequest(
               localIsSmartMonitor: localDisp?.isSmartMonitor ?? false,
               peerDisplay: peerMatch.peerDisplay,
               peerOnline: peerLink.isConnected
           ),
           let localAnchored = peerMatch.local.anchoredLocalVcp60,
           localAnchored != 0,
           let reqId = peerLink.pullBackMonitorToLocalWithRequestId(peerMatch) {
            return .pendingPeerDdcRelay(
                requestId: reqId,
                groupId: endpointKey,
                localDisplayKeys: localKeys,
                targetIsLocal: true,
                requestedInputCode: localAnchored,
                displayLabel: peerMatch.local.displayName
            )
        }
        return .notAttempted
    }

    // MARK: - 异机分屏自动软断开与立即重连调度

    func evaluateOffHostDisconnect() {
        if isEvaluatingOffHostDisconnect {
            hasPendingOffHostReevaluation = true
            return
        }
        isEvaluatingOffHostDisconnect = true
        defer {
            isEvaluatingOffHostDisconnect = false
            if hasPendingOffHostReevaluation {
                hasPendingOffHostReevaluation = false
                evaluateOffHostDisconnect()
            }
        }

        let now = ProcessInfo.processInfo.systemUptime
        let mapping = displayIdentityMapping.displayIdByMonitorId
        let displayById = Dictionary(systemDisplays.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        let monitorSnapshots: [OffHostMonitorSnapshot] = controllers.map { controller in
            makeOffHostMonitorSnapshot(for: controller, displayId: mapping[controller.id])
        }

        // 先行收敛对端切回本机宽限窗口：一旦硬件上报确认回到本机源（或切到新源/超时），立即退场宽限，绝不削弱后续物理 OSD 切走自动软断开
        var minPeerReturnGraceDelay: TimeInterval?
        for snapshot in monitorSnapshots {
            let effectiveLocalPort = OffHostDisconnectPolicy.effectiveLocalPort(
                for: snapshot,
                in: offHostDisconnectState
            )
            offHostDisconnectState.reconcilePeerReturnGrace(
                for: snapshot,
                effectiveLocalPort: effectiveLocalPort,
                now: now
            )
            if offHostDisconnectState.hasActivePeerReturnToLocalGrace(
                for: snapshot,
                effectiveLocalPort: effectiveLocalPort,
                now: now
            ), let grace = offHostDisconnectState.peerReturnToLocalByMonitorId[snapshot.monitorId] {
                let remaining = max(0.05, grace.deadline - now)
                minPeerReturnGraceDelay = minPeerReturnGraceDelay.map { min($0, remaining) } ?? remaining
            }
        }

        let input = OffHostDisconnectInput(
            featureEnabled: offHostAutoDisconnectEnabled,
            isTopologyRebuildBusy: isTopologyRebuildBusy,
            currentDisplays: systemDisplays,
            monitors: monitorSnapshots
        )

        let evaluationActions: [OffHostDisconnectAction]
        let nextWakeupDelay: TimeInterval?

        if softKvm.kvmEngineBackend == .rustCoreV3, let bridge = softKvm.rustSynergyBridge {
            let rustDisplays = systemDisplays.map {
                RustSystemDisplayDescriptor(
                    displayId: $0.id,
                    isActive: $0.isActive,
                    isPhysical: $0.isPhysical,
                    isBuiltin: $0.isBuiltin
                )
            }
            let rustMonitors = monitorSnapshots.map { snapshot -> RustOffHostMonitorSnapshot in
                let effectiveLocalPort = OffHostDisconnectPolicy.effectiveLocalPort(
                    for: snapshot,
                    in: offHostDisconnectState
                )
                let pendingTarget: Int? = {
                    if let explicit = snapshot.switchingTargetSource {
                        return explicit
                    }
                    if offHostDisconnectState.hasActivePeerReturnToLocalGrace(
                        for: snapshot,
                        effectiveLocalPort: effectiveLocalPort,
                        now: now
                    ) {
                        return effectiveLocalPort ?? offHostDisconnectState.peerReturnToLocalByMonitorId[snapshot.monitorId]?.expectedLocalPort
                    }
                    return nil
                }()
                return RustOffHostMonitorSnapshot(
                    monitorId: snapshot.monitorId.uuidString,
                    linkedDisplayId: snapshot.linkedDisplayId,
                    isOnline: snapshot.isOnline,
                    currentSource: snapshot.currentSource.map { UInt16(clamping: $0) },
                    pendingLocalSwitchTarget: pendingTarget.map { UInt16(clamping: $0) },
                    lockedLocalPort: snapshot.lockedLocalPort.map { UInt16(clamping: $0) },
                    pinnedLocalPort: snapshot.pinnedLocalPort.map { UInt16(clamping: $0) },
                    peerConfirmedActiveOnPeer: snapshot.peerConfirmedActiveOnPeer
                )
            }
            let nowMs = Int64((now * 1000.0).rounded())
            if let rustEval = bridge.offHostEvalDecoded(
                featureEnabled: offHostAutoDisconnectEnabled,
                isTopologyRebuildActive: isTopologyRebuildBusy,
                currentDisplays: rustDisplays,
                monitors: rustMonitors,
                nowMs: nowMs
            ) {
                var executed: [OffHostDisconnectAction] = []
                var failedReconnect = false
                for rustAction in rustEval.actions {
                    switch rustAction {
                    case .disconnect(let rawMonId, let displayId, let localPort, let remoteSource):
                        guard let monitorId = UUID(uuidString: rawMonId) else {
                            _ = bridge.offHostActionOutcome(
                                monitorId: rawMonId,
                                wasReconnect: false,
                                succeeded: false,
                                displayId: displayId,
                                localPort: localPort,
                                nowMs: nowMs
                            )
                            continue
                        }
                        let succeeded = displayManager.setDisplayEnabled(displayId, enabled: false, currentDisplays: systemDisplays)
                        _ = bridge.offHostActionOutcome(
                            monitorId: rawMonId,
                            wasReconnect: false,
                            succeeded: succeeded,
                            displayId: displayId,
                            localPort: localPort,
                            nowMs: nowMs
                        )
                        if succeeded {
                            rustAutoDisconnectedMonitorIds.insert(monitorId)
                            executed.append(.disconnect(
                                monitorId: monitorId,
                                displayId: displayId,
                                localPort: Int(localPort),
                                remoteSource: Int(remoteSource)
                            ))
                        }
                    case .reconnect(let rawMonId, let displayId, let rustReason):
                        guard let monitorId = UUID(uuidString: rawMonId) else {
                            _ = bridge.offHostActionOutcome(
                                monitorId: rawMonId,
                                wasReconnect: true,
                                succeeded: false,
                                displayId: displayId,
                                nowMs: nowMs
                            )
                            continue
                        }
                        let succeeded = displayManager.setDisplayEnabled(displayId, enabled: true, currentDisplays: systemDisplays)
                        _ = bridge.offHostActionOutcome(
                            monitorId: rawMonId,
                            wasReconnect: true,
                            succeeded: succeeded,
                            displayId: displayId,
                            nowMs: nowMs
                        )
                        if succeeded {
                            rustAutoDisconnectedMonitorIds.remove(monitorId)
                            let mappedReason: OffHostReconnectReason
                            switch rustReason {
                            case .returnedToLocalHost: mappedReason = .returnedToLocalHost
                            case .featureDisabled: mappedReason = .featureDisabled
                            case .offlineSafetyTimeout: mappedReason = .offlineSafetyTimeout
                            case .monitorRemovedOrUnbound: mappedReason = .monitorRemovedOrUnbound
                            case .lostLocalPortAttribution: mappedReason = .lostLocalPortAttribution
                            case .topologyRebuildRequested: mappedReason = .topologyRebuildRequested
                            }
                            executed.append(.reconnect(monitorId: monitorId, displayId: displayId, reason: mappedReason))
                        } else {
                            failedReconnect = true
                        }
                    }
                }
                evaluationActions = executed
                let baseDelay = rustEval.nextWakeupDelayMs.map { max(0.05, Double($0) / 1000.0) }
                let mergedBaseDelay: TimeInterval? = {
                    switch (baseDelay, minPeerReturnGraceDelay) {
                    case (let a?, let b?): return min(a, b)
                    case (let a?, nil): return a
                    case (nil, let b?): return b
                    case (nil, nil): return nil
                    }
                }()
                nextWakeupDelay = failedReconnect ? min(mergedBaseDelay ?? 0.25, 0.25) : mergedBaseDelay
            } else {
                var nextState = offHostDisconnectState
                let evaluation = OffHostDisconnectPolicy.evaluate(
                    input,
                    state: &nextState,
                    now: now,
                    performSetDisplayEnabled: { [displayManager] displayId, enabled, currentDisplays in
                        displayManager.setDisplayEnabled(displayId, enabled: enabled, currentDisplays: currentDisplays)
                    }
                )
                offHostDisconnectState = nextState
                evaluationActions = evaluation.actions
                nextWakeupDelay = evaluation.nextWakeupDelay
            }
        } else {
            var nextState = offHostDisconnectState
            let evaluation = OffHostDisconnectPolicy.evaluate(
                input,
                state: &nextState,
                now: now,
                performSetDisplayEnabled: { [displayManager] displayId, enabled, currentDisplays in
                    displayManager.setDisplayEnabled(displayId, enabled: enabled, currentDisplays: currentDisplays)
                }
            )
            offHostDisconnectState = nextState
            evaluationActions = evaluation.actions
            nextWakeupDelay = evaluation.nextWakeupDelay
        }

        offHostDisconnectWakeupWorkItem?.cancel()
        offHostDisconnectWakeupWorkItem = nil
        if let delay = nextWakeupDelay {
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.offHostDisconnectWakeupWorkItem = nil
                    self.evaluateOffHostDisconnect()
                }
            }
            offHostDisconnectWakeupWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }

        let ownershipSignature = buildPeerVisibleOwnershipSignature()
        let ownershipChanged = (lastPeerVisibleOwnershipSignature != ownershipSignature)
        lastPeerVisibleOwnershipSignature = ownershipSignature

        guard !evaluationActions.isEmpty else {
            if ownershipChanged {
                peerLink.suppressOsLayoutPush(for: 6.0)
                syncPeerLinkTopology(fromOsDisplayChange: false)
            }
            return
        }

        peerLink.suppressOsLayoutPush(for: 6.0)

        for action in evaluationActions {
            switch action {
            case .disconnect(let monitorId, let displayId, let localPort, let remoteSource):
                let controller = controllers.first(where: { $0.id == monitorId })
                let display = displayById[displayId]
                if let controller {
                    controller.autoSoftDisconnectPin = .init(
                        localPort: localPort,
                        transportFamily: display?.transportFamily ?? controller.autoSoftDisconnectPin?.transportFamily,
                        isConfirmedDpDownstream: display?.isConfirmedDpDownstream ?? controller.autoSoftDisconnectPin?.isConfirmedDpDownstream ?? false
                    )
                    controller.reconcilePortHost()
                }
                let monitorName = controller.map { resolvedMonitorName(for: $0) } ?? monitorId.uuidString
                let peerConfirmed = controller.map { isMonitorConfirmedActiveOnPeer($0) } ?? false
                let context = offHostLogContext(for: controller, peerConfirmed: peerConfirmed)
                AppLogger.shared.info(
                    "异机分屏自动软断开拓扑: [\(monitorName)] displayId=\(displayId) reason=onOtherHost localPort=\(localPort) -> remoteSource=\(remoteSource) \(context)",
                    category: .displayPower
                )

            case .reconnect(let monitorId, let displayId, let reason):
                let controller = controllers.first(where: { $0.id == monitorId })
                if let controller {
                    controller.autoSoftDisconnectPin = nil
                    controller.reconcilePortHost()
                }
                let monitorName = controller.map { resolvedMonitorName(for: $0) } ?? monitorId.uuidString
                let peerConfirmed = controller.map { isMonitorConfirmedActiveOnPeer($0) } ?? false
                let context = offHostLogContext(for: controller, peerConfirmed: peerConfirmed)
                AppLogger.shared.info(
                    "异机分屏自动重连恢复拓扑: [\(monitorName)] displayId=\(displayId) reason=\(reason) \(context)",
                    category: .displayPower
                )
            }
        }

        reloadSystemDisplaysSnapshot()
        lastPeerVisibleOwnershipSignature = buildPeerVisibleOwnershipSignature()
        syncPeerLinkTopology(fromOsDisplayChange: false)
        objectWillChange.send()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
            self?.refreshSystemDisplays()
        }
    }

    /// 返回刚被重新启用的屏幕；**不**清除 `autoSoftDisconnectPin`（需等 WindowServer 重新挂载上线后再清，
    /// 否则 `lockedLocalPort` 会瞬间掉为 `-` 并误发 `PORT_HOST clear`）。
    private func reconnectAutoDisconnectedDisplaysForTopologyRebuild(
        excludingMonitorIds: Set<UUID> = []
    ) -> [(monitorId: UUID, displayId: CGDirectDisplayID)] {
        offHostDisconnectWakeupWorkItem?.cancel()
        offHostDisconnectWakeupWorkItem = nil
        let excludedDisplayIds: Set<CGDirectDisplayID> = Set(
            excludingMonitorIds.compactMap { monitorId in
                offHostDisconnectState.autoDisconnectedRecord(for: monitorId)?.displayId
                    ?? displayIdentityMapping.displayIdByMonitorId[monitorId]
            }
        )
        var nextState = offHostDisconnectState
        var actions = OffHostDisconnectPolicy.reconnectAllForTopologyRebuild(
            currentDisplays: systemDisplays,
            state: &nextState,
            performSetDisplayEnabled: { [displayManager] displayId, enabled, currentDisplays in
                if enabled && excludedDisplayIds.contains(displayId) {
                    return false
                }
                return displayManager.setDisplayEnabled(displayId, enabled: enabled, currentDisplays: currentDisplays)
            }
        )
        offHostDisconnectState = nextState
        if !rustAutoDisconnectedMonitorIds.isEmpty,
           softKvm.kvmEngineBackend == .rustCoreV3,
           let bridge = softKvm.rustSynergyBridge {
            let rustDisplays = systemDisplays.map {
                RustSystemDisplayDescriptor(
                    displayId: $0.id,
                    isActive: $0.isActive,
                    isPhysical: $0.isPhysical,
                    isBuiltin: $0.isBuiltin
                )
            }
            let nowMs = Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
            if let rustEval = bridge.offHostEvalDecoded(
                featureEnabled: offHostAutoDisconnectEnabled,
                isTopologyRebuildActive: true,
                currentDisplays: rustDisplays,
                monitors: [],
                nowMs: nowMs
            ) {
                for rustAction in rustEval.actions {
                    if case .reconnect(let rawMonId, let displayId, _) = rustAction {
                        guard let monitorId = UUID(uuidString: rawMonId) else {
                            _ = bridge.offHostActionOutcome(
                                monitorId: rawMonId,
                                wasReconnect: true,
                                succeeded: false,
                                displayId: displayId,
                                nowMs: nowMs
                            )
                            continue
                        }
                        if excludingMonitorIds.contains(monitorId) {
                            _ = bridge.offHostActionOutcome(
                                monitorId: rawMonId,
                                wasReconnect: true,
                                succeeded: false,
                                displayId: displayId,
                                nowMs: nowMs
                            )
                            continue
                        }
                        let succeeded = displayManager.setDisplayEnabled(displayId, enabled: true, currentDisplays: systemDisplays)
                        _ = bridge.offHostActionOutcome(
                            monitorId: rawMonId,
                            wasReconnect: true,
                            succeeded: succeeded,
                            displayId: displayId,
                            nowMs: nowMs
                        )
                        if succeeded {
                            rustAutoDisconnectedMonitorIds.remove(monitorId)
                            actions.append(.reconnect(monitorId: monitorId, displayId: displayId, reason: .topologyRebuildRequested))
                        }
                    }
                }
            }
        }
        guard !actions.isEmpty else { return [] }
        var restored: [(monitorId: UUID, displayId: CGDirectDisplayID)] = []
        for action in actions {
            if case .reconnect(let monitorId, let displayId, _) = action {
                restored.append((monitorId, displayId))
                AppLogger.shared.info("手动拓扑重建前恢复异机自动软断开屏幕: displayId=\(displayId)", category: .topology)
            }
        }
        reloadSystemDisplaysSnapshot()
        return restored
    }

    /// 退出前恢复所有由本应用关闭的屏幕、Tier 4 软件遮罩与纯黑传输曲线（同步执行）
    func restoreSystemDisplaysBeforeExit() {
        AppLogger.shared.info("退出前恢复软关闭屏幕、软件遮罩与纯黑传输曲线", category: .displayPower)
        cancelAllLocalSwitchWakeTasks()
        offHostDisconnectWakeupWorkItem?.cancel()
        offHostDisconnectWakeupWorkItem = nil
        stopLocalSeamWarpMonitor()
        audioMixer.stop()
        audioOutputMonitor.stop()
        for controller in controllers {
            controller.autoSoftDisconnectPin = nil
        }
        for ext in externalControllers {
            ext.stop()
        }
        ddcRelayTargetSnapshot.replace(with: [])
        screenCalibration.stop()
        softKvm.stop()
        clipboardSync.stop()
        peerLink.stop()
        AlphaDimmingOverlayManager.shared.restoreAll()
        SoftwareGammaDimmer.shared.restoreAll()
        DisplayBlankingTransfer.restoreAll()
        displayManager.restoreTrackedDisabled(allowUntrackedHeadlessBuiltinFallback: true)
        releasePortHostsBeforeExit()
    }

    /// 退出前对仍持有或缓存本机端口租约的显示器发出尽力而为的 `clear`，合并一次 RunLoop 冲刷（总阻塞上限 180ms）
    func releasePortHostsBeforeExit() {
        let targets = controllers.filter(\.hasOwnPortHostLeaseToRelease)
        guard !targets.isEmpty else { return }
        var remaining = 0
        for controller in targets {
            remaining += 1
            let dispatched = controller.dispatchPortHostClearBeforeExit {
                remaining = max(0, remaining - 1)
            }
            if !dispatched {
                remaining = max(0, remaining - 1)
            }
        }
        guard remaining > 0 else { return }
        let deadline = Date().addingTimeInterval(0.18)
        while remaining > 0 && Date() < deadline {
            RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.01))
        }
    }

    func enableAllSystemDisplays() {
        displayPowerError = nil
        AppLogger.shared.info("用户触发一键恢复全部已关闭屏幕", category: .displayPower)
        for controller in controllers
        where offHostDisconnectState.isAutoDisconnected(controller.id)
            || rustAutoDisconnectedMonitorIds.contains(controller.id) {
            let effSrc = controller.switchingTargetSource ?? controller.currentSource
            let effPort = controller.effectiveLocalPort
            rustAutoDisconnectedMonitorIds.remove(controller.id)
            offHostDisconnectState.noteUserManualEnable(
                monitorId: controller.id,
                effectiveSource: effSrc,
                effectiveLocalPort: effPort
            )
            if softKvm.kvmEngineBackend == .rustCoreV3 {
                softKvm.rustSynergyBridge?.offHostNoteManualOverride(
                    monitorId: controller.id.uuidString,
                    displayId: displayIdentityMapping.displayIdByMonitorId[controller.id],
                    enabled: true,
                    effectiveSource: effSrc.map { UInt16(clamping: $0) },
                    effectiveLocalPort: effPort.map { UInt16(clamping: $0) }
                )
            }
            controller.autoSoftDisconnectPin = nil
            controller.reconcilePortHost()
        }
        let snapshot = systemDisplays
        Task { @MainActor [weak self] in
            guard let self else { return }
            _ = await self.displayManager.enableAllDisabled(currentDisplays: snapshot)
            try? await Task.sleep(nanoseconds: 350_000_000)
            guard !Task.isCancelled else { return }
            self.refreshSystemDisplays()
        }
    }

    // MARK: - 手动显示拓扑重建（仅由用户主动点击触发，零后台自动猜测）

    var showTopologyRebuildControl: Bool {
        controllers.count >= 2
    }

    var panelVisibility: MenuBarPanelVisibility {
        MenuBarPanelVisibility.resolve(
            showPictureControlsPref: showPictureControlsInPanel,
            showDisplayPowerPref: showDisplayPowerInPanel,
            showTopologyRebuildPref: showTopologyRebuildInPanel,
            hasSystemDisplays: !systemDisplays.isEmpty,
            supportsTopologyRebuild: showTopologyRebuildControl,
            isTopologyRebuildBusy: isTopologyRebuildBusy,
            showAudioMixerPref: showAudioMixerInPanel
        )
    }

    var isTopologyRebuildBusy: Bool {
        peerLink.handoff.transaction != nil || isPreparingTopologyRebuild || topologyRebuildPhase.isRunning || topologyRebuildTask != nil
    }

    var onlineExternalDisplayCount: Int {
        // 仅统计智能外接显示器：1 台普通屏 + 1 台 G Pro 27U 不能被算作 2 台已就绪
        systemDisplays.filter { !$0.isBuiltin && $0.isOnline && $0.isSmartMonitor }.count
    }

    /// 判断某台控制器当前是否明确切到了对端主机（如 Windows），属于正常跨机使用而非 macOS 拓扑异常
    private func isControllerSwitchedToOtherHost(_ controller: MonitorController) -> Bool {
        guard controller.online, let src = controller.currentSource else {
            return false
        }
        if controller.portHosts[src] == .win {
            return true
        }
        if let locked = controller.lockedLocalPort, src != locked {
            return true
        }
        return false
    }

    var hasMissingExternalDisplay: Bool {
        guard showTopologyRebuildControl else { return false }
        let onlineSmartDisplayIds = Set(
            systemDisplays.filter { !$0.isBuiltin && $0.isOnline && $0.isSmartMonitor }.map(\.id)
        )
        let mappedByMonitor = displayIdentityMapping.displayIdByMonitorId
        let expectedOnlineCount = controllers.reduce(0) { count, controller in
            let isDisplayOnlineInMac = mappedByMonitor[controller.id].map { onlineSmartDisplayIds.contains($0) } ?? false
            if !isDisplayOnlineInMac && isControllerSwitchedToOtherHost(controller) {
                return count
            }
            return count + 1
        }
        return expectedOnlineCount > onlineExternalDisplayCount
    }

    private func collectLocalDisplayKeys(for controller: MonitorController) -> [String] {
        var keys: [String] = []
        func appendIfValid(_ raw: String?) {
            guard let raw, !PeerLayoutEngine.isInvalidDisplayKey(raw) else { return }
            if !keys.contains(where: { $0.caseInsensitiveCompare(raw) == .orderedSame }) {
                keys.append(raw)
            }
        }
        appendIfValid(resolvedSystemDisplay(for: controller)?.stableSettingsKey)
        appendIfValid(controller.profile.linkedDisplayUUID)
        if let did = displayIdentityMapping.displayIdByMonitorId[controller.id],
           let disp = systemDisplays.first(where: { $0.id == did }) {
            appendIfValid(disp.stableSettingsKey)
        }
        return keys
    }

    private func isControllerSoftDisconnected(_ controller: MonitorController) -> Bool {
        if offHostDisconnectState.isAutoDisconnected(controller.id)
            || rustAutoDisconnectedMonitorIds.contains(controller.id)
            || controller.autoSoftDisconnectPin != nil {
            return true
        }
        let did = displayIdentityMapping.displayIdByMonitorId[controller.id]
            ?? offHostDisconnectState.autoDisconnectedRecord(for: controller.id)?.displayId
        if let did, displayManager.isTrackedDisabled(did) {
            return true
        }
        return false
    }

    private func resolveExpectedOwnershipForRebuild(for controller: MonitorController) -> TopologyExpectedOwnership {
        let localKeys = collectLocalDisplayKeys(for: controller)
        let localHostId = peerLink.localHostId
        if !localKeys.isEmpty {
            let expectedEndpoints = localKeys.map { "\(localHostId)|\($0)" }
            if let group = peerLink.physicalTopology.mergedGroups.first(where: { group in
                group.endpointKeys.contains { raw in
                    expectedEndpoints.contains { $0.caseInsensitiveCompare(raw) == .orderedSame }
                }
            }),
               let activePortId = group.activePortId,
               let activePort = group.ports.first(where: { $0.portId == activePortId }) {
                if activePort.hostId == localHostId {
                    return .local
                }
                if let hostId = activePort.hostId, !hostId.isEmpty {
                    let peerPortIds = controller.portHosts.filter { $0.value == .win }.map(\.key)
                    let returnSourceId = PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                        portKind: activePort.kind,
                        label: activePort.label,
                        supportedSourceIds: controller.supportedInputs.map(Set.init),
                        localPortSourceId: controller.effectiveLocalPort ?? controller.lockedLocalPort,
                        peerPortSourceIds: peerPortIds,
                        targetIsLocal: false
                    )?.sourceId ?? controller.portHosts.first(where: { $0.value == .win })?.key
                    return .peer(returnSourceId: returnSourceId)
                }
            }
        }

        if controller.autoSoftDisconnectPin != nil
            || offHostDisconnectState.isAutoDisconnected(controller.id)
            || rustAutoDisconnectedMonitorIds.contains(controller.id) {
            if let cur = controller.currentSource, controller.portHosts[cur] == .win {
                return .peer(returnSourceId: cur)
            }
        }

        return .unspecified
    }

    func rebuildDisplayTopology() {
        guard peerLink.handoff.transaction == nil, !topologyRebuildPhase.isRunning,
              !isPreparingTopologyRebuild,
              topologyRebuildTask == nil else {
            return
        }

        cancelAllLocalSwitchWakeTasks()
        topologyResetTask?.cancel()
        topologyResetTask = nil
        topologyRebuildGeneration &+= 1
        let generation = topologyRebuildGeneration
        let ownershipByMonitorId: [UUID: TopologyExpectedOwnership] = Dictionary(
            uniqueKeysWithValues: controllers.map { ($0.id, resolveExpectedOwnershipForRebuild(for: $0)) }
        )
        let peerOwnedIds = Set(ownershipByMonitorId.compactMap { id, ownership -> UUID? in
            if case .peer = ownership { return id }
            return nil
        })
        let restoredDisplays = reconnectAutoDisconnectedDisplaysForTopologyRebuild(excludingMonitorIds: peerOwnedIds)
        isPreparingTopologyRebuild = true
        AppLogger.shared.info("手动触发显示拓扑重建（已配置显示器: \(controllers.count), 保留异机软断开: \(peerOwnedIds.count)）", category: .topology)

        topologyRebuildTask = Task { @MainActor [weak self] in
            guard let self else { return }
            // 软断开 pin 在 WindowServer 重新挂载屏幕前保持不动；等待结束（或取消 / 异常退出）后统一清除，绝不泄漏
            var pendingPinMonitorIds = restoredDisplays.map(\.monitorId)
            var lockedPortBeforePinClear: [UUID: Int] = [:]
            @MainActor func clearRestoredPins() {
                for monitorId in pendingPinMonitorIds {
                    self.controllers.first(where: { $0.id == monitorId })?.autoSoftDisconnectPin = nil
                }
                pendingPinMonitorIds = []
            }
            defer {
                clearRestoredPins()
                self.isPreparingTopologyRebuild = false
                self.topologyRebuildTask = nil
                self.refreshSystemDisplays()
            }

            // 1. 快速并发探测未在线但已配无线 ADB 的显示器，并为蓝牙在线但尚无输入源的显示器刷一次状态
            let snapshotControllers = self.controllers
            await withTaskGroup(of: Void.self) { group in
                for controller in snapshotControllers {
                    group.addTask { @MainActor in
                        await controller.prepareForTopologyRebuild()
                    }
                }
            }

            // 1b. 等待 WindowServer 把刚恢复的软断开屏幕重新挂载上线（首轮已在线则零开销），避免 captureSnapshot 得到 ext=[]
            if !restoredDisplays.isEmpty {
                for controller in self.controllers where pendingPinMonitorIds.contains(controller.id) {
                    if let port = controller.effectiveLocalPort {
                        lockedPortBeforePinClear[controller.id] = port
                    }
                }
                let waitStartedAt = DispatchTime.now().uptimeNanoseconds
                let allOnline = await TopologyRebuildCoordinator.waitForRestoredDisplaysOnline(
                    displayIds: restoredDisplays.map(\.displayId),
                    isDisplayOnline: {
                        DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline($0))
                            && DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive($0))
                    }
                )
                let waitedMs = Int((DispatchTime.now().uptimeNanoseconds - waitStartedAt) / 1_000_000)
                if allOnline {
                    AppLogger.shared.info("已恢复的软断开屏幕均已重新上线（等待 \(waitedMs)ms）", category: .topology)
                } else {
                    AppLogger.shared.warning("已恢复的软断开屏幕等待 \(waitedMs)ms 后仍未全部上线（或任务已取消），继续规划", category: .topology)
                }
                clearRestoredPins()
            }

            // 2. 采集当前 macOS 外接拓扑快照并构造候选列表
            self.refreshSystemDisplays()
            let topologySnapshot = DisplayTransportInspector.captureSnapshot()
            let identityMap = self.displayIdentityMapping.displayIdByMonitorId
            let candidates: [TopologyMonitorCandidate] = self.controllers.map { controller in
                let ownership = self.resolveExpectedOwnershipForRebuild(for: controller)
                let linkedDid = identityMap[controller.id]
                let isOnlineActive: Bool = linkedDid.map { did in
                    DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(did))
                        && DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(did))
                } ?? false
                let isSoftDisc = self.isControllerSoftDisconnected(controller)
                return TopologyMonitorCandidate(
                    id: controller.id,
                    name: self.resolvedMonitorName(for: controller),
                    currentSource: controller.currentSource,
                    linkedDisplayId: linkedDid,
                    isReachable: controller.online || controller.bluetoothStatus == .ready || controller.adbHealth.online,
                    lockedLocalPort: controller.effectiveLocalPort ?? lockedPortBeforePinClear[controller.id],
                    pluggedPorts: controller.currentPluggedPorts,
                    expectedOwnership: ownership,
                    isDisplayOnlineAndActive: isOnlineActive,
                    isSoftDisconnected: isSoftDisc
                )
            }
            var currentSourceByMonitorId: [UUID: Int] = [:]
            for controller in self.controllers {
                if let source = controller.currentSource {
                    currentSourceByMonitorId[controller.id] = source
                }
            }

            // 3. 规划执行角色与策略
            let plan = TopologyRolePlanner.plan(candidates: candidates, snapshot: topologySnapshot)
            AppLogger.shared.info(
                "拓扑重建角色规划完成: plan=\(self.describeTopologyPlan(plan)) candidates=\(TopologyRebuildDiagnostics.describe(candidates: candidates)) snapshot(ext=\(topologySnapshot.externalDisplayIds), hdmi=\(topologySnapshot.activeHdmiCount), dp=\(topologySnapshot.activeDpCount))",
                category: .topology
            )
            if case .insufficientMonitors(let reason) = plan {
                AppLogger.shared.warning("拓扑重建中止: \(reason)", category: .topology)
                self.isPreparingTopologyRebuild = false
                self.topologyRebuildPhase = .failed(reason)
                return
            }

            if case .alreadyConverged = plan {
                AppLogger.shared.info(
                    "显示拓扑重建短路：期望属本机的外接屏均已在线活跃，跳过 HPD 断链并直接执行旋转/模式自愈与排列收敛",
                    category: .topology
                )
                self.peerLink.performPostRebuildConvergenceSelfHeal()
                self.isPreparingTopologyRebuild = false
                self.topologyRebuildPhase = .succeeded
                self.refreshSystemDisplays()
                self.topologyResetTask = Task { @MainActor [weak self] in
                    try? await Task.sleep(nanoseconds: 5_000_000_000)
                    guard let self, !Task.isCancelled else { return }
                    if self.topologyRebuildGeneration == generation,
                       self.topologyRebuildPhase == .succeeded {
                        self.topologyRebuildPhase = .idle
                    }
                }
                return
            }

            let borrowedPeer = TopologyRolePlanner.borrowedPeerRestoreTarget(for: plan, candidates: candidates)

            // 4. 构造双通道驱动并执行事件驱动闭环重建
            self.isPreparingTopologyRebuild = false
            let driver = TopologyRebuildDriver(
                captureTopology: {
                    DisplayTransportInspector.captureSnapshot()
                },
                holdHpd: { [weak self] monitorId, source, leaseMs in
                    guard let self else { return false }
                    return await self.performTopologyHpdHold(monitorId: monitorId, source: source, leaseMs: leaseMs)
                },
                releaseHpd: { [weak self] monitorId, source in
                    guard let self else { return }
                    await self.performTopologyHpdRelease(monitorId: monitorId, source: source)
                },
                switchSource: { [weak self] monitorId, source in
                    guard let self else { return false }
                    return await self.performTopologySwitchSource(monitorId: monitorId, source: source)
                },
                pulseHpd: { [weak self] monitorId, source, holdMs in
                    guard let self else { return false }
                    return await self.performTopologyHpdPulse(monitorId: monitorId, source: source, holdMs: holdMs)
                }
            )

            let coordinatorPhase = await TopologyRebuildCoordinator.run(
                plan: plan,
                driver: driver,
                currentSourceByMonitorId: currentSourceByMonitorId,
                onPhase: { [weak self] phase in
                    Task { @MainActor [weak self] in
                        guard let self,
                              self.topologyRebuildGeneration == generation,
                              self.topologyRebuildTask != nil else {
                            return
                        }
                        self.topologyRebuildPhase = phase
                    }
                }
            )

            guard self.topologyRebuildGeneration == generation else { return }

            if let borrowedPeer,
               let borrowedController = self.controllers.first(where: { $0.id == borrowedPeer.monitorId }) {
                AppLogger.shared.info(
                    "拓扑重建借道异机屏 [\(self.resolvedMonitorName(for: borrowedController))] 完成，恢复切回异机源(\(borrowedPeer.returnPeerSourceId))并收敛软断开",
                    category: .topology
                )
                borrowedController.switchSource(borrowedPeer.returnPeerSourceId)
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak self] in
                    self?.evaluateOffHostDisconnect()
                }
            }

            // 收敛失败时：刷新等待唤醒屏的实时插拔状态，若其目标端口明确未检测到视频线，给出精准提示（不提前阻断握手）
            var finalPhase = coordinatorPhase
            if case .failed(let reason) = finalPhase, reason == TopologyRebuildCoordinator.convergenceFailedMessage {
                if let target = TopologyRebuildDiagnostics.wakingTarget(of: plan),
                   let wakingController = self.controllers.first(where: { $0.id == target.monitorId }) {
                    await wakingController.refreshStateForTopologyDiagnostics()
                }
                let refreshedCandidates = candidates.map { c -> TopologyMonitorCandidate in
                    guard let controller = self.controllers.first(where: { $0.id == c.id }) else { return c }
                    return TopologyMonitorCandidate(
                        id: c.id,
                        name: c.name,
                        currentSource: c.currentSource,
                        linkedDisplayId: c.linkedDisplayId,
                        isReachable: c.isReachable,
                        lockedLocalPort: c.lockedLocalPort,
                        pluggedPorts: controller.currentPluggedPorts ?? c.pluggedPorts,
                        expectedOwnership: c.expectedOwnership,
                        isDisplayOnlineAndActive: c.isDisplayOnlineAndActive,
                        isSoftDisconnected: c.isSoftDisconnected
                    )
                }
                let refined = TopologyRebuildDiagnostics.failureReason(
                    plan: plan,
                    candidates: refreshedCandidates,
                    defaultReason: reason
                )
                if refined != reason {
                    AppLogger.shared.warning("拓扑重建失败原因已精确定位: \(refined)", category: .topology)
                    finalPhase = .failed(refined)
                }
            }
            guard self.topologyRebuildGeneration == generation else { return }
            self.topologyRebuildPhase = finalPhase
            switch finalPhase {
            case .succeeded:
                AppLogger.shared.info("显示拓扑重建成功", category: .topology)
            case .failed(let reason):
                AppLogger.shared.error("显示拓扑重建失败: \(reason)", category: .topology)
            default:
                AppLogger.shared.info("显示拓扑重建结束: phase=\(finalPhase)", category: .topology)
            }

            // 5. 立即刷新系统屏幕与显示器状态；成功态执行旋转/模式自愈与排列收敛，并在 5 秒后平滑归位为空闲态
            self.refreshSystemDisplays()
            self.refreshAll()

            if finalPhase == .succeeded {
                self.peerLink.performPostRebuildConvergenceSelfHeal()
                self.topologyResetTask = Task { @MainActor [weak self] in
                    try? await Task.sleep(nanoseconds: 5_000_000_000)
                    guard let self, !Task.isCancelled else { return }
                    if self.topologyRebuildGeneration == generation,
                       self.topologyRebuildPhase == .succeeded {
                        self.topologyRebuildPhase = .idle
                    }
                }
            }
        }
    }

    private func performTopologyHpdHold(monitorId: UUID, source: Int, leaseMs: Int) async -> Bool {
        guard let controller = controllers.first(where: { $0.id == monitorId }) else { return false }
        return await controller.performHpdHold(source: source, leaseMs: leaseMs)
    }

    private func performTopologyHpdRelease(monitorId: UUID, source: Int) async {
        guard let controller = controllers.first(where: { $0.id == monitorId }) else { return }
        await controller.performHpdRelease(source: source)
    }

    private func performTopologySwitchSource(monitorId: UUID, source: Int) async -> Bool {
        guard let controller = controllers.first(where: { $0.id == monitorId }) else { return false }
        return await controller.switchSourceForTopology(source)
    }

    private func performTopologyHpdPulse(monitorId: UUID, source: Int, holdMs: Int) async -> Bool {
        guard let controller = controllers.first(where: { $0.id == monitorId }) else { return false }
        return await controller.performHpdPulse(source: source, holdMs: holdMs)
    }

    private func describeTopologyPlan(_ plan: TopologyRebuildPlan) -> String {
        switch plan {
        case .insufficientMonitors(let reason):
            return "insufficientMonitors(\(reason))"
        case .alreadyConverged(let onlineIds):
            let ids = onlineIds.map { String($0.uuidString.prefix(8)) }.joined(separator: ",")
            return "alreadyConverged(local=[\(ids)])"
        case .directWakeSingle(let monitorId, let targetSource):
            return "directWakeSingle(monitor=\(monitorId.uuidString.prefix(8)) src=\(targetSource))"
        case .hdmiAndDp(let hdmiId, let hdmiSrc, let dpId, let dpSrc):
            return "hdmiAndDp(hdmi=\(hdmiId.uuidString.prefix(8)) src=\(hdmiSrc), dp=\(dpId.uuidString.prefix(8)) src=\(dpSrc))"
        case .dpAndHdmi(let dpId, let dpSrc, let hdmiId, let hdmiSrc):
            return "dpAndHdmi(dp=\(dpId.uuidString.prefix(8)) src=\(dpSrc), hdmi=\(hdmiId.uuidString.prefix(8)) src=\(hdmiSrc))"
        case .dualDpStagger(let firstId, let firstSrc, let secondId, let secondSrc):
            return "dualDpStagger(first=\(firstId.uuidString.prefix(8)) src=\(firstSrc), second=\(secondId.uuidString.prefix(8)) src=\(secondSrc))"
        }
    }

    private func registerDisplayReconfigurationCallback() {
        let callback: CGDisplayReconfigurationCallBack = { displayId, flags, _ in
            guard !flags.contains(.beginConfigurationFlag) else { return }
            let rawFlags = flags.rawValue
            let isDisconnectOrDisable = flags.contains(.removeFlag) || flags.contains(.disabledFlag)
            let isTopologyLifecycle = isDisconnectOrDisable || flags.contains(.addFlag) || flags.contains(.enabledFlag)
            DispatchQueue.main.async {
                let message = "CGDisplayReconfiguration: displayId=\(displayId) flags=0x\(String(rawFlags, radix: 16))"
                if isTopologyLifecycle {
                    AppLogger.shared.info(message, category: .displayPower)
                } else {
                    AppLogger.shared.debug(message, category: .displayPower)
                }
                guard let state = AppState.current else { return }
                state.displayManager.invalidateDisplayCaches(for: displayId, bumpEpoch: true)
                state.refreshSystemDisplays(fromOsDisplayChange: true)
                if isDisconnectOrDisable {
                    state.scheduleDelayedDisconnectRecheck()
                }
            }
        }
        CGDisplayRegisterReconfigurationCallback(callback, nil)
    }

    private func registerWorkspaceWakeObservers() {
        let wsCenter = NSWorkspace.shared.notificationCenter
        let sleepNames: [Notification.Name] = [
            NSWorkspace.willSleepNotification,
            NSWorkspace.screensDidSleepNotification,
        ]
        let wakeNames: [Notification.Name] = [
            NSWorkspace.didWakeNotification,
            NSWorkspace.screensDidWakeNotification,
        ]

        let sleepObservers = sleepNames.map { name in
            wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.peerLink.suppressOsLayoutPush(for: 12.0, deferPartialTopologyBroadcast: true)
                    AppLogger.shared.info(
                        "[TOPO] sleep_freeze_armed event=\(name.rawValue) duration=12.0s",
                        category: .displayPower
                    )
                }
            }
        }

        let wakeObservers = wakeNames.map { name in
            wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.peerLink.suppressOsLayoutPush(for: 8.0, deferPartialTopologyBroadcast: true)
                    self.headlessRecoveryCooldownRetryTask?.cancel()
                    self.headlessRecoveryCooldownRetryTask = nil
                    self.headlessRecoveryCooldownUntil = nil
                    self.headlessRecoveryCooldownSignature = nil
                    AppLogger.shared.info("收到系统唤醒事件: \(name.rawValue)", category: .displayPower)
                    self.refreshSystemDisplays()
                    self.bleManager.reconnectAllIfNeeded()
                    for controller in self.controllers {
                        controller.refreshAfterSystemWake()
                    }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 1.0) { [weak self] in
                        guard let self else { return }
                        self.refreshSystemDisplays()
                        self.bleManager.reconnectAllIfNeeded()
                        for controller in self.controllers {
                            controller.refreshAfterSystemWake()
                        }
                    }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in
                        guard let self else { return }
                        for ext in self.externalControllers where ext.online {
                            ext.startProbe(force: true)
                        }
                    }
                }
            }
        }

        workspaceWakeObservers = sleepObservers + wakeObservers
    }

    private func recordClamshellStateIfChanged() {
        let closed = SystemDisplayManager.isClamshellClosed()
        if lastObservedClamshellClosed != closed {
            lastObservedClamshellClosed = closed
            headlessRecoveryCooldownRetryTask?.cancel()
            headlessRecoveryCooldownRetryTask = nil
            headlessRecoveryCooldownUntil = nil
            headlessRecoveryCooldownSignature = nil
            AppLogger.shared.info("合盖状态翻转: AppleClamshellState=\(closed ? "closed" : "open")", category: .displayPower)
        }
    }

    private func handleClamshellDomainNotification() {
        recordClamshellStateIfChanged()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { [weak self] in
            self?.recordClamshellStateIfChanged()
            self?.refreshSystemDisplays()
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.85) { [weak self] in
            self?.recordClamshellStateIfChanged()
            self?.refreshSystemDisplays()
        }
    }

    private func registerClamshellStateObserver() {
        guard let port = IONotificationPortCreate(kIOMainPortDefault) else { return }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"))
        guard service != 0 else {
            IONotificationPortDestroy(port)
            return
        }
        defer { IOObjectRelease(service) }

        IONotificationPortSetDispatchQueue(port, DispatchQueue.main)
        let callback: IOServiceInterestCallback = { _, _, _, _ in
            DispatchQueue.main.async {
                AppState.current?.handleClamshellDomainNotification()
            }
        }
        var notifier: io_object_t = 0
        let kr = IOServiceAddInterestNotification(
            port,
            service,
            kIOGeneralInterest,
            callback,
            nil,
            &notifier
        )
        if kr == KERN_SUCCESS {
            clamshellNotificationPort = port
            clamshellNotifier = notifier
        } else {
            IONotificationPortDestroy(port)
        }
    }

    private func makeController(for profile: MonitorProfile) -> MonitorController {
        let controller = MonitorController(profile: profile, bleManager: bleManager)
        controller.onStateChange = { [weak self] in
            self?.objectWillChange.send()
            self?.refreshAudioDisplaysBindingIfChanged()
        }
        controller.onOwnershipStateChange = { [weak self] in
            self?.evaluateOffHostDisconnect()
            self?.refreshAudioDisplaysBindingIfChanged()
        }
        // 只信任"当前真实映射"：陈旧的 profile.linkedDisplayId（如已指向普通 2K 屏）绝不用于亮度键 / 软熄屏 / HUD 路由
        controller.resolveLinkedDisplayId = { [weak self, weak controller] in
            guard let self, let controller else { return nil }
            return self.displayIdentityMapping.displayIdByMonitorId[controller.id]
        }
        controller.resolveLinkedSmartDisplay = { [weak self, weak controller] in
            guard let self, let controller else { return nil }
            return self.resolvedSystemDisplay(for: controller)
        }
        controller.resolvePeerSmartPortClaims = { [weak self, weak controller] in
            guard let self, let controller,
                  self.peerLink.isConnected,
                  let peerTopo = self.peerLink.peerTopology,
                  let localSmartId = Config.normalizeDeviceId(controller.profile.bluetooth.deviceId) else {
                return nil
            }
            let matched = (peerTopo.smartPortClaims ?? []).filter { $0.smartMonitorId == localSmartId }
            guard !matched.isEmpty else { return nil }
            return (peerHostId: peerTopo.hostId, claims: matched)
        }
        return controller
    }

    private func persistMonitors() {
        Config.saveMonitors(controllers.map(\.profile))
    }

    // MARK: - 通过 ADB 一键启用蓝牙

    var canProvisionBluetooth: Bool {
        BleProvisioner.bundledApkPath != nil || Adb.binary() != nil
    }

    /// 后台执行一键配置；progress 与 completion 均回到主线程
    func provisionBluetooth(
        address: String,
        existingToken: String?,
        progress: @escaping (String) -> Void,
        completion: @escaping (Result<BleProvisioner.Result, BleProvisioner.Failure>) -> Void
    ) {
        DispatchQueue.global(qos: .userInitiated).async {
            let outcome = BleProvisioner.provision(address: address, existingToken: existingToken) { step in
                DispatchQueue.main.async { progress(step) }
            }
            DispatchQueue.main.async { completion(outcome) }
        }
    }

    /// 把一键配置结果写入对应显示器（按 ADB 地址匹配，找不到则新建）
    @discardableResult
    func applyProvisionedBluetooth(_ result: BleProvisioner.Result, address: String, name: String?) -> MonitorController? {
        guard let serial = Config.normalize(address) else { return nil }
        let bluetooth = BluetoothConfig(enabled: true, token: result.token, deviceId: result.deviceId)
        if let existing = controllers.first(where: { $0.profile.adb.normalizedAddress == serial }) {
            var updated = existing.profile
            updated.bluetooth = bluetooth
            if let name { updated.name = name }
            updateMonitor(updated)
            return existing
        }
        let profile = MonitorProfile(
            name: name ?? (controllers.isEmpty ? "Redmi G Pro 27U" : "显示器 \(controllers.count + 1)"),
            bluetooth: bluetooth,
            adb: AdbConfig(enabled: true, address: serial)
        )
        return addMonitor(profile)
    }

    /// 判断某台显示器在蓝牙 Token 验证失败时是否可通过无线 ADB 一键同步修复配对
    func canRepairBluetoothAuthViaAdb(for controller: MonitorController, draftAdbAddress: String? = nil) -> Bool {
        guard canProvisionBluetooth,
              controller.profile.hasBluetooth,
              controller.bluetoothStatus == .authFailed else {
            return false
        }
        if let draft = draftAdbAddress, Config.normalize(draft) != nil {
            return true
        }
        return controller.profile.adb.normalizedAddress != nil || controller.adbHealth.online
    }

    func isRepairingBluetoothAuth(for monitorId: UUID) -> Bool {
        if case .repairing = bleRepairStates[monitorId] {
            return true
        }
        return false
    }

    /// 当蓝牙 authFailed 时，通过无线 ADB 重新将配对 Token 写入显示器并自动落盘重连
    func repairBluetoothAuthViaAdb(
        for controller: MonitorController,
        overrideAddress: String? = nil,
        overrideToken: String? = nil,
        completion: ((Result<BleProvisioner.Result, BleProvisioner.Failure>) -> Void)? = nil
    ) {
        let monitorId = controller.id
        guard !isRepairingBluetoothAuth(for: monitorId) else { return }
        guard let address = overrideAddress.flatMap(Config.normalize) ?? controller.profile.adb.normalizedAddress else {
            let failure = BleProvisioner.Failure.invalidAddress
            bleRepairStates[monitorId] = .failed(failure.message)
            completion?(.failure(failure))
            return
        }

        let existingToken = overrideToken ?? (controller.profile.bluetooth.enabled ? controller.profile.bluetooth.token : nil)
        bleRepairStates[monitorId] = .repairing(step: "正在通过 ADB 同步配对 Token…")

        provisionBluetooth(
            address: address,
            existingToken: existingToken,
            progress: { [weak self] step in
                self?.bleRepairStates[monitorId] = .repairing(step: step)
            },
            completion: { [weak self] outcome in
                guard let self else { return }
                switch outcome {
                case .success(let result):
                    if let current = self.controllers.first(where: { $0.id == monitorId }) {
                        var updated = current.profile
                        updated.bluetooth = BluetoothConfig(
                            enabled: true,
                            token: result.token,
                            deviceId: result.deviceId,
                            peripheralUUID: nil
                        )
                        if updated.adb.normalizedAddress == nil {
                            updated.adb.address = address
                        }
                        self.updateMonitor(updated)
                    }
                    self.bleRepairStates[monitorId] = .succeeded(deviceId: result.deviceId)
                    completion?(.success(result))
                    DispatchQueue.main.asyncAfter(deadline: .now() + 5.0) { [weak self] in
                        guard let self else { return }
                        if case .succeeded = self.bleRepairStates[monitorId] {
                            self.bleRepairStates.removeValue(forKey: monitorId)
                        }
                    }
                case .failure(let failure):
                    self.bleRepairStates[monitorId] = .failed(failure.message)
                    completion?(.failure(failure))
                }
            }
        )
    }

    /// 处理 midisplay://provision?adb=…（兼容旧版 monitorswitch://provision）。任何程序都能打开 URL，所以必须先经用户确认。
    func handleOpenURL(
        _ url: URL,
        preConfirmed: Bool = false,
        completion: ((Result<BleProvisioner.Result, BleProvisioner.Failure>) -> Void)? = nil
    ) {
        guard let request = BleProvisioner.parseProvisionURL(url) else { return }
        // 通过主线程 RunLoop 派发弹窗与后续配对，确保即便调用方处于 DispatchQueue.main.async 栈内也绝不阻塞主队列
        MainRunLoopDispatcher.performOnMainRunLoop { [weak self] in
            guard let self else { return }

            guard self.canProvisionBluetooth else {
                let failure: BleProvisioner.Failure = Adb.binary() == nil ? .adbMissing : .apkMissing
                self.showAlert(
                    identifier: "provision.unavailable",
                    title: "无法一键启用蓝牙",
                    message: failure.message
                )
                completion?(.failure(failure))
                return
            }

            if !preConfirmed {
                let prompt = EngineConfirmPrompt(
                    identifier: "provision.url_confirm",
                    title: "为 \(request.address) 的显示器一键启用蓝牙？",
                    message: "将通过 ADB 在该显示器上安装 MiDisplay BLE、授予蓝牙权限并写入配对 Token，然后把它添加到 MiDisplay。\n\n如果这不是你或你的助手发起的操作，请点「取消」。",
                    confirmTitle: "启用蓝牙",
                    cancelTitle: "取消",
                    style: .informational
                )
                guard self.uiPromptDelegate.confirm(prompt) else { return }
            }

            let existingToken = self.controllers
                .first(where: { $0.profile.adb.normalizedAddress == request.address })
                .flatMap { $0.profile.bluetooth.enabled ? $0.profile.bluetooth.token : nil }
            self.provisionBluetooth(address: request.address, existingToken: existingToken, progress: { _ in }) { [weak self] outcome in
                guard let self else { return }
                switch outcome {
                case .success(let result):
                    self.applyProvisionedBluetooth(result, address: request.address, name: request.name)
                    self.showAlert(
                        identifier: "provision.succeeded",
                        title: "蓝牙已配置",
                        message: "设备 ID \(Config.formatDeviceId(result.deviceId)) 已绑定，几秒内会自动连接。连接成功后显示器可以关闭 Wi-Fi 使用。"
                    )
                case .failure(let failure):
                    self.showAlert(
                        identifier: "provision.failed",
                        title: "一键启用蓝牙失败",
                        message: failure.message
                    )
                }
                completion?(outcome)
            }
        }
    }

    private func showAlert(identifier: String = "app.alert", title: String, message: String) {
        uiPromptDelegate.showAlert(
            EngineAlertPrompt(
                identifier: identifier,
                title: title,
                message: message,
                buttonTitle: "好",
                style: .informational
            )
        )
    }

    // MARK: - BLE 与 ADB 设备发现

    func startBleDiscovery() {
        isScanningBle = true
        bleManager.startDiscovery()
    }

    func stopBleDiscovery() {
        isScanningBle = false
        bleManager.stopDiscovery()
    }

    func refreshAdbDevices() {
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let devices = Adb.connectedDevices()
            Task { @MainActor [weak self] in
                self?.discoveredAdbDevices = devices
            }
        }
    }

    func scanLanForAdbMonitors() {
        guard !isScanningLan else { return }
        isScanningLan = true
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let found = LanScanner.scanAdbMonitors()
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.lanDiscoveredAddresses = found
                self.isScanningLan = false
                if !found.isEmpty {
                    self.permissionManager.reportLocalNetworkGranted()
                }
            }
        }
    }

    private func wireBleManager() {
        bleManager.onStatus = { [weak self] monitorId, status, latencyMs in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.controllers.first(where: { $0.id == monitorId })?.handleBleStatus(status, latencyMs: latencyMs)
                if status == .ready {
                    self.bleRepairStates.removeValue(forKey: monitorId)
                }
            }
        }
        bleManager.onState = { [weak self] monitorId, response in
            MainActor.assumeIsolated {
                self?.controllers.first(where: { $0.id == monitorId })?.handleBleStatePush(response)
            }
        }
        bleManager.onIdentify = { [weak self] monitorId, deviceId, peripheralUUID in
            MainActor.assumeIsolated {
                guard let self, let controller = self.controllers.first(where: { $0.id == monitorId }) else { return }
                var updated = controller.profile
                let normalizedId = Config.normalizeDeviceId(deviceId) ?? updated.bluetooth.deviceId
                if updated.bluetooth.deviceId != normalizedId || updated.bluetooth.peripheralUUID != peripheralUUID {
                    updated.bluetooth.deviceId = normalizedId
                    updated.bluetooth.peripheralUUID = peripheralUUID
                    controller.profile = updated
                    self.persistMonitors()
                }
            }
        }
        bleManager.onDiscoveryUpdate = { [weak self] list in
            MainActor.assumeIsolated {
                self?.discoveredBleMonitors = list
            }
        }
        bleManager.onCentralStateChange = { [weak self] status in
            MainActor.assumeIsolated {
                self?.bleCentralStatus = status
                self?.refreshSystemPermissions()
            }
        }
    }

    private func wirePermissionManager() {
        permissionManager.onSnapshotChange = { [weak self] snapshot in
            MainActor.assumeIsolated {
                self?.handlePermissionSnapshotUpdate(snapshot)
            }
        }
    }

    // MARK: - Dock 与窗口管理

    func applyDockPolicy() {
        if isHeadlessDaemon {
            if NSApplication.shared.activationPolicy() != .prohibited {
                NSApplication.shared.setActivationPolicy(.prohibited)
            }
            return
        }
        let policy: NSApplication.ActivationPolicy = showDockIcon ? .regular : .accessory
        if NSApplication.shared.activationPolicy() != policy {
            NSApplication.shared.setActivationPolicy(policy)
        }
        if let iconPath = Bundle.main.path(forResource: "AppIcon", ofType: "icns"),
           let icon = NSImage(contentsOfFile: iconPath) {
            NSApplication.shared.applicationIconImage = icon
        }
    }

    func startDeferredServices() {
        guard !hasStartedDeferredServices else { return }
        hasStartedDeferredServices = true
        refreshLogSize()
        refreshLaunchAtLoginStatus()
        peerLink.start()
        audioMixer.start()
        for controller in externalControllers {
            controller.startProbe(force: false)
        }
    }

    func openMainWindowOrOnboarding() {
        if controllers.isEmpty && externalControllers.isEmpty {
            openSettings(page: 1)
        } else {
            onDismissQuickPanel?()
            onOpenControlCenterPage?(0)
        }
    }

    func openOnboarding() {
        onDismissQuickPanel?()
        setOnboardingVisible(true)
        refreshSystemDisplays()
        if !controllers.isEmpty || systemDisplays.contains(where: \.isSmartMonitor) {
            refreshAdbDevices()
        }
        onOpenControlCenterPage?(0)
    }

    func setOnboardingVisible(_ visible: Bool) {
        isOnboardingVisible = visible
        if visible {
            refreshSystemPermissions(reprobeLocalNetwork: true)
        }
        updatePermissionPollingState()
    }

    func setSettingsVisible(_ visible: Bool) {
        isSettingsVisible = visible
        if visible {
            refreshSystemPermissions(reprobeLocalNetwork: false)
        }
        updatePermissionPollingState()
    }

    func openSettings(page: Int = 10) {
        onDismissQuickPanel?()
        setSettingsVisible(true)
        refreshVolumeKeyCapture()
        refreshSystemDisplays()
        if !controllers.isEmpty || systemDisplays.contains(where: \.isSmartMonitor) {
            refreshAdbDevices()
        }
        refreshLaunchAtLoginStatus()
        onOpenControlCenterPage?(page)
    }

    var wantsMediaKeyTap: Bool {
        captureVolumeKeys || captureBrightnessKeys
    }

    // MARK: - 开机自启（SMAppService.mainApp）

    var launchAtLoginEnabled: Bool {
        launchAtLoginStatus.isEnabled
    }

    func refreshLaunchAtLoginStatus() {
        let latest = LaunchAtLogin.currentStatus()
        launchAtLoginStatus = latest
        if latest == .enabled {
            launchAtLoginError = nil
        }
    }

    func setLaunchAtLogin(_ enabled: Bool) {
        launchAtLoginError = nil
        do {
            try LaunchAtLogin.setEnabled(enabled)
            launchAtLoginStatus = LaunchAtLogin.currentStatus()
        } catch {
            launchAtLoginStatus = LaunchAtLogin.currentStatus()
            if launchAtLoginStatus != .requiresApproval {
                launchAtLoginError = "无法\(enabled ? "开启" : "关闭")登录时自动启动：\(error.localizedDescription)"
            }
        }
    }

    func openLoginItemsSettings() {
        LaunchAtLogin.openSystemSettingsLoginItems()
    }

    // MARK: - 软件内版本与更新检查

    var currentAppVersion: String {
        UpdateChecker.currentAppVersion
    }

    var isCheckingForUpdates: Bool {
        updateState == .checking
    }

    var isUpdateBusy: Bool {
        switch updateState {
        case .checking, .downloading, .verifying, .installing:
            return true
        default:
            return false
        }
    }

    func checkForUpdates() {
        guard !isUpdateBusy else { return }
        updateCertChangeDetected = false
        updateState = .checking
        let currentVersion = currentAppVersion
        AppLogger.shared.info("开始检查软件更新（当前版本 v\(currentVersion)）", category: .updater)
        Task { [weak self] in
            let outcome = await UpdateChecker.checkForUpdates(currentVersion: currentVersion)
            guard let self else { return }
            switch outcome {
            case .success(let result):
                switch result {
                case .upToDate(let current):
                    AppLogger.shared.info("软件更新检查完成：已是最新版本 v\(current)", category: .updater)
                    self.lastAvailableUpdate = nil
                    self.updateState = .upToDate(current: current)
                case .available(let version, let downloadURL, let checksumURL, let assetName, let releasePageURL):
                    AppLogger.shared.info("发现新版本 v\(version)（asset=\(assetName ?? "unknown")）", category: .updater)
                    self.lastAvailableUpdate = (version, downloadURL, checksumURL, assetName, releasePageURL)
                    self.updateState = .available(
                        version: version,
                        downloadURL: downloadURL,
                        checksumURL: checksumURL,
                        assetName: assetName,
                        releasePageURL: releasePageURL
                    )
                }
            case .failure(let error):
                let message = error.errorDescription ?? error.localizedDescription
                AppLogger.shared.warning("检查更新失败: \(message)", category: .updater)
                self.updateState = .failed(
                    message: message,
                    fallbackURL: UpdateChecker.fallbackReleasePageURL
                )
            }
        }
    }

    func installAvailableUpdate(allowCertChange: Bool = false) {
        guard let target = lastAvailableUpdate else { return }
        guard !isUpdateBusy else { return }

        // 先校验是否允许原地覆盖，避免白下几十 MB 后才报错
        if case .ineligible(let reason) = AppUpdater.evaluateInstallEligibility() {
            AppLogger.shared.warning("无法原地覆盖更新 v\(target.version): \(reason)", category: .updater)
            updateState = .failed(message: reason, fallbackURL: target.downloadURL)
            return
        }

        let downloader = AppUpdateDownloader()
        activeUpdateDownloader = downloader
        updateCertChangeDetected = false
        updateState = .downloading(version: target.version, progress: 0)
        AppLogger.shared.info("开始下载更新包 v\(target.version)（asset=\(target.assetName ?? "unknown")）", category: .updater)

        Task { [weak self] in
            do {
                let prepared = try await downloader.downloadAndPrepare(
                    version: target.version,
                    downloadURL: target.downloadURL,
                    checksumURL: target.checksumURL,
                    assetName: target.assetName,
                    onProgress: { progress in
                        Task { @MainActor [weak self] in
                            guard let self, case .downloading(let v, _) = self.updateState else { return }
                            self.updateState = .downloading(version: v, progress: progress)
                        }
                    },
                    onPhaseVerify: {
                        Task { @MainActor [weak self] in
                            guard let self else { return }
                            AppLogger.shared.info("更新包 v\(target.version) 下载完成，开始校验 SHA256 与代码签名", category: .updater)
                            self.updateState = .verifying(version: target.version)
                        }
                    }
                )

                guard let self else { return }
                self.activeUpdateDownloader = nil

                // 若检测到从稳定签名退化为临时签名或切换证书，交由交互委托确认（无头模式默认 fail-closed，除非显式传 allowCertChange）
                if case .warning(let reason) = prepared.signatureAssessment, !allowCertChange {
                    AppLogger.shared.warning("更新包 v\(target.version) 代码签名差异提示: \(reason)", category: .updater)
                    let prompt = EngineConfirmPrompt(
                        identifier: "updater.signature_change",
                        title: "新版代码签名与当前版本不一致",
                        message: reason,
                        confirmTitle: "继续更新",
                        cancelTitle: "取消",
                        style: .warning
                    )
                    let shouldContinue: Bool
                    if self.uiPromptDelegate.isHeadless {
                        shouldContinue = self.uiPromptDelegate.confirm(prompt)
                    } else {
                        shouldContinue = await MainRunLoopDispatcher.performOnMainRunLoopAsync {
                            self.uiPromptDelegate.confirm(prompt)
                        }
                    }
                    if !shouldContinue {
                        AppLogger.shared.info("用户在签名差异提示后取消更新 v\(target.version)", category: .updater)
                        self.updateCertChangeDetected = true
                        try? FileManager.default.removeItem(at: prepared.workDirURL)
                        self.updateState = .available(
                            version: target.version,
                            downloadURL: target.downloadURL,
                            checksumURL: target.checksumURL,
                            assetName: target.assetName,
                            releasePageURL: target.releasePageURL
                        )
                        return
                    }
                    AppLogger.shared.warning("用户确认忽略签名差异，继续安装 v\(target.version)", category: .updater)
                }

                // 更新前持久化 pre_update_ui_connected 到 state.json，并先向已连接的 MiDisplayUI 下发 ui.quit
                let preUpdate = self.onPrepareForAppUpdateSwap?() ?? PreUpdateModeSnapshot(
                    uiConnected: !self.isHeadlessDaemon,
                    statePersisted: false,
                    uiQuitSent: false
                )

                self.updateState = .installing(version: target.version)
                AppLogger.shared.info(
                    "校验通过，启动脱离进程的更新脚本覆盖安装 v\(target.version)（restoreHeadless=\(preUpdate.restoreHeadless), uiConnected=\(preUpdate.uiConnected)）",
                    category: .updater
                )
                do {
                    try AppUpdater.launchInstallerHelper(
                        for: prepared,
                        restoreHeadless: preUpdate.restoreHeadless
                    )
                } catch {
                    self.onCancelAppUpdateSwap?()
                    try? FileManager.default.removeItem(at: prepared.workDirURL)
                    throw error
                }

                // 给 UI 与 IPC 套接字短暂冲刷时间（让 ui.quit 到达 MiDisplayUI）后再优雅退出引擎，确保恢复软关闭屏幕
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                    if let quit = self.onRequestGracefulQuit {
                        quit()
                    } else {
                        NSApp.terminate(nil)
                    }
                }
            } catch let updateError as AppUpdateError {
                guard let self else { return }
                self.activeUpdateDownloader = nil
                if updateError == .cancelled {
                    AppLogger.shared.info("已取消下载更新 v\(target.version)", category: .updater)
                    self.updateState = .available(
                        version: target.version,
                        downloadURL: target.downloadURL,
                        checksumURL: target.checksumURL,
                        assetName: target.assetName,
                        releasePageURL: target.releasePageURL
                    )
                } else {
                    let message = updateError.errorDescription ?? "更新安装失败"
                    AppLogger.shared.error("更新 v\(target.version) 失败: \(message)", category: .updater)
                    self.updateState = .failed(
                        message: message,
                        fallbackURL: target.downloadURL
                    )
                }
            } catch {
                guard let self else { return }
                self.activeUpdateDownloader = nil
                AppLogger.shared.error("更新 v\(target.version) 异常失败: \(error.localizedDescription)", category: .updater)
                self.updateState = .failed(
                    message: error.localizedDescription,
                    fallbackURL: target.downloadURL
                )
            }
        }
    }

    func cancelUpdateDownload() {
        AppLogger.shared.info("用户请求取消更新下载", category: .updater)
        activeUpdateDownloader?.cancel()
        activeUpdateDownloader = nil
        if let target = lastAvailableUpdate {
            updateState = .available(
                version: target.version,
                downloadURL: target.downloadURL,
                checksumURL: target.checksumURL,
                assetName: target.assetName,
                releasePageURL: target.releasePageURL
            )
        } else {
            updateState = .idle
        }
    }

    // MARK: - 诊断与日志操作

    func refreshLogSize() {
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let bytes = AppLogger.shared.totalLogSizeBytes()
            let formatted = AppLogger.formattedByteSize(bytes)
            Task { @MainActor [weak self] in
                self?.logSizeDescription = formatted
            }
        }
    }

    func openLogsInFinder() {
        let fm = FileManager.default
        let dirURL = AppLogger.shared.logDirectoryURL
        if !fm.fileExists(atPath: dirURL.path) {
            try? fm.createDirectory(at: dirURL, withIntermediateDirectories: true)
        }
        AppLogger.shared.flush()
        let activeURL = AppLogger.shared.activeLogFileURL
        if fm.fileExists(atPath: activeURL.path) {
            NSWorkspace.shared.activateFileViewerSelecting([activeURL])
        } else {
            NSWorkspace.shared.open(dirURL)
        }
        refreshLogSize()
    }

    func buildDiagnosticHeader() -> String {
        let shortVersion = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? currentAppVersion
        let buildVersion = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "-"
        let osVersion = ProcessInfo.processInfo.operatingSystemVersionString
        #if arch(arm64)
        let arch = "arm64"
        #elseif arch(x86_64)
        let arch = "x86_64"
        #else
        let arch = "unknown"
        #endif

        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = TimeZone.current
        formatter.dateFormat = "yyyy-MM-dd HH:mm:ss Z"
        let timestamp = formatter.string(from: Date())

        let localNetLabel: String = {
            switch permissionSnapshot.localNetwork {
            case .granted: return "granted"
            case .blocked: return "blocked"
            case .checking: return "checking"
            }
        }()
        let blePermLabel: String = {
            switch permissionSnapshot.bluetooth {
            case .allowed: return "allowed"
            case .denied: return "denied"
            case .notDetermined: return "notDetermined"
            case .restricted: return "restricted"
            }
        }()

        var lines: [String] = [
            "=== MiDisplay Diagnostic Log ===",
            "Generated: \(timestamp)",
            "App Version: \(shortVersion) (Build \(buildVersion))",
            "macOS: \(osVersion)",
            "Architecture: \(arch)",
            "Debug Logging: \(debugLoggingEnabled ? "enabled" : "disabled")",
            "KVM/DisplaySync Backend: \(softKvm.kvmEngineBackend.rawValue)",
            "Off-Host Auto-Disconnect: \(offHostAutoDisconnectEnabled ? "enabled" : "disabled") (activeAutoDisconnected=\(softKvm.kvmEngineBackend == .rustCoreV3 ? rustAutoDisconnectedMonitorIds.count : offHostDisconnectState.autoDisconnectedMonitorIds.count))",
            "Permissions: accessibility=\(permissionSnapshot.accessibility) (mediaTapActive=\(volumeTapActive)), bluetooth=\(blePermLabel), localNetwork=\(localNetLabel)",
            "Peer Link: \(peerLink.diagnosticSummary(kvmStateLabel: softKvm.currentState.logLabel))",
            "Display Snapshot: \(displayManager.diagnosticSnapshotSummary(displays: systemDisplays))",
            {
                if let summary = gpuiPerfTelemetrySummaryProvider?(), !summary.isEmpty {
                    return summary
                }
                return GpuiPerfTelemetryTracker.formatDisplayOnlyDiagnosticHeaderBlock(
                    display: displayManager.perfTelemetrySnapshot()
                )
            }(),
            "Configured Monitors: \(controllers.count)",
        ]

        // 严禁输出任何 BLE Token 原文
        for (idx, controller) in controllers.enumerated() {
            let name = resolvedMonitorName(for: controller)
            let mappedDisplayId = displayIdentityMapping.displayIdByMonitorId[controller.id]
            let linkedUUID = controller.profile.linkedDisplayUUID.map { String($0.prefix(8)) } ?? "-"
            let linked = mappedDisplayId.map { "\($0)(uuid=\(linkedUUID))" } ?? "unplugged(uuid=\(linkedUUID))"
            let portHostDesc = controller.portHosts.isEmpty
                ? "-"
                : controller.portHosts.keys.sorted().map { "\($0):\(controller.portHosts[$0]?.rawValue ?? "?")" }.joined(separator: ",")
            let bleDesc: String
            if controller.profile.hasBluetooth {
                let devId = controller.profile.bluetooth.deviceId.map { Config.formatDeviceId($0) } ?? "unbound"
                bleDesc = "enabled(status=\(controller.bluetoothStatus.label), online=\(controller.bluetoothHealth.online), deviceId=\(devId))"
            } else {
                bleDesc = "disabled"
            }
            let adbDesc: String
            if controller.profile.hasAdb {
                let addr = controller.profile.adb.normalizedAddress ?? controller.profile.adb.address
                adbDesc = "enabled(addr=\(addr), online=\(controller.adbHealth.online))"
            } else {
                adbDesc = "disabled"
            }
            let primary = controller.activeTransport?.rawValue ?? "none"
            lines.append("  [\(idx + 1)] \(name): linkedDisplay=\(linked), lockedPort=\(controller.lockedLocalPort.map(String.init) ?? "-"), portHosts=\(portHostDesc), primary=\(primary), BLE=\(bleDesc), ADB=\(adbDesc)")
        }

        lines.append("=== Log Entries (Oldest -> Newest) ===")
        return lines.joined(separator: "\n")
    }

    func exportDiagnosticLog(to destinationURL: URL) throws {
        let header = buildDiagnosticHeader()
        try AppLogger.shared.exportCombinedLog(header: header, to: destinationURL)
        AppLogger.shared.info("已导出诊断日志: \(destinationURL.lastPathComponent)", category: .app)
        showDiagnosticLogNotice("已导出至 \(destinationURL.lastPathComponent)", isError: false)
        refreshLogSize()
    }

    func exportDiagnosticLog() {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = TimeZone.current
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        let defaultName = "MiDisplay-Diagnostic-\(formatter.string(from: Date())).log"

        let request = EngineSavePanelRequest(
            identifier: "diagnostics.export_log",
            title: "导出诊断日志",
            prompt: "导出",
            defaultFileName: defaultName,
            allowedFileExtensions: ["log", "txt"],
            canCreateDirectories: true
        )
        uiPromptDelegate.chooseSaveURL(request) { [weak self] destinationURL in
            guard let self, let destinationURL else { return }
            do {
                try self.exportDiagnosticLog(to: destinationURL)
            } catch {
                AppLogger.shared.error("导出诊断日志失败: \(error.localizedDescription)", category: .app)
                self.showDiagnosticLogNotice("导出失败：\(error.localizedDescription)", isError: true)
            }
        }
    }

    func clearLogs() {
        AppLogger.shared.clearLogs()
        AppLogger.shared.info("用户已清空历史诊断日志", category: .app)
        AppLogger.shared.flush()
        refreshLogSize()
        showDiagnosticLogNotice("历史日志已清空", isError: false)
    }

    private func showDiagnosticLogNotice(_ message: String, isError: Bool) {
        diagnosticNoticeClearWorkItem?.cancel()
        diagnosticLogNotice = message
        diagnosticLogNoticeIsError = isError
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.diagnosticLogNotice = nil
                self?.diagnosticLogNoticeIsError = false
            }
        }
        diagnosticNoticeClearWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 4.5, execute: work)
    }

    // MARK: - 多屏幕物理位置一键识别与背光闪烁定位

    /// Overlay only. Rendering a request from a peer must never relay it back,
    /// refresh I/O, pulse a backlight, or change the active input.
    func showDisplayIdentifiers(_ titles: [CGDirectDisplayID: String]) {
        guard !titles.isEmpty else { return }
        DisplayIdentifierOverlay.shared.showAllScreens(
            systemDisplays: systemDisplays,
            controllers: controllers,
            externalControllers: externalControllers,
            titles: titles
        )
    }

    func identifyAllScreens(pulsing controller: MonitorController? = nil) {
        refreshSystemDisplays()
        DisplayIdentifierOverlay.shared.showAllScreens(
            systemDisplays: systemDisplays,
            controllers: controllers,
            externalControllers: externalControllers
        )
        if let controller {
            pulseMonitorBacklight(controller)
        }
    }

    func canPulseMonitorBacklight(_ controller: MonitorController?) -> Bool {
        MonitorBacklightPulser.shared.canPulse(controller)
    }

    func isPulsingMonitorBacklight(_ controller: MonitorController?) -> Bool {
        guard let controller else { return false }
        return MonitorBacklightPulser.shared.isPulsing(controller.id)
    }

    @discardableResult
    func pulseMonitorBacklight(_ controller: MonitorController) -> Bool {
        MonitorBacklightPulser.shared.pulse(controller: controller, bleManager: bleManager) { [weak self] in
            self?.objectWillChange.send()
        }
    }

    // MARK: - 物理屏幕与自定义显示器名称双向映射

    var displayIdentityEntries: [DisplayIdentityMapper.MonitorEntry] {
        controllers.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.id,
                displayName: $0.profile.customName ?? "",
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online,
                linkedDisplayUUID: $0.profile.linkedDisplayUUID,
                manualDisplayOverride: $0.profile.manualDisplayOverride == true
            )
        }
    }

    var displayIdentityMapping: DisplayIdentityMapper.Mapping {
        DisplayIdentityMapper.resolvedMonitorMap(
            displays: systemDisplays,
            monitors: displayIdentityEntries
        )
    }

    /// 统一解析某台控制器的面向用户名称：自定义名优先，留空则自动回退系统识别名
    func resolvedMonitorName(for controller: MonitorController) -> String {
        if let custom = controller.profile.customName {
            return custom
        }
        if let display = resolvedSystemDisplay(for: controller) {
            return display.name
        }
        return controller.profile.displayName
    }

    /// 按物理屏幕查找已关联的控制器：仅依据当前真实映射（UUID 优先；普通外接屏 / 内置屏永远返回 nil）
    func controller(forDisplayId displayId: CGDirectDisplayID) -> MonitorController? {
        guard let mappedId = displayIdentityMapping.monitorIdByDisplayId[displayId] else { return nil }
        return controllers.first(where: { $0.id == mappedId })
    }

    /// 历史配置中当前未插视频线（未映射到任何在连外接屏）的已保存显示器
    var offlineControllers: [MonitorController] {
        let mappedMonitorIds = Set(displayIdentityMapping.displayIdByMonitorId.keys)
        return controllers.filter { !mappedMonitorIds.contains($0.id) }
    }

    /// 以物理屏幕为中心创建或更新对应 `MonitorProfile` 并立即持久化
    @discardableResult
    func upsertProfile(
        for display: SystemDisplayInfo,
        mutate: (inout MonitorProfile) -> Void
    ) -> MonitorController {
        if let existing = controller(forDisplayId: display.id) {
            clearConflictingLinkedDisplay(display.id, excluding: existing.id)
            var updated = existing.profile
            updated.bindDisplayIdentity(to: display)
            updated.fallbackName = display.name
            mutate(&updated)
            updateMonitor(updated)
            return existing
        }

        clearConflictingLinkedDisplay(display.id, excluding: nil)
        let preservedCustomName = externalController(forDisplayId: display.id)?
            .settings.customName
            .trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        var profile = MonitorProfile(
            name: preservedCustomName,
            bluetooth: BluetoothConfig(enabled: false),
            adb: AdbConfig(enabled: false),
            linkedDisplayId: display.id,
            fallbackName: display.name
        )
        profile.bindDisplayIdentity(to: display)
        mutate(&profile)
        return addMonitor(profile)
    }

    /// 持久化屏幕间拖拽 IP（互换或转移）：保证 `(adb + bluetooth)` 作为远端显示器整体原子迁移或互换，绝不拆散串台
    func persistScreenIpDrop(
        sourceDisplay: SystemDisplayInfo,
        targetDisplay: SystemDisplayInfo,
        sourceIp: String,
        targetIp: String?,
        sourceCustomName: String? = nil,
        targetCustomName: String? = nil
    ) {
        let normalizedSourceIp = Config.normalize(sourceIp) ?? sourceIp
        let normalizedTargetIp = targetIp.flatMap {
            let trimmed = $0.trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : (Config.normalize(trimmed) ?? trimmed)
        }

        let sourceController = controller(forDisplayId: sourceDisplay.id)
        let targetController = controller(forDisplayId: targetDisplay.id)

        if let normalizedTargetIp {
            // 互换两块屏幕的远端显示器连接（ADB 与蓝牙凭证作为整体原子互换，物理屏幕槽位的 id/name/linkedDisplayId 保持原位）
            if let sourceController, let targetController, sourceController.id != targetController.id {
                var srcProfile = sourceController.profile
                var dstProfile = targetController.profile
                let sourceBluetooth = srcProfile.bluetooth
                let targetBluetooth = dstProfile.bluetooth

                if sourceBluetooth != targetBluetooth {
                    bleManager.removeTarget(monitorId: sourceController.id)
                    bleManager.removeTarget(monitorId: targetController.id)
                }

                srcProfile.bindDisplayIdentity(to: sourceDisplay)
                srcProfile.fallbackName = sourceDisplay.name
                srcProfile.adb = AdbConfig(enabled: true, address: normalizedTargetIp)
                srcProfile.bluetooth = targetBluetooth

                dstProfile.bindDisplayIdentity(to: targetDisplay)
                dstProfile.fallbackName = targetDisplay.name
                dstProfile.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
                dstProfile.bluetooth = sourceBluetooth

                sourceController.updateProfile(srcProfile)
                targetController.updateProfile(dstProfile)
                persistMonitors()
                syncExternalDisplayControllers()
                objectWillChange.send()
            } else if let sourceController {
                let sourceBluetooth = sourceController.profile.bluetooth
                var srcProfile = sourceController.profile
                srcProfile.bindDisplayIdentity(to: sourceDisplay)
                srcProfile.fallbackName = sourceDisplay.name
                srcProfile.adb = AdbConfig(enabled: true, address: normalizedTargetIp)
                srcProfile.bluetooth = BluetoothConfig()
                updateMonitor(srcProfile)

                let targetName = targetCustomName?.trimmingCharacters(in: .whitespacesAndNewlines)
                upsertProfile(for: targetDisplay) { profile in
                    if let targetName, !targetName.isEmpty {
                        profile.name = targetName
                    }
                    profile.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
                    profile.bluetooth = sourceBluetooth
                }
            } else if let targetController {
                let targetBluetooth = targetController.profile.bluetooth
                var dstProfile = targetController.profile
                dstProfile.bindDisplayIdentity(to: targetDisplay)
                dstProfile.fallbackName = targetDisplay.name
                dstProfile.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
                dstProfile.bluetooth = BluetoothConfig()
                updateMonitor(dstProfile)

                let sourceName = sourceCustomName?.trimmingCharacters(in: .whitespacesAndNewlines)
                upsertProfile(for: sourceDisplay) { profile in
                    if let sourceName, !sourceName.isEmpty {
                        profile.name = sourceName
                    }
                    profile.adb = AdbConfig(enabled: true, address: normalizedTargetIp)
                    profile.bluetooth = targetBluetooth
                }
            }
            return
        }

        // 目标屏幕原本没有 IP：将源屏幕的显示器连接（ADB + 蓝牙）整体转移到目标屏幕，源屏幕彻底还原为普通外接屏
        if let sourceController {
            let movedBluetooth = sourceController.profile.bluetooth
            if let targetController, targetController.id != sourceController.id {
                var dstProfile = targetController.profile
                dstProfile.bindDisplayIdentity(to: targetDisplay)
                dstProfile.fallbackName = targetDisplay.name
                dstProfile.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
                if movedBluetooth.hasPairedCredentials || movedBluetooth.enabled {
                    dstProfile.bluetooth = movedBluetooth
                }
                removeMonitor(id: sourceController.id)
                updateMonitor(dstProfile)
            } else {
                var moved = sourceController.profile
                moved.bindDisplayIdentity(to: targetDisplay)
                moved.fallbackName = targetDisplay.name
                moved.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
                if let targetCustomName {
                    moved.name = targetCustomName.trimmingCharacters(in: .whitespacesAndNewlines)
                }
                updateMonitor(moved)
            }
        } else if let targetController {
            var dstProfile = targetController.profile
            dstProfile.bindDisplayIdentity(to: targetDisplay)
            dstProfile.fallbackName = targetDisplay.name
            dstProfile.adb = AdbConfig(enabled: true, address: normalizedSourceIp)
            updateMonitor(dstProfile)
        }
    }

    /// 解除某块外接屏幕的 IP 绑定：若未配对启用蓝牙，则彻底移除其 MonitorProfile，使其还原为纯普通外接屏
    func unbindScreenIp(for display: SystemDisplayInfo) {
        guard let existing = controller(forDisplayId: display.id) else { return }
        if existing.profile.bluetooth.hasPairedCredentials || existing.profile.bluetooth.enabled {
            var updated = existing.profile
            updated.bindDisplayIdentity(to: display)
            updated.fallbackName = display.name
            updated.adb = AdbConfig(enabled: false, address: "")
            updateMonitor(updated)
        } else {
            removeMonitor(id: existing.id)
        }
    }

    /// 物理屏幕面向用户的显示名称：优先展示对应红米显示器的自定义名称，无匹配或内置屏回退系统名称
    func resolvedDisplayName(for display: SystemDisplayInfo) -> String {
        let entries = displayIdentityEntries
        let mapping = DisplayIdentityMapper.resolvedMonitorMap(displays: systemDisplays, monitors: entries)
        return DisplayIdentityMapper.resolvedDisplayTitle(for: display, monitors: entries, mapping: mapping)
    }

    /// 物理屏幕 ID -> 对应的显示器控制器（显式绑定优先，其次刷新率智能匹配与稳定顺序兜底）
    func resolvedMonitor(for displayId: CGDirectDisplayID) -> MonitorController? {
        guard let monitorId = displayIdentityMapping.monitorIdByDisplayId[displayId] else { return nil }
        return controllers.first(where: { $0.id == monitorId })
    }

    /// 显示器控制器 -> 对应的 macOS 物理屏幕信息（用于跟随旋转方向的横/竖屏图标）
    func resolvedSystemDisplay(for controller: MonitorController) -> SystemDisplayInfo? {
        guard let displayId = displayIdentityMapping.displayIdByMonitorId[controller.id] else { return nil }
        return systemDisplays.first(where: { $0.id == displayId })
    }

    func identifySystemDisplay(_ displayId: CGDirectDisplayID) {
        let info = systemDisplays.first(where: { $0.id == displayId })
        let title = info.map { resolvedDisplayName(for: $0) } ?? "显示器 #\(displayId)"
        let subtitle = info?.subtitle ?? "Display ID \(displayId)"
        DisplayIdentifyOverlayController.shared.flash(displayId: displayId, title: title, subtitle: subtitle)
    }

    var canSwapMonitorDisplayBindings: Bool {
        DisplayIdentityMapper.swappedBindings(
            displays: systemDisplays,
            monitors: displayIdentityEntries
        ) != nil
    }

    /// 立即更新某台已保存显示器的 `linkedDisplayId`（自动清除其他显示器上的冲突绑定）并立刻持久化落盘
    @discardableResult
    func setLinkedDisplayId(_ displayId: CGDirectDisplayID?, for monitorId: UUID) -> Bool {
        guard let controller = controllers.first(where: { $0.id == monitorId }) else { return false }
        var changed = false
        let display = displayId.flatMap { id in systemDisplays.first(where: { $0.id == id }) }
        if let displayId {
            for other in controllers where other.id != monitorId && Self.profile(other.profile, isBoundTo: displayId, display: display) {
                var cleared = other.profile
                cleared.clearDisplayIdentity()
                other.updateProfile(cleared)
                changed = true
            }
        }
        var updated = controller.profile
        if let display {
            updated.bindDisplayIdentity(to: display)
        } else if let displayId {
            updated.clearDisplayIdentity()
            updated.linkedDisplayId = displayId
        } else {
            updated.clearDisplayIdentity()
        }
        if updated != controller.profile {
            controller.updateProfile(updated)
            changed = true
        }
        if changed {
            persistMonitors()
            syncExternalDisplayControllers()
            evaluateOffHostDisconnect()
            objectWillChange.send()
        }
        return changed
    }

    /// 配置是否绑定到某块物理屏：UUID 优先；仅当配置尚无 UUID 时才比较会话内 DisplayID
    private static func profile(_ profile: MonitorProfile, isBoundTo displayId: CGDirectDisplayID, display: SystemDisplayInfo?) -> Bool {
        if let uuid = profile.linkedDisplayUUID {
            return display?.displayUUID == uuid
        }
        return profile.linkedDisplayId == displayId
    }

    /// 清除其他显示器对同一物理屏幕的冲突绑定（在引导页新建或更新显示器前调用）
    func clearConflictingLinkedDisplay(_ displayId: CGDirectDisplayID, excluding monitorId: UUID? = nil) {
        var changed = false
        let display = systemDisplays.first(where: { $0.id == displayId })
        for other in controllers where other.id != monitorId && Self.profile(other.profile, isBoundTo: displayId, display: display) {
            var cleared = other.profile
            cleared.clearDisplayIdentity()
            other.updateProfile(cleared)
            changed = true
        }
        if changed {
            persistMonitors()
            evaluateOffHostDisconnect()
            objectWillChange.send()
        }
    }

    /// 一键交叉互换两台已映射显示器的物理屏幕绑定，立即落盘并在涉及的每块屏幕上弹出 1.8 秒确认浮层
    func swapMonitorDisplayBindings() {
        guard let swapped = DisplayIdentityMapper.swappedBindings(
            displays: systemDisplays,
            monitors: displayIdentityEntries
        ) else {
            return
        }

        for (monitorId, newDisplayId) in swapped {
            guard let controller = controllers.first(where: { $0.id == monitorId }) else { continue }
            var updated = controller.profile
            if let newDisplay = systemDisplays.first(where: { $0.id == newDisplayId }) {
                updated.bindDisplayIdentity(to: newDisplay)
            } else {
                updated.linkedDisplayId = newDisplayId
            }
            updated.manualDisplayOverride = true
            controller.updateProfile(updated)
        }
        persistMonitors()
        syncExternalDisplayControllers()
        evaluateOffHostDisconnect()
        objectWillChange.send()

        let overlayItems: [SwapBindingOverlayItem] = swapped.compactMap { monitorId, displayId in
            guard let controller = controllers.first(where: { $0.id == monitorId }) else { return nil }
            let info = systemDisplays.first(where: { $0.id == displayId })
            return SwapBindingOverlayItem(
                displayId: displayId,
                title: "已绑定：\(resolvedMonitorName(for: controller))",
                subtitle: info?.subtitle ?? "Display ID \(displayId)",
                isBuiltin: info?.isBuiltin ?? false,
                isPortrait: info?.isPortrait ?? false,
                rotationDegrees: info?.rotationDegrees ?? 0
            )
        }
        if !overlayItems.isEmpty {
            SwapBindingOverlayController.shared.flash(items: overlayItems, duration: 1.8)
        }
    }

    func displayIdUnderMouse() -> CGDirectDisplayID? {
        let loc = NSEvent.mouseLocation
        let screen = NSScreen.screens.first(where: { $0.frame.contains(loc) })
            ?? NSScreen.screens.first(where: { $0.frame.insetBy(dx: -2, dy: -2).contains(loc) })
        guard let screen,
              let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
            return nil
        }
        return num.uint32Value
    }

    // MARK: - 物理拓扑归属查询与跨机亮度 0x16 / 0x17 协同闭环

    func resolvedMonitor(forLocalDisplay display: SystemDisplayInfo) -> ResolvedPhysicalMonitor? {
        let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let key = display.stableSettingsKey
        let expectedEp = PhysicalTopologyConfig.endpointKey(hostId: peerLink.localHostId, displayKey: key)
        return resolved.monitors.first { mon in
            if let lk = mon.localDisplayKey, lk.caseInsensitiveCompare(key) == .orderedSame {
                return true
            }
            return mon.endpointKeys.contains { $0.caseInsensitiveCompare(expectedEp) == .orderedSame }
        }
    }

    func peerDisplayKey(for monitor: ResolvedPhysicalMonitor) -> String? {
        monitor.endpointKeys
            .compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
            .first(where: { $0.hostId != peerLink.localHostId })?
            .displayKey
    }

    func peerSmartRelayTarget(for monitor: ResolvedPhysicalMonitor) -> (groupId: String, peerDisplayKey: String)? {
        guard peerLink.isConnected,
              monitor.merged,
              let peerTopo = peerLink.peerTopology,
              let peerKey = peerDisplayKey(for: monitor),
              let peerDesc = peerTopo.displays.first(where: {
                  $0.displayKey.caseInsensitiveCompare(peerKey) == .orderedSame
              }) else {
            return nil
        }
        let peerClaimedIds = Set((peerTopo.smartPortClaims ?? []).compactMap { Config.normalizeDeviceId($0.smartMonitorId) })
        let peerSmartId = Config.normalizeDeviceId(peerDesc.smartMonitorId)
        let hasSmart = (peerSmartId != nil && (peerClaimedIds.contains(peerSmartId!) || monitor.hardwareSwitchKind == .smart))
        guard hasSmart else { return nil }
        return (groupId: monitor.groupId ?? monitor.stableKey, peerDisplayKey: peerDesc.displayKey)
    }

    private func findLocalDisplay(matchingKey key: String?, physicalGroupId: String?) -> SystemDisplayInfo? {
        if let key, !key.isEmpty {
            if let exact = systemDisplays.first(where: {
                $0.stableSettingsKey.caseInsensitiveCompare(key) == .orderedSame
                    || ($0.displayUUID?.caseInsensitiveCompare(key) == .orderedSame)
            }) {
                return exact
            }
        }
        if let gid = physicalGroupId, !gid.isEmpty {
            let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
            let resolved = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
            if let mon = resolved.monitors.first(where: { $0.groupId == gid || $0.stableKey == gid || $0.stableKey == "grp:\(gid)" }),
               let localKey = mon.localDisplayKey {
                return systemDisplays.first(where: {
                    $0.stableSettingsKey.caseInsensitiveCompare(localKey) == .orderedSame
                })
            }
        }
        return nil
    }

    private func findOnlineSmartController(forPhysicalGroupId groupId: String?, targetDisplayKey: String?) -> (controller: MonitorController, monitor: ResolvedPhysicalMonitor?, peerDisplayKey: String?)? {
        let activeLocalPhysicalCount = systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)

        if let gid = groupId, !gid.isEmpty,
           let mon = resolved.monitors.first(where: { $0.groupId == gid || $0.stableKey == gid || $0.stableKey == "grp:\(gid)" }) {
            let localKeys = [mon.localDisplayKey].compactMap { $0 }
                + mon.endpointKeys.compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
                    .filter { $0.hostId == peerLink.localHostId }
                    .map(\.displayKey)
            if let smart = findSmartMonitorController(matchingDisplayKeys: localKeys), smart.online {
                return (smart, mon, peerDisplayKey(for: mon))
            }
            if let peerKey = peerDisplayKey(for: mon),
               let peerDesc = peerLink.peerTopology?.displays.first(where: {
                   $0.displayKey.caseInsensitiveCompare(peerKey) == .orderedSame
               }),
               let sid = Config.normalizeDeviceId(peerDesc.smartMonitorId),
               let smart = controllers.first(where: {
                   $0.online && Config.normalizeDeviceId($0.profile.bluetooth.deviceId) == sid
               }) {
                return (smart, mon, peerKey)
            }
        }

        if let disp = findLocalDisplay(matchingKey: targetDisplayKey, physicalGroupId: groupId),
           let smart = resolvedMonitor(for: disp.id), smart.online {
            let mon = resolvedMonitor(forLocalDisplay: disp)
            return (smart, mon, mon.flatMap { peerDisplayKey(for: $0) })
        }

        if let key = targetDisplayKey, !key.isEmpty,
           let peerDesc = peerLink.peerTopology?.displays.first(where: {
               $0.displayKey.caseInsensitiveCompare(key) == .orderedSame
           }),
           let sid = Config.normalizeDeviceId(peerDesc.smartMonitorId),
           let smart = controllers.first(where: {
               $0.online && Config.normalizeDeviceId($0.profile.bluetooth.deviceId) == sid
           }) {
            return (smart, nil, key)
        }
        return nil
    }

    private func nextBuiltinStepDelta(direction: Int, isRepeat: Bool) -> Int? {
        guard let rawStep = remoteBuiltinBrightnessAccelerator.nextStep(direction: direction, isRepeat: isRepeat) else {
            return nil
        }
        switch rawStep {
        case 1: return 6
        case 2: return 8
        default: return 12
        }
    }

    private func nextRelaySmartStepDelta(direction: Int, isRepeat: Bool) -> Int? {
        guard let rawStep = relaySmartBrightnessAccelerator.nextStep(direction: direction, isRepeat: isRepeat) else {
            return nil
        }
        switch rawStep {
        case 1: return 5
        case 2: return 8
        default: return 12
        }
    }

    /// 接收对端发来的 `0x16 DisplayBrightnessStep`（对端光标在 Mac / 对端滑块调 Mac 屏 / 借道本机智能屏 BLE 中继）
    func handleIncomingDisplayBrightnessStep(_ step: PeerDisplayBrightnessStep) {
        // 路径 1：借道 BLE/ADB 中继执行（画面在对端，本机严禁弹 HUD，执行后回发 0x17 给对端弹 HUD）
        if step.relayExecutionOnly == true {
            guard let found = findOnlineSmartController(
                forPhysicalGroupId: step.physicalGroupId,
                targetDisplayKey: step.targetDisplayKey
            ) else {
                return
            }
            let smart = found.controller
            let replyTargetKey = found.peerDisplayKey ?? step.targetDisplayKey ?? ""
            let groupId = step.physicalGroupId ?? found.monitor?.groupId ?? found.monitor?.stableKey
            let monName = resolvedMonitorName(for: smart)
            if let targetPct = step.targetPercent {
                let clamped = min(max(targetPct, 1), 100)
                smart.setBacklight(clamped)
                schedulePeerTopologyBrightnessSync()
                _ = peerLink.sendDisplayBrightnessHud(PeerDisplayBrightnessHud(
                    senderHostId: peerLink.localHostId,
                    targetDisplayKey: replyTargetKey,
                    physicalGroupId: groupId,
                    monitorName: monName,
                    percent: clamped
                ))
                return
            }
            if step.released {
                relaySmartBrightnessAccelerator.reset()
                return
            }
            guard step.direction != 0,
                  let delta = nextRelaySmartStepDelta(direction: step.direction, isRepeat: step.isRepeat) else {
                return
            }
            let current = Int(smart.backlight.rounded())
            let nextPct = min(max(current + step.direction * delta, 1), 100)
            smart.setBacklight(nextPct)
            schedulePeerTopologyBrightnessSync()
            _ = peerLink.sendDisplayBrightnessHud(PeerDisplayBrightnessHud(
                senderHostId: peerLink.localHostId,
                targetDisplayKey: replyTargetKey,
                physicalGroupId: groupId,
                monitorName: monName,
                percent: nextPct
            ))
            return
        }

        // 路径 2：定位本机目标屏幕（显式指定 key/groupId，或按实时光标所在屏）
        let targetDisplay: SystemDisplayInfo?
        if step.targetDisplayKey != nil || (step.physicalGroupId != nil && step.targetPercent != nil) {
            targetDisplay = findLocalDisplay(
                matchingKey: step.targetDisplayKey,
                physicalGroupId: step.physicalGroupId
            )
        } else {
            guard let cursorId = displayIdUnderMouse() else { return }
            targetDisplay = systemDisplays.first(where: { $0.id == cursorId })
        }
        guard let disp = targetDisplay, disp.isActive else { return }

        // 核对 PhysicalTopology 归属：合并屏非本机活跃归属时拒绝误调
        let topoMon = resolvedMonitor(forLocalDisplay: disp)
        if let topoMon, topoMon.merged && !topoMon.activeOnLocal {
            return
        }

        let displayId = disp.id
        // 2a. MacBook 内置屏 / Apple 原生控光屏：经 BuiltinDisplayServicesDriver 写入并在该块 Mac 屏弹 HUD
        if disp.isBuiltin || BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(disp) {
            if step.released {
                remoteBuiltinBrightnessAccelerator.reset()
                return
            }
            let nextPct: Int
            if let targetPct = step.targetPercent {
                nextPct = min(max(targetPct, 1), 100)
            } else {
                guard step.direction != 0,
                      let delta = nextBuiltinStepDelta(direction: step.direction, isRepeat: step.isRepeat) else {
                    return
                }
                let current = BuiltinDisplayServicesDriver.shared.readBrightnessPercent(for: displayId)
                    ?? builtinBrightnessPercent(for: displayId)
                nextPct = min(max(current + step.direction * delta, 1), 100)
            }
            if disp.isBuiltin {
                setBuiltinDisplayBrightness(nextPct, for: displayId)
            } else {
                _ = BuiltinDisplayServicesDriver.shared.writeBrightnessPercent(nextPct, for: displayId)
                if let ext = externalController(forDisplayId: displayId) {
                    ext.setBrightness(nextPct)
                }
                schedulePeerTopologyBrightnessSync()
            }
            VolumeHUDController.shared.showBrightness(
                monitorName: resolvedDisplayName(for: disp),
                brightness: nextPct,
                targetDisplayId: displayId
            )
            return
        }

        // 2b. 本机已配对在线智能屏（Tier 1）
        if let smart = resolvedMonitor(for: displayId), smart.online {
            if let targetPct = step.targetPercent {
                let clamped = min(max(targetPct, 1), 100)
                smart.setBacklight(clamped)
                schedulePeerTopologyBrightnessSync()
                VolumeHUDController.shared.showBrightness(
                    monitorName: resolvedMonitorName(for: smart),
                    brightness: clamped,
                    targetDisplayId: displayId
                )
            } else if step.released {
                smart.handleBrightnessKeyReleased(direction: step.direction)
            } else if step.direction != 0 {
                for other in controllers where other.id != smart.id {
                    other.cancelBrightnessHoldCountdownIfNeeded()
                }
                for ext in externalControllers {
                    ext.cancelBrightnessHoldCountdownIfNeeded()
                }
                smart.handleBrightnessKeyPressed(direction: step.direction, isRepeat: step.isRepeat, displayId: displayId)
                schedulePeerTopologyBrightnessSync()
            }
            return
        }

        // 2c. 合并屏归属本机，本机无智能屏控制器但对端有已配对在线智能屏 -> 借对端 BLE/ADB 执行（严禁递归）
        if let topoMon, let relay = peerSmartRelayTarget(for: topoMon) {
            _ = peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                senderHostId: peerLink.localHostId,
                direction: step.direction,
                isRepeat: step.isRepeat,
                released: step.released,
                targetDisplayKey: relay.peerDisplayKey,
                physicalGroupId: relay.groupId,
                targetPercent: step.targetPercent,
                relayExecutionOnly: true
            ))
            return
        }

        // 2d. 普通外接屏（Tier 2 DDC / Tier 3 Gamma / Tier 4 Alpha）
        if let ext = externalController(forDisplayId: displayId) {
            if let targetPct = step.targetPercent {
                let clamped = min(max(targetPct, 1), 100)
                ext.setBrightness(clamped)
                schedulePeerTopologyBrightnessSync()
                VolumeHUDController.shared.showBrightness(
                    monitorName: ext.displayName,
                    brightness: clamped,
                    targetDisplayId: displayId
                )
            } else if step.released {
                ext.handleBrightnessKeyReleased(direction: step.direction)
            } else if step.direction != 0 {
                for controller in controllers {
                    controller.cancelBrightnessHoldCountdownIfNeeded()
                }
                for other in externalControllers where other.id != ext.id {
                    other.cancelBrightnessHoldCountdownIfNeeded()
                }
                ext.handleBrightnessKeyPressed(direction: step.direction, isRepeat: step.isRepeat, displayId: displayId)
                schedulePeerTopologyBrightnessSync()
            }
        }
    }

    /// 接收对端发来的 `0x17 DisplayBrightnessHud`：定位本机对应屏幕并在该屏幕上直接弹亮度/倒计时 HUD
    func handleIncomingDisplayBrightnessHud(_ hud: PeerDisplayBrightnessHud) {
        let localDisplayId = findLocalDisplay(
            matchingKey: hud.targetDisplayKey,
            physicalGroupId: hud.physicalGroupId
        )?.id ?? displayIdUnderMouse()

        if let remaining = hud.holdRemainingSec {
            if remaining <= 0 {
                VolumeHUDController.shared.hideImmediately()
            } else {
                VolumeHUDController.shared.showHoldToScreenOff(
                    monitorName: hud.monitorName,
                    remainingSeconds: remaining,
                    progress: CGFloat(hud.holdProgress ?? 1.0),
                    targetDisplayId: localDisplayId
                )
            }
            return
        }
        VolumeHUDController.shared.showBrightness(
            monitorName: hud.monitorName,
            brightness: max(1, hud.percent),
            targetDisplayId: localDisplayId
        )
    }

    /// 供 `Arrangement.swift` 的 `"layout.topo.light"` 跨机/拓扑滑块调用：按物理拓扑归属决定本机执行或跨机 `0x16`/`0x17`
    @discardableResult
    func applyTopologySliderBrightness(monitor: ResolvedPhysicalMonitor, percent: Int) -> Bool {
        let clamped = min(max(percent, 1), 100)
        if monitor.activeOnLocal {
            guard let localKey = monitor.localDisplayKey,
                  let disp = findLocalDisplay(matchingKey: localKey, physicalGroupId: monitor.groupId ?? monitor.stableKey) else {
                return false
            }
            if disp.isBuiltin {
                setBuiltinDisplayBrightness(clamped, for: disp.id)
            } else if let smart = resolvedMonitor(for: disp.id), smart.online {
                smart.setBacklight(clamped)
                schedulePeerTopologyBrightnessSync()
            } else if let relay = peerSmartRelayTarget(for: monitor) {
                _ = peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                    senderHostId: peerLink.localHostId,
                    direction: 0,
                    isRepeat: false,
                    released: false,
                    targetDisplayKey: relay.peerDisplayKey,
                    physicalGroupId: relay.groupId,
                    targetPercent: clamped,
                    relayExecutionOnly: true
                ))
                return true
            } else if let ext = externalController(forDisplayId: disp.id) {
                ext.setBrightness(clamped)
                schedulePeerTopologyBrightnessSync()
            } else {
                return false
            }
            VolumeHUDController.shared.showBrightness(
                monitorName: monitor.name,
                brightness: clamped,
                targetDisplayId: disp.id
            )
            return true
        }

        // 画面归属对端：若本机直连该合并屏在线智能控制器则本机写 BLE 并向对端发 0x17（本机不弹 HUD），否则发 0x16 给对端执行
        let peerKey = peerDisplayKey(for: monitor)
        let groupId = monitor.groupId ?? monitor.stableKey
        if let found = findOnlineSmartController(forPhysicalGroupId: groupId, targetDisplayKey: monitor.localDisplayKey ?? peerKey) {
            found.controller.setBacklight(clamped)
            schedulePeerTopologyBrightnessSync()
            if peerLink.isConnected {
                _ = peerLink.sendDisplayBrightnessHud(PeerDisplayBrightnessHud(
                    senderHostId: peerLink.localHostId,
                    targetDisplayKey: peerKey ?? found.peerDisplayKey ?? "",
                    physicalGroupId: groupId,
                    monitorName: monitor.name,
                    percent: clamped
                ))
            }
            return true
        }
        guard peerLink.isConnected, let peerKey, !peerKey.isEmpty else {
            return false
        }
        return peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
            senderHostId: peerLink.localHostId,
            direction: 0,
            isRepeat: false,
            released: false,
            targetDisplayKey: peerKey,
            physicalGroupId: groupId,
            targetPercent: clamped,
            relayExecutionOnly: false
        ))
    }

    func monitorTargetUnderMouse() -> (controller: MonitorController, displayId: CGDirectDisplayID)? {
        guard let displayId = displayIdUnderMouse() else { return nil }
        let bindings = controllers.map {
            DisplayCursorResolver.MonitorBinding(
                monitorId: $0.id,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online,
                displayName: $0.profile.displayName,
                linkedDisplayUUID: $0.profile.linkedDisplayUUID,
                manualDisplayOverride: $0.profile.manualDisplayOverride == true
            )
        }
        guard let targetId = DisplayCursorResolver.resolveMonitor(
            atDisplayId: displayId,
            displays: systemDisplays,
            monitors: bindings
        ),
        let controller = controllers.first(where: { $0.id == targetId }) else {
            return nil
        }
        return (controller, displayId)
    }

    // MARK: - 全局音量键与亮度键接管

    private func wireVolumeKeyInterceptor() {
        volumeKeyInterceptor.shouldCapture = { [weak self] in
            MainActor.assumeIsolated {
                guard let self, self.captureVolumeKeys else {
                    return false
                }
                return true
            }
        }
        volumeKeyInterceptor.shouldCaptureBrightness = { [weak self] in
            MainActor.assumeIsolated {
                guard let self, self.captureBrightnessKeys else { return false }
                if self.softKvm.liveStateMachineState.isPooledRemoteFocus && self.peerLink.isConnected {
                    return true
                }
                return self.resolveUnifiedMediaKeyTarget(for: self.brightnessKeyTarget, isVolumeKey: false) != nil
            }
        }
        volumeKeyInterceptor.onAction = { [weak self] action in
            MainActor.assumeIsolated {
                guard let self else { return }
                switch action {
                case .volumeUp, .volumeDown, .mute:
                    let targetHostId = AudioVolumeHudDisplayGate.resolveVolumeKeyTargetHostId(
                        isPooledRemoteFocus: self.softKvm.liveStateMachineState.isPooledRemoteFocus,
                        peerConnected: self.peerLink.isConnected,
                        connectedPeerHostId: self.peerLink.connectedPeerHostId,
                        localHostId: self.peerLink.localHostId,
                        fallbackLocalHostId: self.audioMixer.localHostId
                    )
                    self.audioMixer.handleGlobalVolumeKey(
                        action: action,
                        targetHostId: targetHostId,
                        displayId: self.displayIdUnderMouse()
                    )
                case .brightnessUp(let isRepeat):
                    if self.softKvm.liveStateMachineState.isPooledRemoteFocus && self.peerLink.isConnected {
                        for controller in self.controllers { controller.cancelBrightnessHoldCountdownIfNeeded() }
                        for ext in self.externalControllers { ext.cancelBrightnessHoldCountdownIfNeeded() }
                        self.activeRemoteBrightnessForwardDirection = 1
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: 1,
                            isRepeat: isRepeat,
                            released: false,
                            targetDisplayKey: nil
                        ))
                        return
                    }
                    switch self.resolveUnifiedMediaKeyTarget(for: self.brightnessKeyTarget, isVolumeKey: false) {
                    case .smart(let controller, let hudDisplay):
                        for other in self.controllers where other.id != controller.id {
                            other.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        for ext in self.externalControllers {
                            ext.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        controller.handleBrightnessKeyPressed(direction: 1, isRepeat: isRepeat, displayId: hudDisplay)
                        self.schedulePeerTopologyBrightnessSync()
                    case .external(let ext, let hudDisplay):
                        for controller in self.controllers {
                            controller.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        for other in self.externalControllers where other.id != ext.id {
                            other.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        ext.handleBrightnessKeyPressed(direction: 1, isRepeat: isRepeat, displayId: hudDisplay)
                        self.schedulePeerTopologyBrightnessSync()
                    case .peerSmartRelay(let groupId, let peerDisplayKey, let localDisplayId, _):
                        self.activePeerSmartRelayTarget = (groupId, peerDisplayKey, localDisplayId)
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: 1,
                            isRepeat: isRepeat,
                            released: false,
                            targetDisplayKey: peerDisplayKey,
                            physicalGroupId: groupId,
                            targetPercent: nil,
                            relayExecutionOnly: true
                        ))
                    case nil:
                        break
                    }
                case .brightnessDown(let isRepeat):
                    if self.softKvm.liveStateMachineState.isPooledRemoteFocus && self.peerLink.isConnected {
                        for controller in self.controllers { controller.cancelBrightnessHoldCountdownIfNeeded() }
                        for ext in self.externalControllers { ext.cancelBrightnessHoldCountdownIfNeeded() }
                        self.activeRemoteBrightnessForwardDirection = -1
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: -1,
                            isRepeat: isRepeat,
                            released: false,
                            targetDisplayKey: nil
                        ))
                        return
                    }
                    switch self.resolveUnifiedMediaKeyTarget(for: self.brightnessKeyTarget, isVolumeKey: false) {
                    case .smart(let controller, let hudDisplay):
                        for other in self.controllers where other.id != controller.id {
                            other.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        for ext in self.externalControllers {
                            ext.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        controller.handleBrightnessKeyPressed(direction: -1, isRepeat: isRepeat, displayId: hudDisplay)
                        self.schedulePeerTopologyBrightnessSync()
                    case .external(let ext, let hudDisplay):
                        for controller in self.controllers {
                            controller.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        for other in self.externalControllers where other.id != ext.id {
                            other.cancelBrightnessHoldCountdownIfNeeded()
                        }
                        ext.handleBrightnessKeyPressed(direction: -1, isRepeat: isRepeat, displayId: hudDisplay)
                        self.schedulePeerTopologyBrightnessSync()
                    case .peerSmartRelay(let groupId, let peerDisplayKey, let localDisplayId, _):
                        self.activePeerSmartRelayTarget = (groupId, peerDisplayKey, localDisplayId)
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: -1,
                            isRepeat: isRepeat,
                            released: false,
                            targetDisplayKey: peerDisplayKey,
                            physicalGroupId: groupId,
                            targetPercent: nil,
                            relayExecutionOnly: true
                        ))
                    case nil:
                        break
                    }
                case .brightnessUpReleased:
                    if (self.softKvm.liveStateMachineState.isPooledRemoteFocus || self.activeRemoteBrightnessForwardDirection != nil)
                        && self.peerLink.isConnected {
                        self.activeRemoteBrightnessForwardDirection = nil
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: 1,
                            isRepeat: false,
                            released: true,
                            targetDisplayKey: nil
                        ))
                    }
                    if let relay = self.activePeerSmartRelayTarget {
                        self.activePeerSmartRelayTarget = nil
                        if self.peerLink.isConnected {
                            _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                                senderHostId: self.peerLink.localHostId,
                                direction: 1,
                                isRepeat: false,
                                released: true,
                                targetDisplayKey: relay.peerDisplayKey,
                                physicalGroupId: relay.groupId,
                                targetPercent: nil,
                                relayExecutionOnly: true
                            ))
                        }
                    }
                    for controller in self.controllers {
                        controller.handleBrightnessKeyReleased(direction: 1)
                    }
                    for ext in self.externalControllers {
                        ext.handleBrightnessKeyReleased(direction: 1)
                    }
                case .brightnessDownReleased:
                    if (self.softKvm.liveStateMachineState.isPooledRemoteFocus || self.activeRemoteBrightnessForwardDirection != nil)
                        && self.peerLink.isConnected {
                        self.activeRemoteBrightnessForwardDirection = nil
                        _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                            senderHostId: self.peerLink.localHostId,
                            direction: -1,
                            isRepeat: false,
                            released: true,
                            targetDisplayKey: nil
                        ))
                    }
                    if let relay = self.activePeerSmartRelayTarget {
                        self.activePeerSmartRelayTarget = nil
                        if self.peerLink.isConnected {
                            _ = self.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
                                senderHostId: self.peerLink.localHostId,
                                direction: -1,
                                isRepeat: false,
                                released: true,
                                targetDisplayKey: relay.peerDisplayKey,
                                physicalGroupId: relay.groupId,
                                targetPercent: nil,
                                relayExecutionOnly: true
                            ))
                        }
                    }
                    for controller in self.controllers {
                        controller.handleBrightnessKeyReleased(direction: -1)
                    }
                    for ext in self.externalControllers {
                        ext.handleBrightnessKeyReleased(direction: -1)
                    }
                }
            }
        }
    }

    func refreshVolumeKeyCapture() {
        applyVolumeKeyCaptureSetting(promptIfNeeded: false)
    }

    func openAccessibilitySettings() {
        _ = VolumeKeyInterceptor.isAccessibilityTrusted(prompt: true)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
        startPermissionPollingIfNeeded()
    }

    func openBluetoothSettings() {
        bleManager.prewarmAuthorization()
        bleManager.openBluetoothPrivacySettings()
        startPermissionPollingIfNeeded()
    }

    func openLocalNetworkSettings() {
        PermissionManager.openLocalNetworkPrivacySettings()
        startPermissionPollingIfNeeded()
    }

    func refreshSystemPermissions(reprobeLocalNetwork: Bool = false) {
        permissionManager.refresh(
            bleManager: bleManager,
            reprobeLocalNetworkIfNeeded: reprobeLocalNetwork
        )
        let latest = permissionManager.snapshot
        if permissionSnapshot != latest {
            handlePermissionSnapshotUpdate(latest)
        } else {
            syncAccessibilityCaptureIfReady(granted: latest.accessibility)
            updatePermissionPollingState()
        }
    }

    private func handlePermissionSnapshotUpdate(_ snapshot: SystemPermissionSnapshot) {
        let previous = permissionSnapshot
        permissionSnapshot = snapshot
        accessibilityGranted = snapshot.accessibility

        if previous != snapshot {
            AppLogger.shared.info(
                "系统权限状态变更: localNetwork=\(snapshot.localNetwork), bluetooth=\(snapshot.bluetooth), accessibility=\(snapshot.accessibility)",
                category: .app
            )
            if previous.accessibility != snapshot.accessibility {
                AppLogger.shared.info(
                    "辅助功能权限变更: \(previous.accessibility) -> \(snapshot.accessibility)",
                    category: .hotkey
                )
            }
        }

        // 本地网络从待定/拦截变为就绪：仅当用户确实已配置智能屏时才后台重启内置 adb server 并重扫局域网，
        // 避免通用外接屏用户触发不必要的 ADB 后台进程与局域网扫描。
        if !controllers.isEmpty, localNetworkRecoveryGate.shouldTriggerAdbRestart(for: snapshot.localNetwork) {
            AppLogger.shared.info("本地网络权限就绪，后台重启内置 ADB server 并重新扫描局域网", category: .adb)
            DispatchQueue.global(qos: .userInitiated).async { [weak self] in
                Adb.restartServer()
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.refreshAdbDevices()
                    self.scanLanForAdbMonitors()
                    if !self.controllers.isEmpty {
                        self.refreshAll()
                    }
                }
            }
        }

        syncAccessibilityCaptureIfReady(granted: snapshot.accessibility)
        updatePermissionPollingState()
    }

    private func syncAccessibilityCaptureIfReady(granted: Bool) {
        accessibilityGranted = granted
        guard wantsMediaKeyTap else { return }
        if granted && !volumeTapActive {
            volumeTapActive = volumeKeyInterceptor.start()
        } else if !granted && volumeTapActive {
            volumeKeyInterceptor.stop()
            volumeTapActive = false
        }
    }

    func restartAdbServerAndRefresh(completion: (() -> Void)? = nil) {
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            Adb.restartServer()
            Task { @MainActor [weak self] in
                self?.refreshAdbDevices()
                self?.refreshAll()
                completion?()
            }
        }
    }

    private func applyVolumeKeyCaptureSetting(promptIfNeeded: Bool) {
        accessibilityGranted = VolumeKeyInterceptor.isAccessibilityTrusted(prompt: false)
        guard wantsMediaKeyTap else {
            volumeKeyInterceptor.stop()
            volumeTapActive = false
            updatePermissionPollingState()
            controllers.forEach {
                $0.cancelBrightnessHoldCountdownIfNeeded()
                $0.resetVolumeAccelerator()
            }
            externalControllers.forEach {
                $0.cancelBrightnessHoldCountdownIfNeeded()
                $0.resetVolumeAccelerator()
            }
            audioMixer.resetVolumeAccelerator()
            return
        }

        if !accessibilityGranted && promptIfNeeded {
            accessibilityGranted = VolumeKeyInterceptor.isAccessibilityTrusted(prompt: true)
        }

        if accessibilityGranted {
            volumeTapActive = volumeKeyInterceptor.start()
        } else {
            volumeKeyInterceptor.stop()
            volumeTapActive = false
        }

        updatePermissionPollingState()
    }

    private var shouldPollPermissions: Bool {
        guard isOnboardingVisible || isSettingsVisible else {
            return false
        }
        if permissionSnapshot.hasPendingItems {
            return true
        }
        if wantsMediaKeyTap && !volumeTapActive {
            return true
        }
        return false
    }

    private func updatePermissionPollingState() {
        if shouldPollPermissions {
            startPermissionPollingIfNeeded()
        } else {
            stopPermissionPolling()
        }
    }

    private func startPermissionPollingIfNeeded() {
        guard shouldPollPermissions, permissionPollTimer == nil else { return }
        permissionPollTimer = Timer.scheduledTimer(withTimeInterval: 1.2, repeats: true) { [weak self] _ in
            Task { @MainActor in
                guard let self else { return }
                guard self.shouldPollPermissions else {
                    self.stopPermissionPolling()
                    return
                }
                self.refreshSystemPermissions(
                    reprobeLocalNetwork: self.isOnboardingVisible && self.permissionSnapshot.localNetwork != .granted
                )
            }
        }
    }

    private func stopPermissionPolling() {
        permissionPollTimer?.invalidate()
        permissionPollTimer = nil
    }

    // MARK: - 全局切源快捷键与多屏同步联动（软 KVM）

    private var hotkeyMonitorCandidates: [InputHotkeyResolver.MonitorCandidate] {
        controllers.map {
            InputHotkeyResolver.MonitorCandidate(
                id: $0.id,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online,
                linkedDisplayUUID: $0.profile.linkedDisplayUUID
            )
        }
    }

    private func willSwitchingDisplaysLeaveLocalZeroActive(_ switchedDisplayIds: Set<CGDirectDisplayID>) -> Bool {
        guard !switchedDisplayIds.isEmpty else { return false }
        let activeLocalIds = Set(systemDisplays.filter { $0.isActive && !$0.isVirtual }.map(\.id))
        guard !activeLocalIds.isEmpty else { return true }
        return activeLocalIds.isSubset(of: switchedDisplayIds)
    }

    private func isTargetPortOwnedByPeer(_ sourceId: Int, on controller: MonitorController) -> Bool {
        if let localPort = controller.effectiveLocalPort, localPort == sourceId {
            return false
        }
        if controller.isPeerClaimedPort(sourceId) {
            return true
        }
        if peerLink.isConnected,
           let peerOs = PeerWireConstants.normalizeOsTag(peerLink.peerTopology?.os),
           peerOs == "macos" {
            if let localPort = controller.effectiveLocalPort,
               localPort != sourceId,
               controller.portHosts[sourceId] == .mac {
                return true
            }
            return false
        }
        return controller.portHosts[sourceId] == .win
    }

    private func cancelLocalSwitchWakeTask(for monitorId: UUID) {
        localSwitchWakeGenerations[monitorId, default: 0] &+= 1
        localSwitchWakeTasks.removeValue(forKey: monitorId)?.cancel()
    }

    private func cancelAllLocalSwitchWakeTasks() {
        for (monitorId, task) in localSwitchWakeTasks {
            localSwitchWakeGenerations[monitorId, default: 0] &+= 1
            task.cancel()
        }
        localSwitchWakeTasks.removeAll()
    }

    private func isTargetPortOwnedByLocal(_ sourceId: Int, on controller: MonitorController) -> Bool {
        if isTargetPortOwnedByPeer(sourceId, on: controller) {
            return false
        }
        if sourceId == controller.effectiveLocalPort
            || sourceId == controller.lockedLocalPort
            || controller.portHosts[sourceId] == .mac {
            return true
        }
        let localKeys = collectLocalDisplayKeys(for: controller)
        if !localKeys.isEmpty {
            let localHostId = peerLink.localHostId
            let expectedEndpoints = localKeys.map { "\(localHostId)|\($0)" }
            for group in peerLink.physicalTopology.mergedGroups {
                let matchesGroup = group.endpointKeys.contains { raw in
                    expectedEndpoints.contains { $0.caseInsensitiveCompare(raw) == .orderedSame }
                }
                guard matchesGroup,
                      let activePortId = group.activePortId,
                      let activePort = group.ports.first(where: { $0.portId == activePortId }),
                      activePort.hostId == localHostId else {
                    continue
                }
                return true
            }
        }
        return false
    }

    private func ensureMonitorUnsoftDisconnectedForLocalSwitch(_ controller: MonitorController) {
        let did = displayIdentityMapping.displayIdByMonitorId[controller.id]
            ?? offHostDisconnectState.autoDisconnectedRecord(for: controller.id)?.displayId
            ?? controller.profile.linkedDisplayId
        let isAutoDisconnected = offHostDisconnectState.isAutoDisconnected(controller.id)
            || rustAutoDisconnectedMonitorIds.contains(controller.id)
            || controller.autoSoftDisconnectPin != nil
            || (did.map { displayManager.isTrackedDisabled($0) } == true)
        guard isAutoDisconnected else { return }

        let reenabled: Bool
        if let did {
            reenabled = displayManager.setDisplayEnabled(did, enabled: true, currentDisplays: systemDisplays)
        } else {
            reenabled = false
        }
        controller.autoSoftDisconnectPin = nil
        let effPort = controller.effectiveLocalPort
        offHostDisconnectState.noteUserManualEnable(
            monitorId: controller.id,
            effectiveSource: effPort,
            effectiveLocalPort: effPort
        )
        if let did {
            offHostDisconnectState.noteUserManualEnableByDisplayId(did)
        }
        let wasRustAutoDisconnected = rustAutoDisconnectedMonitorIds.remove(controller.id) != nil
        if softKvm.kvmEngineBackend == .rustCoreV3, let bridge = softKvm.rustSynergyBridge {
            if wasRustAutoDisconnected, let did {
                let nowMs = Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
                _ = bridge.offHostActionOutcome(
                    monitorId: controller.id.uuidString,
                    wasReconnect: true,
                    succeeded: reenabled,
                    displayId: did,
                    nowMs: nowMs
                )
            } else {
                bridge.offHostNoteManualOverride(
                    monitorId: controller.id.uuidString,
                    displayId: did,
                    enabled: true,
                    effectiveSource: effPort.map { UInt16(clamping: $0) },
                    effectiveLocalPort: effPort.map { UInt16(clamping: $0) }
                )
            }
        }
        AppLogger.shared.info(
            "[\(resolvedMonitorName(for: controller))] 切回本机源前解除自动软断开 (displayId=\(did.map(String.init) ?? "nil"), reenabled=\(reenabled))",
            category: .topology
        )
        reloadSystemDisplaysSnapshot()
    }

    private static func captureLiveOnlineExternalDisplayIds() -> Set<CGDirectDisplayID> {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success, count > 0 else {
            return []
        }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else {
            return []
        }
        var result = Set<CGDirectDisplayID>()
        for id in ids.prefix(Int(count)) where !DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(id)) {
            result.insert(id)
        }
        return result
    }

    private func scheduleLocalSwitchWakeMonitor(for controller: MonitorController, sourceId: Int) {
        let monitorId = controller.id
        cancelLocalSwitchWakeTask(for: monitorId)
        let generation = localSwitchWakeGenerations[monitorId, default: 0]
        let monitorName = resolvedMonitorName(for: controller)
        let baselineExternalIds = Self.captureLiveOnlineExternalDisplayIds()

        localSwitchWakeTasks[monitorId] = Task { @MainActor [weak self, weak controller] in
            guard let self, let controller else { return }
            defer {
                if self.localSwitchWakeGenerations[monitorId] == generation {
                    self.localSwitchWakeTasks.removeValue(forKey: monitorId)
                }
            }
            let outcome = await LocalSwitchWakeMonitor.monitorAndPulseIfDormant(
                timeoutMs: 2_200,
                pollIntervalMs: 150,
                pulseHoldMs: 800,
                isDisplayOnlineAndActive: { @MainActor [weak self] in
                    guard let self else { return false }
                    if let did = self.displayIdentityMapping.displayIdByMonitorId[monitorId],
                       DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(did)),
                       DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(did)) {
                        return true
                    }
                    let liveExternalIds = Self.captureLiveOnlineExternalDisplayIds()
                    let snapshotExternalIds = Set(
                        self.systemDisplays.filter { !$0.isBuiltin && $0.isOnline }.map(\.id)
                    )
                    if liveExternalIds != snapshotExternalIds || (liveExternalIds != baselineExternalIds && self.displayIdentityMapping.displayIdByMonitorId[monitorId] == nil) {
                        self.reloadSystemDisplaysSnapshot()
                        if let did = self.displayIdentityMapping.displayIdByMonitorId[monitorId],
                           DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(did)),
                           DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(did)) {
                            return true
                        }
                    }
                    return false
                },
                isSoftDisconnected: { @MainActor [weak self, weak controller] in
                    guard let self, let controller else { return false }
                    return self.isControllerSoftDisconnected(controller)
                },
                isTopologyRebuildActive: { @MainActor [weak self] in
                    guard let self else { return true }
                    return self.isTopologyRebuildBusy || self.localSwitchWakeGenerations[monitorId] != generation
                },
                sendHpdPulse: { @MainActor [weak controller] holdMs in
                    AppLogger.shared.info(
                        "[\(monitorName)] 切回本机源(\(sourceId)) 2.2s 后仍未枚举上线，自动补发 HPD pulse(\(holdMs)ms) 催醒休眠 Sink",
                        category: .topology
                    )
                    guard let controller else { return false }
                    return await controller.performHpdPulse(source: sourceId, holdMs: holdMs)
                }
            )
            switch outcome {
            case .cameOnline(let waitedMs):
                AppLogger.shared.info(
                    "[\(monitorName)] 切回本机源(\(sourceId)) 监护确认已枚举上线 (waited=\(waitedMs)ms)",
                    category: .topology
                )
            case .pulsedHpd(let succeeded, let waitedMs):
                AppLogger.shared.info(
                    "[\(monitorName)] 切回本机源(\(sourceId)) 休眠催醒 HPD pulse 完成 (ok=\(succeeded), waited=\(waitedMs)ms)",
                    category: .topology
                )
            case .skippedSoftDisconnected:
                AppLogger.shared.info(
                    "[\(monitorName)] 切回本机源(\(sourceId)) 监护跳过：显示器已处于软断开态",
                    category: .topology
                )
            case .cancelled:
                AppLogger.shared.debug(
                    "[\(monitorName)] 切回本机源(\(sourceId)) 监护已取消",
                    category: .topology
                )
            }
        }
    }

    func setInputFromPanel(_ source: InputSource, for controller: MonitorController) {
        peerLink.suppressOsLayoutPush(for: 6.0)
        let targetIds = InputHotkeyResolver.resolvePanelTargets(
            syncEnabled: syncInputSwitchInPanel,
            monitors: hotkeyMonitorCandidates,
            initiatedMonitorId: controller.id
        )
        let targets = targetIds.compactMap { id in
            controllers.first(where: { $0.id == id })
        }
        guard !targets.isEmpty else {
            cancelLocalSwitchWakeTask(for: controller.id)
            if isTargetPortOwnedByLocal(source.sourceId, on: controller) {
                ensureMonitorUnsoftDisconnectedForLocalSwitch(controller)
                controller.switchSource(source.sourceId) { [weak self] ok in
                    guard let self, ok else { return }
                    self.scheduleLocalSwitchWakeMonitor(for: controller, sourceId: source.sourceId)
                }
            } else {
                controller.switchSource(source.sourceId)
            }
            syncPhysicalTopologyAfterLocalSmartSwitch(controller: controller, sourceId: source.sourceId)
            if isTargetPortOwnedByPeer(source.sourceId, on: controller) {
                let switchedIds = Set([displayIdentityMapping.displayIdByMonitorId[controller.id]].compactMap { $0 })
                softKvm.notifyInputSourceSwitchedToPeer(
                    forceIfLocalZeroDisplay: willSwitchingDisplaysLeaveLocalZeroActive(switchedIds)
                )
            }
            return
        }
        var switchedAnyToPeer = false
        var switchedToPeerDisplayIds = Set<CGDirectDisplayID>()
        for target in targets {
            cancelLocalSwitchWakeTask(for: target.id)
            if isTargetPortOwnedByLocal(source.sourceId, on: target) {
                ensureMonitorUnsoftDisconnectedForLocalSwitch(target)
                target.switchSource(source.sourceId) { [weak self] ok in
                    guard let self, ok else { return }
                    self.scheduleLocalSwitchWakeMonitor(for: target, sourceId: source.sourceId)
                }
            } else {
                target.switchSource(source.sourceId)
            }
            syncPhysicalTopologyAfterLocalSmartSwitch(controller: target, sourceId: source.sourceId)
            if isTargetPortOwnedByPeer(source.sourceId, on: target) {
                switchedAnyToPeer = true
                if let did = displayIdentityMapping.displayIdByMonitorId[target.id] {
                    switchedToPeerDisplayIds.insert(did)
                }
            }
        }
        if switchedAnyToPeer {
            softKvm.notifyInputSourceSwitchedToPeer(
                forceIfLocalZeroDisplay: willSwitchingDisplaysLeaveLocalZeroActive(switchedToPeerDisplayIds)
            )
        }
        if syncInputSwitchInPanel {
            let candidateCodes = Self.mappedStandardDdcCodes(for: source)
            for ext in externalControllers where ext.display.isActive && ext.backendKind == .ddc && ext.capabilities.supportsInputSwitch {
                if let matched = ext.inputOptions.first(where: { $0.vcpOpcode == DdcVcpCode.inputSource && candidateCodes.contains($0.code) }) {
                    switchExternalDisplayInput(ext, to: matched.spec)
                }
            }
        }
    }

    private func syncPhysicalTopologyAfterLocalSmartSwitch(controller: MonitorController, sourceId: Int) {
        var keys: [String] = []
        if let disp = resolvedSystemDisplay(for: controller) {
            keys.append(disp.stableSettingsKey)
        } else if let did = displayIdentityMapping.displayIdByMonitorId[controller.id],
                  let disp = systemDisplays.first(where: { $0.id == did }) {
            keys.append(disp.stableSettingsKey)
        }
        if let uuid = controller.profile.linkedDisplayUUID, !uuid.isEmpty {
            keys.append(uuid)
        }
        guard !keys.isEmpty else { return }
        let peerPortIds = controller.portHosts.filter { $0.value == .win }.map(\.key)
        peerLink.syncActivePortForLocalSmartSwitch(
            localDisplayKeys: keys,
            sourceId: sourceId,
            localPortSourceId: controller.effectiveLocalPort ?? controller.lockedLocalPort,
            peerPortSourceIds: peerPortIds,
            supportedSourceIds: controller.supportedInputs.map(Set.init)
        )
    }
}

// MARK: - 多屏一键互换绑定确认浮层（在互换涉及的每块物理屏幕上同步弹出 1.8 秒）

private struct SwapBindingOverlayItem {
    let displayId: CGDirectDisplayID
    let title: String
    let subtitle: String
    let isBuiltin: Bool
    let isPortrait: Bool
    let rotationDegrees: Int
}

private final class SwapBindingOverlayPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@MainActor
private final class SwapBindingOverlayController {
    static let shared = SwapBindingOverlayController()
    private var activePanels: [SwapBindingOverlayPanel] = []
    private var dismissWorkItem: DispatchWorkItem?
    private var generation: Int = 0

    func flash(items: [SwapBindingOverlayItem], duration: TimeInterval = 1.8) {
        let screens = NSScreen.screens
        guard !screens.isEmpty, !items.isEmpty else { return }

        generation &+= 1
        let currentGeneration = generation
        dismissWorkItem?.cancel()
        dismissAllImmediately()

        let cardSize = NSSize(width: 392, height: 124)
        let inset = SwapBindingOverlayView.shadowInset
        let panelSize = NSSize(width: cardSize.width + inset * 2, height: cardSize.height + inset * 2)

        for (index, item) in items.enumerated() {
            guard let screen = screens.first(where: {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == item.displayId
            }) else {
                continue
            }

            let panel = SwapBindingOverlayPanel(
                contentRect: NSRect(origin: .zero, size: panelSize),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            panel.isFloatingPanel = true
            panel.level = .statusBar
            panel.backgroundColor = .clear
            panel.isOpaque = false
            panel.hasShadow = false
            panel.ignoresMouseEvents = true
            panel.hidesOnDeactivate = false
            panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

            let swapIndex: Int? = items.count > 1 ? index + 1 : nil
            let hosting = NSHostingView(
                rootView: SwapBindingOverlayView(item: item, swapIndex: swapIndex, size: cardSize)
            )
            hosting.frame = NSRect(origin: .zero, size: panelSize)
            panel.contentView = hosting

            let frame = screen.frame
            panel.setFrameOrigin(NSPoint(
                x: round(frame.midX - panelSize.width / 2),
                y: round(frame.midY - panelSize.height / 2)
            ))
            panel.alphaValue = 1
            panel.orderFrontRegardless()
            activePanels.append(panel)
        }

        guard !activePanels.isEmpty else { return }
        let work = DispatchWorkItem { [weak self] in
            self?.fadeOutAll(expectedGeneration: currentGeneration)
        }
        dismissWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + duration, execute: work)
    }

    private func fadeOutAll(expectedGeneration: Int) {
        guard generation == expectedGeneration else { return }
        let panelsToClose = activePanels
        guard !panelsToClose.isEmpty else { return }

        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
            dismissAllImmediately()
            return
        }

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.25
            for panel in panelsToClose {
                panel.animator().alphaValue = 0
            }
        }, completionHandler: { [weak self] in
            Task { @MainActor in
                guard let self, self.generation == expectedGeneration else {
                    for panel in panelsToClose {
                        panel.orderOut(nil)
                    }
                    return
                }
                self.dismissAllImmediately()
            }
        })
    }

    private func dismissAllImmediately() {
        for panel in activePanels {
            panel.orderOut(nil)
        }
        activePanels.removeAll()
    }
}

private struct SwapBindingOverlayView: View {
    let item: SwapBindingOverlayItem
    let swapIndex: Int?
    let size: NSSize
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let shadowInset: CGFloat = 18

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let outerInset: CGFloat = 16
        let innerRadius = DS.concentricRadius(outer: DS.cardRadius, inset: outerInset)

        FloatingHudSurface(cornerRadius: DS.cardRadius) {
            HStack(spacing: 14) {
                ZStack {
                    RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                        .fill(p.tile.opacity(0.65))
                        .frame(width: 52, height: 52)

                    if let swapIndex {
                        Text("\(swapIndex)")
                            .font(.system(size: 28, weight: .semibold).monospacedDigit())
                            .tracking(-0.8)
                            .foregroundStyle(p.ink)
                    } else {
                        MonitorOrientationIcon(
                            isBuiltin: item.isBuiltin,
                            isPortrait: item.isPortrait,
                            rotationDegrees: item.rotationDegrees,
                            isActive: true,
                            size: 22
                        )
                        .foregroundStyle(p.ink)
                    }
                }

                VStack(alignment: .leading, spacing: 6) {
                    HStack(spacing: 7) {
                        if swapIndex != nil {
                            MonitorOrientationIcon(
                                isBuiltin: item.isBuiltin,
                                isPortrait: item.isPortrait,
                                rotationDegrees: item.rotationDegrees,
                                isActive: true,
                                size: 16
                            )
                            .foregroundStyle(p.titanium)
                        }

                        Text(item.title)
                            .font(.system(size: 18, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .minimumScaleFactor(0.75)
                    }

                    HStack(spacing: 8) {
                        HStack(spacing: 4) {
                            Image(systemName: "checkmark.circle.fill")
                                .font(.system(size: 11, weight: .semibold))
                            Text("已互换")
                                .font(.system(size: 12, weight: .semibold))
                        }
                        .foregroundStyle(p.inkCapsuleText)
                        .padding(.horizontal, 9)
                        .padding(.vertical, 3.5)
                        .background {
                            Capsule().fill(p.inkCapsuleFill)
                        }
                        .fixedSize()

                        Text(item.subtitle)
                            .font(.system(size: 13, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(outerInset)
            .frame(width: size.width, height: size.height)
        }
        .padding(Self.shadowInset)
    }
}
