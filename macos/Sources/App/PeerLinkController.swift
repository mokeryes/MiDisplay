import AppKit
import CoreGraphics
import Foundation
import SwiftUI

/// macOS 端 MiDisplay Peer Synergy v2 主控器：
/// - 统筹 `PeerIdentityStore`、`PeerDiscoveryService`（UDP 49527 + `/24` TCP 49528 主动扫描）与 `PeerConnectionEngine`（Control 49528 + Bulk 49529）；
/// - 无 6 位配对码一键直连、双向互拨自动信任、首次入站审批浮窗、干净解绑（`0x03`）；
/// - 规范时钟校准（`PeerClockCalibrator`）与严格 Latest-`updatedAtMs`-Wins 多屏物理毫米统一布局（`UnifiedWorkspaceLayout`）；
/// - 监听本机 macOS 屏幕排列变更实时同步，以及按 OS 过滤的 `CGConfigureDisplayOrigin` 写回（含 2500ms 防回环窗口）；
/// - 协调跨机共享 DDC 显示器端口自学习与双向切源接力（`0x12` / `0x13`）；
/// - 保留 `connection` 属性以便 Wave 3（剪贴板/文件流）与 Wave 4（软 KVM）直接挂载处理器。
@MainActor
final class PeerLinkController: ObservableObject {
    @Published private(set) var linkStatus: PeerLinkStatus = .unpaired
    @Published private(set) var pairedPeer: TrustedPeerRecord?
    @Published private(set) var discoveredHosts: [PeerDiscoveredHost] = []
    @Published private(set) var isScanning = false
    @Published private(set) var isConnecting = false
    @Published private(set) var connectionError: String?
    @Published private(set) var pendingTrustRequest: PendingTrustRequest?
    @Published private(set) var lastRelayNotice: String?
    @Published private(set) var lastRelayNoticeIsError = false

    @Published private(set) var localTopology: PeerHostTopology?
    @Published private(set) var peerTopology: PeerHostTopology?
    @Published private(set) var unifiedLayout: UnifiedWorkspaceLayout?
    @Published private(set) var matchedDdcMonitors: [PeerMatchedDdcMonitor] = []
    @Published private(set) var linkDiagnostics: PeerLinkDiagnosticReport = .empty

    /// 收到对端 `DdcRelayRequest`（0x12）时由 `AppState` 执行本机 DDC 切源并返回 `DdcRelayAck`（0x13）
    var onIncomingDdcRelayRequest: ((DdcRelayRequest) -> DdcRelayAck)?
    /// 将投影后的本机显示器原点提交至 macOS CoreGraphics（由 `AppState` 注入 `displayManager.applyDisplayOrigins`）
    var onApplyLocalDisplayOrigins: (([(displayId: CGDirectDisplayID, x: Int32, y: Int32)]) -> Bool)?

    let identityStore: PeerIdentityStore
    let connection: PeerConnectionEngine
    private let discovery: PeerDiscoveryService
    private let trustPromptPanel = IncomingTrustPromptPanelController()

    private var clockCalibrator: PeerClockCalibrator
    private var suppressOsLayoutCallbackUntilMs: Int64 = 0
    private var lastLocalOsBoundsSignature: String = ""

    private var autoReconnectTimer: Timer?
    private var linkDiagTimer: Timer?
    private var startupScanWorkItem: DispatchWorkItem?
    private var relayNoticeClearWorkItem: DispatchWorkItem?
    private var lastAutoDialAttemptAt: Date = .distantPast
    private var lastUpgradeDialAttemptAt: Date = .distantPast
    private var lastConnectedRemoteIP: String?
    private var lastConnectedLocalInterface: String?
    private var peerReportedTransport: PeerTransportKind = .unknown
    private var peerReportedLinkLocal: Bool = false
    private var lastSentTransportKey: String?
    private var isStarted = false
    private var lastLocalMonitorsSnapshot: [LocalDdcMonitorIdentity] = []
    private var lastSystemDisplaysSnapshot: [SystemDisplayInfo] = []
    private var lastExternalControllersSnapshot: [ExternalDisplayController] = []
    private var rttTracker = PeerRttTracker()
    private var lastWifiSnapshot: PeerWifiSnapshot?
    private var lastRegionCode: String? = PeerLinkSystemProbe.currentRegionCode()
    private var lastLoggedAdvisoryTag: String = ""
    private let wifiProbeQueue = DispatchQueue(label: "com.midisplay.peer.wifiprobe", qos: .utility)

    init(identityStore: PeerIdentityStore = PeerIdentityStore()) {
        self.identityStore = identityStore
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
        let connRef = self.connection
        self.discovery = PeerDiscoveryService(
            localHostId: identityStore.hostId,
            localHostNameProvider: hostNameProvider,
            ctrlPortProvider: { connRef.boundCtrlPort > 0 ? connRef.boundCtrlPort : PeerWireConstants.controlPort },
            bulkPortProvider: { connRef.boundBulkPort > 0 ? connRef.boundBulkPort : PeerWireConstants.bulkPort }
        )

        self.pairedPeer = identityStore.pairedPeer
        self.unifiedLayout = identityStore.unifiedLayout
        self.linkStatus = identityStore.pairedPeer == nil ? .unpaired : .disconnected

        wireCallbacks()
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

    var isBulkConnected: Bool {
        if case .connected(_, _, let bulkReady) = linkStatus { return bulkReady }
        return false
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
        do {
            try connection.startListeners()
        } catch {
            AppLogger.shared.warning("PeerLink 默认端口监听失败 (\(error))，仍保持发现服务运行", category: .peer)
        }
        discovery.start()
        startAutoReconnectTimer()

        // 启动 500ms 后自动触发一次主动子网扫描与 UDP discover 查询
        startupScanWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.scanNow()
        }
        startupScanWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5, execute: work)
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        startupScanWorkItem?.cancel()
        startupScanWorkItem = nil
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
        discovery.broadcastBeaconNow()
    }

    func scanNow() {
        discovery.scanNow()
    }

    // MARK: - 无码一键连接、手动 IP 连接与入站审批

    func connect(to host: PeerDiscoveredHost) {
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
        guard LanScanner.parseIPv4(trimmedIP) != nil else {
            connectionError = "请输入有效的 IPv4 地址"
            return
        }
        connectionError = nil
        isConnecting = true
        connection.connect(
            ip: trimmedIP,
            ctrlPort: PeerWireConstants.controlPort,
            bulkPort: PeerWireConstants.bulkPort,
            expectedHostId: nil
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
        guard let host = pairedDiscoveredHost else { return }
        dialKnownPeer(to: host.activeEndpoint, hostId: host.hostId)
    }

    func unpair() {
        trustPromptPanel.dismiss()
        connection.sendUnpairNotifyAndDisconnect()
        clearLocalPairedState()
        AppLogger.shared.info("PeerLink 已断开并解除对端信任", category: .peer)
    }

    private func clearLocalPairedState() {
        identityStore.clearPairedPeer()
        clockCalibrator = PeerClockCalibrator(initialBiasMs: 0)
        pairedPeer = nil
        peerTopology = nil
        matchedDdcMonitors = []
        connectionError = nil
        pendingTrustRequest = nil
        linkStatus = .unpaired
        lastConnectedRemoteIP = nil
        lastConnectedLocalInterface = nil
        peerReportedTransport = .unknown
        peerReportedLinkLocal = false
        lastSentTransportKey = nil
        recomputeLinkDiagnostics()
        if let localTopo = localTopology {
            let localOnly = PeerLayoutEngine.convertHostTopologyToMmPlacements(topology: localTopo, anchorOriginMm: .zero)
            unifiedLayout = UnifiedWorkspaceLayout(
                v: PeerWireConstants.protocolVersion,
                updatedAtMs: canonicalNowMs(),
                updatedByHostId: identityStore.hostId,
                applyToSystem: false,
                displays: localOnly
            )
        } else {
            unifiedLayout = nil
        }
    }

    // MARK: - 拓扑构建、多屏统一布局同步与 macOS 系统排列写回

    func updateLocalTopology(
        systemDisplays: [SystemDisplayInfo],
        externalControllers: [ExternalDisplayController],
        fromOsDisplayChange: Bool = false
    ) {
        lastSystemDisplaysSnapshot = systemDisplays
        lastExternalControllersSnapshot = externalControllers

        let extByDisplayId = Dictionary(uniqueKeysWithValues: externalControllers.map { ($0.displayId, $0) })
        let physicalDisplays = systemDisplays.filter { $0.isPhysical }

        var descriptors: [PeerDisplayDescriptor] = []
        descriptors.reserveCapacity(physicalDisplays.count)

        for display in physicalDisplays {
            let ext = extByDisplayId[display.id]
            let boundsW = display.bounds.width > 0 ? Double(display.bounds.width) : Double(max(display.width, 1))
            let boundsH = display.bounds.height > 0 ? Double(display.bounds.height) : Double(max(display.height, 1))
            let pixelW = display.width > 0 ? display.width : Int(boundsW.rounded())
            let pixelH = display.height > 0 ? display.height : Int(boundsH.rounded())
            let scale = boundsW > 0 ? max(1.0, (Double(pixelW) / boundsW * 100.0).rounded() / 100.0) : 1.0
            let supportsDdc = ext.map { $0.backendKind == .ddc && $0.capabilities.supportsInputSwitch } ?? false
            let anchoredCode = ext?.anchoredLocalInputCode ?? 0

            descriptors.append(PeerDisplayDescriptor(
                displayKey: display.stableSettingsKey,
                name: ext?.displayName ?? display.name,
                pnpId: display.pnpHardwareId,
                serialNumber: display.serialNumber,
                boundsX: Double(display.bounds.origin.x),
                boundsY: Double(display.bounds.origin.y),
                boundsW: boundsW,
                boundsH: boundsH,
                pixelWidth: pixelW,
                pixelHeight: pixelH,
                scaleFactor: scale,
                rotationDegrees: display.rotationDegrees,
                orientedWidthMm: display.orientedWidthMm,
                orientedHeightMm: display.orientedHeightMm,
                isActive: display.isActive,
                isBuiltin: display.isBuiltin,
                isPrimary: display.isMain,
                isSmartMonitor: display.isSmartMonitor,
                supportsDdcInput: supportsDdc,
                anchoredVcp60: anchoredCode
            ))
        }

        let topology = PeerHostTopology(
            hostId: identityStore.hostId,
            hostName: localHostName,
            os: "macos",
            activeDisplayCount: descriptors.filter(\.isActive).count,
            displays: descriptors,
            localTransport: isConnected ? linkDiagnostics.transport.rawValue : nil,
            localLinkLocal: isConnected ? linkDiagnostics.isLinkLocal : nil
        )

        let topologyChanged = (topology != localTopology)
        localTopology = topology
        rebuildLocalDdcIdentitiesAndMatch()

        let boundsSignature = Self.activeBoundsSignature(for: descriptors)
        let nowMs = PeerLayoutEngine.currentEpochMs()
        let isSuppressed = nowMs <= suppressOsLayoutCallbackUntilMs
        let boundsActuallyChanged = !lastLocalOsBoundsSignature.isEmpty && boundsSignature != lastLocalOsBoundsSignature
        lastLocalOsBoundsSignature = boundsSignature

        if fromOsDisplayChange && !isSuppressed && boundsActuallyChanged {
            // 用户在 macOS 系统设置中调整了屏幕排列或热插拔屏幕 -> 实时重建本机集群、按对端活跃拓扑裁剪离线屏、盖新时间戳并立即推送
            let updated = PeerLayoutEngine.updateLocalClusterFromOsChange(
                existingLayout: unifiedLayout,
                localTopology: topology,
                peerTopology: peerTopology,
                updatedAtMs: canonicalNowMs()
            )
            unifiedLayout = updated
            identityStore.saveUnifiedLayout(updated)
            if isConnected {
                sendLocalTopologyWithCurrentTransport()
                _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: updated)
            }
        } else {
            // 防回环窗口内或常规刷新：仅刷新元数据与补齐缺失屏幕，不覆盖用户布局坐标也不虚抬时间戳
            let existingStamp = unifiedLayout?.updatedAtMs ?? canonicalNowMs()
            let existingBy = unifiedLayout?.updatedByHostId ?? identityStore.hostId
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: topology,
                peerTopology: peerTopology,
                updatedByHostId: existingBy,
                updatedAtMs: existingStamp
            )
            if reconciled != unifiedLayout {
                unifiedLayout = reconciled
                if pairedPeer != nil {
                    identityStore.saveUnifiedLayout(reconciled)
                }
            }
            if topologyChanged && isConnected {
                sendLocalTopologyWithCurrentTransport()
            }
        }
    }

    /// 用户在 MiDisplay 画布中拖动任意屏幕并点击「应用」时调用：
    /// 盖规范时间戳、`applyToSystem = true`、持久化、推送至对端，并在本机执行按 OS 过滤的 `CGConfigureDisplayOrigin` 写回。
    func applyUnifiedLayout(_ displays: [UnifiedDisplayPlacement]) {
        let stamped = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: canonicalNowMs(),
            updatedByHostId: identityStore.hostId,
            applyToSystem: true,
            displays: displays
        )
        unifiedLayout = stamped
        identityStore.saveUnifiedLayout(stamped)
        if isConnected {
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: stamped)
        }
        applyUnifiedLayoutToLocalSystem(stamped)
    }

    /// 将多屏布局严格过滤为仅本机 macOS 活跃屏幕，闭合跨机夹心缝隙并写入系统排列（含 2500ms 防回环守卫）。
    func applyUnifiedLayoutToLocalSystem(_ layout: UnifiedWorkspaceLayout) {
        let activePhysical = lastSystemDisplaysSnapshot.filter { $0.isPhysical && $0.isActive }
        guard activePhysical.count >= 2 else { return }

        var localDisplaySizes: [String: CGSize] = [:]
        var displayByKey: [String: SystemDisplayInfo] = [:]
        for disp in activePhysical {
            let w = disp.bounds.width > 0 ? disp.bounds.width : CGFloat(max(disp.width, 1))
            let h = disp.bounds.height > 0 ? disp.bounds.height : CGFloat(max(disp.height, 1))
            localDisplaySizes[disp.stableSettingsKey] = CGSize(width: w, height: h)
            displayByKey[disp.stableSettingsKey] = disp
        }

        let primaryKey = activePhysical.first(where: \.isMain)?.stableSettingsKey
        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: layout,
            hostId: identityStore.hostId,
            localDisplaySizes: localDisplaySizes,
            primaryDisplayKey: primaryKey
        )
        guard projected.count >= 2 else { return }

        var originsToApply: [(displayId: CGDirectDisplayID, x: Int32, y: Int32)] = []
        var anyDiffers = false
        for item in projected {
            guard let disp = displayByKey[item.displayKey] else { continue }
            let curX = Int(disp.bounds.origin.x.rounded())
            let curY = Int(disp.bounds.origin.y.rounded())
            if abs(curX - item.osX) > 1 || abs(curY - item.osY) > 1 {
                anyDiffers = true
            }
            originsToApply.append((displayId: disp.id, x: Int32(item.osX), y: Int32(item.osY)))
        }

        guard anyDiffers, originsToApply.count >= 2 else { return }

        suppressOsLayoutCallbackUntilMs = PeerLayoutEngine.currentEpochMs() + 2500
        _ = onApplyLocalDisplayOrigins?(originsToApply)
    }

    // MARK: - 双向 DDC 接力请求

    @discardableResult
    func requestPeerDdcSwitch(
        pnpId: String,
        serialNumber: UInt32,
        targetDisplayKey: String = "",
        targetInputCode: UInt16,
        displayLabel: String
    ) -> Bool {
        guard isConnected else {
            showRelayNotice("对端未连接", isError: true)
            return false
        }
        let req = DdcRelayRequest(
            requestId: UUID().uuidString,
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
                "PeerLink 已向 \(peerName) 发送 DDC 切源接力: \(displayLabel) (\(pnpId)) -> 0x\(String(format: "%02X", targetInputCode))",
                category: .peer
            )
            showRelayNotice("已请求 \(peerName) 切换「\(displayLabel)」…", isError: false)
        } else {
            showRelayNotice("发送切换指令失败", isError: true)
        }
        return sent
    }

    @discardableResult
    func pullBackMonitorToLocal(_ match: PeerMatchedDdcMonitor) -> Bool {
        guard let localCode = match.local.anchoredLocalVcp60, localCode != 0 else {
            showRelayNotice("未记录「\(match.local.displayName)」的本机输入口", isError: true)
            return false
        }
        return requestPeerDdcSwitch(
            pnpId: match.local.pnpId,
            serialNumber: match.local.serialNumber,
            targetDisplayKey: match.peerDisplay.displayKey,
            targetInputCode: localCode,
            displayLabel: match.local.displayName
        )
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
                self?.isScanning = scanning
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

        connection.onPeerUnpaired = { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                AppLogger.shared.info("PeerLink 收到对端解除连接通知 (0x03)，已清除本机信任记录", category: .peer)
                self.clearLocalPairedState()
            }
        }

        connection.onStatusChanged = { [weak self] status in
            Task { @MainActor [weak self] in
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
                }
            }
        }

        connection.registerControlHandler(for: .topologyHello) { [weak self] _, payload in
            guard let topo = try? JSONDecoder().decode(PeerHostTopology.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.handleIncomingTopology(topo)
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
    }

    private func handlePendingTrustRequestChanged(_ request: PendingTrustRequest?) {
        pendingTrustRequest = request
        guard let request else {
            trustPromptPanel.dismiss()
            return
        }
        // 若设置窗口未处于前置可见状态，弹出极简非阻塞置顶审批浮窗，避免用户错过请求
        let synergySettingsFrontmost = NSApp.isActive && NSApp.windows.contains { win in
            win.isVisible && win.isKeyWindow && win.title == SettingsPane.synergy.windowTitle
        }
        if !synergySettingsFrontmost {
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

        if isConnected && !wasConnected {
            lastConnectedRemoteIP = currentRemoteIP
            lastConnectedLocalInterface = currentLocalIface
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
            // 无缝链路切换（如 Wi-Fi 升轨到有线直连）时立即刷新诊断并补发最新 localTransport
            if currentRemoteIP != lastConnectedRemoteIP || currentLocalIface != lastConnectedLocalInterface {
                lastConnectedRemoteIP = currentRemoteIP
                lastConnectedLocalInterface = currentLocalIface
                peerReportedTransport = .unknown
                peerReportedLinkLocal = false
                lastSentTransportKey = nil
                rttTracker.reset()
                lastLoggedAdvisoryTag = ""
                recomputeLinkDiagnostics()
                sendLocalTopologyWithCurrentTransport()
                refreshLinkDiagnostics()
            }
        } else if !isConnected {
            lastConnectedRemoteIP = nil
            lastConnectedLocalInterface = nil
            peerReportedTransport = .unknown
            peerReportedLinkLocal = false
            lastSentTransportKey = nil
            rttTracker.reset()
            lastLoggedAdvisoryTag = ""
            linkDiagTimer?.invalidate()
            linkDiagTimer = nil
            recomputeLinkDiagnostics()
        }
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

    func diagnosticSummary(role: SoftKvmRole) -> String {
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
        return linkDiagnostics.formattedSummary(statusLabel: statusLabel, roleLabel: role.rawValue)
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
            PeerLinkDiagnosticsEvaluator.isLinkLocalIPv4(localIP)
                || PeerLinkDiagnosticsEvaluator.isLinkLocalIPv4(remoteIP)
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
            advisory: advisory
        )
        if report != linkDiagnostics {
            linkDiagnostics = report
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
                "PeerLink 控制链路抖动提示: \(advisory.title)（\(advisory.suggestion)）[\(report.formattedSummary(statusLabel: "connected", roleLabel: "local"))]",
                category: .peer
            )
        } else if !advisory.isWarning {
            lastLoggedAdvisoryTag = ""
        }
    }

    private func sendLocalTopologyWithCurrentTransport() {
        guard let current = localTopology else { return }
        let transportStr = isConnected ? linkDiagnostics.transport.rawValue : nil
        let linkLocalFlag = isConnected ? linkDiagnostics.isLinkLocal : nil
        let updated = PeerHostTopology(
            hostId: current.hostId,
            hostName: current.hostName,
            os: current.os,
            activeDisplayCount: current.activeDisplayCount,
            displays: current.displays,
            localTransport: transportStr,
            localLinkLocal: linkLocalFlag
        )
        localTopology = updated
        if isConnected {
            _ = connection.sendControlJSON(msgType: .topologyHello, value: updated)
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
                updatedAtMs: existingStamp
            )
            if cleaned != unifiedLayout {
                unifiedLayout = cleaned
                if pairedPeer != nil {
                    identityStore.saveUnifiedLayout(cleaned)
                }
            }
        }

        sendLocalTopologyWithCurrentTransport()
        if let layout = unifiedLayout, !layout.displays.isEmpty {
            var syncCopy = layout
            syncCopy.applyToSystem = false
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: syncCopy)
        }
    }

    private func handleDiscoveredHostsChanged(_ hosts: [PeerDiscoveredHost]) {
        discoveredHosts = hosts
        maybeAutoConnectPairedPeer()
        maybeUpgradeActiveEndpoint()
    }

    private func handleEndpointSwitched(hostId: String, endpoint: PeerEndpointCandidate) {
        guard let peer = pairedPeer, peer.peerHostId == hostId else { return }
        if let activeIP = connection.activeControlRemoteIP, activeIP != endpoint.ip {
            lastUpgradeDialAttemptAt = Date()
            AppLogger.shared.info("PeerLink 检测到更优链路 \(endpoint.ip)（原 \(activeIP)），执行平滑切换", category: .peer)
            dialKnownPeer(to: endpoint, hostId: hostId)
        } else if !isConnected {
            maybeAutoConnectPairedPeer()
        }
    }

    /// 持续健康升轨：若当前已连接在次优链路（如 Wi-Fi），而发现表中最优健康端点不同且冷却已过（>=4s），自动重试切到更优链路。
    private func maybeUpgradeActiveEndpoint() {
        guard isStarted,
              !isConnecting,
              isConnected,
              let peer = pairedPeer,
              let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }),
              let activeIP = connection.activeControlRemoteIP else {
            return
        }
        let candidate = host.activeEndpoint
        guard candidate.ip != activeIP,
              !candidate.isFailed,
              candidate.consecutiveHealthyProbes >= PeerEndpointSelector.requiredHealthyProbesToPreempt else {
            return
        }
        let now = Date()
        guard now.timeIntervalSince(lastUpgradeDialAttemptAt) >= 4.0 else { return }
        lastUpgradeDialAttemptAt = now
        AppLogger.shared.info(
            "PeerLink 持续升轨检测到更优健康链路 \(candidate.ip)（原 \(activeIP)），尝试平滑切换",
            category: .peer
        )
        dialKnownPeer(to: candidate, hostId: peer.peerHostId)
    }

    private func maybeAutoConnectPairedPeer() {
        guard isStarted,
              !isConnecting,
              !isConnected,
              let peer = pairedPeer,
              let host = discoveredHosts.first(where: { $0.hostId == peer.peerHostId }) else {
            return
        }
        if case .connecting = linkStatus { return }

        let now = Date()
        guard now.timeIntervalSince(lastAutoDialAttemptAt) >= 2.2 else { return }
        let elapsedMs = max(0, PeerLayoutEngine.currentEpochMs() - host.firstSeenMs)
        guard PeerEndpointSelector.shouldInitiateResume(
            localHostId: identityStore.hostId,
            peerHostId: peer.peerHostId,
            elapsedSinceDiscoveredMs: elapsedMs
        ) else {
            return
        }
        dialKnownPeer(to: host.activeEndpoint, hostId: peer.peerHostId)
    }

    private func dialKnownPeer(to endpoint: PeerEndpointCandidate, hostId: String) {
        lastAutoDialAttemptAt = Date()
        connection.connect(
            ip: endpoint.ip,
            ctrlPort: endpoint.ctrlPort,
            bulkPort: endpoint.bulkPort,
            expectedHostId: hostId,
            connectTimeoutMs: 3000,
            handshakeTimeoutMs: 5000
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

    private func handleIncomingTopology(_ topo: PeerHostTopology) {
        peerTopology = topo
        peerReportedTransport = PeerTransportKind.parse(topo.localTransport)
        peerReportedLinkLocal = topo.localLinkLocal ?? false
        if var peer = pairedPeer, peer.peerHostId == topo.hostId,
           (peer.peerHostName != topo.hostName || peer.peerOs != topo.os.lowercased()) {
            peer.peerHostName = topo.hostName
            peer.peerOs = topo.os.lowercased()
            identityStore.savePairedPeer(peer)
            pairedPeer = peer
        }
        rebuildLocalDdcIdentitiesAndMatch()
        recomputeLinkDiagnostics()

        if let localTopo = localTopology {
            let hadPeerDisplays = unifiedLayout?.displays.contains(where: { $0.hostId == topo.hostId }) ?? false
            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: unifiedLayout,
                localTopology: localTopo,
                peerTopology: topo,
                updatedByHostId: unifiedLayout?.updatedByHostId ?? identityStore.hostId,
                updatedAtMs: hadPeerDisplays ? (unifiedLayout?.updatedAtMs ?? canonicalNowMs()) : canonicalNowMs()
            )
            if reconciled != unifiedLayout {
                unifiedLayout = reconciled
                identityStore.saveUnifiedLayout(reconciled)
                if !hadPeerDisplays && isConnected {
                    _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: reconciled)
                }
            }
        }
    }

    private func handleIncomingUnifiedLayout(_ remote: UnifiedWorkspaceLayout) {
        let localBefore = unifiedLayout
        let resolved = PeerLayoutEngine.resolveConflict(local: localBefore, remote: remote)
        if resolved == remote {
            var stored: UnifiedWorkspaceLayout
            if let localTopo = localTopology {
                // 保留远端对仍活跃屏幕的坐标，同时按双方当前活跃拓扑彻底剔除已下线的幽灵屏
                stored = PeerLayoutEngine.reconcileUnifiedLayout(
                    existingLayout: remote,
                    localTopology: localTopo,
                    peerTopology: peerTopology,
                    updatedByHostId: remote.updatedByHostId,
                    updatedAtMs: remote.updatedAtMs
                )
                stored.applyToSystem = remote.applyToSystem
            } else if let peerTopo = peerTopology {
                let activePeerKeys = Set(peerTopo.displays.filter(\.isActive).map(\.displayKey))
                stored = remote
                stored.displays = remote.displays.filter {
                    $0.hostId != peerTopo.hostId || activePeerKeys.contains($0.displayKey)
                }
            } else {
                stored = remote
            }
            unifiedLayout = stored
            identityStore.saveUnifiedLayout(stored)
            if remote.applyToSystem {
                applyUnifiedLayoutToLocalSystem(stored)
            }
        } else if let local = localBefore, local.updatedAtMs > remote.updatedAtMs, isConnected {
            // 本机拥有更新时间戳 -> 先按活跃拓扑清洗后回推本机布局覆盖对端陈旧副本
            var pushCopy: UnifiedWorkspaceLayout
            if let localTopo = localTopology {
                pushCopy = PeerLayoutEngine.reconcileUnifiedLayout(
                    existingLayout: local,
                    localTopology: localTopo,
                    peerTopology: peerTopology,
                    updatedByHostId: local.updatedByHostId,
                    updatedAtMs: local.updatedAtMs
                )
            } else {
                pushCopy = local
            }
            pushCopy.applyToSystem = false
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: pushCopy)
        }
    }

    private func handleIncomingDdcRelayRequest(_ request: DdcRelayRequest) {
        let ack: DdcRelayAck
        if let handler = onIncomingDdcRelayRequest {
            ack = handler(request)
        } else {
            ack = DdcRelayAck(requestId: request.requestId, ok: false, error: "no_local_handler")
        }
        _ = connection.sendControlJSON(msgType: .ddcRelayAck, value: ack)
    }

    private func handleIncomingDdcRelayAck(_ ack: DdcRelayAck) {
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
        autoReconnectTimer?.invalidate()
        let timer = Timer(timeInterval: 2.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.maybeAutoConnectPairedPeer()
                self?.maybeUpgradeActiveEndpoint()
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        autoReconnectTimer = timer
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
            .map {
                "\($0.displayKey):\(Int($0.boundsX.rounded())),\(Int($0.boundsY.rounded())),\(Int($0.boundsW.rounded()))x\(Int($0.boundsH.rounded()))@\($0.rotationDegrees)"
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
