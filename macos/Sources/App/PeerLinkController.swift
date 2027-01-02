import AppKit
import CoreGraphics
import Foundation
import Network
import SwiftUI

/// Stage 2 模式写回请求载荷（封装逻辑尺寸、像素尺寸、HiDPI、刷新率、有效旋转角与提交域）。
struct LocalDisplayModeRestoreRequest: Equatable {
    let displayId: CGDirectDisplayID
    let targetLogicalWidth: Int
    let targetLogicalHeight: Int
    let targetPixelWidth: Int?
    let targetPixelHeight: Int?
    let preferHiDPI: Bool?
    let targetRefreshRateHz: Int?
    let effectiveRotationDegrees: Int?
    let configureOption: CGConfigureOption
}

/// macOS 端 MiDisplay Peer Synergy v2 主控器：
/// - 统筹 `PeerIdentityStore`、`PeerDiscoveryService`（UDP 49527 + `/24` TCP 49528 主动扫描）与 `PeerConnectionEngine`（Control 49528 + Bulk 49529）；
/// - 无 6 位配对码一键直连、双向互拨自动信任、首次入站审批浮窗、干净解绑（`0x03`）；
/// - 规范时钟校准（`PeerClockCalibrator`）与严格 Latest-`updatedAtMs`-Wins 多屏物理毫米统一布局（`UnifiedWorkspaceLayout`）；
/// - 监听本机 macOS 屏幕排列变更实时同步，以及按 OS 过滤的 `CGConfigureDisplayOrigin` 写回（含 2500ms 防回环窗口）；
/// - 协调跨机共享 DDC 显示器端口自学习与双向切源接力（`0x12` / `0x13`）；
/// - 保留 `connection` 属性以便 Wave 3（剪贴板/文件流）与 Wave 4（软 KVM）直接挂载处理器。
@MainActor
final class PeerLinkController: ObservableObject {
    @Published private(set) var linkStatus: PeerLinkStatus = .unpaired {
        didSet {
            guard linkStatus != oldValue else { return }
            reconcileDiscoveryBeaconPolicy()
        }
    }
    @Published private(set) var pairedPeer: TrustedPeerRecord? {
        didSet {
            guard pairedPeer?.peerHostId != oldValue?.peerHostId else { return }
            reconcileDiscoveryBeaconPolicy()
            reconcileAutoReconnectTimer(resetBackoff: true)
        }
    }
    private(set) var discoveredHosts: [PeerDiscoveredHost] = []
    @Published private(set) var isScanning = false {
        didSet {
            guard isScanning != oldValue else { return }
            reconcileDiscoveryBeaconPolicy()
        }
    }
    @Published private(set) var isConnecting = false
    @Published private(set) var connectionError: String?
    @Published private(set) var pendingTrustRequest: PendingTrustRequest?
    @Published private(set) var lastRelayNotice: String?
    @Published private(set) var lastRelayNoticeIsError = false

    @Published private(set) var localTopology: PeerHostTopology?
    @Published private(set) var peerTopology: PeerHostTopology?
    @Published private(set) var crossMouseSpeed: CrossMouseSpeed = .unedited
    @Published private(set) var unifiedLayout: UnifiedWorkspaceLayout?
    @Published private(set) var physicalTopology: PhysicalTopologyConfig = .empty
    @Published private(set) var matchedDdcMonitors: [PeerMatchedDdcMonitor] = []
    private(set) var linkDiagnostics: PeerLinkDiagnosticReport = .empty

    /// 跨屏鼠标速度倍率变化回调（供 `SoftKvmController` 同步入站缩放器）
    var onCrossMouseSpeedChanged: ((CrossMouseSpeed) -> Void)?
    private var crossMouseSpeedPeerId: String = ""
    private var lastSentMouseTopology: PeerHostTopology?
    private var lastRawMouseSpeedHelloGeneration: UInt64 = 0
    private var pendingMouseSpeedSaveWorkItem: DispatchWorkItem?
    private var pendingMouseSpeedSavePeerId: String?

    /// 当前连接会话内对端是否已显式声明支持 `0x0040` 未缩放传感器增量（重连须重新获知）
    var isPeerRawUnscaledMouseDeltaSupported: Bool {
        guard isConnected,
              let peerId = pairedPeer?.peerHostId, !peerId.isEmpty,
              let peerTopo = peerTopology,
              peerTopo.hostId == peerId else {
            return false
        }
        return peerTopo.rawUnscaledMouseDeltaSupported
    }

    /// 收到对端 `DdcRelayRequest`（0x12）时由 `AppState` 执行本机 DDC 切源并返回 `DdcRelayAck`（0x13）
    var onIncomingDdcRelayRequest: ((DdcRelayRequest) -> DdcRelayAck)?
    /// 异步版 `DdcRelayRequest`（0x12）回调：允许在唤醒过渡期等待探测重试后再回传 `0x13`
    var onIncomingDdcRelayRequestAsync: ((DdcRelayRequest, @escaping (DdcRelayAck) -> Void) -> Void)?
    /// 收到对端 `DdcRelayAck`（0x13）时回调（用于释放挂起的异步软断开或失败回滚）
    var onIncomingDdcRelayAck: ((DdcRelayAck) -> Void)?
    /// 收到对端 `0x16 DisplayBrightnessStep` 时回调
    var onIncomingDisplayBrightnessStep: ((PeerDisplayBrightnessStep) -> Void)?
    /// 收到对端 `0x17 DisplayBrightnessHud` 时回调
    var onIncomingDisplayBrightnessHud: ((PeerDisplayBrightnessHud) -> Void)?
    /// 仅向本机浮层交付当前已配对会话明确命中的本机共享外接屏。
    var onIncomingDisplayIdentify: (([PeerDisplayIdentifyTarget]) -> Void)?
    private var displayIdentifyGeneration: UInt64 = 0
    @Published private(set) var handoff = HandoffSession()
    var localRebuildBusy: () -> Bool = { false }
    var hasLocalOnlineSmartController: (([String]) -> Bool)?
    var onWakeLocalDisplayForRemoteSwitch: ((String) -> Void)?
    private var handoffHelloGeneration: UInt64 = 0
    private var handoffCatalogRetry: Task<Void, Never>?
    private var proxyTask: Task<Void, Never>?
    private var proxySubmitted = false
    private var handoffPoll: Task<Void, Never>?
    private var handoffTimeout: Task<Void, Never>?
    private var pendingRemoteWakeDisplayKey: (requestId: String, displayKey: String)?
    private var postSwitchRebuildCheckTask: Task<Void, Never>?
    /// 由 `AppState` 注入本机已配对且在线的智能显示器 ID 集合（用于准确判定 `hardwareSwitchKind`）
    var pairedSmartMonitorIdsProvider: (() -> Set<String>)?
    /// 由 `AppState` 注入本机已配对且在线的智能显示器绑定本地 displayKey 集合（覆盖仅 ADB 配对场景）
    var pairedSmartLocalDisplayKeysProvider: (() -> Set<String>)?
    var clipboardClockProvider: (() -> UInt64)?
    var onPeerClipboardClock: ((UInt64, UInt64?) -> Void)?
    var onClipboardSessionChanged: ((Bool) -> Void)?
    private var lastClipboardClockRequest: UInt64?
    /// 由宿主注入：当前协同设置页是否处于前台可见状态（替代已退役的旧设置窗口标题检测）
    var isSynergyPageVisibleProvider: (() -> Bool)?
    /// 由宿主注入：当前链路诊断 UI 是否处于前台可见状态（`nil` 视为不可见）
    var isLinkDiagnosticsUiVisibleProvider: (() -> Bool)?
    /// 将投影后的本机显示器原点提交至 macOS CoreGraphics（由 `AppState` 注入 `displayManager.applyDisplayOrigins`）
    var onApplyLocalDisplayOrigins: (([(displayId: CGDirectDisplayID, x: Int32, y: Int32)], CGConfigureOption) -> Bool)?
    /// 将权威旋转角写回 macOS 显示器（由 `AppState` 注入 `displayManager.setDisplayRotation`）
    var onApplyLocalDisplayRotation: ((CGDirectDisplayID, Int) -> Bool)?
    /// 将权威逻辑分辨率/HiDPI/刷新率模式写回 macOS 显示器（由 `AppState` 注入 `displayManager.restoreDisplayMode`）
    var onRestoreLocalDisplayMode: ((LocalDisplayModeRestoreRequest) -> Bool)?
    /// 将权威逻辑分辨率/HiDPI/刷新率模式写回 macOS 显示器并返回降级诊断详情（由 `AppState` 注入 `displayManager.restoreDisplayModeDetailed`）
    var onRestoreLocalDisplayModeDetailed: ((LocalDisplayModeRestoreRequest) -> DisplayModeRestoreResult)?
    /// Stage 1 异步就绪探测：校验旋转角已生效且 WindowServer 已产出目标方向的可用桌面模式
    var onCheckDisplayOrientationModeReady: ((CGDirectDisplayID, Int) -> Bool)?
    /// 构造指定物理屏幕的 Layer 2 托管提示（含面板最大原生像素与防塌缩最优默认 Hz）
    var onBuildModeCustodyHint: ((SystemDisplayInfo) -> DisplayModeCustody)?
    /// 旋转/模式自愈或拓扑重建后立即重采本机系统屏幕快照（由 `AppState` 注入）
    var onRefreshSystemDisplaysSnapshot: (() -> [SystemDisplayInfo])?
    /// 实屏校准会话是否处于激活态（用于延长防回环抑制与拦截入站 0x11 的即时系统提交）
    var isCalibrationActiveProvider: () -> Bool = { false }
    /// 收到对端 `0x14 CalibrationStateSync` 时交给 `ScreenCalibrationController` 处理
    var onIncomingCalibrationStateSync: ((CalibrationStateSyncPayload) -> Void)?
    /// 收到对端 `0x15 CalibrationCursorSync` 时交给 `ScreenCalibrationController` 更新平行辅助线
    var onIncomingCalibrationCursorSync: ((CalibrationCursorSyncPayload) -> Void)?
    /// 校准期间收到对端 `0x11 SharedLayoutSync` 胜出布局后的专用回调（由校准控制器按 `.forSession` 分级提交）
    var onIncomingCalibrationLayoutApplied: ((UnifiedWorkspaceLayout, Bool) -> Void)?
    /// 对端拓扑更新或连接状态变化时回调（供 `AppState` 立即复评被对端佐证暂缓的异机离线逃生阀）
    var onPeerTopologyOrLinkChanged: (() -> Void)?
    /// 物理拓扑 `activePortId` 变更时回调（参数：nextConfig, prevConfig, changedGroups, targetStandaloneEndpointKey, isLocalInitiated, manualMarkOnly）
    var onPhysicalTopologyActivePortChanged: ((PhysicalTopologyConfig, PhysicalTopologyConfig, [PhysicalMergedGroup], String?, Bool, Bool) -> PhysicalTopologyActivateOutcome)?
    /// 物理拓扑（本机/对端拓扑、合并组或活跃端口）变化后回调（供音频协调器动态归一、去活与 10s 路由承接）
    var onAudioPhysicalTopologyChanged: (() -> Void)?
    /// 控制链路诊断快照变化时回调（供 `SoftKvmController` 更新全自动三档回报率输入）
    var onLinkDiagnosticsUpdated: ((PeerLinkDiagnosticReport) -> Void)?
    /// Phase 3 RustSynergyBridge 共享弱引用（由 `AppState` 注入，避免重复创建 `MdCoreRuntime`）
    weak var synergyBridge: RustSynergyBridge?
    private var lastRegisteredRustPeerHostId: String?
    /// 收到对端音频混合器控制面消息（0x40..0x46）时回调
    var onIncomingAudioControlMessage: ((PeerMessageType, Data) -> Void)?
    /// 对端连接就绪或断开时通知音频混合器协调器
    var onAudioPeerLinkStateChanged: ((Bool) -> Void)?
    /// 对端 UDP 目标地址（含 IPv6 Link-Local `%iface`）或链路介质（wired/wifi）变化时通知音频混合器热更新
    var onAudioPeerEndpointChanged: (() -> Void)?

    let identityStore: PeerIdentityStore
    let connection: PeerConnectionEngine
    private let discovery: PeerDiscoveryService
    private let trustPromptPanel = IncomingTrustPromptPanelController()
    let disableLanBind: Bool
    var shouldPresentInteractivePanelsProvider: (() -> Bool)?

    static let lanDiscoveryAuthorizedKey = "peerLink.lanDiscoveryAuthorizedByUser"

    private var clockCalibrator: PeerClockCalibrator
    private var suppressOsLayoutCallbackUntilMs: Int64 = 0
    private var suppressOsLayoutPushUntil: Date = .distantPast
    private var wakeFreezeGate = WakeTopologyFreezeGate()
    private var wakeFreezeReconcileWorkItem: DispatchWorkItem?
    private var hasDeferredPartialTopologyBroadcast: Bool = false
    private var workspaceSleepWakeObservers: [NSObjectProtocol] = []
    private var lastLocalOsBoundsSignature: String = ""
    private var hasInitializedLocalOsBoundsSignature: Bool = false
    private var writeGateState = DisplayWriteGateState()
    private var pendingOsProjectionAfterConvergence: Bool = false
    private var convergencePendingSinceMs: Int64?
    private var convergedProjectionWorkItem: DispatchWorkItem?
    private var custodyPipelineGeneration: UInt64 = 0
    private var custodyPipelineTask: Task<Void, Never>?
    private var custodyPipelineIsInspectorPriority: Bool = false
    private var custodyPipelinePendingCompletion: (() -> Void)?
    private var refreshRateRetryTask: Task<Void, Never>?
    private var refreshRateRetryCountByDisplayId: [CGDirectDisplayID: Int] = [:]
    private static let maxRefreshRateRetryAttempts = 2
    private static let refreshRateRetryDelayNs: UInt64 = 1_200_000_000

    private static let autoReconnectBackoffIntervals: [TimeInterval] = [2.5, 5.0, 10.0, 15.0]
    private var autoReconnectTimer: Timer?
    private var autoReconnectBackoffIndex: Int = 0
    private var isDiscoveryActiveForUi: Bool = false
    private var linkDiagTimer: Timer?
    private var startupScanWorkItem: DispatchWorkItem?
    private var relayNoticeClearWorkItem: DispatchWorkItem?
    private var lastAutoDialAttemptAt: Date = .distantPast
    private var lastUpgradeDialAttemptAt: Date = .distantPast
    private var lastConnectedRemoteIP: String?
    private var lastConnectedLocalInterface: String?
    private var lastConnectedDialTarget: String?
    private var lastConnectedControlGeneration: UInt64 = 0
    private var peerReportedTransport: PeerTransportKind = .unknown
    private var peerReportedLinkLocal: Bool = false
    private var lastSentTransportKey: String?
    private var linkDiagnosticsUiChangeGate = PeerLinkDiagnosticsUiChangeGate()
    private var isStarted = false
    private var isLanDiscoveryActivated = false
    private var lastLocalMonitorsSnapshot: [LocalDdcMonitorIdentity] = []
    private var lastSystemDisplaysSnapshot: [SystemDisplayInfo] = []
    private var lastExternalControllersSnapshot: [ExternalDisplayController] = []
    private var lastSmartMonitorBindingsSnapshot: [PeerSmartMonitorBinding] = []
    private var lastSmartPortClaimsSnapshot: [PeerSmartPortClaim] = []
    private var lastBuiltinBrightnessByDisplayId: [CGDirectDisplayID: Int] = [:]
    private var cachedLocalDisplayMetadata: [String: PeerDisplayDescriptor] = [:]
    private var lastReconciledTopologyRevision: UInt64 = 0
    private var lastMergedPhysicalGroupId: String? = nil
    private var suppressAudioTopologyCallbackDuringActivation: Bool = false
    private var rttTracker = PeerRttTracker()
    private var lastClockDiagRefreshUptime: TimeInterval = 0
    private var lastWifiSnapshot: PeerWifiSnapshot?
    private var lastRegionCode: String? = PeerLinkSystemProbe.currentRegionCode()
    private var lastLoggedAdvisoryTag: String = ""
    private final class CalibrationCursorSyncSenderBox: @unchecked Sendable {
        weak var connection: PeerConnectionEngine?

        init(connection: PeerConnectionEngine) {
            self.connection = connection
        }

        func send(_ payload: Data) {
            _ = connection?.sendControl(msgType: .calibrationCursorSync, payload: payload)
        }
    }

    private let wifiProbeQueue = DispatchQueue(label: "com.midisplay.peer.wifiprobe", qos: .utility)
    private let calibrationCursorSyncQueue = DispatchQueue(label: "com.midisplay.calibration.cursorsync", qos: .userInteractive)
    private var calibrationCursorSyncBox: CalibrationCursorSyncSenderBox?

    // Scheme B: OS 网卡插拔监听 + 带内 advertisedEndpoints 双向无感有线升轨 + 阶梯退避
    private var pathMonitor: NWPathMonitor?
    private let pathMonitorQueue = DispatchQueue(label: "com.midisplay.peer.netpath", qos: .utility)
    private var lastNetworkSnapshotSignature: String = ""
    private var peerAdvertisedEndpoints: [PeerAdvertisedEndpoint] = []
    private var isWiredUpgradeProbing = false
    private var wiredUpgradeFailureCount = 0
    private var nextWiredUpgradeAllowedAt: Date = .distantPast
    private var lastFallbackDialAttemptAt: Date = .distantPast

    init(
        identityStore: PeerIdentityStore = PeerIdentityStore(),
        disableLanBind: Bool = false
    ) {
        self.identityStore = identityStore
        self.disableLanBind = disableLanBind
        self.clockCalibrator = PeerClockCalibrator(initialBiasMs: identityStore.lastClockBiasMs)

        let hostNameProvider: () -> String = {
            let localized = Host.current().localizedName?.trimmingCharacters(in: .whitespacesAndNewlines)
            if let localized, !localized.isEmpty {
                return localized
            }
            return ProcessInfo.processInfo.hostName
        }

        self.connection = PeerConnectionEngine(
            identityStore: identityStore,
            localHostNameProvider: hostNameProvider,
            controlPort: PeerWireConstants.controlPort,
            bulkPort: PeerWireConstants.bulkPort
        )
        self.calibrationCursorSyncBox = CalibrationCursorSyncSenderBox(connection: self.connection)
        let connRef = self.connection
        self.discovery = PeerDiscoveryService(
            localHostId: identityStore.hostId,
            localHostNameProvider: hostNameProvider,
            ctrlPortProvider: { connRef.boundCtrlPort > 0 ? connRef.boundCtrlPort : PeerWireConstants.controlPort },
            bulkPortProvider: { connRef.boundBulkPort > 0 ? connRef.boundBulkPort : PeerWireConstants.bulkPort }
        )

        self.pairedPeer = identityStore.pairedPeer
        self.unifiedLayout = identityStore.unifiedLayout
        let restoredPhysicalTopology = identityStore.workspaceStore.physicalTopology
            ?? identityStore.unifiedLayout?.physicalTopology
            ?? .empty
        self.physicalTopology = restoredPhysicalTopology
        self.lastReconciledTopologyRevision = restoredPhysicalTopology.revision
        self.linkStatus = identityStore.pairedPeer == nil ? .unpaired : .disconnected
        selectMouseSpeedPeer(identityStore.pairedPeer?.peerHostId ?? "")

        wireCallbacks()
        reconcileDiscoveryBeaconPolicy()
    }

    deinit {
        wakeFreezeReconcileWorkItem?.cancel()
        convergedProjectionWorkItem?.cancel()
        custodyPipelineTask?.cancel()
        refreshRateRetryTask?.cancel()
        for obs in workspaceSleepWakeObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
    }

    var localHostId: String { identityStore.hostId }
    var localHostName: String {
        let localized = Host.current().localizedName?.trimmingCharacters(in: .whitespacesAndNewlines)
        if let localized, !localized.isEmpty { return localized }
        return ProcessInfo.processInfo.hostName
    }

    var isConnected: Bool {
        if case .connected = linkStatus { return true }
        return false
    }

    var connectedPeerHostId: String? {
        guard isConnected else { return nil }
        return peerTopology?.hostId ?? pairedPeer?.peerHostId
    }

    var connectedPeerHostName: String? {
        guard isConnected else { return nil }
        if let name = peerTopology?.hostName, !name.isEmpty { return name }
        if let name = pairedPeer?.peerHostName, !name.isEmpty { return name }
        return nil
    }

    var connectedPeerOs: String? {
        guard isConnected else { return nil }
        if let os = peerTopology?.os, !os.isEmpty { return os }
        if let os = pairedPeer?.peerOs, !os.isEmpty { return os }
        return nil
    }

    var connectedPeerIp: String? {
        guard isConnected else { return nil }
        return connection.activeControlRemoteIP ?? lastConnectedRemoteIP
    }

    /// 供音频媒体面 UDP 49530 发送使用的对端地址：保留 IPv6 Link-Local `%iface` scope 后缀，避免 Darwin `sendto` 因 `sin6_scope_id == 0` 失败
    var connectedPeerUdpTarget: String? {
        guard isConnected else { return nil }
        if let dial = connection.activeControlDialTarget, !dial.isEmpty {
            return dial
        }
        if let cachedDial = lastConnectedDialTarget, !cachedDial.isEmpty {
            return cachedDial
        }
        guard let bare = connection.activeControlRemoteIP ?? lastConnectedRemoteIP, !bare.isEmpty else {
            return nil
        }
        if !bare.contains("%"),
           LanScanner.isIPv6LinkLocal(bare),
           let iface = connection.activeControlLocalInterface ?? lastConnectedLocalInterface,
           !iface.isEmpty {
            return "\(bare)%\(iface)"
        }
        return bare
    }

    var isWiredLink: Bool {
        guard isConnected else { return false }
        return linkDiagnostics.transport == .wired
    }

    @discardableResult
    func sendAudioControlMessage(type: PeerMessageType, payload: Data) -> Bool {
        guard isConnected else { return false }
        return connection.sendControl(msgType: type, payload: payload)
    }

    @discardableResult
    func sendAudioControlJSON<T: Encodable>(type: PeerMessageType, value: T) -> Bool {
        guard isConnected else { return false }
        return connection.sendControlJSON(msgType: type, value: value)
    }

    var isBulkConnected: Bool {
        if connection.isBulkConnected { return true }
        if case .connected(_, _, let bulkReady) = linkStatus { return bulkReady }
        return false
    }

    var clockSyncSnapshot: PeerClockSync {
        connection.clockSyncSnapshot
    }

    var peerSupportsSymmetricV2: Bool {
        connection.peerSupportsSymmetricV2
    }

    func triggerClockSyncWarmupBurst() {
        connection.triggerClockSyncWarmupBurst()
    }

    func setClockSyncHighRate(_ pooledActive: Bool) {
        connection.setClockSyncHighRate(pooledActive)
    }

    var pairedDiscoveredHost: PeerDiscoveredHost? {
        guard let peer = pairedPeer else { return nil }
        return discoveredHosts.first(where: { $0.hostId == peer.peerHostId })
    }

    var connectionStatusText: String {
        switch linkStatus {
        case .unpaired:
            return "未连接"
        case .disconnected:
            return pairedPeer == nil ? "未连接" : "等待上线"
        case .connecting:
            return "连接中…"
        case .connected:
            return "已连接"
        }
    }

    var pullBackCandidates: [PeerMatchedDdcMonitor] {
        guard isConnected else { return [] }
        return matchedDdcMonitors.filter(\.canPullBackViaPeerRelay)
    }

    func peerMatch(forDisplayKey displayKey: String) -> PeerMatchedDdcMonitor? {
        matchedDdcMonitors.first(where: { $0.local.displayKey == displayKey })
    }

    func canonicalNowMs() -> Int64 {
        clockCalibrator.canonicalNowMs(
            localEpochMs: PeerLayoutEngine.currentEpochMs(),
            currentLayoutUpdatedAtMs: unifiedLayout?.updatedAtMs
        )
    }

    // MARK: - 生命周期

    func start() {
        guard !isStarted else { return }
        isStarted = true
        registerWorkspaceSleepWakeObservers()

        let lanAuthorized = UserDefaults.standard.bool(forKey: Self.lanDiscoveryAuthorizedKey)
        if pairedPeer != nil || lanAuthorized {
            activateLanNetworkingIfNeeded(authorizeUserFlag: false, triggerInitialScan: true)
        } else {
            AppLogger.shared.info(
                "PeerLink 冷启动静默就绪（未配对且尚未进入多机协同，暂不启动监听与局域网扫描）",
                category: .peer
            )
        }
    }

    func stop() {
        flushPendingMouseSpeedPersistence()
        custodyPipelineGeneration &+= 1
        custodyPipelineTask?.cancel()
        custodyPipelineTask = nil
        refreshRateRetryTask?.cancel()
        refreshRateRetryTask = nil
        refreshRateRetryCountByDisplayId.removeAll()
        guard isStarted else { return }
        isStarted = false
        isLanDiscoveryActivated = false
        unregisterWorkspaceSleepWakeObservers()
        wakeFreezeReconcileWorkItem?.cancel()
        wakeFreezeReconcileWorkItem = nil
        clearPendingOsProjectionAfterConvergence()
        hasDeferredPartialTopologyBroadcast = false
        startupScanWorkItem?.cancel()
        startupScanWorkItem = nil
        stopNetworkPathMonitor()
        autoReconnectTimer?.invalidate()
        autoReconnectTimer = nil
        linkDiagTimer?.invalidate()
        linkDiagTimer = nil
        relayNoticeClearWorkItem?.cancel()
        relayNoticeClearWorkItem = nil
        trustPromptPanel.dismiss()
        discovery.stop()
        connection.stop()
    }

    func broadcastBeaconNow() {
        guard isLanDiscoveryActivated else { return }
        discovery.broadcastBeaconNow()
    }

    func setDiscoveryActiveForUi(_ active: Bool) {
        guard isDiscoveryActiveForUi != active else { return }
        isDiscoveryActiveForUi = active
        reconcileDiscoveryBeaconPolicy()
    }

    private func reconcileDiscoveryBeaconPolicy() {
        let alreadyOnWiredLink = isConnected && isWiredLink
        let shouldBroadcast = isDiscoveryActiveForUi || isScanning || (pairedPeer != nil && !alreadyOnWiredLink)
        discovery.setBeaconBroadcastEnabled(shouldBroadcast)
    }

    func scanNow() {
        if !isStarted {
            isStarted = true
            registerWorkspaceSleepWakeObservers()
        }
        activateLanNetworkingIfNeeded(authorizeUserFlag: true, triggerInitialScan: false)
        discovery.setBeaconBroadcastEnabled(true)
        discovery.scanNow()
    }

    private func activateLanNetworkingIfNeeded(authorizeUserFlag: Bool, triggerInitialScan: Bool) {
        if disableLanBind {
            AppLogger.shared.info("PeerLink 已启用 --no-lan-bind，跳过 UDP 49527 / TCP 49528-49529 监听绑定", category: .peer)
            return
        }
        if authorizeUserFlag && !UserDefaults.standard.bool(forKey: Self.lanDiscoveryAuthorizedKey) {
            UserDefaults.standard.set(true, forKey: Self.lanDiscoveryAuthorizedKey)
        }
        guard isStarted, !isLanDiscoveryActivated else { return }
        isLanDiscoveryActivated = true
        do {
            try connection.startListeners()
        } catch {
            AppLogger.shared.warning("PeerLink 默认端口监听失败 (\(error))，仍保持发现服务运行", category: .peer)
        }
        reconcileDiscoveryBeaconPolicy()
        discovery.start()
        startNetworkPathMonitor()
        reconcileAutoReconnectTimer(resetBackoff: true)

        if triggerInitialScan {
            // 启动 500ms 后自动触发一次主动子网扫描与 UDP discover 查询
            startupScanWorkItem?.cancel()
            let work = DispatchWorkItem { [weak self] in
                self?.scanNow()
            }
            startupScanWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5, execute: work)
        }
    }

    private func registerWorkspaceSleepWakeObservers() {
        unregisterWorkspaceSleepWakeObservers()
        let wsCenter = NSWorkspace.shared.notificationCenter
        let sleepNames: [NSNotification.Name] = [
            NSWorkspace.willSleepNotification,
            NSWorkspace.screensDidSleepNotification,
        ]
        for name in sleepNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    let nowMs = PeerLayoutEngine.currentEpochMs()
                    self.wakeFreezeGate.enterSleep(nowMs: nowMs)
                    self.wakeFreezeReconcileWorkItem?.cancel()
                    self.wakeFreezeReconcileWorkItem = nil
                    AppLogger.shared.info("PeerLink 进入休眠拓扑冻结态 (\(name.rawValue))，保护已校准布局", category: .peer)
                }
            }
            workspaceSleepWakeObservers.append(obs)
        }

        let wakeNames: [NSNotification.Name] = [
            NSWorkspace.didWakeNotification,
            NSWorkspace.screensDidWakeNotification,
        ]
        for name in wakeNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    let nowMs = PeerLayoutEngine.currentEpochMs()
                    self.wakeFreezeGate.handleWake(nowMs: nowMs)
                    self.markPendingOsProjectionAfterConvergence(nowMs: nowMs)
                    let remainingMs = self.wakeFreezeGate.remainingFreezeMs(nowMs: nowMs)
                    AppLogger.shared.info("PeerLink 收到系统唤醒事件 (\(name.rawValue))，启用 \(remainingMs)ms 拓扑冻结保护窗", category: .peer)
                    self.schedulePostWakeFreezeReconcile(afterMs: remainingMs + 150)
                }
            }
            workspaceSleepWakeObservers.append(obs)
        }
    }

    private func unregisterWorkspaceSleepWakeObservers() {
        for obs in workspaceSleepWakeObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        workspaceSleepWakeObservers.removeAll()
    }

    private func schedulePostWakeFreezeReconcile(afterMs: Int64) {
        wakeFreezeReconcileWorkItem?.cancel()
        let clampedDelaySec = max(0.15, Double(afterMs) / 1000.0)
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.wakeFreezeReconcileWorkItem = nil
                if self.hasDeferredPartialTopologyBroadcast, !self.lastSystemDisplaysSnapshot.isEmpty {
                    self.markPendingOsProjectionAfterConvergence()
                    self.updateLocalTopology(
                        systemDisplays: self.lastSystemDisplaysSnapshot,
                        externalControllers: self.lastExternalControllersSnapshot,
                        smartMonitorBindings: self.lastSmartMonitorBindingsSnapshot,
                        smartPortClaims: self.lastSmartPortClaimsSnapshot,
                        fromOsDisplayChange: false
                    )
                } else {
                    self.scheduleConvergedOsProjectionIfNeeded()
                }
            }
        }
        wakeFreezeReconcileWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + clampedDelaySec, execute: work)
    }

    // MARK: - 无码一键连接、手动 IP 连接与入站审批

    func connect(to host: PeerDiscoveredHost) {
        if !isStarted {
            isStarted = true
            registerWorkspaceSleepWakeObservers()
        }
        activateLanNetworkingIfNeeded(authorizeUserFlag: true, triggerInitialScan: false)
        connectionError = nil
        isConnecting = true
        connection.connect(
            ip: host.activeEndpoint.ip,
            ctrlPort: host.activeEndpoint.ctrlPort,
            bulkPort: host.activeEndpoint.bulkPort,
            expectedHostId: host.hostId
        ) { [weak self] result in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isConnecting = false
                switch result {
                case .success(let record):
                    self.pairedPeer = record
                    self.connectionError = nil
                    self.onSessionAuthenticated()
                case .failure(let error):
                    self.connectionError = Self.localizedConnectionError(error)
                }
            }
        }
    }

    func connectToManualIP(_ rawIP: String) {
        let trimmedIP = rawIP.trimmingCharacters(in: .whitespacesAndNewlines)
        guard LanScanner.isValidHostIP(trimmedIP) else {
            connectionError = "请输入有效的 IPv4 或 IPv6 地址"
            return
        }
        if !isStarted {
            isStarted = true
            registerWorkspaceSleepWakeObservers()
        }
        activateLanNetworkingIfNeeded(authorizeUserFlag: true, triggerInitialScan: false)
        let (bare, scope) = LanScanner.splitScopedIP(trimmedIP)
        var boundIface: String? = scope
        if boundIface == nil && LanScanner.isIPv6LinkLocal(bare) {
            boundIface = LanScanner.activePhysicalInterfaceEndpoints()
                .first(where: { $0.family == "ipv6" && $0.isLinkLocal && $0.isWired })?
                .interfaceName
                ?? LanScanner.activePhysicalInterfaceEndpoints()
                .first(where: { $0.family == "ipv6" && $0.isLinkLocal })?
                .interfaceName
        }

        connectionError = nil
        isConnecting = true
        connection.connect(
            ip: trimmedIP,
            ctrlPort: PeerWireConstants.controlPort,
            bulkPort: PeerWireConstants.bulkPort,
            expectedHostId: nil,
            boundInterfaceName: boundIface
        ) { [weak self] result in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isConnecting = false
                switch result {
                case .success(let record):
                    self.pairedPeer = record
                    self.connectionError = nil
                    self.onSessionAuthenticated()
                case .failure(let error):
                    self.connectionError = Self.localizedConnectionError(error)
                }
            }
        }
    }

    func approvePendingTrustRequest() {
        trustPromptPanel.dismiss()
        connection.approvePendingTrustRequest()
    }

    func rejectPendingTrustRequest() {
        trustPromptPanel.dismiss()
        connection.rejectPendingTrustRequest()
    }

    func reconnectNow() {
        reconcileAutoReconnectTimer(resetBackoff: true)
        if let host = pairedDiscoveredHost {
            let (_, scope) = LanScanner.splitScopedIP(host.activeEndpoint.ip)
            dialKnownPeer(to: host.activeEndpoint, hostId: host.hostId, boundInterfaceName: scope)
        } else {
            _ = attemptImmediateFallbackReconnect(excludingBareIP: "")
        }
    }

    func unpair() {
        trustPromptPanel.dismiss()
        connection.sendUnpairNotifyAndDisconnect()
        clearLocalPairedState()
        AppLogger.shared.info("PeerLink 已断开并解除对端信任", category: .peer)
    }

    private func clearLocalPairedState() {
        if let prevPeer = lastRegisteredRustPeerHostId {
            synergyBridge?.unregisterPeer(hostId: prevPeer)
            lastRegisteredRustPeerHostId = nil
        }
        let nowMs = canonicalNowMs()
        let stripped = PeerLayoutEngine.stripRemotePeerDisplaysOnUnpair(
            from: unifiedLayout ?? identityStore.unifiedLayout,
            localHostId: identityStore.hostId,
            rememberedOrigins: identityStore.rememberedDisplayOriginRecords,
            nowMs: nowMs
        )
        identityStore.clearPairedPeer(nowMs: nowMs)
        clockCalibrator = PeerClockCalibrator(initialBiasMs: 0)
        pairedPeer = nil
        resetHandoff()
        peerTopology = nil
        lastSentMouseTopology = nil
        lastRawMouseSpeedHelloGeneration = 0
        selectMouseSpeedPeer("")
        matchedDdcMonitors = []
        lastMergedPhysicalGroupId = nil
        connectionError = nil
        pendingTrustRequest = nil
        let wasConnected = isConnected
        linkStatus = .unpaired
        if wasConnected { onClipboardSessionChanged?(false) }
        lastConnectedRemoteIP = nil
        lastConnectedLocalInterface = nil
        peerReportedTransport = .unknown
        peerReportedLinkLocal = false
        lastSentTransportKey = nil
        peerAdvertisedEndpoints = []
        wiredUpgradeFailureCount = 0
        nextWiredUpgradeAllowedAt = .distantPast
        recomputeLinkDiagnostics()

        // 100% 保留本机多屏已校准的物理毫米坐标并同步落盘至独立 DisplayWorkspaceStore
        if let preservedLayout = stripped.layout {
            identityStore.saveRememberedDisplayOrigins(stripped.rememberedOrigins)
            identityStore.saveRuntimeProjectedLayout(preservedLayout)
            unifiedLayout = preservedLayout
        } else if let localTopo = localTopology {
            identityStore.saveRememberedDisplayOrigins(stripped.rememberedOrigins)
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: nil,
                localTopology: localTopo,
                peerTopology: nil,
                updatedByHostId: identityStore.hostId,
                updatedAtMs: nowMs,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords
            )
            identityStore.saveRuntimeProjectedLayout(reconciled)
            unifiedLayout = reconciled
        } else {
            identityStore.saveRememberedDisplayOrigins(stripped.rememberedOrigins)
            identityStore.saveRuntimeProjectedLayout(nil)
            unifiedLayout = nil
        }
        onPeerTopologyOrLinkChanged?()
        notifyAudioPhysicalTopologyChanged()
    }

    /// 异机分屏自动软断开/恢复及其随后异步到达的系统显示重配置回调窗口内，
    /// 禁止将自动拓扑变化误判为“用户在系统设置中主动拖动屏幕排列”，强制走增量 `reconcileUnifiedLayout` 保护已校准坐标。
    /// 仅当 `deferPartialTopologyBroadcast == true`（如系统休眠/唤醒窗口）时才同步延长 `wakeFreezeGate` 拦截残缺拓扑广播。
    func suppressOsLayoutPush(for duration: TimeInterval, deferPartialTopologyBroadcast: Bool = false) {
        guard duration > 0 else { return }
        let target = Date().addingTimeInterval(duration)
        if target > suppressOsLayoutPushUntil {
            suppressOsLayoutPushUntil = target
        }
        if deferPartialTopologyBroadcast {
            let nowMs = PeerLayoutEngine.currentEpochMs()
            let durationMs = Int64((duration * 1000.0).rounded())
            wakeFreezeGate.extendSuppression(durationMs: durationMs, nowMs: nowMs)
            let remainingMs = wakeFreezeGate.remainingFreezeMs(nowMs: nowMs)
            if remainingMs > 0 {
                schedulePostWakeFreezeReconcile(afterMs: remainingMs + 150)
            }
        }
    }

    private func sendSharedLayoutSync(_ layout: UnifiedWorkspaceLayout) {
        guard isConnected else { return }
        var wire = layout
        if wire.sharedNamesOnly != true {
            let records = identityStore.rememberedDisplayOriginRecords
            wire.canonicalOrigins = records.isEmpty ? nil : records
        }
        _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: wire)
    }

    private func markPendingOsProjectionAfterConvergence(nowMs: Int64 = PeerLayoutEngine.currentEpochMs()) {
        pendingOsProjectionAfterConvergence = true
        if convergencePendingSinceMs == nil {
            convergencePendingSinceMs = nowMs
        }
    }

    private func offHostDisplayIdsSnapshot() -> Set<CGDirectDisplayID> {
        Set(lastSmartMonitorBindingsSnapshot.filter(\.isVisiblyOnOtherHost).map(\.displayId))
    }

    private func cancelCustodyPipeline(force: Bool = true) {
        if !force && custodyPipelineIsInspectorPriority && custodyPipelineTask != nil {
            return
        }
        custodyPipelineGeneration &+= 1
        custodyPipelineTask?.cancel()
        custodyPipelineTask = nil
        custodyPipelineIsInspectorPriority = false
        if force {
            refreshRateRetryTask?.cancel()
            refreshRateRetryTask = nil
            refreshRateRetryCountByDisplayId.removeAll()
        }
        if let pending = custodyPipelinePendingCompletion {
            custodyPipelinePendingCompletion = nil
            pending()
        }
    }

    private func clearPendingOsProjectionAfterConvergence() {
        pendingOsProjectionAfterConvergence = false
        convergencePendingSinceMs = nil
        convergedProjectionWorkItem?.cancel()
        cancelCustodyPipeline(force: false)
        convergedProjectionWorkItem = nil
    }

    private func scheduleConvergedOsProjectionIfNeeded(nowMs: Int64 = PeerLayoutEngine.currentEpochMs()) {
        guard pendingOsProjectionAfterConvergence else { return }
        let blockedByHandoff = (handoff.transaction?.kind == .begin)
        let blockedByWakeFreeze = wakeFreezeGate.shouldSuppressDestructiveOsResynthesis(nowMs: nowMs)
        let blockedByCalibration = isCalibrationActiveProvider()
        if blockedByHandoff || blockedByWakeFreeze || blockedByCalibration {
            // 保持 pendingOsProjectionAfterConvergence = true，但重置等待起点避免阻塞期间 1800ms 超时静默过期
            convergencePendingSinceMs = nil
            convergedProjectionWorkItem?.cancel()
            cancelCustodyPipeline(force: false)
            convergedProjectionWorkItem = nil
            if blockedByWakeFreeze {
                let remainingMs = wakeFreezeGate.remainingFreezeMs(nowMs: nowMs)
                if remainingMs > 0 && wakeFreezeReconcileWorkItem == nil {
                    schedulePostWakeFreezeReconcile(afterMs: remainingMs + 150)
                }
            }
            if blockedByCalibration {
                let work = DispatchWorkItem { [weak self] in
                    Task { @MainActor [weak self] in
                        guard let self else { return }
                        self.convergedProjectionWorkItem = nil
                        self.scheduleConvergedOsProjectionIfNeeded(nowMs: PeerLayoutEngine.currentEpochMs())
                    }
                }
                convergedProjectionWorkItem = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.3, execute: work)
            }
            return
        }
        guard let localTopo = localTopology else { return }

        if convergencePendingSinceMs == nil {
            convergencePendingSinceMs = nowMs
        }
        let activeLocalDisplayKeys = Set(localTopo.displays.filter(\.isActive).map(\.displayKey))
        let canonicalOrigins = identityStore.rememberedDisplayOriginRecords
        let pendingSince = convergencePendingSinceMs ?? nowMs
        let elapsedMs = max(0, nowMs - pendingSince)

        let readiness = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: identityStore.hostId,
            physicalTopology: physicalTopology,
            observedLocalActiveKeys: activeLocalDisplayKeys,
            localDescriptors: localTopo.displays,
            canonicalOrigins: canonicalOrigins,
            currentLayout: unifiedLayout,
            elapsedSinceFirstMissingMs: elapsedMs
        )

        switch readiness {
        case .deferPendingMissing(let missingKeys):
            convergedProjectionWorkItem?.cancel()
            cancelCustodyPipeline(force: false)
            let work = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.convergedProjectionWorkItem = nil
                    self.scheduleConvergedOsProjectionIfNeeded(nowMs: PeerLayoutEngine.currentEpochMs())
                }
            }
            convergedProjectionWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3, execute: work)
            AppLogger.shared.info(
                "PeerLink 终态收敛等待缺失期望本机屏 \(missingKeys.sorted().joined(separator: ",")) (elapsed=\(elapsedMs)ms)，暂缓 OS 坐标投影",
                category: .peer
            )

        case .readyToProject(let isSandwiched):
            clearPendingOsProjectionAfterConvergence()
            if custodyPipelineIsInspectorPriority && custodyPipelineTask != nil {
                return
            }
            runStrictCustodyPipeline(isSandwiched: isSandwiched, reason: "converged")
        }
    }

    /// 供软重连路径显式调度 3-Stage 确定性托管恢复。
    func scheduleSoftReconnectCustodyPipeline() {
        if custodyPipelineTask != nil {
            // 已有 Stage 1 异步旋转等待进行中，避免重复打断并重启轮询
            return
        }
        markPendingOsProjectionAfterConvergence()
        scheduleConvergedOsProjectionIfNeeded()
    }

    /// 冷启动 / 更新重启 / 会话认证 / 入站 `0x11` 权威常量合并后的主动物理布局接管。
    func scheduleColdStartCustodyProjectionIfNeeded(reason: String = "cold_start") {
        guard let localTopo = localTopology else { return }
        let allActiveWorkspaceDisplays = lastSystemDisplaysSnapshot.filter {
            $0.isWorkspaceCalibratable && $0.isActive
        }
        let nowMs = PeerLayoutEngine.currentEpochMs()
        let decision = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: identityStore.hostId,
            allActiveWorkspaceDisplays: allActiveWorkspaceDisplays,
            offHostDisplayIds: offHostDisplayIdsSnapshot(),
            localTopology: localTopo,
            peerTopology: peerTopology,
            canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
            currentLayout: unifiedLayout,
            physicalTopology: physicalTopology.isDefaultEmpty ? nil : physicalTopology,
            isCalibrationActive: isCalibrationActiveProvider(),
            isWakeFrozen: wakeFreezeGate.shouldSuppressDestructiveOsResynthesis(nowMs: nowMs),
            isHandoffInProgress: handoff.transaction?.kind == .begin
        )

        switch decision {
        case .skipNoCanonicalRecords:
            if reason == "cold_start" {
                AppLogger.shared.info(
                    "[Peer] 主动物理布局托管检查(\(reason)): 无本机历史权威常量，跳过接管",
                    category: .peer
                )
            }
        case .skipAlreadyConverged:
            if reason == "cold_start" {
                AppLogger.shared.info(
                    "[Peer] 主动物理布局托管检查(\(reason)): 本机屏幕旋转/模式与坐标均已收敛，零 OS 写入",
                    category: .peer
                )
            }
        case .deferWhileBusy(let busyReason):
            AppLogger.shared.info(
                "[Peer] 主动物理布局托管检查(\(reason)) 暂缓: busy=\(busyReason)，已登记收敛后自动补跑",
                category: .peer
            )
            markPendingOsProjectionAfterConvergence(nowMs: nowMs)
            scheduleConvergedOsProjectionIfNeeded(nowMs: nowMs)
        case .deferPartialSubset(let missingKeys):
            AppLogger.shared.info(
                "[Peer] 主动物理布局托管检查(\(reason)) 暂缓: 存在过渡期异机屏子集 missing=\(missingKeys.sorted().joined(separator: ","))，已登记收敛后自动补跑",
                category: .peer
            )
            markPendingOsProjectionAfterConvergence(nowMs: nowMs)
            scheduleConvergedOsProjectionIfNeeded(nowMs: nowMs)
        case .project(let isSandwiched, let hasRotationOrModeDrift, let hasOriginDrift):
            if custodyPipelineTask != nil {
                AppLogger.shared.info(
                    "[Peer] 主动物理布局托管检查(\(reason)): 已有 Stage 1 旋转等待流水线运行中，保持当前流程不打断",
                    category: .peer
                )
                return
            }
            AppLogger.shared.info(
                "[Peer] 主动物理布局托管接管(\(reason)): isSandwiched=\(isSandwiched) hasRotationOrModeDrift=\(hasRotationOrModeDrift) hasOriginDrift=\(hasOriginDrift)",
                category: .peer
            )
            runStrictCustodyPipeline(isSandwiched: isSandwiched, reason: reason)
        }
    }

    private func buildLocalModeHints(for displays: [SystemDisplayInfo]) -> [String: DisplayModeCustody] {
        var hints: [String: DisplayModeCustody] = [:]
        hints.reserveCapacity(displays.count)
        for disp in displays where disp.isActive && !PeerLayoutEngine.isInvalidDisplayKey(disp.stableSettingsKey) {
            let fullId = "\(identityStore.hostId)#\(disp.stableSettingsKey)"
            if let builder = onBuildModeCustodyHint {
                hints[fullId] = builder(disp)
            } else {
                let lw = (disp.bounds.width.isFinite && disp.bounds.width > 0)
                    ? Int(disp.bounds.width.rounded())
                    : disp.width
                let lh = (disp.bounds.height.isFinite && disp.bounds.height > 0)
                    ? Int(disp.bounds.height.rounded())
                    : disp.height
                hints[fullId] = DisplayModeCustody(
                    logicalWidth: lw > 0 ? lw : nil,
                    logicalHeight: lh > 0 ? lh : nil,
                    pixelWidth: disp.nativePixelWidth > 0 ? disp.nativePixelWidth : nil,
                    pixelHeight: disp.nativePixelHeight > 0 ? disp.nativePixelHeight : nil,
                    preferHiDPI: disp.isCurrentModeHiDPI,
                    refreshRateHz: disp.refreshRateHz,
                    nativePixelWidth: disp.panelMaxPixelWidth ?? (disp.nativePixelWidth > 0 ? disp.nativePixelWidth : nil),
                    nativePixelHeight: disp.panelMaxPixelHeight ?? (disp.nativePixelHeight > 0 ? disp.nativePixelHeight : nil)
                )
            }
        }
        return hints
    }

    private static func activeModeSignatures(for descriptors: [PeerDisplayDescriptor]) -> [String: DisplayModeSignature] {
        var out: [String: DisplayModeSignature] = [:]
        out.reserveCapacity(descriptors.count)
        for desc in descriptors where desc.isActive {
            let lw = Int(desc.boundsW.rounded())
            let lh = Int(desc.boundsH.rounded())
            let isHiDPI = lw > 0 && lh > 0 && desc.pixelWidth >= lw * 2 && desc.pixelHeight >= lh * 2
            out[desc.displayKey] = DisplayModeSignature(
                logicalWidth: lw,
                logicalHeight: lh,
                pixelWidth: desc.pixelWidth,
                pixelHeight: desc.pixelHeight,
                isHiDPI: isHiDPI,
                refreshRateHz: desc.refreshRateHz
            )
        }
        return out
    }

    /// 3-Stage 异步确定性显示托管流水线（Pillar B）：
    /// - Stage 1（旋转 + 非阻塞异步稳定等待）：先施加旋转，绝不 0ms 同步切换模式；若发出旋转则以 80ms 间隔轮询最长 1800ms，
    ///   每跳续期防回环抑制，待 `CGDisplayRotation == targetRot` 且目标方向可用模式就绪（或超时兜底）后进入 Stage 2/3；
    /// - Stage 2（分辨率 + HiDPI + 刷新率，`.permanently`）：覆盖单屏与多屏（`activeCount >= 1`），改写 WindowServer 陈旧组合记忆；
    /// - Stage 3（重采几何快照 + 投影多屏原点）：更新拓扑/门控基线；多屏时非夹心用 `.permanently`、跨机夹心用 `.forSession`。
    private func runStrictCustodyPipeline(
        isSandwiched: Bool,
        reason: String,
        isInspectorPriority: Bool = false,
        preAppliedRotationTargets: [(displayId: CGDirectDisplayID, displayKey: String, targetRot: Int)] = [],
        onComplete: (() -> Void)? = nil
    ) {
        cancelCustodyPipeline(force: true)
        let gen = custodyPipelineGeneration
        custodyPipelineIsInspectorPriority = isInspectorPriority
        custodyPipelinePendingCompletion = onComplete

        let finishPipeline: () -> Void = { [weak self] in
            guard let self else { return }
            self.custodyPipelineIsInspectorPriority = false
            let cb = self.custodyPipelinePendingCompletion
            self.custodyPipelinePendingCompletion = nil
            cb?()
        }

        if preAppliedRotationTargets.isEmpty, let refreshed = onRefreshSystemDisplaysSnapshot?() {
            lastSystemDisplaysSnapshot = refreshed
        }

        let canonicalOrigins = identityStore.rememberedDisplayOriginRecords
        let actions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: identityStore.hostId,
            activeDisplays: lastSystemDisplaysSnapshot,
            canonicalOrigins: canonicalOrigins,
            excludedDisplayIds: offHostDisplayIdsSnapshot()
        )

        var rotatedTargets = preAppliedRotationTargets
        let preAppliedIds = Set(preAppliedRotationTargets.map(\.displayId))
        var failedRotationIds = Set<CGDirectDisplayID>()
        let rotationActions = actions.filter { $0.targetRotationDegrees != nil && !preAppliedIds.contains($0.displayId) }
        if !rotationActions.isEmpty {
            let suppressUntil = PeerLayoutEngine.currentEpochMs() + 4500
            if suppressUntil > suppressOsLayoutCallbackUntilMs {
                suppressOsLayoutCallbackUntilMs = suppressUntil
            }
            for action in rotationActions {
                guard let targetRot = action.targetRotationDegrees else { continue }
                let ok = onApplyLocalDisplayRotation?(action.displayId, targetRot) ?? false
                AppLogger.shared.info(
                    "[Peer] Custody Stage 1 旋转下发(\(reason)): displayId=\(action.displayId) key=\(action.displayKey) target=\(targetRot)° ok=\(ok)",
                    category: .peer
                )
                if ok {
                    rotatedTargets.append((displayId: action.displayId, displayKey: action.displayKey, targetRot: targetRot))
                } else {
                    failedRotationIds.insert(action.displayId)
                }
            }
        }

        let runnableActions = actions.filter { !failedRotationIds.contains($0.displayId) }
        if rotatedTargets.isEmpty {
            executeCustodyStage2And3(
                actions: runnableActions,
                isSandwiched: isSandwiched,
                hadRotationChange: false,
                reason: reason,
                onComplete: finishPipeline
            )
            return
        }

        // Stage 1 non-blocking async settle loop: poll every 80ms up to 1800ms, renewing suppression every tick.
        let startedAtMs = PeerLayoutEngine.currentEpochMs()
        custodyPipelineTask = Task { @MainActor [weak self] in
            let pollIntervalNs: UInt64 = 80_000_000
            let maxWaitMs: Int64 = 1800
            var settled = false
            while !Task.isCancelled {
                try? await Task.sleep(nanoseconds: pollIntervalNs)
                guard !Task.isCancelled, let self, self.custodyPipelineGeneration == gen else {
                    return
                }
                let nowMs = PeerLayoutEngine.currentEpochMs()
                let renewedUntil = nowMs + 3800
                if renewedUntil > self.suppressOsLayoutCallbackUntilMs {
                    self.suppressOsLayoutCallbackUntilMs = renewedUntil
                }
                let allReady = rotatedTargets.allSatisfy { target in
                    self.onCheckDisplayOrientationModeReady?(target.displayId, target.targetRot) ?? true
                }
                if allReady {
                    settled = true
                    break
                }
                if nowMs - startedAtMs >= maxWaitMs {
                    break
                }
            }
            guard !Task.isCancelled, let self, self.custodyPipelineGeneration == gen else {
                return
            }
            self.custodyPipelineTask = nil
            let elapsedMs = PeerLayoutEngine.currentEpochMs() - startedAtMs
            AppLogger.shared.info(
                "[Peer] Custody Stage 1 异步等待结束(\(reason)): settled=\(settled) elapsed=\(elapsedMs)ms targets=\(rotatedTargets.count)",
                category: .peer
            )
            if let refreshed = self.onRefreshSystemDisplaysSnapshot?() {
                self.lastSystemDisplaysSnapshot = refreshed
            }
            let refreshedActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
                localHostId: self.identityStore.hostId,
                activeDisplays: self.lastSystemDisplaysSnapshot,
                canonicalOrigins: self.identityStore.rememberedDisplayOriginRecords,
                excludedDisplayIds: self.offHostDisplayIdsSnapshot()
            ).filter { !failedRotationIds.contains($0.displayId) }
            // Merge any original mode target whose display just finished rotating with refreshed plan.
            let finalActions = refreshedActions.isEmpty ? runnableActions : refreshedActions
            self.executeCustodyStage2And3(
                actions: finalActions,
                isSandwiched: isSandwiched,
                hadRotationChange: true,
                reason: reason,
                onComplete: finishPipeline
            )
        }
    }

    private func executeCustodyStage2And3(
        actions: [DisplayRotationModeRecoveryAction],
        isSandwiched: Bool,
        hadRotationChange: Bool,
        reason: String,
        onComplete: (() -> Void)?
    ) {
        // Stage 2: Apply Mode + HiDPI + Refresh Rate with .permanently (works for activeCount >= 1).
        var appliedAnyMode = false
        var degradedRequests: [LocalDisplayModeRestoreRequest] = []
        let modeActions = actions.filter { $0.targetLogicalWidth != nil && $0.targetLogicalHeight != nil }
        if !modeActions.isEmpty {
            let suppressUntil = PeerLayoutEngine.currentEpochMs() + 3800
            if suppressUntil > suppressOsLayoutCallbackUntilMs {
                suppressOsLayoutCallbackUntilMs = suppressUntil
            }
            for action in modeActions {
                guard let targetW = action.targetLogicalWidth, let targetH = action.targetLogicalHeight else { continue }
                let req = LocalDisplayModeRestoreRequest(
                    displayId: action.displayId,
                    targetLogicalWidth: targetW,
                    targetLogicalHeight: targetH,
                    targetPixelWidth: action.targetPixelWidth,
                    targetPixelHeight: action.targetPixelHeight,
                    preferHiDPI: action.preferHiDPI,
                    targetRefreshRateHz: action.targetRefreshRateHz,
                    effectiveRotationDegrees: action.effectiveRotationDegrees,
                    configureOption: .permanently
                )
                let ok: Bool
                let refreshRateDegraded: Bool
                let chosenHzText: String
                if let detailedHandler = onRestoreLocalDisplayModeDetailed {
                    let result = detailedHandler(req)
                    ok = result.succeeded
                    refreshRateDegraded = result.refreshRateDegraded
                    chosenHzText = result.chosenRefreshRateHz.map { "\(Int($0.rounded()))Hz" } ?? "-"
                } else {
                    ok = onRestoreLocalDisplayMode?(req) ?? false
                    refreshRateDegraded = false
                    chosenHzText = "-"
                }
                if ok {
                    appliedAnyMode = true
                }
                if refreshRateDegraded {
                    degradedRequests.append(req)
                } else if ok {
                    refreshRateRetryCountByDisplayId.removeValue(forKey: req.displayId)
                }
                AppLogger.shared.info(
                    "[Peer] Custody Stage 2 模式写回(\(reason)): displayId=\(action.displayId) key=\(action.displayKey) \(targetW)x\(targetH) rot=\(action.effectiveRotationDegrees)° hidpi=\(String(describing: action.preferHiDPI)) hz=\(String(describing: action.targetRefreshRateHz)) chosenHz=\(chosenHzText) degraded=\(refreshRateDegraded) ok=\(ok)",
                    category: .peer
                )
            }
        }

        // Stage 3: Refresh geometry snapshot, rebuild topology/gate baseline, and project origins if activeCount >= 2.
        let healed = hadRotationChange || appliedAnyMode
        if healed, let refreshed = onRefreshSystemDisplaysSnapshot?() {
            lastSystemDisplaysSnapshot = refreshed
        }

        let effectiveLocalTopo = buildLocalHostTopologyFromSnapshots(
            systemDisplays: lastSystemDisplaysSnapshot,
            externalControllers: lastExternalControllersSnapshot,
            smartMonitorBindings: lastSmartMonitorBindingsSnapshot,
            smartPortClaims: lastSmartPortClaimsSnapshot,
            builtinBrightnessByDisplayId: lastBuiltinBrightnessByDisplayId
        )
        let topologyChanged = (effectiveLocalTopo != localTopology)
        if topologyChanged || healed {
            localTopology = effectiveLocalTopo
            rebuildLocalDdcIdentitiesAndMatch()
        }
        lastLocalOsBoundsSignature = Self.activeBoundsSignature(for: effectiveLocalTopo.displays)
        hasInitializedLocalOsBoundsSignature = true
        let effectiveActiveLocalDisplayKeys = Set(effectiveLocalTopo.displays.filter(\.isActive).map(\.displayKey))
        var healedRotations: [String: Int] = [:]
        for desc in effectiveLocalTopo.displays where desc.isActive {
            healedRotations[desc.displayKey] = desc.rotationDegrees
        }
        let healedModes = Self.activeModeSignatures(for: effectiveLocalTopo.displays)
        writeGateState = DisplayWriteGateState(
            hasInitialized: true,
            lastStableActiveDisplayKeys: effectiveActiveLocalDisplayKeys,
            lastStableRotations: healedRotations,
            lastStableModeSignatures: healedModes
        )

        let canonicalOrigins = identityStore.rememberedDisplayOriginRecords
        let modeHints = buildLocalModeHints(for: lastSystemDisplaysSnapshot)
        if effectiveActiveLocalDisplayKeys.count >= 2 {
            let existingStamp = unifiedLayout?.updatedAtMs ?? canonicalNowMs()
            let existingBy = unifiedLayout?.updatedByHostId ?? identityStore.hostId
            let peerOnlyExisting: UnifiedWorkspaceLayout? = unifiedLayout.map { current in
                UnifiedWorkspaceLayout(
                    v: current.v,
                    updatedAtMs: current.updatedAtMs,
                    updatedByHostId: current.updatedByHostId,
                    applyToSystem: false,
                    displays: current.displays.filter { $0.hostId != identityStore.hostId },
                    physicalTopology: current.physicalTopology
                )
            }
            let deterministicLayout = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: peerOnlyExisting,
                localTopology: effectiveLocalTopo,
                peerTopology: peerTopology,
                updatedByHostId: existingBy,
                updatedAtMs: existingStamp,
                rememberedOriginRecords: canonicalOrigins,
                physicalTopology: physicalTopology
            )
            if deterministicLayout != unifiedLayout {
                unifiedLayout = deterministicLayout
                identityStore.saveRuntimeProjectedLayout(deterministicLayout, modeHints: modeHints)
                syncTopologyToRustBridge()
            }
            let liveSandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
                activeLocalKeys: effectiveActiveLocalDisplayKeys,
                localHostId: identityStore.hostId,
                canonicalOrigins: canonicalOrigins,
                currentLayout: deterministicLayout,
                physicalTopology: physicalTopology
            )
            let effectiveSandwiched = liveSandwich.isSandwiched
            let originOpt: CGConfigureOption = effectiveSandwiched ? .forSession : .permanently
            _ = applyUnifiedLayoutToLocalSystem(
                deterministicLayout,
                configureOption: originOpt,
                suppressWindowMs: healed ? 3800 : 2500,
                forceApplyEvenIfUnchanged: false
            )
            AppLogger.shared.info(
                "[Peer] Custody Stage 3 原点投影完成(\(reason)): active=\(effectiveActiveLocalDisplayKeys.count) sandwiched=\(effectiveSandwiched) healed=\(healed) option=\(effectiveSandwiched ? "forSession" : "permanently")",
                category: .peer
            )
        } else {
            AppLogger.shared.info(
                "[Peer] Custody Stage 3 单屏收敛完成(\(reason)): active=\(effectiveActiveLocalDisplayKeys.count) healed=\(healed)",
                category: .peer
            )
        }

        if !degradedRequests.isEmpty {
            scheduleRefreshRateDegradationRetry(for: degradedRequests, reason: reason)
        }

        if isConnected && (healed || topologyChanged) {
            sendLocalTopologyWithCurrentTransport()
        }
        onComplete?()
    }

    private func scheduleRefreshRateDegradationRetry(
        for requests: [LocalDisplayModeRestoreRequest],
        reason: String
    ) {
        var eligible: [LocalDisplayModeRestoreRequest] = []
        var seenIds = Set<CGDirectDisplayID>()
        for req in requests {
            guard seenIds.insert(req.displayId).inserted else { continue }
            let attempts = refreshRateRetryCountByDisplayId[req.displayId] ?? 0
            if attempts < Self.maxRefreshRateRetryAttempts {
                refreshRateRetryCountByDisplayId[req.displayId] = attempts + 1
                eligible.append(req)
            } else {
                AppLogger.shared.info(
                    "[Peer] 刷新率降级重试已达上限(\(Self.maxRefreshRateRetryAttempts)次)，停止重试: displayId=\(req.displayId) targetHz=\(String(describing: req.targetRefreshRateHz)) reason=\(reason)",
                    category: .peer
                )
            }
        }
        guard !eligible.isEmpty else { return }

        let gen = custodyPipelineGeneration
        refreshRateRetryTask?.cancel()
        let attemptSummary = eligible.map { req in
            "\(req.displayId)#\(refreshRateRetryCountByDisplayId[req.displayId] ?? 0)/\(Self.maxRefreshRateRetryAttempts)"
        }.joined(separator: ",")
        AppLogger.shared.info(
            "[Peer] 调度刷新率降级有界重试(\(reason)): delay=1.2s targets=[\(attemptSummary)]",
            category: .peer
        )
        refreshRateRetryTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: Self.refreshRateRetryDelayNs)
            guard !Task.isCancelled, let self, self.custodyPipelineGeneration == gen else {
                return
            }
            self.refreshRateRetryTask = nil
            guard !self.isCalibrationActiveProvider(),
                  self.handoff.transaction?.kind != .begin else {
                return
            }
            let offHostIds = self.offHostDisplayIdsSnapshot()
            let suppressUntil = PeerLayoutEngine.currentEpochMs() + 3500
            if suppressUntil > self.suppressOsLayoutCallbackUntilMs {
                self.suppressOsLayoutCallbackUntilMs = suppressUntil
            }
            var stillDegraded: [LocalDisplayModeRestoreRequest] = []
            var recoveredAny = false
            for req in eligible {
                guard !offHostIds.contains(req.displayId) else {
                    self.refreshRateRetryCountByDisplayId.removeValue(forKey: req.displayId)
                    continue
                }
                if let detailedHandler = self.onRestoreLocalDisplayModeDetailed {
                    let result = detailedHandler(req)
                    let chosenHzText = result.chosenRefreshRateHz.map { "\(Int($0.rounded()))Hz" } ?? "-"
                    AppLogger.shared.info(
                        "[Peer] 刷新率降级重试结果(\(reason)): displayId=\(req.displayId) targetHz=\(String(describing: req.targetRefreshRateHz)) chosenHz=\(chosenHzText) degraded=\(result.refreshRateDegraded) ok=\(result.succeeded)",
                        category: .peer
                    )
                    if result.refreshRateDegraded {
                        stillDegraded.append(req)
                    } else if result.succeeded {
                        self.refreshRateRetryCountByDisplayId.removeValue(forKey: req.displayId)
                        recoveredAny = true
                    }
                } else if let fallback = self.onRestoreLocalDisplayMode {
                    if fallback(req) {
                        self.refreshRateRetryCountByDisplayId.removeValue(forKey: req.displayId)
                        recoveredAny = true
                    }
                }
            }
            if recoveredAny, let refreshed = self.onRefreshSystemDisplaysSnapshot?() {
                self.lastSystemDisplaysSnapshot = refreshed
                let refreshedTopo = self.buildLocalHostTopologyFromSnapshots(
                    systemDisplays: self.lastSystemDisplaysSnapshot,
                    externalControllers: self.lastExternalControllersSnapshot,
                    smartMonitorBindings: self.lastSmartMonitorBindingsSnapshot,
                    smartPortClaims: self.lastSmartPortClaimsSnapshot,
                    builtinBrightnessByDisplayId: self.lastBuiltinBrightnessByDisplayId
                )
                if refreshedTopo != self.localTopology {
                    self.localTopology = refreshedTopo
                    self.rebuildLocalDdcIdentitiesAndMatch()
                }
                if self.isConnected {
                    self.sendLocalTopologyWithCurrentTransport()
                }
            }
            if !stillDegraded.isEmpty {
                self.scheduleRefreshRateDegradationRetry(for: stillDegraded, reason: reason)
            }
        }
    }

    /// 手动显示拓扑重建短路（`.alreadyConverged`）或成功（`.succeeded`）后触发：
    /// 刷新快照 -> 3-Stage 异步确定性托管自愈（旋转 -> 模式 `.permanently` -> 原点投影）。
    func performPostRebuildConvergenceSelfHeal() {
        clearPendingOsProjectionAfterConvergence()
        if let refreshed = onRefreshSystemDisplaysSnapshot?() {
            lastSystemDisplaysSnapshot = refreshed
        }
        let activeKeys = DisplayConvergenceEvaluator.effectiveActiveLocalDisplayKeys(
            from: lastSystemDisplaysSnapshot,
            offHostDisplayIds: offHostDisplayIdsSnapshot()
        )
        let sandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: activeKeys,
            localHostId: identityStore.hostId,
            canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
            currentLayout: unifiedLayout,
            physicalTopology: physicalTopology
        )
        runStrictCustodyPipeline(isSandwiched: sandwich.isSandwiched, reason: "post_rebuild")
    }

    /// Inspector 直接旋转控制（Pillar C）：
    /// 1) 开启防回环抑制；
    /// 2) 以规范时间戳权威更新 `canonicalOrigins`（含本端点旋转/物理尺寸/转置后 Layer 2 + 同 `mergedGroup` 兄弟强制同步旋转、物理方向、居中槽位与转置后的兄弟独立 Layer 2）；
    /// 3) 广播 `0x11`；
    /// 4) 执行 Stage 1 (旋转 + 异步等待) -> Stage 2 (转置模式 + Hz `.permanently`) -> Stage 3 (重采快照 + 原点投影)。
    @discardableResult
    func commitInspectorDisplayRotation(
        display: SystemDisplayInfo,
        degrees: Int,
        onComplete: ((Bool) -> Void)? = nil
    ) -> Bool {
        guard [0, 90, 180, 270].contains(degrees),
              !display.isBuiltin,
              display.isPhysical,
              display.isActive,
              !PeerLayoutEngine.isInvalidDisplayKey(display.stableSettingsKey) else {
            return false
        }

        let nowMs = PeerLayoutEngine.currentEpochMs()
        let suppressUntil = nowMs + 4800
        if suppressUntil > suppressOsLayoutCallbackUntilMs {
            suppressOsLayoutCallbackUntilMs = suppressUntil
        }
        suppressOsLayoutPush(for: 4.8)

        let needsHardwareRotate = (display.normalizedRotation != degrees)
        var preAppliedTargets: [(displayId: CGDirectDisplayID, displayKey: String, targetRot: Int)] = []
        if needsHardwareRotate {
            let applied = onApplyLocalDisplayRotation?(display.id, degrees) ?? false
            AppLogger.shared.info(
                "[Peer] Inspector Stage 1 旋转下发: displayId=\(display.id) key=\(display.stableSettingsKey) target=\(degrees)° ok=\(applied)",
                category: .peer
            )
            guard applied else {
                return false
            }
            preAppliedTargets.append((displayId: display.id, displayKey: display.stableSettingsKey, targetRot: degrees))
        }

        let stamp = canonicalNowMs()
        let fullId = "\(identityStore.hostId)#\(display.stableSettingsKey)"
        let currentHint = onBuildModeCustodyHint?(display) ?? DisplayModeCustody(
            logicalWidth: display.bounds.width > 0 ? Int(display.bounds.width.rounded()) : display.width,
            logicalHeight: display.bounds.height > 0 ? Int(display.bounds.height.rounded()) : display.height,
            pixelWidth: display.nativePixelWidth > 0 ? display.nativePixelWidth : nil,
            pixelHeight: display.nativePixelHeight > 0 ? display.nativePixelHeight : nil,
            preferHiDPI: display.isCurrentModeHiDPI,
            refreshRateHz: display.refreshRateHz
        )

        let localTopo = localTopology ?? buildLocalHostTopologyFromSnapshots(
            systemDisplays: lastSystemDisplaysSnapshot,
            externalControllers: lastExternalControllersSnapshot,
            smartMonitorBindings: lastSmartMonitorBindingsSnapshot,
            smartPortClaims: lastSmartPortClaimsSnapshot,
            builtinBrightnessByDisplayId: lastBuiltinBrightnessByDisplayId
        )
        var baseDisplays: [UnifiedDisplayPlacement]
        if let existing = unifiedLayout, !existing.displays.isEmpty {
            baseDisplays = existing.displays
        } else {
            baseDisplays = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: peerTopology,
                updatedByHostId: identityStore.hostId,
                updatedAtMs: stamp,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                physicalTopology: physicalTopology
            ).displays
        }

        if !baseDisplays.contains(where: { $0.id == fullId }) {
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: peerTopology,
                updatedByHostId: identityStore.hostId,
                updatedAtMs: stamp,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                physicalTopology: physicalTopology
            )
            if let synthesized = reconciled.displays.first(where: { $0.id == fullId }) {
                baseDisplays.append(synthesized)
            } else {
                let lw = display.bounds.width > 0 ? display.bounds.width : Double(display.width)
                let lh = display.bounds.height > 0 ? display.bounds.height : Double(display.height)
                let wMm = display.orientedWidthMm > 0 ? display.orientedWidthMm : 597.0
                let hMm = display.orientedHeightMm > 0 ? display.orientedHeightMm : 336.0
                baseDisplays.append(UnifiedDisplayPlacement(
                    hostId: identityStore.hostId,
                    hostOs: "macos",
                    hostName: localTopo.hostName,
                    displayKey: display.stableSettingsKey,
                    pnpId: display.pnpHardwareId,
                    serialNumber: display.serialNumber,
                    name: display.name,
                    isBuiltin: display.isBuiltin,
                    isPrimary: display.isMain,
                    rotationDegrees: display.normalizedRotation,
                    widthMm: wMm,
                    heightMm: hMm,
                    logicalW: lw,
                    logicalH: lh,
                    xMm: 0,
                    yMm: 0,
                    smartMonitorId: nil
                ))
            }
        }

        var targetPlacement: UnifiedDisplayPlacement?
        if let idx = baseDisplays.firstIndex(where: { $0.id == fullId }) {
            let old = baseDisplays[idx]
            let orientedPhys = PeerRememberedOrigin.alignedPhysicalSize(old.widthMm, old.heightMm, forRotation: degrees)
            let newX = PeerLayoutEngine.round1(old.xMm + (old.widthMm - orientedPhys.0) * 0.5)
            let newY = PeerLayoutEngine.round1(old.yMm + (old.heightMm - orientedPhys.1) * 0.5)
            let alignedL = PeerRememberedOrigin.alignedDimensions(
                Int(old.logicalW.rounded()),
                Int(old.logicalH.rounded()),
                forRotation: degrees
            )
            baseDisplays[idx].rotationDegrees = degrees
            baseDisplays[idx].widthMm = orientedPhys.0
            baseDisplays[idx].heightMm = orientedPhys.1
            baseDisplays[idx].xMm = newX
            baseDisplays[idx].yMm = newY
            baseDisplays[idx].logicalW = Double(alignedL.0)
            baseDisplays[idx].logicalH = Double(alignedL.1)
            targetPlacement = baseDisplays[idx]
        }

        let alignedLogical = (currentHint.logicalWidth != nil && currentHint.logicalHeight != nil)
            ? PeerRememberedOrigin.alignedDimensions(currentHint.logicalWidth!, currentHint.logicalHeight!, forRotation: degrees)
            : nil
        let alignedPixel = (currentHint.pixelWidth != nil && currentHint.pixelHeight != nil)
            ? PeerRememberedOrigin.alignedDimensions(currentHint.pixelWidth!, currentHint.pixelHeight!, forRotation: degrees)
            : nil
        let targetHint = DisplayModeCustody(
            logicalWidth: alignedLogical?.0 ?? currentHint.logicalWidth,
            logicalHeight: alignedLogical?.1 ?? currentHint.logicalHeight,
            pixelWidth: alignedPixel?.0 ?? currentHint.pixelWidth,
            pixelHeight: alignedPixel?.1 ?? currentHint.pixelHeight,
            preferHiDPI: currentHint.preferHiDPI,
            refreshRateHz: currentHint.refreshRateHz,
            nativePixelWidth: currentHint.nativePixelWidth,
            nativePixelHeight: currentHint.nativePixelHeight,
            fallbackRefreshRateHz: currentHint.fallbackRefreshRateHz
        )

        let stamped = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: stamp,
            updatedByHostId: identityStore.hostId,
            applyToSystem: false,
            displays: baseDisplays,
            physicalTopology: physicalTopology.isDefaultEmpty ? nil : physicalTopology
        )
        unifiedLayout = stamped
        if let targetPlacement {
            let targetOnlyLayout = UnifiedWorkspaceLayout(
                v: PeerWireConstants.protocolVersion,
                updatedAtMs: stamp,
                updatedByHostId: identityStore.hostId,
                applyToSystem: false,
                displays: [targetPlacement],
                physicalTopology: physicalTopology.isDefaultEmpty ? nil : physicalTopology
            )
            identityStore.saveAuthoritativeUserLayout(
                targetOnlyLayout,
                canonicalStampMs: stamp,
                modeHints: [fullId: targetHint]
            )
            // Keep unifiedLayout persisted on disk with full display set without stomping other timestamps.
            identityStore.saveRuntimeProjectedLayout(stamped, modeHints: [fullId: targetHint])
        } else {
            identityStore.saveAuthoritativeUserLayout(
                stamped,
                canonicalStampMs: stamp,
                modeHints: [fullId: targetHint]
            )
        }
        syncTopologyToRustBridge()
        sendSharedLayoutSync(stamped)

        let activeKeys = DisplayConvergenceEvaluator.effectiveActiveLocalDisplayKeys(
            from: lastSystemDisplaysSnapshot,
            offHostDisplayIds: offHostDisplayIdsSnapshot()
        )
        let sandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: activeKeys,
            localHostId: identityStore.hostId,
            canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
            currentLayout: unifiedLayout,
            physicalTopology: physicalTopology
        )
        runStrictCustodyPipeline(
            isSandwiched: sandwich.isSandwiched,
            reason: "inspector_rotation",
            isInspectorPriority: true,
            preAppliedRotationTargets: preAppliedTargets
        ) {
            onComplete?(true)
        }
        return true
    }

    /// Inspector 直接分辨率/HiDPI/刷新率控制提交（Pillar C）：
    /// 在 `displayManager.restoreDisplayMode(..., .permanently)` 成功后调用，权威写入本端点 Layer 2 托管、广播 `0x11` 并在多屏下重投影原点。
    func commitInspectorDisplayModeCustody(
        displayKey: String,
        updatedSystemDisplays: [SystemDisplayInfo],
        modeCustody: DisplayModeCustody,
        reprojectOriginsIfMultiDisplay: Bool
    ) {
        guard !PeerLayoutEngine.isInvalidDisplayKey(displayKey) else { return }
        lastSystemDisplaysSnapshot = updatedSystemDisplays

        let nowMs = PeerLayoutEngine.currentEpochMs()
        let suppressUntil = nowMs + 3500
        if suppressUntil > suppressOsLayoutCallbackUntilMs {
            suppressOsLayoutCallbackUntilMs = suppressUntil
        }
        suppressOsLayoutPush(for: 3.5)

        let localTopo = buildLocalHostTopologyFromSnapshots(
            systemDisplays: updatedSystemDisplays,
            externalControllers: lastExternalControllersSnapshot,
            smartMonitorBindings: lastSmartMonitorBindingsSnapshot,
            smartPortClaims: lastSmartPortClaimsSnapshot,
            builtinBrightnessByDisplayId: lastBuiltinBrightnessByDisplayId
        )
        localTopology = localTopo
        rebuildLocalDdcIdentitiesAndMatch()

        let stamp = canonicalNowMs()
        let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: unifiedLayout,
            localTopology: localTopo,
            peerTopology: peerTopology,
            updatedByHostId: identityStore.hostId,
            updatedAtMs: stamp,
            rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
            physicalTopology: physicalTopology
        )

        let fullId = "\(identityStore.hostId)#\(displayKey)"
        var stamped = reconciled
        stamped.updatedAtMs = stamp
        stamped.updatedByHostId = identityStore.hostId
        stamped.applyToSystem = false
        unifiedLayout = stamped
        if let targetDisp = stamped.displays.first(where: { $0.id == fullId }) {
            let targetOnlyLayout = UnifiedWorkspaceLayout(
                v: stamped.v,
                updatedAtMs: stamp,
                updatedByHostId: identityStore.hostId,
                applyToSystem: false,
                displays: [targetDisp],
                physicalTopology: stamped.physicalTopology
            )
            identityStore.saveAuthoritativeUserLayout(
                targetOnlyLayout,
                canonicalStampMs: stamp,
                modeHints: [fullId: modeCustody]
            )
            identityStore.saveRuntimeProjectedLayout(stamped, modeHints: [fullId: modeCustody])
        } else {
            var modeHints = buildLocalModeHints(for: updatedSystemDisplays)
            modeHints[fullId] = modeCustody
            identityStore.saveAuthoritativeUserLayout(stamped, canonicalStampMs: stamp, modeHints: modeHints)
        }
        syncTopologyToRustBridge()

        lastLocalOsBoundsSignature = Self.activeBoundsSignature(for: localTopo.displays)
        hasInitializedLocalOsBoundsSignature = true
        let activeKeys = Set(localTopo.displays.filter(\.isActive).map(\.displayKey))
        var activeRotations: [String: Int] = [:]
        for desc in localTopo.displays where desc.isActive {
            activeRotations[desc.displayKey] = desc.rotationDegrees
        }
        writeGateState = DisplayWriteGateState(
            hasInitialized: true,
            lastStableActiveDisplayKeys: activeKeys,
            lastStableRotations: activeRotations,
            lastStableModeSignatures: Self.activeModeSignatures(for: localTopo.displays)
        )

        if reprojectOriginsIfMultiDisplay && activeKeys.count >= 2 {
            let sandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
                activeLocalKeys: activeKeys,
                localHostId: identityStore.hostId,
                canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
                currentLayout: stamped,
                physicalTopology: physicalTopology
            )
            _ = applyUnifiedLayoutToLocalSystem(
                stamped,
                configureOption: sandwich.isSandwiched ? .forSession : .permanently,
                suppressWindowMs: 3500,
                forceApplyEvenIfUnchanged: false
            )
        }

        if isConnected {
            sendLocalTopologyWithCurrentTransport()
            sendSharedLayoutSync(stamped)
        }
    }

    // MARK: - 拓扑构建、多屏统一布局同步与 macOS 系统排列写回

    private func buildLocalHostTopologyFromSnapshots(
        systemDisplays: [SystemDisplayInfo],
        externalControllers: [ExternalDisplayController],
        smartMonitorBindings: [PeerSmartMonitorBinding],
        smartPortClaims: [PeerSmartPortClaim],
        builtinBrightnessByDisplayId: [CGDirectDisplayID: Int]
    ) -> PeerHostTopology {
        let extByDisplayId = Dictionary(uniqueKeysWithValues: externalControllers.map { ($0.displayId, $0) })
        let bindingByDisplayId = Dictionary(
            smartMonitorBindings.map { ($0.displayId, $0) },
            uniquingKeysWith: { first, _ in first }
        )
        let workspaceDisplays = systemDisplays.filter { $0.isWorkspaceCalibratable }

        var descriptors: [PeerDisplayDescriptor] = []
        descriptors.reserveCapacity(workspaceDisplays.count)

        for display in workspaceDisplays {
            guard !PeerLayoutEngine.isInvalidDisplayKey(display.stableSettingsKey) else {
                continue
            }
            let ext = extByDisplayId[display.id]
            let binding = bindingByDisplayId[display.id]
            let cached = cachedLocalDisplayMetadata[display.stableSettingsKey]
            let boundsW: Double = {
                if display.bounds.width > 0 { return Double(display.bounds.width) }
                if display.width > 0 { return Double(display.width) }
                if let c = cached, c.boundsW > 0 { return c.boundsW }
                return 1.0
            }()
            let boundsH: Double = {
                if display.bounds.height > 0 { return Double(display.bounds.height) }
                if display.height > 0 { return Double(display.height) }
                if let c = cached, c.boundsH > 0 { return c.boundsH }
                return 1.0
            }()
            let pixelSize: (width: Int, height: Int) = {
                if display.nativePixelWidth > 0 && display.nativePixelHeight > 0 {
                    return (display.nativePixelWidth, display.nativePixelHeight)
                }
                if let c = cached, c.pixelWidth > 0 && c.pixelHeight > 0 {
                    return (c.pixelWidth, c.pixelHeight)
                }
                let fallbackW = display.width > 0 ? display.width : Int(boundsW.rounded())
                let fallbackH = display.height > 0 ? display.height : Int(boundsH.rounded())
                return (fallbackW, fallbackH)
            }()
            let pixelW = pixelSize.width
            let pixelH = pixelSize.height
            let scale = boundsW > 0 ? max(1.0, (Double(pixelW) / boundsW * 100.0).rounded() / 100.0) : (cached?.scaleFactor ?? 1.0)
            let supportsDdc = ext.map { $0.backendKind == .ddc && $0.capabilities.supportsInputSwitch } ?? (cached?.supportsDdcInput ?? false)
            let persistedAnchoredCode: UInt16? = {
                if let c = ext?.settings.lastAnchoredLocalInputCode, c != 0 { return c }
                if let c = ext?.anchoredLocalInputCode, c != 0 { return c }
                if display.isPhysicalExternal && !display.isSmartMonitor,
                   let c = DdcSettingsStore.shared.settings(for: display).lastAnchoredLocalInputCode, c != 0 {
                    return c
                }
                return nil
            }()
            let anchoredCode = persistedAnchoredCode ?? (cached?.anchoredVcp60 ?? 0)
            let brightnessPercent: Int? = {
                if display.isBuiltin {
                    return display.isActive ? builtinBrightnessByDisplayId[display.id] : nil
                }
                if let binding, binding.isOnline, let pct = binding.brightnessPercent {
                    return pct
                }
                if let ext, ext.hasProbedOnce && display.isActive {
                    return min(100, max(0, Int(ext.brightness.rounded())))
                }
                return nil
            }()
            let isVisiblyActive = display.isActive && !(binding?.isVisiblyOnOtherHost ?? false)
            let pnpId = !display.pnpHardwareId.isEmpty ? display.pnpHardwareId : (cached?.pnpId ?? "")
            let serial = display.serialNumber != 0 ? display.serialNumber : (cached?.serialNumber ?? 0)
            let mfgWeek = display.manufactureWeek ?? cached?.manufactureWeek
            let mfgYear = display.manufactureYear ?? cached?.manufactureYear
            let transport = display.transportFamily?.rawValue ?? cached?.transportFamily
            let refreshRateHz: Int? = {
                if let hz = display.refreshRateHz, hz > 0 { return hz }
                if let cachedHz = cached?.refreshRateHz, cachedHz > 0 { return cachedHz }
                return nil
            }()
            let orientedW = display.orientedWidthMm > 0 ? display.orientedWidthMm : (cached?.orientedWidthMm ?? 508.0)
            let orientedH = display.orientedHeightMm > 0 ? display.orientedHeightMm : (cached?.orientedHeightMm ?? 285.75)

            let descriptor = PeerDisplayDescriptor(
                displayKey: display.stableSettingsKey,
                name: binding?.displayName ?? ext?.displayName ?? display.name,
                pnpId: pnpId,
                serialNumber: serial,
                boundsX: Double(display.bounds.origin.x),
                boundsY: Double(display.bounds.origin.y),
                boundsW: boundsW,
                boundsH: boundsH,
                pixelWidth: pixelW,
                pixelHeight: pixelH,
                scaleFactor: scale,
                rotationDegrees: display.rotationDegrees,
                orientedWidthMm: orientedW,
                orientedHeightMm: orientedH,
                isActive: isVisiblyActive,
                isBuiltin: display.isBuiltin,
                isPrimary: display.isMain,
                isSmartMonitor: display.isSmartMonitor,
                supportsDdcInput: supportsDdc,
                anchoredVcp60: anchoredCode,
                smartMonitorId: binding?.smartMonitorId ?? cached?.smartMonitorId,
                manufactureWeek: mfgWeek,
                manufactureYear: mfgYear,
                transportFamily: transport,
                refreshRateHz: refreshRateHz,
                brightnessPercent: brightnessPercent
            )
            if display.isActive {
                cachedLocalDisplayMetadata[display.stableSettingsKey] = descriptor
            }
            descriptors.append(descriptor)
        }

        return PeerHostTopology(
            hostId: identityStore.hostId,
            hostName: localHostName,
            os: "macos",
            activeDisplayCount: descriptors.filter(\.isActive).count,
            displays: descriptors,
            localTransport: isConnected ? linkDiagnostics.transport.rawValue : nil,
            localLinkLocal: isConnected ? linkDiagnostics.isLinkLocal : nil,
            advertisedEndpoints: buildLocalAdvertisedEndpoints(),
            smartPortClaims: PeerSmartPortClaim.sanitizedAndSorted(smartPortClaims),
            rawUnscaledMouseDeltaSupported: true,
            systemMouseSpeedScale: KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
        )
    }

    func updateLocalTopology(
        systemDisplays: [SystemDisplayInfo],
        externalControllers: [ExternalDisplayController],
        smartMonitorBindings: [PeerSmartMonitorBinding] = [],
        smartPortClaims: [PeerSmartPortClaim] = [],
        builtinBrightnessByDisplayId: [CGDirectDisplayID: Int] = [:],
        fromOsDisplayChange: Bool = false
    ) {
        lastSystemDisplaysSnapshot = systemDisplays
        lastExternalControllersSnapshot = externalControllers
        lastSmartMonitorBindingsSnapshot = smartMonitorBindings
        lastSmartPortClaimsSnapshot = smartPortClaims
        lastBuiltinBrightnessByDisplayId = builtinBrightnessByDisplayId

        // A leased HPD intentionally removes the other display. Keep that
        // transient subset out of the saved layout and the peer's workspace.
        // The handoff observer reads live CG/IOKit state independently.
        if handoff.transaction?.kind == .begin {
            hasDeferredPartialTopologyBroadcast = true
            return
        }

        let topology = buildLocalHostTopologyFromSnapshots(
            systemDisplays: systemDisplays,
            externalControllers: externalControllers,
            smartMonitorBindings: smartMonitorBindings,
            smartPortClaims: smartPortClaims,
            builtinBrightnessByDisplayId: builtinBrightnessByDisplayId
        )
        let descriptors = topology.displays

        let topologyChanged = (topology != localTopology)
        if topologyChanged {
            localTopology = topology
        }
        rebuildLocalDdcIdentitiesAndMatch()

        let boundsSignature = Self.activeBoundsSignature(for: descriptors)
        let nowMs = PeerLayoutEngine.currentEpochMs()
        let isOffHostLayoutPushSuppressed = Date() < suppressOsLayoutPushUntil
        let isWakeFrozen = wakeFreezeGate.shouldSuppressDestructiveOsResynthesis(nowMs: nowMs)
        let isSuppressed = (nowMs <= suppressOsLayoutCallbackUntilMs)
            || isCalibrationActiveProvider()
            || isOffHostLayoutPushSuppressed
            || isWakeFrozen
            || pendingOsProjectionAfterConvergence
        let boundsActuallyChanged = hasInitializedLocalOsBoundsSignature && boundsSignature != lastLocalOsBoundsSignature
        hasInitializedLocalOsBoundsSignature = true
        lastLocalOsBoundsSignature = boundsSignature
        let rememberedOriginRecords = identityStore.rememberedDisplayOriginRecords

        let activeLocalDisplayKeys = Set(descriptors.filter(\.isActive).map(\.displayKey))
        var activeLocalRotations: [String: Int] = [:]
        activeLocalRotations.reserveCapacity(activeLocalDisplayKeys.count)
        for desc in descriptors where desc.isActive {
            activeLocalRotations[desc.displayKey] = desc.rotationDegrees
        }
        let activeLocalModeSignatures = Self.activeModeSignatures(for: descriptors)
        var cachedLocalModeHints: [String: DisplayModeCustody]?
        func resolveLocalModeHints() -> [String: DisplayModeCustody] {
            if let existing = cachedLocalModeHints { return existing }
            let built = buildLocalModeHints(for: systemDisplays)
            cachedLocalModeHints = built
            return built
        }

        let localPrefix = "\(identityStore.hostId)#"
        var rememberedLocalDisplayKeys = Set(
            identityStore.rememberedDisplayOriginRecords.keys.compactMap { key -> String? in
                guard key.hasPrefix(localPrefix) else { return nil }
                let displayKey = String(key.dropFirst(localPrefix.count))
                return PeerLayoutEngine.isInvalidDisplayKey(displayKey) ? nil : displayKey
            }
        )
        if let existing = unifiedLayout {
            for disp in existing.displays where disp.hostId == identityStore.hostId {
                if !PeerLayoutEngine.isInvalidDisplayKey(disp.displayKey) {
                    rememberedLocalDisplayKeys.insert(disp.displayKey)
                }
            }
        }
        let shouldDeferPartialBroadcast = wakeFreezeGate.shouldDeferPartialTopologyBroadcast(
            activeLocalDisplayKeys: activeLocalDisplayKeys,
            rememberedLocalDisplayKeys: rememberedLocalDisplayKeys,
            nowMs: nowMs
        )

        if !writeGateState.hasInitialized {
            _ = writeGateState.evaluateOsDisplayChange(
                currentActiveDisplayKeys: activeLocalDisplayKeys,
                currentRotations: activeLocalRotations,
                currentModeSignatures: activeLocalModeSignatures,
                isSuppressed: true
            )
        }

        let gateDecision: OsDisplayChangeGateDecision? = fromOsDisplayChange
            ? writeGateState.evaluateOsDisplayChange(
                currentActiveDisplayKeys: activeLocalDisplayKeys,
                currentRotations: activeLocalRotations,
                currentModeSignatures: activeLocalModeSignatures,
                isSuppressed: isSuppressed
            )
            : nil

        if case .activeSetChanged(let added, let removed) = gateDecision {
            // 结构性活跃集变化（无论 6s 定时器是否过期或物理 OSD 切源）：
            // 100% 阻断权威常量写入，延长防回环抑制至 >1800ms 收敛等待上限避免同批重配置回调误判为稳态编辑，并触发终态收敛确定性投影。
            let settleUntil = nowMs + 2300
            if settleUntil > suppressOsLayoutCallbackUntilMs {
                suppressOsLayoutCallbackUntilMs = settleUntil
            }
            markPendingOsProjectionAfterConvergence(nowMs: nowMs)
            AppLogger.shared.info(
                "PeerLink 结构性写门控拦截活跃屏集合变化 (added=\(added.sorted().joined(separator: ",")), removed=\(removed.sorted().joined(separator: ",")))，保持权威常量只读并调度终态收敛投影",
                category: .peer
            )
        }

        if case .allowStationaryOsEdit(let rotationChangedKeys) = gateDecision,
           (boundsActuallyChanged || !rotationChangedKeys.isEmpty || !writeGateState.lastModeChangedKeys.isEmpty) {
            hasDeferredPartialTopologyBroadcast = false
            let localModeHints = resolveLocalModeHints()
            // 仅当活跃屏集合严格稳态且未受抑制时，允许写入权威常量（跨机夹心时自动冻结被夹心轴；同步更新分辨率/HiDPI/Hz 托管）
            let editResult = DisplayConvergenceEvaluator.applyStationaryOsChange(
                existingLayout: unifiedLayout,
                localTopology: topology,
                peerTopology: peerTopology,
                canonicalOrigins: rememberedOriginRecords,
                physicalTopology: physicalTopology,
                updatedAtMs: canonicalNowMs(),
                modeHints: localModeHints
            )
            unifiedLayout = editResult.layout
            identityStore.saveRememberedDisplayOrigins(editResult.updatedCanonicalOrigins)
            identityStore.saveRuntimeProjectedLayout(editResult.layout, modeHints: localModeHints)
            syncTopologyToRustBridge()
            if editResult.sandwichAxes.isSandwiched {
                AppLogger.shared.info(
                    "PeerLink 稳态系统设置编辑命中跨机夹心保护 (xSandwiched=\(editResult.sandwichAxes.xSandwiched), ySandwiched=\(editResult.sandwichAxes.ySandwiched))，已冻结被夹心轴权威坐标",
                    category: .peer
                )
            }
            if isConnected {
                sendLocalTopologyWithCurrentTransport()
                sendSharedLayoutSync(editResult.layout)
            }
        } else {
            if shouldDeferPartialBroadcast {
                hasDeferredPartialTopologyBroadcast = true
                let remainingMs = wakeFreezeGate.remainingFreezeMs(nowMs: nowMs)
                if remainingMs > 0 {
                    schedulePostWakeFreezeReconcile(afterMs: remainingMs + 150)
                }
                AppLogger.shared.info(
                    "PeerLink 处于冻结保护窗口且在线本机屏为记忆屏真子集 (\(activeLocalDisplayKeys.count)/\(rememberedLocalDisplayKeys.count))，拦截残缺拓扑广播并静候全部屏幕上线",
                    category: .peer
                )
                return
            }

            let wasDeferredPartial = hasDeferredPartialTopologyBroadcast
            hasDeferredPartialTopologyBroadcast = false

            if fromOsDisplayChange && (isOffHostLayoutPushSuppressed || isWakeFrozen) && boundsActuallyChanged {
                AppLogger.shared.info(
                    "PeerLink 处于休眠唤醒/异机软断开保护窗口，跳过 OS 布局重排覆盖，改走增量 reconcileUnifiedLayout 保护已校准坐标",
                    category: .peer
                )
            }
            // 防回环窗口内、活跃集变化或常规刷新：仅刷新运行时活跃视图（权威常量 100% 只读，仅对缺失新键补种并带防塌缩守卫）
            let existingStamp = unifiedLayout?.updatedAtMs ?? canonicalNowMs()
            let existingBy = unifiedLayout?.updatedByHostId ?? identityStore.hostId
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: topology,
                peerTopology: peerTopology,
                updatedByHostId: existingBy,
                updatedAtMs: existingStamp,
                rememberedOriginRecords: rememberedOriginRecords,
                physicalTopology: physicalTopology
            )
            let reconciledChanged = (reconciled != unifiedLayout)
            if reconciledChanged {
                let hasMissingLocalModeCustody = activeLocalDisplayKeys.contains { displayKey in
                    guard let record = rememberedOriginRecords["\(identityStore.hostId)#\(displayKey)"] else {
                        return true
                    }
                    return record.logicalWidth == nil || record.pixelWidth == nil || record.refreshRateHz == nil
                }
                let modeHints = hasMissingLocalModeCustody ? resolveLocalModeHints() : [:]
                unifiedLayout = reconciled
                identityStore.saveRuntimeProjectedLayout(reconciled, modeHints: modeHints)
                syncTopologyToRustBridge()
            }
            if pendingOsProjectionAfterConvergence {
                scheduleConvergedOsProjectionIfNeeded(nowMs: nowMs)
            }
            if isConnected {
                if topologyChanged || wasDeferredPartial {
                    sendLocalTopologyWithCurrentTransport()
                }
                if (isOffHostLayoutPushSuppressed || wasDeferredPartial) && reconciledChanged {
                    var syncCopy = reconciled
                    syncCopy.applyToSystem = false
                    sendSharedLayoutSync(syncCopy)
                }
            }
        }
        if topologyChanged {
            notifyAudioPhysicalTopologyChanged()
        }
    }

    private func notifyAudioPhysicalTopologyChanged() {
        guard !suppressAudioTopologyCallbackDuringActivation else { return }
        onAudioPhysicalTopologyChanged?()
    }

    /// 用户在 MiDisplay 画布中拖动任意屏幕并点击「应用」时调用：
    /// 盖规范时间戳、`applyToSystem = true`、持久化、推送至对端，并在本机执行按 OS 过滤的 `CGConfigureDisplayOrigin` 写回。
    func applyUnifiedLayout(_ displays: [UnifiedDisplayPlacement]) {
        let stamped = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: canonicalNowMs(),
            updatedByHostId: identityStore.hostId,
            applyToSystem: true,
            displays: displays,
            physicalTopology: physicalTopology
        )
        unifiedLayout = stamped
        identityStore.saveAuthoritativeUserLayout(
            stamped,
            canonicalStampMs: stamped.updatedAtMs,
            modeHints: buildLocalModeHints(for: lastSystemDisplaysSnapshot)
        )
        syncTopologyToRustBridge()
        sendSharedLayoutSync(stamped)
        applyUnifiedLayoutToLocalSystem(stamped)
    }

    /// 实屏校准期间更新统一布局、持久化并按需广播 `0x11`（不自动触发 `.permanently` OS 写回，由校准控制器按分级策略提交）
    func commitCalibrationUnifiedLayout(_ layout: UnifiedWorkspaceLayout, broadcastToPeer: Bool) {
        var stamped = layout
        if stamped.physicalTopology == nil && !physicalTopology.isDefaultEmpty {
            stamped.physicalTopology = physicalTopology
        }
        unifiedLayout = stamped
        identityStore.saveAuthoritativeUserLayout(stamped, canonicalStampMs: stamped.updatedAtMs)
        syncTopologyToRustBridge()
        if broadcastToPeer {
            sendSharedLayoutSync(stamped)
        }
    }

    /// 实屏校准收尾（如入站 `0x14 user_commit`）时仅将当前布局写入权威物理常量层（不广播、不改 `updatedAtMs`）。
    func persistAuthoritativeCalibrationLayout(_ layout: UnifiedWorkspaceLayout) {
        var stamped = layout
        if stamped.physicalTopology == nil && !physicalTopology.isDefaultEmpty {
            stamped.physicalTopology = physicalTopology
        }
        identityStore.saveAuthoritativeUserLayout(stamped, canonicalStampMs: stamped.updatedAtMs)
    }

    // MARK: - 物理显示器连接拓扑（PhysicalTopologyConfig）解析、变更与 0x11 同步

    var lastMergedTopologyGroupId: String? {
        lastMergedPhysicalGroupId
    }

    func resolvedPhysicalTopology(activeLocalPhysicalCount: Int) -> ResolvedPhysicalTopology {
        let resolved = buildPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        if lastMergedPhysicalGroupId != nil {
            lastMergedPhysicalGroupId = PhysicalTopologyEngine.resolveUndoMergeGroupId(
                lastMergedGroupId: lastMergedPhysicalGroupId,
                in: resolved
            )
        }
        return resolved
    }

    private func buildPhysicalTopology(activeLocalPhysicalCount: Int) -> ResolvedPhysicalTopology {
        var pairedSmartIds = pairedSmartMonitorIdsProvider?() ?? []
        for binding in lastSmartMonitorBindingsSnapshot where binding.isOnline {
            if let sid = binding.smartMonitorId {
                pairedSmartIds.insert(sid)
            }
        }
        let pairedLocalDisplayKeys = pairedSmartLocalDisplayKeysProvider?() ?? []
        let remoteSmartPeerDisplayKeys: Set<String> = Set(
            handoff.panels.filter(\.online).map(\.displayKey).filter { !$0.isEmpty }
        )
        return PhysicalTopologyEngine.resolve(
            localTopology: localTopology,
            peerTopology: peerTopology,
            localHostId: identityStore.hostId,
            localHostName: localHostName,
            peerHostId: peerTopology?.hostId ?? pairedPeer?.peerHostId,
            peerHostName: peerTopology?.hostName ?? pairedPeer?.peerHostName,
            peerOs: peerTopology?.os ?? pairedPeer?.peerOs,
            peerOnline: isConnected,
            config: physicalTopology,
            activeLocalPhysicalCount: activeLocalPhysicalCount,
            pairedSmartMonitorIds: pairedSmartIds,
            pairedSmartLocalDisplayKeys: pairedLocalDisplayKeys,
            remoteSmartPeerDisplayKeys: remoteSmartPeerDisplayKeys
        )
    }

    // Store labels without touching the wiring revision or the coordinate clock.
    func renameSharedMonitor(_ monitor: ResolvedPhysicalMonitor, name: String) -> Bool {
        guard let next = PhysicalTopologyEngine.renameSharedMonitor(
            monitor, name: name, in: physicalTopology, localHostId: localHostId,
            nowMs: clockCalibrator.canonicalNowMs()
        ) else { return false }
        if next == physicalTopology { return true }
        guard storeSharedNames(next) else { return false }
        if isConnected {
            let wire = UnifiedWorkspaceLayout(
                updatedAtMs: 0, updatedByHostId: localHostId, applyToSystem: false,
                displays: [], physicalTopology: next, sharedNamesOnly: true)
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: wire)
        }
        return true
    }

    private func mergeIncomingSharedNames(from source: PhysicalTopologyConfig) {
        var next = physicalTopology
        if next.mergeSharedNames(from: source) {
            _ = storeSharedNames(next)
        }
    }

    private func storeSharedNames(_ next: PhysicalTopologyConfig) -> Bool {
        guard identityStore.workspaceStore.savePhysicalTopology(next) else {
            // The store stages the new value in memory before the disk write.
            identityStore.workspaceStore.savePhysicalTopology(physicalTopology)
            return false
        }
        physicalTopology = next
        unifiedLayout?.physicalTopology = next
        return true
    }

    func commitPhysicalTopology(_ nextConfig: PhysicalTopologyConfig, broadcastToPeer: Bool = true) {
        physicalTopology = nextConfig
        if let lastId = lastMergedPhysicalGroupId,
           !nextConfig.mergedGroups.contains(where: { $0.groupId == lastId }) {
            lastMergedPhysicalGroupId = nil
        }
        identityStore.workspaceStore.savePhysicalTopology(nextConfig)

        let existingStamp = (unifiedLayout?.updatedAtMs ?? 0) > 0 ? unifiedLayout!.updatedAtMs : canonicalNowMs()
        let existingBy = (unifiedLayout?.updatedAtMs ?? 0) > 0 ? (unifiedLayout?.updatedByHostId ?? identityStore.hostId) : identityStore.hostId
        var layoutToSync: UnifiedWorkspaceLayout
        if let localTopo = localTopology {
            layoutToSync = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: peerTopology,
                updatedByHostId: existingBy,
                updatedAtMs: existingStamp,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                physicalTopology: nextConfig
            )
        } else if var existing = unifiedLayout {
            existing.updatedAtMs = existingStamp
            existing.updatedByHostId = existingBy
            existing.applyToSystem = false
            existing.physicalTopology = nextConfig.isDefaultEmpty ? nil : nextConfig
            layoutToSync = existing
        } else {
            layoutToSync = UnifiedWorkspaceLayout(
                v: PeerWireConstants.protocolVersion,
                updatedAtMs: existingStamp,
                updatedByHostId: existingBy,
                applyToSystem: false,
                displays: [],
                physicalTopology: nextConfig
            )
        }
        layoutToSync.applyToSystem = false
        unifiedLayout = layoutToSync
        identityStore.saveRuntimeProjectedLayout(layoutToSync)
        syncTopologyToRustBridge()
        if broadcastToPeer {
            sendSharedLayoutSync(layoutToSync)
        }
        notifyAudioPhysicalTopologyChanged()
    }

    func mergePhysicalTopologySuspect(suspectGroupId: UInt32, activeLocalPhysicalCount: Int) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let previousConfig = physicalTopology
        guard let next = PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: suspectGroupId,
            in: previousConfig,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        lastMergedPhysicalGroupId = PhysicalTopologyEngine.newlyMergedGroupId(
            before: previousConfig,
            after: next
        )
        commitPhysicalTopology(next)
        return true
    }

    @discardableResult
    func separatePhysicalTopologySuspect(suspectGroupId: UInt32, activeLocalPhysicalCount: Int = 0) -> Bool {
        guard suspectGroupId > 0 else { return false }
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        guard let next = PhysicalTopologyEngine.separateSuspectGroup(
            suspectGroupId: suspectGroupId,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        commitPhysicalTopology(next)
        return true
    }

    func mergePhysicalTopologyMonitors(monitorKeyA: String, monitorKeyB: String, activeLocalPhysicalCount: Int) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let previousConfig = physicalTopology
        guard let next = PhysicalTopologyEngine.mergeMonitors(
            monitorKeyA: monitorKeyA,
            monitorKeyB: monitorKeyB,
            in: previousConfig,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        lastMergedPhysicalGroupId = PhysicalTopologyEngine.newlyMergedGroupId(
            before: previousConfig,
            after: next
        )
        commitPhysicalTopology(next)
        return true
    }

    func splitPhysicalTopologyMonitor(monitorKey: String, activeLocalPhysicalCount: Int) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let splitGroupId = resolved.monitors.first(where: { $0.stableKey == monitorKey })?.groupId
        guard let next = PhysicalTopologyEngine.splitGroup(
            monitorKey: monitorKey,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        if let lastId = lastMergedPhysicalGroupId,
           splitGroupId == lastId || !next.mergedGroups.contains(where: { $0.groupId == lastId }) {
            lastMergedPhysicalGroupId = nil
        }
        commitPhysicalTopology(next)
        return true
    }

    func wirePhysicalTopologyPort(
        monitorKey: String,
        portId: String,
        targetHostUiId: UInt32,
        activeLocalPhysicalCount: Int
    ) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        guard let next = PhysicalTopologyEngine.wirePort(
            monitorKey: monitorKey,
            portId: portId,
            targetHostUiId: targetHostUiId,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        commitPhysicalTopology(next)
        return true
    }

    func setPhysicalTopologyPortLabel(
        monitorKey: String,
        portId: String,
        label: String,
        activeLocalPhysicalCount: Int
    ) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        guard let next = PhysicalTopologyEngine.setPortLabel(
            monitorKey: monitorKey,
            portId: portId,
            label: label,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        commitPhysicalTopology(next)
        return true
    }

    func addPhysicalTopologyManualPort(
        monitorKey: String,
        kindCode: UInt32,
        activeLocalPhysicalCount: Int
    ) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        guard let next = PhysicalTopologyEngine.addManualPort(
            monitorKey: monitorKey,
            kindCode: kindCode,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        commitPhysicalTopology(next)
        return true
    }

    func removePhysicalTopologyManualPort(
        monitorKey: String,
        portId: String,
        activeLocalPhysicalCount: Int
    ) -> Bool {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        guard let next = PhysicalTopologyEngine.removeManualPort(
            monitorKey: monitorKey,
            portId: portId,
            in: physicalTopology,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs()
        ) else {
            return false
        }
        commitPhysicalTopology(next)
        return true
    }

    func activatePhysicalTopologyPort(
        monitorKey: String,
        portId: String,
        activeLocalPhysicalCount: Int,
        manualMarkOnly: Bool = false
    ) -> PhysicalTopologyActivateOutcome {
        let resolved = resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
        let prevConfig = physicalTopology
        guard handoff.transaction == nil else { return .denied }
        // Only delegate to Windows proxy when Mac does NOT own a local online smart controller
        // for this monitor. If Mac is paired locally, always use Mac's own direct BLE/ADB engine (main behavior).
        if !manualMarkOnly {
            suppressOsLayoutPush(for: 6.0)
        }
        if !manualMarkOnly, let monitor = resolved.monitors.first(where: { $0.stableKey == monitorKey }) {
            let localKeys = monitor.endpointKeys.compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
                .filter { $0.hostId == localHostId }
                .map(\.displayKey)
            let localSmartReady = hasLocalOnlineSmartController?(localKeys) == true
            if !localSmartReady, let panel = remoteController(for: monitor), panel.online {
                guard let port = monitor.ports.first(where: { $0.portId == portId }),
                      port.canActivate, port.detected, let owner = port.hostId,
                      owner == localHostId || owner == connectedPeerHostId,
                      let source = panel.target(kind: port.kind, label: port.label, toWindows: owner != localHostId)
                else { return .denied }
                if owner == localHostId {
                    let hasLocalHandle = lastSystemDisplaysSnapshot.contains { disp in
                        localKeys.contains { disp.stableSettingsKey.caseInsensitiveCompare($0) == .orderedSame }
                    }
                    // If Apple Silicon DCP evicted this external display (not even in trackedDisabled)
                    // while the other external display is active, run Proxy Rebuild directly so
                    // HDMI dual-pipe lock is released and DP HPD is pulsed automatically.
                    if !hasLocalHandle,
                       rebuildOffer.ports[panel.key]?.contains(source) == true,
                       requestRebuildViaWindows(key: panel.key, source: source) {
                        return .applied
                    }
                }
                // Never call CGSConfigureDisplayEnabled(true) BEFORE hardware switches inputs:
                // waking a sleeping DP port before the monitor switches to DP causes macOS DCP to evict it.
                // Wake on incoming 0x11 or 0x19 .done after hardware confirmation instead.
                return requestHardwareInput(
                    key: panel.key,
                    source: source,
                    wakeLocalDisplayKeyOnDone: owner == localHostId ? localKeys.first : nil
                ) ? .applied : .denied
            }
        }
        if !manualMarkOnly,
           let targetMonitor = resolved.monitors.first(where: { $0.stableKey == monitorKey }),
           targetMonitor.hardwareSwitchKind == .none {
            return .switchUnavailable(needsSmartPairing: targetMonitor.needsSmartPairing)
        }
        guard let result = PhysicalTopologyEngine.activatePort(
            monitorKey: monitorKey,
            portId: portId,
            in: prevConfig,
            resolved: resolved,
            localHostId: identityStore.hostId,
            nowMs: canonicalNowMs(),
            manualAttributionOnly: manualMarkOnly
        ) else {
            return .denied
        }

        let groups = result.materializedGroup.map { [$0] } ?? []
        // 先提交并广播 0x11 SharedLayoutSync 唤醒对端、更新统一布局与音频归属，再执行硬件切源与 0x12 DDC 中继
        lastReconciledTopologyRevision = result.config.revision
        commitPhysicalTopology(result.config, broadcastToPeer: true)
        let outcome = onPhysicalTopologyActivePortChanged?(
            result.config,
            prevConfig,
            groups,
            result.targetStandaloneEndpointKey,
            true,
            manualMarkOnly
        ) ?? .applied
        if !manualMarkOnly && outcome == .applied {
            markPendingOsProjectionAfterConvergence()
            scheduleConvergedOsProjectionIfNeeded()
        }
        return outcome
    }

    func commitRollbackPhysicalTopology(_ rolledBack: PhysicalTopologyConfig) {
        lastReconciledTopologyRevision = rolledBack.revision
        commitPhysicalTopology(rolledBack, broadcastToPeer: true)
    }

    func syncActivePortForLocalSmartSwitch(
        localDisplayKeys: [String],
        sourceId: Int,
        localPortSourceId: Int?,
        peerPortSourceIds: [Int],
        supportedSourceIds: Set<Int>?
    ) {
        guard !localDisplayKeys.isEmpty, !physicalTopology.mergedGroups.isEmpty else { return }
        let loweredKeys = Set(localDisplayKeys.map { $0.lowercased() })
        let sourceIsLocal = (localPortSourceId != nil && localPortSourceId == sourceId)
        let sourceIsPeer = !sourceIsLocal
            && (peerPortSourceIds.contains(sourceId) || (localPortSourceId != nil && localPortSourceId != sourceId))

        var next = physicalTopology
        for idx in next.mergedGroups.indices {
            let group = next.mergedGroups[idx]
            let matchesGroup = group.endpointKeys.contains { raw in
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(raw),
                      parsed.hostId == localHostId else { return false }
                return loweredKeys.contains(parsed.displayKey.lowercased())
            }
            guard matchesGroup else { continue }

            var selected: PhysicalPortEntry?
            for port in group.ports {
                guard let hostId = port.hostId, !hostId.isEmpty else { continue }
                let portIsLocal = (hostId == localHostId)
                let resolved = PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                    portKind: port.kind,
                    label: port.label,
                    supportedSourceIds: supportedSourceIds,
                    localPortSourceId: localPortSourceId,
                    peerPortSourceIds: peerPortSourceIds,
                    targetIsLocal: portIsLocal
                )
                guard resolved?.sourceId == sourceId else { continue }
                if let existing = selected {
                    let existingLocal = (existing.hostId == localHostId)
                    if (sourceIsLocal && portIsLocal && !existingLocal)
                        || (sourceIsPeer && !portIsLocal && existingLocal) {
                        selected = port
                    } else {
                        selected = nil
                        break
                    }
                } else {
                    selected = port
                }
            }

            if let selected, selected.portId != group.activePortId {
                next.mergedGroups[idx].activePortId = selected.portId
                next.revision &+= 1
                next.updatedAtMs = max(canonicalNowMs(), physicalTopology.updatedAtMs + 1)
                next.originHostId = localHostId
                next.manualAttributionOnly = false
                lastReconciledTopologyRevision = next.revision
                commitPhysicalTopology(next, broadcastToPeer: true)
                markPendingOsProjectionAfterConvergence()
                scheduleConvergedOsProjectionIfNeeded()
            }
            break
        }
    }

    func noteManualLocalDisplayPowerChanged(displayKey: String, enabled: Bool) {
        guard !displayKey.isEmpty, !physicalTopology.mergedGroups.isEmpty else { return }
        guard let result = PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: identityStore.hostId,
            displayKey: displayKey,
            enabled: enabled,
            in: physicalTopology,
            localTopology: localTopology,
            peerTopology: peerTopology,
            nowMs: canonicalNowMs()
        ) else {
            return
        }
        lastReconciledTopologyRevision = result.config.revision
        commitPhysicalTopology(result.config, broadcastToPeer: true)
        if enabled {
            scheduleSoftReconnectCustodyPipeline()
        }
        AppLogger.shared.info(
            "PeerLink 同步手动屏幕电源切换至物理拓扑 activePortId (displayKey=\(displayKey), enabled=\(enabled), rev=\(result.config.revision))",
            category: .peer
        )
    }

    func sendCalibrationStateSync(_ payload: CalibrationStateSyncPayload) {
        if isConnected {
            _ = connection.sendControlJSON(msgType: .calibrationStateSync, value: payload)
        }
        if !payload.active && pendingOsProjectionAfterConvergence {
            DispatchQueue.main.async { [weak self] in
                self?.scheduleConvergedOsProjectionIfNeeded()
            }
        }
    }

    func sendCalibrationCursorSync(_ payload: CalibrationCursorSyncPayload) {
        guard isConnected, let box = calibrationCursorSyncBox else { return }
        let encoded = payload.encode()
        calibrationCursorSyncQueue.async {
            box.send(encoded)
        }
    }

    /// 将多屏布局严格过滤为仅本机 macOS 活跃屏幕，闭合跨机夹心缝隙并写入系统排列（默认 2500ms / 校准期 4000ms 防回环守卫）。
    @discardableResult
    func applyUnifiedLayoutToLocalSystem(
        _ layout: UnifiedWorkspaceLayout,
        configureOption: CGConfigureOption = .permanently,
        suppressWindowMs: Int64 = 2500,
        forceApplyEvenIfUnchanged: Bool = false
    ) -> [CalibrationOriginCompensation]? {
        let activeWorkspaceDisplays = lastSystemDisplaysSnapshot.filter { $0.isWorkspaceCalibratable && $0.isActive }
        guard activeWorkspaceDisplays.count >= 2 else { return nil }

        var localDisplaySizes: [String: CGSize] = [:]
        var displayByKey: [String: SystemDisplayInfo] = [:]
        for disp in activeWorkspaceDisplays {
            let w = disp.bounds.width > 0 ? disp.bounds.width : CGFloat(max(disp.width, 1))
            let h = disp.bounds.height > 0 ? disp.bounds.height : CGFloat(max(disp.height, 1))
            localDisplaySizes[disp.stableSettingsKey] = CGSize(width: w, height: h)
            displayByKey[disp.stableSettingsKey] = disp
        }

        let primaryKey = activeWorkspaceDisplays.first(where: \.isMain)?.stableSettingsKey
        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: layout,
            hostId: identityStore.hostId,
            localDisplaySizes: localDisplaySizes,
            primaryDisplayKey: primaryKey
        )
        guard projected.count >= 2 else { return nil }

        var originsToApply: [(displayId: CGDirectDisplayID, x: Int32, y: Int32)] = []
        var compensations: [CalibrationOriginCompensation] = []
        var anyDiffers = false
        for item in projected {
            guard let disp = displayByKey[item.displayKey] else { continue }
            let curX = Int(disp.bounds.origin.x.rounded())
            let curY = Int(disp.bounds.origin.y.rounded())
            if abs(curX - item.osX) > 1 || abs(curY - item.osY) > 1 {
                anyDiffers = true
            }
            originsToApply.append((displayId: disp.id, x: Int32(item.osX), y: Int32(item.osY)))
            let size = localDisplaySizes[item.displayKey] ?? CGSize(width: CGFloat(item.osW), height: CGFloat(item.osH))
            compensations.append(CalibrationOriginCompensation(
                displayId: disp.id,
                oldOrigin: disp.bounds.origin,
                newOrigin: CGPoint(x: CGFloat(item.osX), y: CGFloat(item.osY)),
                size: size
            ))
        }

        guard (anyDiffers || forceApplyEvenIfUnchanged), originsToApply.count >= 2 else { return nil }

        let activeWorkspaceDisplayKeys = Set(
            activeWorkspaceDisplays.compactMap { disp -> String? in
                let key = disp.stableSettingsKey
                return DisplayIdentityMapper.isInvalidDisplayKey(key) ? nil : key
            }
        )
        let projectedDisplayKeys = Set(
            projected.compactMap { item -> String? in
                guard let key = displayByKey[item.displayKey]?.stableSettingsKey,
                      !DisplayIdentityMapper.isInvalidDisplayKey(key) else {
                    return nil
                }
                return key
            }
        )
        let liveSandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: projectedDisplayKeys,
            localHostId: identityStore.hostId,
            canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
            currentLayout: layout,
            physicalTopology: physicalTopology
        )
        let guardDecision = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: projectedDisplayKeys,
            activeWorkspaceDisplayKeys: activeWorkspaceDisplayKeys,
            requestedPermanent: configureOption == .permanently,
            isSandwiched: liveSandwich.isSandwiched,
            allowSessionFallbackOnPartialSubset: forceApplyEvenIfUnchanged
        )
        let effectiveOption: CGConfigureOption
        switch guardDecision {
        case .skipPartialSubset(let missingKeys):
            AppLogger.shared.info(
                "[Peer] 护栏拦截局部子集原点写入: projected=\(projectedDisplayKeys.count)/physical=\(activeWorkspaceDisplayKeys.count) missing=\(missingKeys.sorted().joined(separator: ","))",
                category: .peer
            )
            return nil
        case .apply(let usePermanentOption, let downgradedReason):
            effectiveOption = usePermanentOption ? .permanently : .forSession
            if let downgradedReason {
                AppLogger.shared.info(
                    "[Peer] 原点写入配置域降级为 forSession: reason=\(downgradedReason) projected=\(projectedDisplayKeys.count)/physical=\(activeWorkspaceDisplayKeys.count)",
                    category: .peer
                )
            }
        }

        let targetSuppressUntil = PeerLayoutEngine.currentEpochMs() + max(suppressWindowMs, 2500)
        if targetSuppressUntil > suppressOsLayoutCallbackUntilMs {
            suppressOsLayoutCallbackUntilMs = targetSuppressUntil
        }
        let ok = onApplyLocalDisplayOrigins?(originsToApply, effectiveOption) ?? false
        return ok ? compensations : nil
    }

    // MARK: - 双向 DDC 接力请求与跨机亮度协同（0x12/0x13 & 0x16/0x17）

    func sendPeerDdcRelayRequest(
        pnpId: String,
        serialNumber: UInt32,
        targetDisplayKey: String = "",
        targetInputCode: UInt16,
        displayLabel: String
    ) -> String? {
        guard isConnected else {
            showRelayNotice("对端未连接", isError: true)
            return nil
        }
        let reqId = UUID().uuidString
        let req = DdcRelayRequest(
            requestId: reqId,
            pnpId: pnpId,
            serialNumber: serialNumber,
            targetDisplayKey: targetDisplayKey,
            vcpCode: DdcVcpCode.inputSource,
            targetInputCode: targetInputCode
        )
        let sent = connection.sendControlJSON(msgType: .ddcRelayRequest, value: req)
        if sent {
            let peerName = pairedPeer?.peerHostName ?? "对端"
            AppLogger.shared.info(
                "PeerLink 已向 \(peerName) 发送 DDC 切源接力: \(displayLabel) (\(pnpId)) -> 0x\(String(format: "%02X", targetInputCode)) (reqId=\(reqId))",
                category: .peer
            )
            showRelayNotice("已请求 \(peerName) 切换「\(displayLabel)」…", isError: false)
            return reqId
        } else {
            showRelayNotice("发送切换指令失败", isError: true)
            return nil
        }
    }

    @discardableResult
    func requestPeerDdcSwitch(
        pnpId: String,
        serialNumber: UInt32,
        targetDisplayKey: String = "",
        targetInputCode: UInt16,
        displayLabel: String
    ) -> Bool {
        sendPeerDdcRelayRequest(
            pnpId: pnpId,
            serialNumber: serialNumber,
            targetDisplayKey: targetDisplayKey,
            targetInputCode: targetInputCode,
            displayLabel: displayLabel
        ) != nil
    }

    func pullBackMonitorToLocalWithRequestId(_ match: PeerMatchedDdcMonitor) -> String? {
        guard let localCode = match.local.anchoredLocalVcp60, localCode != 0 else {
            showRelayNotice("未记录「\(match.local.displayName)」的本机输入口", isError: true)
            return nil
        }
        return sendPeerDdcRelayRequest(
            pnpId: match.local.pnpId,
            serialNumber: match.local.serialNumber,
            targetDisplayKey: match.peerDisplay.displayKey,
            targetInputCode: localCode,
            displayLabel: match.local.displayName
        )
    }

    @discardableResult
    func pullBackMonitorToLocal(_ match: PeerMatchedDdcMonitor) -> Bool {
        pullBackMonitorToLocalWithRequestId(match) != nil
    }

    @discardableResult
    func sendDisplayBrightnessStep(_ step: PeerDisplayBrightnessStep) -> Bool {
        guard isConnected else { return false }
        return connection.sendControlJSON(msgType: .displayBrightnessStep, value: step)
    }

    @discardableResult
    func sendDisplayBrightnessHud(_ hud: PeerDisplayBrightnessHud) -> Bool {
        guard isConnected else { return false }
        return connection.sendControlJSON(msgType: .displayBrightnessHud, value: hud)
    }

    // Independent of GPUI visibility. The Windows controller holds the recovery
    // lease, including during blackouts, app shutdown and connection changes.
    private func bindHandoff(_ peer: PeerHostTopology, generation: UInt64) {
        guard isConnected, peer.os == "windows", peer.supportsDisplayHandoff == true,
              pairedPeer?.peerHostId == peer.hostId,
              connection.isActiveControlSession(generation: generation, peerHostId: peer.hostId)
        else { resetHandoff(); return }
        guard handoff.generation != generation else {
            if peer.supportsRebuildProxy != true && handoff.rebuildStep != nil {
                _ = cancelHardwareInput(handoff.cancelId)
            }
            return
        }
        resetHandoff()
        handoff.reset(to: generation)
        _ = sendHandoff(HandoffFrame(kind: .list))
        // Windows may still be processing our Hello. Stop even on a valid
        // empty catalogue; retries never start or resume a hardware operation.
        handoffCatalogRetry = Task { @MainActor [weak self] in
            for delay in [500, 1500, 3000] {
                do { try await Task.sleep(nanoseconds: UInt64(delay) * 1_000_000) } catch { return }
                guard let self, !Task.isCancelled, self.handoff.generation == generation else { return }
                self.sendLocalTopologyWithCurrentTransport()
                _ = self.sendHandoff(HandoffFrame(kind: .list))
            }
        }
    }

    private func resetHandoff() {
        if handoff.transaction?.kind == .begin {
            // The Windows watchdog still owns release if the link was lost.
            suppressOsLayoutPush(for: 3.5, deferPartialTopologyBroadcast: true)
        }
        handoffCatalogRetry?.cancel()
        handoffCatalogRetry = nil
        proxyTask?.cancel()
        proxyTask = nil
        handoffPoll?.cancel()
        handoffPoll = nil
        handoffTimeout?.cancel()
        handoffTimeout = nil
        postSwitchRebuildCheckTask?.cancel()
        postSwitchRebuildCheckTask = nil
        pendingRemoteWakeDisplayKey = nil
        if handoff.generation != 0 { handoff.reset(to: 0) }
    }

    private func sendHandoff(_ frame: HandoffFrame) -> Bool {
        guard isConnected, let peer = pairedPeer?.peerHostId,
              connection.isActiveControlSession(generation: handoff.generation, peerHostId: peer) else { return false }
        return connection.sendControlJSON(msgType: .displayHandoff, value: frame,
                                          requiringGeneration: handoff.generation)
    }

    func remoteController(for monitor: ResolvedPhysicalMonitor) -> HandoffPanel? {
        guard !monitor.builtin, let peer = connectedPeerHostId, peer == pairedPeer?.peerHostId,
              connection.isActiveControlSession(generation: handoff.generation, peerHostId: peer) else { return nil }
        return HandoffPanel.matching(monitor.endpointKeys, hostId: peer, panels: handoff.panels)
    }

    var rebuildOffer: RebuildProxyOffer {
        let active = lastSystemDisplaysSnapshot.filter { $0.isActive && $0.isOnline }
        let outputs = active.filter(\.isSmartMonitor).map {
            HandoffFrame.Output(key: $0.displayUUID ?? "", transport: $0.transportFamily)
        }
        return rebuildOffer(for: .observation(id: "", active: outputs, builtin: active.contains(where: \.isBuiltin)))
    }

    private func rebuildOffer(for observation: HandoffFrame) -> RebuildProxyOffer {
        guard isConnected, let peer = pairedPeer?.peerHostId else {
            return .unavailable("请连接已配对的 Windows 电脑")
        }
        guard connection.isActiveControlSession(generation: handoffHelloGeneration, peerHostId: peer) else {
            return .unavailable("尚未收到 Windows 的控制信息，请稍后重试")
        }
        if let block = RebuildProxyOffer.sessionBlock(
            hello: peerTopology, generation: handoffHelloGeneration, windows: peer, session: handoff
        ) {
            return block
        }
        guard handoff.transaction == nil, !localRebuildBusy() else {
            return .unavailable("请等待当前显示操作完成", supported: true)
        }
        return .evaluate(state: observation, panels: handoff.panels, topology: physicalTopology,
                         mac: localHostId, windows: peer)
    }

    func requestRebuildViaWindows(key: UInt32, source: UInt32) -> Bool {
        let cached = rebuildOffer
        guard cached.ports[key]?.contains(source) == true,
              let target = handoff.panels.first(where: { $0.key == key }) else { return false }
        let id = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        let generation = handoff.generation
        let revision = physicalTopology.revision
        let fresh = rebuildOffer(for: DisplayTransportInspector.observeHandoff(id: id))
        guard fresh.holder == cached.holder,
              let proxy = RebuildProxyPlan(id: id, offer: fresh, target: target, source: source,
                                           snapshot: DisplayTransportInspector.captureSnapshot()),
              handoff.accept(proxy.request, generation: generation) else { return false }
        proxySubmitted = false
        startHandoffTimeout(id: id, generation: generation)
        proxyTask = Task { @MainActor [weak self] in
            let driver = proxy.driver { [weak self] command, acknowledgement in
                guard let self else { return false }
                return await self.proxyExchange(proxy.request, command, acknowledgement,
                                                generation: generation, revision: revision)
            }
            let result = await TopologyRebuildCoordinator.run(
                plan: proxy.plan, driver: driver, timing: .init(hdmiLeaseMs: 15_000))
            guard let self, !Task.isCancelled, self.handoff.generation == generation,
                  self.handoff.transaction?.id == id else { return }
            guard case .succeeded = result else {
                _ = self.cancelHardwareInput(self.handoff.cancelId)
                return
            }
            // Enumeration alone is insufficient. Windows must confirm fresh
            // telemetry for the expected two outputs, built-in and ADB input.
            _ = await self.proxyExchange(proxy.request, .finish, .done,
                                         generation: generation, revision: revision)
        }
        return true
    }

    private func proxyExchange(
        _ request: HandoffFrame, _ kind: HandoffFrame.Kind, _ ack: HandoffFrame.Kind,
        generation: UInt64, revision: UInt64
    ) async -> Bool {
        guard !Task.isCancelled, generation == handoff.generation,
              request.id == handoff.transaction?.id, handoff.cancelId != 0 else { return false }
        let command = kind == .rebuild ? request : HandoffFrame(kind: kind, id: request.id)
        guard revision == physicalTopology.revision, peerTopology?.supportsRebuildProxy == true,
              !localRebuildBusy(),
              (kind == .rebuild ? handoff.rebuildStep == .rebuild : handoff.accept(command, generation: generation)),
              sendHandoff(command) else {
            _ = cancelHardwareInput(handoff.cancelId)
            return false
        }
        if kind == .rebuild { proxySubmitted = true }
        // Final verification includes two bounded input reads and two fresh
        // telemetry windows. Windows also enforces a 34 s overall deadline.
        let deadline = ContinuousClock.now + .seconds(kind == .rebuild ? 11 : (kind == .finish ? 10 : 7))
        while !Task.isCancelled, generation == handoff.generation, request.id == handoff.transaction?.id {
            if handoff.rebuildStep == ack { return true }
            guard ContinuousClock.now < deadline, revision == physicalTopology.revision else {
                _ = cancelHardwareInput(handoff.cancelId)
                return false
            }
            do { try await Task.sleep(nanoseconds: 30_000_000) } catch { return false }
        }
        // A terminal reply, disconnect or explicit cancellation tears down
        // this task. Only HandoffSession may publish the terminal result.
        return false
    }

    func requestHardwareInput(
        key: UInt32,
        source: UInt32,
        wakeLocalDisplayKeyOnDone: String? = nil
    ) -> Bool {
        guard handoff.transaction == nil, !localRebuildBusy(),
              handoff.panels.contains(where: { $0.key == key && $0.online && $0.inputs.contains(source) })
        else { return false }
        suppressOsLayoutPush(for: 6.0)
        postSwitchRebuildCheckTask?.cancel()
        postSwitchRebuildCheckTask = nil
        let id = UUID().uuidString.replacingOccurrences(of: "-", with: "").lowercased()
        let frame = HandoffFrame(kind: .request, id: id, key: key, source: source)
        guard sendHandoff(frame), handoff.accept(frame, generation: handoff.generation) else { return false }
        if let wakeKey = wakeLocalDisplayKeyOnDone, !wakeKey.isEmpty {
            pendingRemoteWakeDisplayKey = (requestId: id, displayKey: wakeKey)
        } else {
            pendingRemoteWakeDisplayKey = nil
        }
        startHandoffTimeout(id: id, generation: handoff.generation)
        return true
    }

    func cancelHardwareInput(_ token: UInt32) -> Bool {
        guard token != 0, token == handoff.cancelId, let active = handoff.transaction else { return false }
        if handoff.rebuildStep == .rebuild && !proxySubmitted {
            // No remote lease exists yet, so there will be no rollback reply.
            receiveHandoff(HandoffFrame(kind: .failed, id: active.id), generation: handoff.generation)
            return true
        }
        let cancel = HandoffFrame(kind: .cancel, id: active.id)
        let sent = sendHandoff(cancel)
        if handoff.rebuildStep != nil {
            // The local coordinator must never advance after a failed ACK,
            // even if the transport cannot deliver cancellation to Windows.
            proxyTask?.cancel()
        } else if !sent { return false }
        return handoff.accept(cancel, generation: handoff.generation)
    }

    private func startHandoffTimeout(id: String, generation: UInt64) {
        handoffTimeout?.cancel()
        handoffTimeout = Task { @MainActor [weak self] in
            do { try await Task.sleep(nanoseconds: 45_000_000_000) } catch { return }
            guard let self, self.handoff.generation == generation, self.handoff.transaction?.id == id else { return }
            _ = self.sendHandoff(HandoffFrame(kind: .cancel, id: id))
            self.receiveHandoff(HandoffFrame(kind: .uncertain, id: id), generation: generation)
        }
    }

    private func receiveHandoff(_ frame: HandoffFrame, generation: UInt64) {
        guard isConnected, generation == handoff.generation, let peer = pairedPeer?.peerHostId,
              connection.isActiveControlSession(generation: generation, peerHostId: peer) else { return }
        if frame.kind == .begin && localRebuildBusy() {
            _ = sendHandoff(HandoffFrame(kind: .cancel, id: frame.id))
            return
        }
        let wasObserving = handoff.transaction?.kind == .begin
        guard handoff.accept(frame, generation: generation) else {
            if frame.kind == .begin && frame.id != handoff.transaction?.id {
                _ = sendHandoff(HandoffFrame(kind: .cancel, id: frame.id))
            } else if handoff.rebuildStep != nil && frame.id == handoff.transaction?.id {
                // An out-of-order acknowledgment for our active lease must
                // not allow a later operation to continue.
                _ = cancelHardwareInput(handoff.cancelId)
            }
            return
        }
        if frame.kind == .catalog {
            handoffCatalogRetry?.cancel()
            handoffCatalogRetry = nil
            return
        }
        guard let id = frame.id else { return }
        switch frame.kind {
        case .held, .awake, .pulsed, .released: return // keep reporting fresh scanouts
        default: break
        }
        handoffPoll?.cancel()
        handoffTimeout?.cancel()
        guard frame.kind == .begin else {
            proxyTask?.cancel()
            proxyTask = nil
            if let pendingWake = pendingRemoteWakeDisplayKey, pendingWake.requestId == id {
                pendingRemoteWakeDisplayKey = nil
                if frame.kind == .done {
                    onWakeLocalDisplayForRemoteSwitch?(pendingWake.displayKey)
                }
            }
            if wasObserving {
                // Reuse the wake gate to replay the latest snapshot without
                // treating mode changes as a user editing the spatial layout.
                suppressOsLayoutPush(for: 1.5, deferPartialTopologyBroadcast: true)
            } else if pendingOsProjectionAfterConvergence {
                scheduleConvergedOsProjectionIfNeeded()
            }
            _ = sendHandoff(HandoffFrame(kind: .list))
            return
        }
        startHandoffTimeout(id: id, generation: generation)
        handoffPoll = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                let state = await Task.detached(priority: .userInitiated) {
                    DisplayTransportInspector.observeHandoff(id: id)
                }.value
                guard let self, !Task.isCancelled, self.handoff.generation == generation,
                      self.handoff.transaction?.id == id, self.sendHandoff(state) else { return }
                do { try await Task.sleep(nanoseconds: 200_000_000) } catch { return }
            }
        }
    }

    func participatesInDisplayIdentify(_ monitor: ResolvedPhysicalMonitor) -> Bool {
        DisplayIdentifyRouting.participates(monitor, hostId: identityStore.hostId)
    }

    private var displayIdentifyPeer: PeerHostTopology? {
        guard isConnected, let peer = peerTopology, pairedPeer?.peerHostId == peer.hostId,
              peer.supportsDisplayIdentify == true,
              connection.isActiveControlSession(generation: displayIdentifyGeneration, peerHostId: peer.hostId)
        else { return nil }
        return peer
    }

    /// Numbers queued on this connection, not a claim that the peer rendered them.
    func sendDisplayIdentify(_ targets: [(monitor: ResolvedPhysicalMonitor, number: Int, name: String)]) -> Set<Int> {
        guard !targets.isEmpty, let peer = displayIdentifyPeer,
              let request = DisplayIdentifyRouting.outgoing(targets, senderHostId: identityStore.hostId, receiver: peer),
              connection.sendControlJSON(msgType: .displayIdentify, value: request, requiringGeneration: displayIdentifyGeneration)
        else { return [] }
        return Set(request.targets.map(\.number))
    }

    private func handleIncomingDisplayIdentify(_ request: PeerDisplayIdentifyRequest, generation: UInt64) {
        guard generation == displayIdentifyGeneration, let peer = displayIdentifyPeer,
              let local = localTopology, local.hostId == identityStore.hostId else { return }
        let targets = DisplayIdentifyRouting.incoming(
            request, senderHostId: peer.hostId, receiver: local,
            resolved: buildPhysicalTopology(activeLocalPhysicalCount: local.activeDisplayCount)
        )
        if !targets.isEmpty { onIncomingDisplayIdentify?(targets) }
    }

    // MARK: - 内部回调接线

    private func wireCallbacks() {
        discovery.onDiscoveredHostsChanged = { [weak self] hosts in
            Task { @MainActor [weak self] in
                self?.handleDiscoveredHostsChanged(hosts)
            }
        }

        discovery.onEndpointSwitched = { [weak self] hostId, endpoint in
            Task { @MainActor [weak self] in
                self?.handleEndpointSwitched(hostId: hostId, endpoint: endpoint)
            }
        }

        discovery.onScanningChanged = { [weak self] scanning in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isScanning = scanning
                self.reconcileDiscoveryBeaconPolicy()
            }
        }

        connection.onProbeReceived = { [weak self] probe, remoteIP in
            self?.discovery.recordDiscoveredHost(
                hostId: probe.hostId,
                hostName: probe.hostName,
                os: probe.os,
                ip: remoteIP,
                ctrlPort: probe.ctrlPort,
                bulkPort: probe.bulkPort
            )
        }

        connection.onPendingTrustRequestChanged = { [weak self] request in
            Task { @MainActor [weak self] in
                self?.handlePendingTrustRequestChanged(request)
            }
        }

        connection.onClockSample = { [weak self] t1, t2, t3, peerHostId in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let bias = self.clockCalibrator.recordSample(
                    localSendTsMs: t1,
                    peerTsMs: t2,
                    localRecvTsMs: t3,
                    localHostId: self.identityStore.hostId,
                    peerHostId: peerHostId
                )
                self.identityStore.saveClockBiasMs(bias)
            }
        }

        connection.onControlRttSample = { [weak self] rttMs in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.rttTracker.record(rttMs: rttMs)
                self.recomputeLinkDiagnostics()
            }
        }

        connection.onClockSyncUpdated = { [weak self] clockSnap, symV2 in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let now = ProcessInfo.processInfo.systemUptime
                let capabilityChanged = (self.linkDiagnostics.peerSupportsSymmetricV2 != symV2)
                let syncStateChanged = (self.linkDiagnostics.clockSyncSynchronized != clockSnap.isSynchronized)
                if capabilityChanged || syncStateChanged || (now - self.lastClockDiagRefreshUptime) >= 1.0 {
                    self.lastClockDiagRefreshUptime = now
                    self.recomputeLinkDiagnostics()
                }
            }
        }

        connection.onPeerUnpaired = { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                AppLogger.shared.info("PeerLink 收到对端解除连接通知 (0x03)，已清除本机信任记录", category: .peer)
                self.clearLocalPairedState()
            }
        }

        // Session changes and Hello frames must reach the main queue in wire order.
        connection.onStatusChanged = { [weak self] status in
            DispatchQueue.main.async { [weak self] in
                self?.handleConnectionStatusChanged(status)
            }
        }

        connection.onPaired = { [weak self] record in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.pairedPeer = record
                self.connectionError = nil
                self.onSessionAuthenticated()
            }
        }

        connection.onControlDisconnected = { [weak self] remoteIP, reason in
            Task { @MainActor [weak self] in
                guard let self else { return }
                AppLogger.shared.info("PeerLink Control 断开 (\(remoteIP)): \(reason ?? "unknown")", category: .peer)
                if let peerId = self.pairedPeer?.peerHostId {
                    self.discovery.markEndpointFailed(hostId: peerId, ip: remoteIP)
                    self.attemptImmediateFallbackReconnect(excludingBareIP: remoteIP)
                }
            }
        }

        connection.registerSessionControlHandler(for: .topologyHello) { [weak self] _, payload, generation in
            guard generation != 0, let topo = try? JSONDecoder().decode(PeerHostTopology.self, from: payload) else { return }
            DispatchQueue.main.async { [weak self] in
                guard let self, generation == self.connection.activeControlSessionGeneration else { return }
                self.handoffHelloGeneration = generation
                self.displayIdentifyGeneration = topo.supportsDisplayIdentify == true ? generation : 0
                self.handleIncomingTopology(topo)
                self.bindHandoff(topo, generation: generation)
            }
        }

        connection.registerSessionControlHandler(for: .displayHandoff) { [weak self] header, payload, generation in
            guard header.flags == 0, header.streamId == 0, let frame = HandoffFrame.decodeIncoming(payload) else { return }
            DispatchQueue.main.async { [weak self] in self?.receiveHandoff(frame, generation: generation) }
        }
        connection.registerSessionControlHandler(for: .displayIdentify) { [weak self] header, payload, generation in
            guard header.flags == 0, header.streamId == 0, let request = PeerDisplayIdentifyRequest.decode(payload) else { return }
            DispatchQueue.main.async { [weak self] in
                self?.handleIncomingDisplayIdentify(request, generation: generation)
            }
        }

        connection.registerControlHandler(for: .sharedLayoutSync) { [weak self] _, payload in
            guard let layout = try? JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.handleIncomingUnifiedLayout(layout)
            }
        }

        connection.registerControlHandler(for: .ddcRelayRequest) { [weak self] _, payload in
            guard let req = try? JSONDecoder().decode(DdcRelayRequest.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.handleIncomingDdcRelayRequest(req)
            }
        }

        connection.registerControlHandler(for: .ddcRelayAck) { [weak self] _, payload in
            guard let ack = try? JSONDecoder().decode(DdcRelayAck.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.handleIncomingDdcRelayAck(ack)
            }
        }

        connection.registerControlHandler(for: .calibrationStateSync) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(CalibrationStateSyncPayload.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.onIncomingCalibrationStateSync?(decoded)
                if !decoded.active && self.pendingOsProjectionAfterConvergence {
                    self.scheduleConvergedOsProjectionIfNeeded()
                }
            }
        }

        connection.registerControlHandler(for: .calibrationCursorSync) { [weak self] _, payload in
            guard let decoded = try? CalibrationCursorSyncPayload.decode(payload) else { return }
            Task { @MainActor [weak self] in
                self?.onIncomingCalibrationCursorSync?(decoded)
            }
        }

        connection.registerControlHandler(for: .displayBrightnessStep) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(PeerDisplayBrightnessStep.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.onIncomingDisplayBrightnessStep?(decoded)
            }
        }

        connection.registerControlHandler(for: .displayBrightnessHud) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(PeerDisplayBrightnessHud.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.onIncomingDisplayBrightnessHud?(decoded)
            }
        }

        let audioControlTypes: [PeerMessageType] = [
            .audioSessionHello,
            .audioCatalogSync,
            .audioMixerStateSync,
            .audioTileMutation,
            .audioGlobalVolumeStep,
            .audioStreamSubscription,
            .audioDiagnosticStats,
        ]
        for audioMsgType in audioControlTypes {
            connection.registerControlHandler(for: audioMsgType) { [weak self] _, payload in
                Task { @MainActor [weak self] in
                    self?.onIncomingAudioControlMessage?(audioMsgType, payload)
                }
            }
        }
    }

    private func handlePendingTrustRequestChanged(_ request: PendingTrustRequest?) {
        pendingTrustRequest = request
        guard let request else {
            trustPromptPanel.dismiss()
            return
        }
        // 若协同设置页未处于前台可见状态，且允许展示交互浮窗，弹出极简非阻塞置顶审批浮窗，避免用户错过请求
        let interactiveAllowed = shouldPresentInteractivePanelsProvider?() ?? true
        let synergySettingsFrontmost = isSynergyPageVisibleProvider?() ?? false
        if interactiveAllowed && !synergySettingsFrontmost {
            trustPromptPanel.show(
                request: request,
                onApprove: { [weak self] in self?.approvePendingTrustRequest() },
                onReject: { [weak self] in self?.rejectPendingTrustRequest() }
            )
        }
    }

    private func handleConnectionStatusChanged(_ status: PeerLinkStatus) {
        let wasConnected = isConnected
        linkStatus = status
        pairedPeer = identityStore.pairedPeer

        let currentRemoteIP = connection.activeControlRemoteIP
        let currentLocalIface = connection.activeControlLocalInterface
        let currentDialTarget = connection.activeControlDialTarget
        let currentControlGen = connection.activeControlSessionGeneration
        let controlSessionReplaced = isConnected && wasConnected && currentControlGen != 0
            && currentControlGen != lastConnectedControlGeneration
        if isConnected != wasConnected || controlSessionReplaced {
            lastClipboardClockRequest = nil
            lastSentMouseTopology = nil
            selectMouseSpeedPeer(pairedPeer?.peerHostId ?? "")
            if var peer = peerTopology,
               !(isConnected && lastRawMouseSpeedHelloGeneration == currentControlGen && currentControlGen != 0) {
                if peer.rawUnscaledMouseDeltaSupported || peer.systemMouseSpeedScale != nil || peer.crossMouseSpeed != nil {
                    peer.rawUnscaledMouseDeltaSupported = false
                    peer.systemMouseSpeedScale = nil
                    peer.crossMouseSpeed = nil
                    peerTopology = peer
                }
            }
            onClipboardSessionChanged?(isConnected)
        }

        if isConnected && !wasConnected {
            lastConnectedRemoteIP = currentRemoteIP
            lastConnectedLocalInterface = currentLocalIface
            lastConnectedDialTarget = currentDialTarget
            lastConnectedControlGeneration = currentControlGen
            peerReportedTransport = .unknown
            peerReportedLinkLocal = false
            lastSentTransportKey = nil
            if let peerId = pairedPeer?.peerHostId {
                clockCalibrator.updateBias(localHostId: identityStore.hostId, peerHostId: peerId)
            }
            rttTracker.reset()
            lastLoggedAdvisoryTag = ""
            recomputeLinkDiagnostics()
            onSessionAuthenticated()
            refreshLinkDiagnostics()
            startLinkDiagTimer()
        } else if isConnected && wasConnected {
            // 1) 对端重启并快速重连导致 Control TCP 会话被原地静默替换（connected 始终为 true）：
            //    必须重新发送拓扑/布局并触发完整音频 0x40 握手，杜绝新对端陷入 peers=0 半开状态。
            if controlSessionReplaced {
                lastConnectedControlGeneration = currentControlGen
                lastConnectedRemoteIP = currentRemoteIP
                lastConnectedLocalInterface = currentLocalIface
                lastConnectedDialTarget = currentDialTarget
                peerReportedTransport = .unknown
                peerReportedLinkLocal = false
                lastSentTransportKey = nil
                rttTracker.reset()
                lastLoggedAdvisoryTag = ""
                recomputeLinkDiagnostics()
                onSessionAuthenticated()
                refreshLinkDiagnostics()
            } else if currentRemoteIP != lastConnectedRemoteIP
                || currentLocalIface != lastConnectedLocalInterface
                || currentDialTarget != lastConnectedDialTarget {
                // 2) 同会话或无缝链路切换（如 Wi-Fi 升轨到有线直连）时立即刷新诊断、补发最新 localTransport 并热更新音频 UDP 目标
                lastConnectedRemoteIP = currentRemoteIP
                lastConnectedLocalInterface = currentLocalIface
                lastConnectedDialTarget = currentDialTarget
                peerReportedTransport = .unknown
                peerReportedLinkLocal = false
                lastSentTransportKey = nil
                rttTracker.reset()
                lastLoggedAdvisoryTag = ""
                recomputeLinkDiagnostics()
                sendLocalTopologyWithCurrentTransport()
                refreshLinkDiagnostics()
                onAudioPeerEndpointChanged?()
            }
        } else if !isConnected {
            lastConnectedRemoteIP = nil
            lastConnectedLocalInterface = nil
            lastConnectedDialTarget = nil
            lastConnectedControlGeneration = 0
            peerReportedTransport = .unknown
            peerReportedLinkLocal = false
            lastSentTransportKey = nil
            rttTracker.reset()
            lastLoggedAdvisoryTag = ""
            linkDiagTimer?.invalidate()
            linkDiagTimer = nil
            recomputeLinkDiagnostics()
        }
        if !isConnected || handoff.generation != currentControlGen { resetHandoff() }
        // The authenticated Hello may reach the main queue before the
        // connection status callback. Never reuse a prior socket's Hello.
        if isConnected, handoffHelloGeneration == currentControlGen, let peer = peerTopology {
            bindHandoff(peer, generation: currentControlGen)
        }
        if isConnected != wasConnected || controlSessionReplaced {
            reconcileAutoReconnectTimer(resetBackoff: true)
            syncPeerAndTelemetryToRustBridge()
            onPeerTopologyOrLinkChanged?()
            onAudioPeerLinkStateChanged?(isConnected)
        }
    }

    // MARK: - Phase 3 RustSynergyBridge 拓扑 / 对端 / RTT 同步

    func wireSynergyBridge(_ bridge: RustSynergyBridge?) {
        synergyBridge = bridge
        lastRegisteredRustPeerHostId = nil
        syncPeerAndTelemetryToRustBridge()
        syncTopologyToRustBridge()
    }

    private func syncPeerAndTelemetryToRustBridge() {
        guard let bridge = synergyBridge else { return }
        if isConnected, let peerId = connectedPeerHostId, !peerId.isEmpty {
            if lastRegisteredRustPeerHostId != peerId {
                if let prev = lastRegisteredRustPeerHostId {
                    bridge.unregisterPeer(hostId: prev)
                }
                let osTag = connectedPeerOs ?? "windows"
                bridge.registerPeer(hostId: peerId, osKind: KvmHostOsKind.from(osTag: osTag))
                lastRegisteredRustPeerHostId = peerId
            }
            if linkDiagnostics.rttStats.sampleCount > 0 {
                let rttMs = max(0, linkDiagnostics.rttStats.latestMs)
                let rttUs = UInt32(min(rttMs * 1_000, Int(UInt32.max)))
                bridge.updatePeerRtt(
                    hostId: peerId,
                    rttUs: rttUs,
                    wired: linkDiagnostics.transport == .wired,
                    lossPermille: 0
                )
            }
        } else if let prev = lastRegisteredRustPeerHostId {
            bridge.unregisterPeer(hostId: prev)
            lastRegisteredRustPeerHostId = nil
        }
    }

    func syncTopologyToRustBridge() {
        guard let bridge = synergyBridge, let layout = unifiedLayout, !layout.displays.isEmpty else {
            return
        }
        var descriptorByKey: [String: PeerDisplayDescriptor] = [:]
        if let localTopo = localTopology {
            for d in localTopo.displays {
                descriptorByKey["\(localTopo.hostId)#\(d.displayKey)"] = d
            }
        }
        if let peerTopo = peerTopology {
            for d in peerTopo.displays {
                descriptorByKey["\(peerTopo.hostId)#\(d.displayKey)"] = d
            }
        }
        let nodes: [RustUnifiedDisplayNode] = layout.displays.compactMap { p in
            let desc = descriptorByKey["\(p.hostId)#\(p.displayKey)"]
            let pnpBytes = Array((desc?.pnpId ?? "UNK").uppercased().utf8.prefix(3))
            let paddedPnp = pnpBytes.count == 3 ? pnpBytes : [0x55, 0x4E, 0x4B]
            let bounds = RustRectF64(
                x: desc?.boundsX ?? 0.0,
                y: desc?.boundsY ?? 0.0,
                width: desc?.boundsW ?? Double(max(desc?.pixelWidth ?? 1920, 1)),
                height: desc?.boundsH ?? Double(max(desc?.pixelHeight ?? 1080, 1))
            )
            let wMm = p.widthMm > 0 ? p.widthMm : (desc?.orientedWidthMm ?? 600.0)
            let hMm = p.heightMm > 0 ? p.heightMm : (desc?.orientedHeightMm ?? 340.0)
            guard wMm > 0, hMm > 0 else { return nil }
            return RustUnifiedDisplayNode(
                hostId: p.hostId,
                displayKey: p.displayKey,
                edidPnpId: paddedPnp,
                edidSerial: desc?.serialNumber ?? 0,
                widthMm: wMm,
                heightMm: hMm,
                xMm: p.xMm,
                yMm: p.yMm,
                boundsOs: bounds,
                pixelWidth: UInt32(max(desc?.pixelWidth ?? 0, 0)),
                pixelHeight: UInt32(max(desc?.pixelHeight ?? 0, 0)),
                rotationDeg: UInt16(max(desc?.rotationDegrees ?? 0, 0)),
                anchoredVcp60: desc?.anchoredVcp60,
                isActive: desc?.isActive ?? true
            )
        }
        guard !nodes.isEmpty else { return }
        let rustLayout = RustUnifiedWorkspaceLayout(
            layoutRevision: UInt64(max(layout.updatedAtMs, 1)),
            originHostId: layout.updatedByHostId.isEmpty ? localHostId : layout.updatedByHostId,
            updatedAtMs: layout.updatedAtMs,
            nodes: nodes
        )
        _ = bridge.applyTopology(layout: rustLayout, mergeLww: false)
    }

    func refreshLinkDiagnostics() {
        wifiProbeQueue.async { [weak self] in
            let wifi = PeerLinkSystemProbe.probeWifiSnapshot()
            let region = PeerLinkSystemProbe.currentRegionCode()
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.lastWifiSnapshot = wifi
                if let region, !region.isEmpty {
                    self.lastRegionCode = region
                }
                self.recomputeLinkDiagnostics()
            }
        }
    }

    func diagnosticSummary(kvmStateLabel: String = "locked") -> String {
        let statusLabel: String
        switch linkStatus {
        case .unpaired:
            statusLabel = "unpaired"
        case .disconnected:
            statusLabel = "disconnected"
        case .connecting(let ip):
            statusLabel = "connecting(\(ip))"
        case .connected(_, let ip, let bulkReady):
            statusLabel = "connected(\(ip),bulk=\(bulkReady))"
        }
        return linkDiagnostics.formattedSummary(statusLabel: statusLabel, kvmStateLabel: kvmStateLabel)
    }

    private func startLinkDiagTimer() {
        linkDiagTimer?.invalidate()
        let timer = Timer(timeInterval: 15.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isConnected else { return }
                self.refreshLinkDiagnostics()
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        linkDiagTimer = timer
    }

    private func recomputeLinkDiagnostics() {
        let activeIface = isConnected ? connection.activeControlLocalInterface : nil
        let localIP = isConnected ? connection.activeControlLocalIP : nil
        let remoteIP = isConnected ? connection.activeControlRemoteIP : nil
        let syncTransportHint = isConnected ? PeerLinkSystemProbe.interfaceTransportKind(forBSDName: activeIface) : nil
        let transport: PeerTransportKind
        if isConnected {
            transport = PeerLinkDiagnosticsEvaluator.resolveTransportKind(
                localInterfaceName: activeIface,
                wifiInterfaceName: lastWifiSnapshot?.interfaceName,
                remoteIP: remoteIP,
                localInterfaceTransportHint: syncTransportHint
            )
        } else {
            transport = .unknown
        }

        let isLinkLocal = isConnected && (
            PeerLinkDiagnosticsEvaluator.isLinkLocalAddress(localIP)
                || PeerLinkDiagnosticsEvaluator.isLinkLocalAddress(remoteIP)
                || connection.activeControlIsLinkLocal
        )
        let peerTransport: PeerTransportKind = isConnected ? peerReportedTransport : .unknown
        let peerLinkLocal: Bool = isConnected ? peerReportedLinkLocal : false

        let advisory: PeerLinkAdvisory
        if isConnected {
            advisory = PeerLinkDiagnosticsEvaluator.evaluate(
                transport: transport,
                wifi: lastWifiSnapshot,
                rtt: rttTracker,
                fallbackRegionCode: lastRegionCode
            )
        } else {
            advisory = .none
        }

        let clockSnap = connection.clockSyncSnapshot
        let symV2 = connection.peerSupportsSymmetricV2

        let report = PeerLinkDiagnosticReport(
            transport: transport,
            activeInterfaceName: activeIface,
            localIP: localIP,
            remoteIP: remoteIP,
            isLinkLocal: isLinkLocal,
            peerTransport: peerTransport,
            peerLinkLocal: peerLinkLocal,
            wifi: lastWifiSnapshot,
            rttSummary: rttTracker.diagnosticSummary,
            rttStats: rttTracker.stats,
            advisory: advisory,
            peerSupportsSymmetricV2: symV2,
            clockSyncSynchronized: clockSnap.isSynchronized,
            clockSyncMinRttUs: clockSnap.isSynchronized ? clockSnap.minRttUs : nil,
            clockSyncEpsilonUs: clockSnap.epsilonUs
        )
        let previous = linkDiagnostics
        let previousTransport = previous.transport
        if report != previous {
            linkDiagnostics = report
            syncPeerAndTelemetryToRustBridge()
            onLinkDiagnosticsUpdated?(report)
            if linkDiagnosticsUiChangeGate.shouldNotifyUi(
                previous: previous,
                current: report,
                isDiagnosticsUiVisible: isLinkDiagnosticsUiVisibleProvider?() ?? false,
                nowUptime: ProcessInfo.processInfo.systemUptime
            ) {
                objectWillChange.send()
            }
            if isConnected && report.transport != previousTransport
                && (previousTransport == .wired || report.transport == .wired) {
                onAudioPeerEndpointChanged?()
            }
        }

        // 若本机自身传输介质或 Link-Local 状态在建连后发生真实变化，补发一次 TopologyHello 同步给对端（避免循环）
        if isConnected {
            let currentTransportKey = "\(transport.rawValue)|\(isLinkLocal)"
            if lastSentTransportKey != nil && lastSentTransportKey != currentTransportKey {
                sendLocalTopologyWithCurrentTransport()
            }
        }

        if isConnected && advisory.isWarning && advisory.diagnosticTag != lastLoggedAdvisoryTag {
            lastLoggedAdvisoryTag = advisory.diagnosticTag
            AppLogger.shared.warning(
                "PeerLink 控制链路抖动提示: \(advisory.title)（\(advisory.suggestion)）[\(report.formattedSummary(statusLabel: "connected", kvmStateLabel: "symmetric"))]",
                category: .peer
            )
        } else if !advisory.isWarning {
            lastLoggedAdvisoryTag = ""
        }
    }

    private func buildLocalAdvertisedEndpoints() -> [PeerAdvertisedEndpoint] {
        let ctrlPort = Int(connection.boundCtrlPort > 0 ? connection.boundCtrlPort : PeerWireConstants.controlPort)
        let bulkPort = Int(connection.boundBulkPort > 0 ? connection.boundBulkPort : PeerWireConstants.bulkPort)
        let raw = LanScanner.activePhysicalInterfaceEndpoints()
        var result: [PeerAdvertisedEndpoint] = []
        var seenIPs = Set<String>()
        result.reserveCapacity(raw.count)
        for ep in raw {
            guard seenIPs.insert(ep.ip).inserted else { continue }
            result.append(PeerAdvertisedEndpoint(
                ip: ep.ip,
                family: ep.family,
                transport: ep.isWired ? "wired" : "wifi",
                isLinkLocal: ep.isLinkLocal,
                ctrlPort: ctrlPort,
                bulkPort: bulkPort
            ))
        }
        return result
    }

    func selectMouseSpeedPeer(_ peerId: String) {
        let normalized = peerId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard normalized != crossMouseSpeedPeerId else { return }
        flushPendingMouseSpeedPersistence()
        crossMouseSpeedPeerId = normalized
        let loaded = Config.loadCrossMouseSpeed(
            localHostId: identityStore.hostId,
            peerHostId: normalized
        )
        if crossMouseSpeed != loaded {
            crossMouseSpeed = loaded
        }
        onCrossMouseSpeedChanged?(loaded)
    }

    func flushPendingMouseSpeedPersistence() {
        pendingMouseSpeedSaveWorkItem?.cancel()
        pendingMouseSpeedSaveWorkItem = nil
        let targetPeer = pendingMouseSpeedSavePeerId ?? crossMouseSpeedPeerId
        pendingMouseSpeedSavePeerId = nil
        guard !targetPeer.isEmpty, targetPeer == crossMouseSpeedPeerId, crossMouseSpeed.isValid else {
            return
        }
        Config.saveCrossMouseSpeed(
            crossMouseSpeed,
            localHostId: identityStore.hostId,
            peerHostId: targetPeer
        )
    }

    private func scheduleMouseSpeedPersistence() {
        pendingMouseSpeedSaveWorkItem?.cancel()
        let peerId = crossMouseSpeedPeerId
        let speed = crossMouseSpeed
        let localId = identityStore.hostId
        pendingMouseSpeedSavePeerId = peerId
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingMouseSpeedSaveWorkItem = nil
            self.pendingMouseSpeedSavePeerId = nil
            guard !peerId.isEmpty, speed.isValid else { return }
            Config.saveCrossMouseSpeed(speed, localHostId: localId, peerHostId: peerId)
        }
        pendingMouseSpeedSaveWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(250), execute: work)
    }

    private func publishMouseSpeedOnly() {
        guard isConnected,
              let peerId = pairedPeer?.peerHostId, !peerId.isEmpty,
              crossMouseSpeedPeerId == peerId else {
            return
        }
        guard var topo = lastSentMouseTopology else {
            sendLocalTopologyWithCurrentTransport()
            return
        }
        topo.rawUnscaledMouseDeltaSupported = true
        topo.systemMouseSpeedScale = KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
        topo.crossMouseSpeed = crossMouseSpeed.isValid ? crossMouseSpeed : nil
        topo.clipboardClock = nil
        topo.clipboardClockRequest = nil
        topo.clipboardClockReply = nil
        _ = connection.sendControlJSON(msgType: .topologyHello, value: topo)
        lastSentMouseTopology = topo
    }

    /// 供 GPUI 滑条修改跨屏鼠标速度倍率（严格遵循 `SYMMETRIC_KVM_SPEC.md` §5.2.1）：
    /// 仅在已连接、对端本次连接声明 `rawUnscaledMouseDeltaSupported` 且 KVM 跨屏开启时允许修改。
    func updateCrossMouseSpeedFromUI(percent: Int, kvmCrossingActive: Bool) -> Bool {
        guard (CrossMouseSpeed.minPercent...CrossMouseSpeed.maxPercent).contains(percent),
              isPeerRawUnscaledMouseDeltaSupported,
              kvmCrossingActive,
              let peerId = pairedPeer?.peerHostId, !peerId.isEmpty else {
            return false
        }
        selectMouseSpeedPeer(peerId)
        if percent == crossMouseSpeed.percent {
            return true
        }
        let localId = identityStore.hostId
        let stamp = clockCalibrator.canonicalNowMs(
            localEpochMs: PeerLayoutEngine.currentEpochMs(),
            currentLayoutUpdatedAtMs: crossMouseSpeed.updatedAtMs
        )
        let next = CrossMouseSpeed(percent: percent, updatedAtMs: stamp, updatedBy: localId)
        guard next.shouldReplace(crossMouseSpeed, localHostId: localId, peerHostId: peerId) else {
            return false
        }
        crossMouseSpeed = next
        onCrossMouseSpeedChanged?(next)
        publishMouseSpeedOnly()
        scheduleMouseSpeedPersistence()
        return true
    }

    func requestClipboardClock(_ request: UInt64) {
        sendLocalTopologyWithCurrentTransport(clipboardClockRequest: request)
    }

    private func sendLocalTopologyWithCurrentTransport(
        clipboardClockRequest: UInt64? = nil,
        clipboardClockReply: UInt64? = nil
    ) {
        guard let current = localTopology else { return }
        let transportStr = isConnected ? linkDiagnostics.transport.rawValue : nil
        let linkLocalFlag = isConnected ? linkDiagnostics.isLinkLocal : nil
        let endpoints = buildLocalAdvertisedEndpoints()
        let currentMouseSpeedScale = KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
        let updated = PeerHostTopology(
            hostId: current.hostId,
            hostName: current.hostName,
            os: current.os,
            activeDisplayCount: current.activeDisplayCount,
            displays: current.displays,
            localTransport: transportStr,
            localLinkLocal: linkLocalFlag,
            advertisedEndpoints: endpoints,
            smartPortClaims: current.smartPortClaims,
            rawUnscaledMouseDeltaSupported: true,
            systemMouseSpeedScale: currentMouseSpeedScale
        )
        if updated != localTopology {
            localTopology = updated
        }
        if isConnected {
            if let peerId = pairedPeer?.peerHostId, !peerId.isEmpty {
                selectMouseSpeedPeer(peerId)
            }
            var hello = updated
            hello.supportsDisplayIdentify = true
            hello.supportsDisplayHandoff = true
            hello.supportsRebuildProxy = true
            hello.rawUnscaledMouseDeltaSupported = true
            hello.systemMouseSpeedScale = currentMouseSpeedScale
            if let peerId = pairedPeer?.peerHostId,
               !peerId.isEmpty,
               crossMouseSpeedPeerId == peerId,
               crossMouseSpeed.isValid {
                hello.crossMouseSpeed = crossMouseSpeed
            } else {
                hello.crossMouseSpeed = nil
            }
            hello.clipboardClock = clipboardClockProvider?()
            hello.clipboardClockRequest = clipboardClockRequest
            hello.clipboardClockReply = clipboardClockReply
            if connection.sendControlJSON(msgType: .topologyHello, value: hello) {
                var base = hello
                base.clipboardClock = nil
                base.clipboardClockRequest = nil
                base.clipboardClockReply = nil
                lastSentMouseTopology = base
            }
            lastSentTransportKey = "\(linkDiagnostics.transport.rawValue)|\(linkDiagnostics.isLinkLocal)"
        }
    }

    private func onSessionAuthenticated() {
        recomputeLinkDiagnostics()

        // 发送 SharedLayoutSync 前先针对当前本机活跃拓扑清洗掉已不存在的本机旧屏，杜绝发送幽灵屏
        if let localTopo = localTopology {
            let existingStamp = unifiedLayout?.updatedAtMs ?? canonicalNowMs()
            let existingBy = unifiedLayout?.updatedByHostId ?? identityStore.hostId
            let cleaned = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: peerTopology,
                updatedByHostId: existingBy,
                updatedAtMs: existingStamp,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                physicalTopology: physicalTopology
            )
            if cleaned != unifiedLayout {
                unifiedLayout = cleaned
                identityStore.saveRuntimeProjectedLayout(cleaned)
            }
        }

        sendLocalTopologyWithCurrentTransport()
        if unifiedLayout?.displays.isEmpty == false || !physicalTopology.isDefaultEmpty {
            var wire = unifiedLayout ?? UnifiedWorkspaceLayout(
                updatedAtMs: 0, updatedByHostId: localHostId, displays: [])
            wire.sharedNamesOnly = nil
            wire.applyToSystem = false
            wire.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
            sendSharedLayoutSync(wire)
        }
        scheduleColdStartCustodyProjectionIfNeeded(reason: "session_authenticated")
    }

    /// 当前活跃控制信道的严格介质分级：0 = 有线直连 (Link-Local)，1 = 有线局域网，2 = 无线/未知
    private func currentActiveTransportTier() -> Int {
        guard isConnected else { return 2 }
        let localTransport: PeerTransportKind
        if connection.activeControlLocalTransport == .wired || linkDiagnostics.transport == .wired {
            localTransport = .wired
        } else {
            localTransport = linkDiagnostics.transport
        }
        let isLL = linkDiagnostics.isLinkLocal || connection.activeControlIsLinkLocal
        if localTransport == .wired && isLL { return 0 }
        if localTransport == .wired { return 1 }
        return 2
    }

    private func handleDiscoveredHostsChanged(_ hosts: [PeerDiscoveredHost]) {
        let previous = discoveredHosts
        discoveredHosts = hosts
        if PeerDiscoveredHost.hasSubstantiveChange(from: previous, to: hosts) {
            objectWillChange.send()
        }
        maybeAutoConnectPairedPeer()
        maybeUpgradeActiveEndpoint()
    }

    private func handleEndpointSwitched(hostId: String, endpoint: PeerEndpointCandidate) {
        guard let peer = pairedPeer, peer.peerHostId == hostId else { return }
        if isConnected, let activeIP = connection.activeControlRemoteIP {
            let (activeBare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(activeIP))
            let (candBare, candScope) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(endpoint.ip))
            guard candBare != activeBare else { return }

            // 铁律：有线健康绝不降级回无线，也不在同级或低级端点间来回踢人
            let activeTier = currentActiveTransportTier()
            let candidateTier = endpoint.transportTier
            if activeTier < 2 && connection.isActiveControlHeartbeatHealthy {
                guard candidateTier < activeTier else {
                    AppLogger.shared.debug(
                        "PeerLink 保持当前健康有线链路 (tier=\(activeTier), \(activeBare))，忽略非更优切换候选 \(endpoint.ip) (tier=\(candidateTier))",
                        category: .peer
                    )
                    return
                }
            } else {
                guard candidateTier < activeTier else { return }
            }

            lastUpgradeDialAttemptAt = Date()
            AppLogger.shared.info("PeerLink 检测到更优链路 \(endpoint.ip)（原 \(activeIP)），执行平滑无感升轨", category: .peer)
            dialKnownPeer(
                to: endpoint,
                hostId: hostId,
                boundInterfaceName: candScope,
                suppressConnectingStatus: true
            )
        } else if !isConnected {
            maybeAutoConnectPairedPeer()
        }
    }

    /// 持续健康升轨：优先基于带内 `advertisedEndpoints` 直接 TCP 探活升轨到有线，其次检查发现表更优有线候选。
    /// 严格遵守“有线健康绝不降级回无线”铁律。
    private func maybeUpgradeActiveEndpoint() {
        guard isStarted,
              !isConnecting,
              isConnected,
              let peer = pairedPeer,
              let activeIP = connection.activeControlRemoteIP else {
            return
        }

        // 1. 优先尝试带内交换的有线端点直连升轨（不等待 UDP ping/pong，不受单边发起限制）
        maybeProbeWiredUpgrade(immediate: false)

        // 2. 兜底检查发现表中已通过 RTT 探活的更优有线端点
        guard let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }) else {
            return
        }
        let candidate = host.activeEndpoint
        let (activeBare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(activeIP))
        let (candBare, candScope) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(candidate.ip))
        guard candBare != activeBare,
              !candidate.isFailed,
              candidate.consecutiveHealthyProbes >= PeerEndpointSelector.requiredHealthyProbesToPreempt else {
            return
        }

        let activeTier = currentActiveTransportTier()
        let candidateTier = candidate.transportTier
        // 严格只允许向上升轨（Wi-Fi -> 有线，或 有线局域网 -> 有线直连），健康有线严禁降级！
        guard candidateTier < activeTier else { return }

        let now = Date()
        guard now.timeIntervalSince(lastUpgradeDialAttemptAt) >= 4.0 else { return }
        lastUpgradeDialAttemptAt = now
        AppLogger.shared.info(
            "PeerLink 持续升轨检测到更优健康有线链路 \(candidate.ip)（原 \(activeIP)），尝试平滑无感切换",
            category: .peer
        )
        dialKnownPeer(
            to: candidate,
            hostId: peer.peerHostId,
            boundInterfaceName: candScope,
            suppressConnectingStatus: true
        )
    }

    private struct WiredUpgradeDialPlan {
        let dialTarget: String
        let bareIP: String
        let ctrlPort: UInt16
        let bulkPort: UInt16
        let boundInterfaceName: String?
        let tier: Int
    }

    /// 构造有线升轨候选清单：
    /// 1. 对端有线 IPv6 `fe80::` × 本机所有活跃物理有线口（配对为 `fe80::...%<enX>`，Tier 0）
    /// 2. 对端有线 IPv4 Link-Local `169.254.x.x` × 本机同网段物理有线口（Tier 0）
    /// 3. 对端有线局域网 IPv4 × 本机活跃物理有线口（Tier 1，仅当当前为无线时）
    private func buildWiredUpgradeCandidates(currentTier: Int) -> [WiredUpgradeDialPlan] {
        guard currentTier > 0, let peer = pairedPeer else { return [] }
        let localEndpoints = LanScanner.activePhysicalInterfaceEndpoints()
        let localWiredV6Ifaces = Array(Set(
            localEndpoints
                .filter { $0.isWired && $0.family == "ipv6" && $0.isLinkLocal }
                .map(\.interfaceName)
        )).sorted()
        let localWiredV4Ifaces = localEndpoints.filter { $0.isWired && $0.family == "ipv4" }
        let eligibleV4Ifaces = PeerNetworkInterfaces.activeEligibleInterfaces()

        let activeBare = connection.activeControlRemoteIP.map {
            LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix($0)).address
        } ?? ""
        let activeIface = connection.activeControlLocalInterface ?? ""

        // 汇总对端有线候选（来自带内 TopologyHello.advertisedEndpoints + 发现表）
        var peerWiredV6: [(ip: String, ctrlPort: UInt16, bulkPort: UInt16)] = []
        var peerWiredV4LL: [(ip: String, ctrlPort: UInt16, bulkPort: UInt16)] = []
        var peerWiredV4Lan: [(ip: String, ctrlPort: UInt16, bulkPort: UInt16)] = []

        for ep in peerAdvertisedEndpoints {
            let (bare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(ep.ip))
            guard !bare.isEmpty else { continue }
            let cPort = UInt16(clamping: ep.ctrlPort > 0 ? ep.ctrlPort : Int(PeerWireConstants.controlPort))
            let bPort = UInt16(clamping: ep.bulkPort > 0 ? ep.bulkPort : Int(PeerWireConstants.bulkPort))
            let isWired = (ep.transport == "wired") || ep.isLinkLocal
            guard isWired else { continue }

            if ep.family == "ipv6" && LanScanner.isIPv6LinkLocal(bare) {
                peerWiredV6.append((bare, cPort, bPort))
            } else if LanScanner.parseIPv4(bare) != nil {
                if LanScanner.isLinkLocalAddress(bare) {
                    peerWiredV4LL.append((bare, cPort, bPort))
                } else {
                    peerWiredV4Lan.append((bare, cPort, bPort))
                }
            }
        }

        if let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }) {
            for cand in host.allEndpoints where cand.isWiredHint && !cand.isFailed {
                let (bare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(cand.ip))
                guard !bare.isEmpty else { continue }
                if cand.isIPv6 && LanScanner.isIPv6LinkLocal(bare) {
                    peerWiredV6.append((bare, cand.ctrlPort, cand.bulkPort))
                } else if LanScanner.parseIPv4(bare) != nil {
                    if cand.isLinkLocal {
                        peerWiredV4LL.append((bare, cand.ctrlPort, cand.bulkPort))
                    } else {
                        peerWiredV4Lan.append((bare, cand.ctrlPort, cand.bulkPort))
                    }
                }
            }
        }

        var plans: [WiredUpgradeDialPlan] = []
        var seenKeys = Set<String>()

        // Tier 0a: IPv6 fe80:: 配对每个本机活跃物理有线口
        for target in peerWiredV6 {
            for ifaceName in localWiredV6Ifaces {
                let dial = "\(target.ip)%\(ifaceName)"
                let key = "\(dial)|\(ifaceName)"
                guard seenKeys.insert(key).inserted else { continue }
                if target.ip == activeBare && ifaceName == activeIface { continue }
                plans.append(WiredUpgradeDialPlan(
                    dialTarget: dial,
                    bareIP: target.ip,
                    ctrlPort: target.ctrlPort,
                    bulkPort: target.bulkPort,
                    boundInterfaceName: ifaceName,
                    tier: 0
                ))
            }
        }

        // Tier 0b: IPv4 169.254.x.x 配对本机物理有线 169.254 口
        for target in peerWiredV4LL {
            let matched = PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: target.ip, among: eligibleV4Ifaces)
            let candidateIfaces: [String]
            if let matched, matched.isWiredHint {
                candidateIfaces = [matched.name]
            } else {
                candidateIfaces = Array(Set(localWiredV4Ifaces.filter(\.isLinkLocal).map(\.interfaceName))).sorted()
            }
            for ifaceName in candidateIfaces {
                let key = "\(target.ip)|\(ifaceName)"
                guard seenKeys.insert(key).inserted else { continue }
                if target.ip == activeBare && ifaceName == activeIface { continue }
                plans.append(WiredUpgradeDialPlan(
                    dialTarget: target.ip,
                    bareIP: target.ip,
                    ctrlPort: target.ctrlPort,
                    bulkPort: target.bulkPort,
                    boundInterfaceName: ifaceName,
                    tier: 0
                ))
            }
        }

        // Tier 1: 有线 LAN IPv4（仅当当前处于无线 Tier 2 时升轨）
        if currentTier > 1 {
            for target in peerWiredV4Lan {
                let matched = PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: target.ip, among: eligibleV4Ifaces)
                let candidateIfaces: [String]
                if let matched, matched.isWiredHint {
                    candidateIfaces = [matched.name]
                } else {
                    candidateIfaces = Array(Set(localWiredV4Ifaces.filter { !$0.isLinkLocal }.map(\.interfaceName))).sorted()
                }
                for ifaceName in candidateIfaces {
                    let key = "\(target.ip)|\(ifaceName)"
                    guard seenKeys.insert(key).inserted else { continue }
                    if target.ip == activeBare && ifaceName == activeIface { continue }
                    plans.append(WiredUpgradeDialPlan(
                        dialTarget: target.ip,
                        bareIP: target.ip,
                        ctrlPort: target.ctrlPort,
                        bulkPort: target.bulkPort,
                        boundInterfaceName: ifaceName,
                        tier: 1
                    ))
                }
            }
        }

        return plans
    }

    /// 双向无感有线 TCP 探活升轨（阶梯退避 3s -> 10s -> 30s，网卡变更或收到新 advertisedEndpoints 立即重置）
    private func maybeProbeWiredUpgrade(immediate: Bool) {
        guard isStarted,
              isConnected,
              !isConnecting,
              !isWiredUpgradeProbing,
              let peer = pairedPeer else {
            return
        }
        let activeTier = currentActiveTransportTier()
        guard activeTier > 0 else { return }
        if !immediate && Date() < nextWiredUpgradeAllowedAt {
            return
        }

        let plans = buildWiredUpgradeCandidates(currentTier: activeTier)
        guard !plans.isEmpty else { return }

        isWiredUpgradeProbing = true
        AppLogger.shared.info(
            "PeerLink 启动无感有线升轨探活（当前 tier=\(activeTier)，候选数=\(plans.count)）",
            category: .peer
        )
        runWiredUpgradeProbeStep(plans: plans, index: 0, hostId: peer.peerHostId)
    }

    private func runWiredUpgradeProbeStep(plans: [WiredUpgradeDialPlan], index: Int, hostId: String) {
        guard isStarted, isConnected, pairedPeer?.peerHostId == hostId else {
            isWiredUpgradeProbing = false
            return
        }
        // 若探活期间对端已反连成功升轨至更优有线，立即收手
        if currentActiveTransportTier() == 0 {
            isWiredUpgradeProbing = false
            wiredUpgradeFailureCount = 0
            nextWiredUpgradeAllowedAt = .distantPast
            return
        }
        guard index < plans.count else {
            isWiredUpgradeProbing = false
            wiredUpgradeFailureCount += 1
            let delay: TimeInterval
            switch wiredUpgradeFailureCount {
            case 1: delay = 3.0
            case 2: delay = 10.0
            default: delay = 30.0
            }
            nextWiredUpgradeAllowedAt = Date().addingTimeInterval(delay)
            AppLogger.shared.debug(
                "PeerLink 有线升轨探活暂未连通，维持当前无线连接，\(Int(delay))s 后重试",
                category: .peer
            )
            return
        }

        let plan = plans[index]
        guard plan.tier < currentActiveTransportTier() else {
            runWiredUpgradeProbeStep(plans: plans, index: index + 1, hostId: hostId)
            return
        }

        connection.connect(
            ip: plan.dialTarget,
            ctrlPort: plan.ctrlPort,
            bulkPort: plan.bulkPort,
            expectedHostId: hostId,
            boundInterfaceName: plan.boundInterfaceName,
            connectTimeoutMs: 1200,
            handshakeTimeoutMs: 3000,
            suppressConnectingStatus: true
        ) { [weak self] result in
            Task { @MainActor [weak self] in
                guard let self else { return }
                switch result {
                case .success:
                    self.isWiredUpgradeProbing = false
                    self.wiredUpgradeFailureCount = 0
                    self.nextWiredUpgradeAllowedAt = .distantPast
                    AppLogger.shared.info(
                        "PeerLink 无感升轨成功：已切换至有线链路 \(plan.dialTarget) (iface=\(plan.boundInterfaceName ?? "-"))",
                        category: .peer
                    )
                    self.recomputeLinkDiagnostics()
                    self.sendLocalTopologyWithCurrentTransport()
                case .failure(let error):
                    AppLogger.shared.debug(
                        "PeerLink 有线升轨候选 \(plan.dialTarget) 不可达: \(error)",
                        category: .peer
                    )
                    self.runWiredUpgradeProbeStep(plans: plans, index: index + 1, hostId: hostId)
                }
            }
        }
    }

    // MARK: - OS 网卡变化监听（NWPathMonitor）与拔线秒退回无线

    private func startNetworkPathMonitor() {
        stopNetworkPathMonitor()
        lastNetworkSnapshotSignature = Self.networkEndpointsSignature(LanScanner.activePhysicalInterfaceEndpoints())
        let monitor = NWPathMonitor()
        monitor.pathUpdateHandler = { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleSystemNetworkPathChanged()
            }
        }
        monitor.start(queue: pathMonitorQueue)
        pathMonitor = monitor
    }

    private func stopNetworkPathMonitor() {
        pathMonitor?.cancel()
        pathMonitor = nil
    }

    private func handleSystemNetworkPathChanged() {
        guard isStarted else { return }
        let activeEndpoints = LanScanner.activePhysicalInterfaceEndpoints()
        let sig = Self.networkEndpointsSignature(activeEndpoints)
        guard sig != lastNetworkSnapshotSignature else { return }
        lastNetworkSnapshotSignature = sig

        AppLogger.shared.info("PeerLink 检测到系统物理网卡变化，刷新端点并重置升轨退避", category: .peer)
        wiredUpgradeFailureCount = 0
        nextWiredUpgradeAllowedAt = .distantPast
        reconcileAutoReconnectTimer(resetBackoff: true)
        discovery.broadcastBeaconNow()

        if isConnected {
            let activeLocalIface = connection.activeControlLocalInterface ?? ""
            let activeLocalIfaces = Set(activeEndpoints.map(\.interfaceName))
            let wasWired = currentActiveTransportTier() < 2

            // 若当前走有线且该物理有线口已消失/断开，立即触发快速回退重连无线端点
            if wasWired,
               !activeLocalIface.isEmpty,
               activeLocalIface != "lo0",
               !activeLocalIfaces.contains(activeLocalIface) {
                let deadRemote = connection.activeControlRemoteIP ?? ""
                AppLogger.shared.warning(
                    "PeerLink 当前有线网卡 \(activeLocalIface) 已断开，立即回退无线链路",
                    category: .peer
                )
                if let peerId = pairedPeer?.peerHostId, !deadRemote.isEmpty {
                    discovery.markEndpointFailed(hostId: peerId, ip: deadRemote)
                }
                if !attemptImmediateFallbackReconnect(excludingBareIP: deadRemote, keepExistingWhileDialing: true) {
                    connection.disconnectActiveSessions()
                }
                return
            }

            // 1. 立即重发带最新 advertisedEndpoints 的 TopologyHello
            sendLocalTopologyWithCurrentTransport()
            // 2. 立即触发一轮有线升轨探测
            maybeProbeWiredUpgrade(immediate: true)
        } else if pairedPeer != nil {
            maybeAutoConnectPairedPeer()
        }
    }

    /// 断线或拔线后快速回退（优先其他健康有线，其次无线发现端点或对端上次上报的 Wi-Fi 端点）
    @discardableResult
    private func attemptImmediateFallbackReconnect(
        excludingBareIP: String,
        keepExistingWhileDialing: Bool = false
    ) -> Bool {
        guard isStarted,
              !isConnecting,
              let peer = pairedPeer else {
            return false
        }
        let now = Date()
        guard now.timeIntervalSince(lastFallbackDialAttemptAt) >= 0.8 else { return false }

        let (excludedBare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(excludingBareIP))
        var candidates: [(ip: String, ctrlPort: UInt16, bulkPort: UInt16, boundIface: String?)] = []
        var seen = Set<String>()

        if let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }) {
            for ep in host.allEndpoints where !ep.isFailed {
                let (bare, scope) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(ep.ip))
                guard !bare.isEmpty, bare != excludedBare, seen.insert(ep.ip).inserted else { continue }
                candidates.append((ep.ip, ep.ctrlPort, ep.bulkPort, scope))
            }
        }

        // 补充对端上次 TopologyHello 上报的 Wi-Fi / LAN 端点作为拔线无损退回兜底
        for ep in peerAdvertisedEndpoints {
            let (bare, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(ep.ip))
            guard !bare.isEmpty, bare != excludedBare else { continue }
            guard ep.family == "ipv4" && !ep.isLinkLocal else { continue }
            guard seen.insert(bare).inserted else { continue }
            let cPort = UInt16(clamping: ep.ctrlPort > 0 ? ep.ctrlPort : Int(PeerWireConstants.controlPort))
            let bPort = UInt16(clamping: ep.bulkPort > 0 ? ep.bulkPort : Int(PeerWireConstants.bulkPort))
            candidates.append((bare, cPort, bPort, nil))
        }

        guard let first = candidates.first else { return false }
        lastFallbackDialAttemptAt = now
        lastAutoDialAttemptAt = now
        AppLogger.shared.info("PeerLink 执行快速故障退回重连: \(first.ip)", category: .peer)
        connection.connect(
            ip: first.ip,
            ctrlPort: first.ctrlPort,
            bulkPort: first.bulkPort,
            expectedHostId: peer.peerHostId,
            boundInterfaceName: first.boundIface,
            connectTimeoutMs: 2500,
            handshakeTimeoutMs: 4000,
            suppressConnectingStatus: keepExistingWhileDialing
        ) { [weak self] result in
            if case .failure(let error) = result {
                AppLogger.shared.debug("PeerLink 快速回退重连 \(first.ip) 失败: \(error)", category: .peer)
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    if let peerId = self.pairedPeer?.peerHostId {
                        self.discovery.markEndpointFailed(hostId: peerId, ip: first.ip)
                    }
                    if keepExistingWhileDialing {
                        self.connection.disconnectActiveSessions()
                    }
                }
            }
        }
        return true
    }

    private static func networkEndpointsSignature(_ endpoints: [LanScanner.PhysicalInterfaceEndpoint]) -> String {
        endpoints
            .map { "\($0.interfaceName)|\($0.family)|\($0.ip)|\($0.isWired)" }
            .joined(separator: ";")
    }

    private func maybeAutoConnectPairedPeer() {
        guard isStarted,
              !isConnecting,
              !isConnected,
              let peer = pairedPeer else {
            return
        }
        if case .connecting = linkStatus { return }

        let now = Date()
        guard now.timeIntervalSince(lastAutoDialAttemptAt) >= 2.2 else { return }

        if let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }) {
            let elapsedMs = max(0, PeerLayoutEngine.currentEpochMs() - host.firstSeenMs)
            guard PeerEndpointSelector.shouldInitiateResume(
                localHostId: identityStore.hostId,
                peerHostId: peer.peerHostId,
                elapsedSinceDiscoveredMs: elapsedMs
            ) else {
                return
            }
            let (_, scope) = LanScanner.splitScopedIP(host.activeEndpoint.ip)
            dialKnownPeer(to: host.activeEndpoint, hostId: peer.peerHostId, boundInterfaceName: scope)
        } else if !peerAdvertisedEndpoints.isEmpty {
            _ = attemptImmediateFallbackReconnect(excludingBareIP: "")
        }
    }

    private func dialKnownPeer(
        to endpoint: PeerEndpointCandidate,
        hostId: String,
        boundInterfaceName: String? = nil,
        suppressConnectingStatus: Bool = false
    ) {
        lastAutoDialAttemptAt = Date()
        connection.connect(
            ip: endpoint.ip,
            ctrlPort: endpoint.ctrlPort,
            bulkPort: endpoint.bulkPort,
            expectedHostId: hostId,
            boundInterfaceName: boundInterfaceName,
            connectTimeoutMs: 3000,
            handshakeTimeoutMs: 5000,
            suppressConnectingStatus: suppressConnectingStatus
        ) { [weak self] result in
            if case .failure(let error) = result {
                AppLogger.shared.debug("PeerLink 自动重连 \(endpoint.ip) 失败: \(error)", category: .peer)
                Task { @MainActor [weak self] in
                    if let peerId = self?.pairedPeer?.peerHostId {
                        self?.discovery.markEndpointFailed(hostId: peerId, ip: endpoint.ip)
                    }
                }
            }
        }
    }

    private func handleIncomingTopology(_ hello: PeerHostTopology) {
        let currentControlGen = connection.activeControlSessionGeneration
        let matchesActivePeer = isConnected && pairedPeer?.peerHostId == hello.hostId
        if matchesActivePeer {
            lastRawMouseSpeedHelloGeneration = currentControlGen
            if let clock = hello.clipboardClock {
                onPeerClipboardClock?(clock, hello.clipboardClockReply)
            }
            if let request = hello.clipboardClockRequest, hello.clipboardClockReply == nil,
               request != lastClipboardClockRequest {
                lastClipboardClockRequest = request
                sendLocalTopologyWithCurrentTransport(clipboardClockReply: request)
            }
        }
        // A refresh carries a full Hello for legacy clients. Its transient fields
        // must not change display equality or trigger layout / audio negotiation.
        var topo = hello
        if !matchesActivePeer {
            topo.rawUnscaledMouseDeltaSupported = false
            topo.systemMouseSpeedScale = nil
            topo.crossMouseSpeed = nil
        }
        topo.clipboardClock = nil
        topo.clipboardClockRequest = nil
        topo.clipboardClockReply = nil

        let mouseUpdate = (topo.crossMouseSpeed != nil)
        var mouseChanged = false
        if matchesActivePeer, let peerId = pairedPeer?.peerHostId, !peerId.isEmpty {
            selectMouseSpeedPeer(peerId)
            if let incomingSpeed = topo.crossMouseSpeed,
               incomingSpeed.shouldReplace(crossMouseSpeed, localHostId: identityStore.hostId, peerHostId: peerId) {
                // 收到更胜出的对端倍率：原样保留版本号与作者，落盘并更新缩放器，绝不回传 TopologyHello 回声。
                crossMouseSpeed = incomingSpeed
                onCrossMouseSpeedChanged?(incomingSpeed)
                scheduleMouseSpeedPersistence()
                mouseChanged = true
            }
            if var existing = peerTopology,
               existing.hostId == topo.hostId,
               existing.systemMouseSpeedScale != topo.systemMouseSpeedScale {
                existing.systemMouseSpeedScale = topo.systemMouseSpeedScale
                peerTopology = existing
                mouseChanged = true
            }
        }
        topo.crossMouseSpeed = nil
        let clockExchange = (hello.clipboardClockRequest != nil || hello.clipboardClockReply != nil)
        if (clockExchange || mouseUpdate || mouseChanged), topo == peerTopology {
            return
        }
        peerTopology = topo
        peerReportedTransport = PeerTransportKind.parse(topo.localTransport)
        peerReportedLinkLocal = topo.localLinkLocal ?? false
        if let incomingEndpoints = topo.advertisedEndpoints {
            let endpointsChanged = (incomingEndpoints != peerAdvertisedEndpoints)
            peerAdvertisedEndpoints = incomingEndpoints
            if endpointsChanged {
                wiredUpgradeFailureCount = 0
                nextWiredUpgradeAllowedAt = .distantPast
                maybeProbeWiredUpgrade(immediate: true)
            }
        }
        if var peer = pairedPeer, peer.peerHostId == topo.hostId,
           (peer.peerHostName != topo.hostName || peer.peerOs != topo.os.lowercased()) {
            peer.peerHostName = topo.hostName
            peer.peerOs = topo.os.lowercased()
            identityStore.savePairedPeer(peer)
            pairedPeer = peer
        }
        rebuildLocalDdcIdentitiesAndMatch()
        recomputeLinkDiagnostics()

        // 若本机刚收到对端拓扑且当前仍在无线，触发一次有线升轨检查
        if currentActiveTransportTier() > 0 && !peerAdvertisedEndpoints.isEmpty {
            maybeProbeWiredUpgrade(immediate: false)
        }

        if let localTopo = localTopology {
            let hadPeerDisplays = unifiedLayout?.displays.contains(where: { $0.hostId == topo.hostId }) ?? false
            let preservedStampMs = unifiedLayout?.updatedAtMs ?? 0
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: topo,
                updatedByHostId: unifiedLayout?.updatedByHostId ?? identityStore.hostId,
                updatedAtMs: preservedStampMs,
                rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                physicalTopology: physicalTopology
            )
            if reconciled != unifiedLayout {
                unifiedLayout = reconciled
                identityStore.saveRuntimeProjectedLayout(reconciled)
                syncTopologyToRustBridge()
                if !hadPeerDisplays {
                    var runtimeSync = reconciled
                    runtimeSync.applyToSystem = false
                    sendSharedLayoutSync(runtimeSync)
                }
            }
        }
        onPeerTopologyOrLinkChanged?()
        notifyAudioPhysicalTopologyChanged()
    }

    private func handleIncomingUnifiedLayout(_ remote: UnifiedWorkspaceLayout) {
        // A rename carries group identity for matching only. Never adopt its
        // ports, coordinate data or apply flag, even if its revision is higher.
        if remote.sharedNamesOnly == true {
            if let source = remote.physicalTopology { mergeIncomingSharedNames(from: source) }
            return
        }

        // 1. 独立执行 PhysicalTopologyConfig 的 LWW 仲裁（不受 UnifiedWorkspaceLayout.updatedAtMs 胜负影响）
        var physicalTopologyAccepted = false
        var shouldEchoNewerLocalPhysicalTopology = false
        var pendingChangedActiveGroups: [PhysicalMergedGroup] = []
        let prevPhysicalTopology = physicalTopology
        if let received = remote.physicalTopology, !received.isDefaultEmpty {
            if PhysicalTopologyConfig.shouldAccept(incoming: received, over: physicalTopology) {
                let prevTopo = physicalTopology
                let incomingTopo = received.preservingSharedNames(from: prevTopo)
                physicalTopology = incomingTopo
                if let lastId = lastMergedPhysicalGroupId,
                   !incomingTopo.mergedGroups.contains(where: { $0.groupId == lastId }) {
                    lastMergedPhysicalGroupId = nil
                }
                identityStore.workspaceStore.savePhysicalTopology(incomingTopo)
                physicalTopologyAccepted = true
                if incomingTopo.revision >= lastReconciledTopologyRevision {
                    pendingChangedActiveGroups = PhysicalTopologyEngine.changedActivePortGroups(
                        from: prevTopo,
                        to: incomingTopo
                    )
                    lastReconciledTopologyRevision = incomingTopo.revision
                }
            } else {
                // A peer with identical or older wiring can have newer labels.
                mergeIncomingSharedNames(from: received)
                shouldEchoNewerLocalPhysicalTopology =
                    PhysicalTopologyConfig.shouldAccept(incoming: physicalTopology, over: received)
            }
        } else if !physicalTopology.isDefaultEmpty {
            shouldEchoNewerLocalPhysicalTopology = true
        }

        // 1b. 每键 LWW 合并对端 0x11 携带的权威物理常量 canonicalOrigins（不受 unifiedLayout LWW 胜负影响）
        var localCanonicalOriginsUpdated = false
        if let incomingCanonical = remote.canonicalOrigins, !incomingCanonical.isEmpty {
            let localPrefix = "\(identityStore.hostId)#"
            let beforeLocalCanonical = identityStore.rememberedDisplayOriginRecords.filter { $0.key.hasPrefix(localPrefix) }
            _ = identityStore.mergeCanonicalOrigins(incomingCanonical, physicalTopology: physicalTopology)
            let afterLocalCanonical = identityStore.rememberedDisplayOriginRecords.filter { $0.key.hasPrefix(localPrefix) }
            localCanonicalOriginsUpdated = (afterLocalCanonical != beforeLocalCanonical)
        }

        // 2. 执行 UnifiedWorkspaceLayout 坐标 LWW 仲裁与去重
        var triggeredIncoming0x11Custody = false
        let localBefore = unifiedLayout
        let isAuthoritativeRemote = remote.applyToSystem || isCalibrationActiveProvider()
        let resolved = PeerLayoutEngine.resolveConflict(local: localBefore, remote: remote)
        if resolved == remote {
            if isAuthoritativeRemote {
                // 显式 applyToSystem=true 或校准期对端 0x11（含跨机缝 applyToSystem=false 松手帧）均写入权威常量与 mergedGroup 兄弟槽位
                var authoritativeRemote = remote
                authoritativeRemote.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
                identityStore.saveAuthoritativeUserLayout(authoritativeRemote, canonicalStampMs: remote.updatedAtMs)
            }
            var stored: UnifiedWorkspaceLayout
            if let localTopo = localTopology {
                // 保留远端对仍活跃屏幕的坐标，同时按双方当前活跃拓扑彻底剔除已下线的幽灵屏
                stored = PeerLayoutEngine.reconcileUnifiedLayout(
                    existingLayout: remote,
                    localTopology: localTopo,
                    peerTopology: peerTopology,
                    updatedByHostId: remote.updatedByHostId,
                    updatedAtMs: remote.updatedAtMs,
                    rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                    physicalTopology: physicalTopology
                )
                stored.applyToSystem = remote.applyToSystem
            } else if let peerTopo = peerTopology {
                let activePeerKeys = Set(peerTopo.displays.filter(\.isActive).map(\.displayKey))
                stored = remote
                stored.displays = remote.displays.filter {
                    $0.hostId != peerTopo.hostId || activePeerKeys.contains($0.displayKey)
                }
                stored.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
            } else {
                stored = remote
                stored.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
            }
            stored.canonicalOrigins = nil
            unifiedLayout = stored
            // 非校准期且 applyToSystem=false 的 0x11 仅靠步骤 1b 的 canonicalOrigins 每键 LWW 合并传递权威常量，运行时投影写绝不覆盖已有常量
            identityStore.saveRuntimeProjectedLayout(stored)
            if isCalibrationActiveProvider() {
                onIncomingCalibrationLayoutApplied?(stored, remote.applyToSystem)
            } else if remote.applyToSystem {
                let activeKeys = DisplayConvergenceEvaluator.effectiveActiveLocalDisplayKeys(
                    from: lastSystemDisplaysSnapshot,
                    offHostDisplayIds: offHostDisplayIdsSnapshot()
                )
                let sandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
                    activeLocalKeys: activeKeys,
                    localHostId: identityStore.hostId,
                    canonicalOrigins: identityStore.rememberedDisplayOriginRecords,
                    currentLayout: stored,
                    physicalTopology: physicalTopology
                )
                triggeredIncoming0x11Custody = true
                runStrictCustodyPipeline(isSandwiched: sandwich.isSandwiched, reason: "incoming_0x11")
            }
            if shouldEchoNewerLocalPhysicalTopology {
                var echoCopy = stored
                echoCopy.applyToSystem = false
                echoCopy.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
                sendSharedLayoutSync(echoCopy)
            }
        } else if let local = localBefore {
            var updatedLocal: UnifiedWorkspaceLayout
            if let localTopo = localTopology {
                updatedLocal = PeerLayoutEngine.reconcileUnifiedLayout(
                    existingLayout: local,
                    localTopology: localTopo,
                    peerTopology: peerTopology,
                    updatedByHostId: local.updatedByHostId,
                    updatedAtMs: local.updatedAtMs,
                    rememberedOriginRecords: identityStore.rememberedDisplayOriginRecords,
                    physicalTopology: physicalTopology
                )
            } else {
                updatedLocal = local
                updatedLocal.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
            }
            updatedLocal.canonicalOrigins = nil
            if physicalTopologyAccepted && updatedLocal != unifiedLayout {
                unifiedLayout = updatedLocal
                identityStore.saveRuntimeProjectedLayout(updatedLocal)
            }
            if local.updatedAtMs > remote.updatedAtMs || shouldEchoNewerLocalPhysicalTopology {
                var pushCopy = updatedLocal
                pushCopy.applyToSystem = false
                pushCopy.physicalTopology = physicalTopology.isDefaultEmpty ? nil : physicalTopology
                sendSharedLayoutSync(pushCopy)
            }
        }

        // 3. 若远端推来更新的 revision 且合并屏 activePortId 变化，触发本机硬件切源 / OS 软断开重连闭环
        let willScheduleActiveGroupProjection = !pendingChangedActiveGroups.isEmpty && !physicalTopology.manualAttributionOnly
        if !pendingChangedActiveGroups.isEmpty {
            if !physicalTopology.manualAttributionOnly {
                suppressOsLayoutPush(for: 6.0)
                markPendingOsProjectionAfterConvergence()
            }
            _ = onPhysicalTopologyActivePortChanged?(
                physicalTopology,
                prevPhysicalTopology,
                pendingChangedActiveGroups,
                nil,
                false,
                physicalTopology.manualAttributionOnly
            )
            if !physicalTopology.manualAttributionOnly {
                schedulePostSwitchRebuildCheckIfNeeded(for: pendingChangedActiveGroups)
                scheduleConvergedOsProjectionIfNeeded()
            }
        }
        if localCanonicalOriginsUpdated
            && !isCalibrationActiveProvider()
            && !triggeredIncoming0x11Custody
            && !willScheduleActiveGroupProjection {
            scheduleColdStartCustodyProjectionIfNeeded(reason: "incoming_0x11_canonical_merge")
        }
        if physicalTopologyAccepted || !pendingChangedActiveGroups.isEmpty {
            notifyAudioPhysicalTopologyChanged()
        }
    }

    private func schedulePostSwitchRebuildCheckIfNeeded(for changedGroups: [PhysicalMergedGroup]) {
        guard let peer = connectedPeerHostId else { return }
        var targetToCheck: (localKey: String, panelKey: UInt32, source: UInt32)?
        for group in changedGroups {
            guard let activeId = group.activePortId,
                  let port = group.ports.first(where: { $0.portId == activeId }),
                  port.hostId == localHostId else { continue }
            let localKeys = group.endpointKeys.compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
                .filter { $0.hostId == localHostId }
                .map(\.displayKey)
            guard let localKey = localKeys.first else { continue }
            let hasLocalHandle = lastSystemDisplaysSnapshot.contains { disp in
                localKeys.contains { disp.stableSettingsKey.caseInsensitiveCompare($0) == .orderedSame }
            }
            guard !hasLocalHandle else { continue }
            guard let panel = HandoffPanel.matching(group.endpointKeys, hostId: peer, panels: handoff.panels),
                  panel.online,
                  let source = panel.target(kind: port.kind, label: port.label, toWindows: false) else { continue }
            targetToCheck = (localKey: localKey, panelKey: panel.key, source: source)
            break
        }
        guard let check = targetToCheck else { return }
        postSwitchRebuildCheckTask?.cancel()
        postSwitchRebuildCheckTask = Task { @MainActor [weak self] in
            do { try await Task.sleep(nanoseconds: 1_200_000_000) } catch { return }
            guard let self, !Task.isCancelled else { return }
            let nowActive = self.lastSystemDisplaysSnapshot.contains {
                $0.stableSettingsKey.caseInsensitiveCompare(check.localKey) == .orderedSame && $0.isActive
            }
            guard !nowActive, self.handoff.transaction == nil, !self.localRebuildBusy() else { return }
            if self.rebuildOffer.ports[check.panelKey]?.contains(check.source) == true {
                AppLogger.shared.info(
                    "PeerLink 检测到切回 Mac 的外接屏(\(check.localKey))未能在 1.2s 内被 macOS 枚举，自动触发代控拓扑重建 (panel=\(check.panelKey), source=\(check.source))",
                    category: .peer
                )
                _ = self.requestRebuildViaWindows(key: check.panelKey, source: check.source)
            }
        }
    }

    private func handleIncomingDdcRelayRequest(_ request: DdcRelayRequest) {
        if let asyncHandler = onIncomingDdcRelayRequestAsync {
            asyncHandler(request) { [weak self] ack in
                if Thread.isMainThread {
                    MainActor.assumeIsolated {
                        _ = self?.connection.sendControlJSON(msgType: .ddcRelayAck, value: ack)
                    }
                } else {
                    Task { @MainActor [weak self] in
                        _ = self?.connection.sendControlJSON(msgType: .ddcRelayAck, value: ack)
                    }
                }
            }
            return
        }
        let ack: DdcRelayAck
        if let handler = onIncomingDdcRelayRequest {
            ack = handler(request)
        } else {
            ack = DdcRelayAck(requestId: request.requestId, ok: false, error: "no_local_handler")
        }
        _ = connection.sendControlJSON(msgType: .ddcRelayAck, value: ack)
    }

    private func handleIncomingDdcRelayAck(_ ack: DdcRelayAck) {
        onIncomingDdcRelayAck?(ack)
        if ack.ok {
            showRelayNotice("已完成信号源切换", isError: false)
        } else {
            showRelayNotice("切换失败：\(ack.error ?? "未找到匹配显示器")", isError: true)
        }
    }

    private func rebuildLocalDdcIdentitiesAndMatch() {
        var identities: [LocalDdcMonitorIdentity] = []
        var seenDisplayKeys = Set<String>()
        var seenPnpSerial = Set<String>()

        for ext in lastExternalControllersSnapshot {
            let pnp = ext.display.pnpHardwareId
            let serial = ext.display.serialNumber
            let id = LocalDdcMonitorIdentity(
                displayKey: ext.displayKey,
                displayName: ext.displayName,
                pnpId: pnp,
                serialNumber: serial,
                isCurrentlyActiveLocally: ext.display.isActive,
                anchoredLocalVcp60: ext.anchoredLocalInputCode ?? ext.settings.lastAnchoredLocalInputCode
            )
            identities.append(id)
            seenDisplayKeys.insert(ext.displayKey)
            if !pnp.isEmpty {
                seenPnpSerial.insert("\(pnp)#\(serial)")
            }
        }

        for saved in DdcSettingsStore.shared.allSettings() {
            guard !seenDisplayKeys.contains(saved.displayKey),
                  let parsed = PeerDdcMatcher.parseEdidDisplayKey(saved.edidDisplayKey) else {
                continue
            }
            if seenPnpSerial.contains("\(parsed.pnpId)#\(parsed.serialNumber)") {
                continue
            }
            let fallbackName = saved.trimmedCustomName ?? "外接显示器 (\(parsed.pnpId))"
            identities.append(LocalDdcMonitorIdentity(
                displayKey: saved.displayKey,
                displayName: fallbackName,
                pnpId: parsed.pnpId,
                serialNumber: parsed.serialNumber,
                isCurrentlyActiveLocally: false,
                anchoredLocalVcp60: saved.lastAnchoredLocalInputCode
            ))
            seenDisplayKeys.insert(saved.displayKey)
        }

        lastLocalMonitorsSnapshot = identities
        if let peerTopo = peerTopology {
            matchedDdcMonitors = PeerDdcMatcher.matchMonitors(
                localMonitors: identities,
                peerTopology: peerTopo
            )
        } else {
            matchedDdcMonitors = []
        }
    }

    private func startAutoReconnectTimer() {
        reconcileAutoReconnectTimer(resetBackoff: true)
    }

    private func reconcileAutoReconnectTimer(resetBackoff: Bool) {
        autoReconnectTimer?.invalidate()
        autoReconnectTimer = nil
        if resetBackoff {
            autoReconnectBackoffIndex = 0
        }
        guard isStarted, isLanDiscoveryActivated, pairedPeer != nil else {
            return
        }
        let interval: TimeInterval
        if isConnected {
            autoReconnectBackoffIndex = 0
            interval = (currentActiveTransportTier() == 0) ? 15.0 : 5.0
        } else {
            let clampedIndex = min(max(autoReconnectBackoffIndex, 0), Self.autoReconnectBackoffIntervals.count - 1)
            interval = Self.autoReconnectBackoffIntervals[clampedIndex]
        }
        let timer = Timer(timeInterval: interval, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleAutoReconnectTimerFired()
            }
        }
        timer.tolerance = 1.0
        RunLoop.main.add(timer, forMode: .common)
        autoReconnectTimer = timer
    }

    private func handleAutoReconnectTimerFired() {
        autoReconnectTimer = nil
        guard isStarted, isLanDiscoveryActivated, pairedPeer != nil else {
            return
        }
        if isConnected {
            maybeUpgradeActiveEndpoint()
            reconcileAutoReconnectTimer(resetBackoff: true)
        } else {
            maybeAutoConnectPairedPeer()
            autoReconnectBackoffIndex = min(
                autoReconnectBackoffIndex + 1,
                Self.autoReconnectBackoffIntervals.count - 1
            )
            reconcileAutoReconnectTimer(resetBackoff: false)
        }
    }

    private func showRelayNotice(_ text: String, isError: Bool) {
        lastRelayNotice = text
        lastRelayNoticeIsError = isError
        relayNoticeClearWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.lastRelayNotice = nil
        }
        relayNoticeClearWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 4.0, execute: work)
    }

    private static func activeBoundsSignature(for descriptors: [PeerDisplayDescriptor]) -> String {
        descriptors
            .filter(\.isActive)
            .sorted { $0.displayKey < $1.displayKey }
            .map { desc in
                let lw = Int(desc.boundsW.rounded())
                let lh = Int(desc.boundsH.rounded())
                let hidpi = (lw > 0 && lh > 0 && desc.pixelWidth >= lw * 2 && desc.pixelHeight >= lh * 2) ? 1 : 0
                let hz = desc.refreshRateHz ?? 0
                return "\(desc.displayKey):\(Int(desc.boundsX.rounded())),\(Int(desc.boundsY.rounded())),\(lw)x\(lh)@\(desc.rotationDegrees)#\(desc.pixelWidth)x\(desc.pixelHeight)@\(hz)h\(hidpi)"
            }
            .joined(separator: "|")
    }

    private static func localizedConnectionError(_ error: Error) -> String {
        if let cryptoErr = error as? PeerCryptoError {
            switch cryptoErr {
            case .handshakeRejected(let msg) where msg.contains("rejected"):
                return "对方拒绝了连接请求"
            default:
                return "连接被拒绝"
            }
        }
        if let sockErr = error as? PeerSocketError {
            switch sockErr {
            case .connectTimedOut(let ip, _):
                return "连接 \(ip) 超时"
            case .connectFailed(let ip, _, _):
                return "无法连接到 \(ip)"
            default:
                return "网络连接失败"
            }
        }
        return "连接失败"
    }
}

// MARK: - 非阻塞置顶首次入站连接审批浮窗（设置窗口未置顶时立即呈现，严格遵循 DESIGN.md 单色 Liquid Glass）

@MainActor
private final class IncomingTrustPromptPanelController {
    private var panel: NSPanel?

    func show(
        request: PendingTrustRequest,
        onApprove: @escaping () -> Void,
        onReject: @escaping () -> Void
    ) {
        dismiss()

        let contentView = IncomingTrustPromptCardView(
            request: request,
            onApprove: { [weak self] in
                self?.dismiss()
                onApprove()
            },
            onReject: { [weak self] in
                self?.dismiss()
                onReject()
            }
        )
        let hosting = NSHostingView(rootView: contentView)
        let size = NSSize(width: 368, height: 112)
        hosting.frame = NSRect(origin: .zero, size: size)

        let p = NSPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.level = .floating
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.hidesOnDeactivate = false
        p.isReleasedWhenClosed = false
        p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        p.contentView = hosting

        if let screen = NSScreen.main ?? NSScreen.screens.first {
            let vf = screen.visibleFrame
            let x = vf.maxX - size.width - 20
            let y = vf.maxY - size.height - 20
            p.setFrameOrigin(NSPoint(x: x, y: y))
        } else {
            p.center()
        }

        p.orderFrontRegardless()
        self.panel = p
    }

    func dismiss() {
        panel?.orderOut(nil)
        panel = nil
    }
}

private struct IncomingTrustPromptCardView: View {
    let request: PendingTrustRequest
    let onApprove: () -> Void
    let onReject: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        VStack(alignment: .leading, spacing: 14) {
            HStack(spacing: 10) {
                AirIconWell(
                    systemImage: request.os == "windows" ? "desktopcomputer" : "laptopcomputer",
                    size: 34,
                    iconSize: 15,
                    radius: 10
                )
                Text("\(request.hostName) (\(request.osDisplayLabel)) 请求连接")
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(2)
                Spacer(minLength: 4)
            }

            HStack(spacing: 8) {
                Spacer()
                Button("拒绝", action: onReject)
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))
                Button("允许", action: onApprove)
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 30))
            }
        }
        .padding(16)
        .frame(width: 368, alignment: .leading)
        .background {
            RoundedRectangle(cornerRadius: 20, style: .continuous)
                .fill(p.surface)
        }
        .overlay {
            RoundedRectangle(cornerRadius: 20, style: .continuous)
                .strokeBorder(
                    LinearGradient(colors: [p.rimTop, p.rimBottom], startPoint: .top, endPoint: .bottom),
                    lineWidth: 0.75
                )
        }
    }
}
