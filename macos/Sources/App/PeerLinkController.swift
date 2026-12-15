import AppKit
import CoreGraphics
import Foundation
import SwiftUI

/// macOS 端 MiDisplay Peer Link 主控器：
/// - 统筹 `PeerIdentityStore`、`PeerDiscoveryService`（UDP 49527）与 `PeerConnectionEngine`（Control 49528 + Bulk 49529）；
/// - 维护配对码倒计时、已发现主机、自动重连与网线直连/局域网 RTT 迟滞切路；
/// - 自动同步本机与对端物理 `mm` 显示拓扑（`TopologyHello` `0x10`）及双机布局（`SharedLayoutSync` `0x11`）；
/// - 协调跨机共享 DDC 显示器端口自学习与双向切源接力（`DdcRelayRequest` `0x12` / `DdcRelayAck` `0x13`）；
/// - 保留 `connection` 属性以便 Wave 3（剪贴板/文件流）与 Wave 4（软 KVM）直接挂载处理器。
@MainActor
final class PeerLinkController: ObservableObject {
    @Published private(set) var linkStatus: PeerLinkStatus = .unpaired
    @Published private(set) var pairedPeer: TrustedPeerRecord?
    @Published private(set) var discoveredHosts: [PeerDiscoveredHost] = []
    @Published private(set) var activePairingCode: String?
    @Published private(set) var pairingRemainingSeconds: Int = 0
    @Published private(set) var isPairingInProgress = false
    @Published private(set) var pairingError: String?
    @Published private(set) var lastRelayNotice: String?
    @Published private(set) var lastRelayNoticeIsError = false

    @Published private(set) var localTopology: PeerHostTopology?
    @Published private(set) var peerTopology: PeerHostTopology?
    @Published private(set) var sharedLayout: SharedPeerLayout?
    @Published private(set) var matchedDdcMonitors: [PeerMatchedDdcMonitor] = []

    /// 收到对端 `DdcRelayRequest`（0x12）时由 `AppState` 执行本机 DDC 切源并返回 `DdcRelayAck`（0x13）
    var onIncomingDdcRelayRequest: ((DdcRelayRequest) -> DdcRelayAck)?

    let identityStore: PeerIdentityStore
    let pairingCodeManager: PeerPairingCodeManager
    let connection: PeerConnectionEngine
    private let discovery: PeerDiscoveryService

    private var pairingCountdownTimer: Timer?
    private var autoReconnectTimer: Timer?
    private var relayNoticeClearWorkItem: DispatchWorkItem?
    private var lastAutoDialAttemptAt: Date = .distantPast
    private var isStarted = false
    private var lastLocalMonitorsSnapshot: [LocalDdcMonitorIdentity] = []
    private var lastSystemDisplaysSnapshot: [SystemDisplayInfo] = []
    private var lastExternalControllersSnapshot: [ExternalDisplayController] = []

    init(identityStore: PeerIdentityStore = PeerIdentityStore()) {
        self.identityStore = identityStore
        self.pairingCodeManager = PeerPairingCodeManager()
        let hostNameProvider: () -> String = {
            let localized = Host.current().localizedName?.trimmingCharacters(in: .whitespacesAndNewlines)
            if let localized, !localized.isEmpty {
                return localized
            }
            return ProcessInfo.processInfo.hostName
        }

        self.connection = PeerConnectionEngine(
            identityStore: identityStore,
            pairingCodeManager: pairingCodeManager,
            localHostNameProvider: hostNameProvider,
            controlPort: PeerWireConstants.controlPort,
            bulkPort: PeerWireConstants.bulkPort
        )
        let connRef = self.connection
        let codeMgrRef = self.pairingCodeManager
        self.discovery = PeerDiscoveryService(
            localHostId: identityStore.hostId,
            localHostNameProvider: hostNameProvider,
            localIdFingerprint: identityStore.idFingerprint,
            ctrlPortProvider: { connRef.boundCtrlPort > 0 ? connRef.boundCtrlPort : PeerWireConstants.controlPort },
            bulkPortProvider: { connRef.boundBulkPort > 0 ? connRef.boundBulkPort : PeerWireConstants.bulkPort },
            pairingOpenProvider: { codeMgrRef.activeCodeIfValid() != nil }
        )

        self.pairedPeer = identityStore.pairedPeer
        self.sharedLayout = identityStore.sharedLayout
        self.linkStatus = identityStore.pairedPeer == nil ? .unpaired : .disconnected

        wireCallbacks()
    }

    var localHostId: String { identityStore.hostId }
    var localFingerprint: String { identityStore.idFingerprint }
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

    var isDirectCableActive: Bool {
        guard case .connected(_, let ip, _) = linkStatus else { return false }
        if let ipVal = LanScanner.parseIPv4(ip), PeerNetworkInterfaces.isLinkLocalIPv4(ipVal) {
            return true
        }
        return pairedDiscoveredHost?.isDirectLinkLocal ?? false
    }

    var connectionStatusText: String {
        switch linkStatus {
        case .unpaired:
            return "未配对"
        case .disconnected:
            return pairedPeer == nil ? "未配对" : "已配对 · 等待对端在线"
        case .connecting:
            return "正在连接…"
        case .connected(_, let ip, _):
            let isLinkLocal = LanScanner.parseIPv4(ip).map(PeerNetworkInterfaces.isLinkLocalIPv4) ?? false
            let discovered = pairedDiscoveredHost
            let rttMs = discovered?.rttMs
            let rttSuffix: String
            if let rttMs {
                if rttMs < 1.0 {
                    rttSuffix = String(format: " %.1fms", max(0.1, rttMs))
                } else {
                    rttSuffix = String(format: " %.0fms", rttMs.rounded())
                }
            } else {
                rttSuffix = ""
            }
            if isLinkLocal || (discovered?.isDirectLinkLocal == true) {
                return "在线 · 网线直连\(rttSuffix)"
            }
            if discovered?.isWired == true {
                return "在线 · 有线局域网\(rttSuffix)"
            }
            return "在线 · 局域网\(rttSuffix)"
        }
    }

    /// 处于对端活跃、本机切离/离线且已知本机锚定端口的共享 DDC 显示器（可一键「切回本机」）
    var pullBackCandidates: [PeerMatchedDdcMonitor] {
        guard isConnected else { return [] }
        return matchedDdcMonitors.filter(\.canPullBackViaPeerRelay)
    }

    func peerMatch(forDisplayKey displayKey: String) -> PeerMatchedDdcMonitor? {
        matchedDdcMonitors.first(where: { $0.local.displayKey == displayKey })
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
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        pairingCountdownTimer?.invalidate()
        pairingCountdownTimer = nil
        autoReconnectTimer?.invalidate()
        autoReconnectTimer = nil
        relayNoticeClearWorkItem?.cancel()
        relayNoticeClearWorkItem = nil
        discovery.stop()
        connection.stop()
    }

    func broadcastBeaconNow() {
        discovery.broadcastBeaconNow()
    }

    // MARK: - 配对与连接控制

    func openSixDigitPairingCode() {
        pairingError = nil
        let state = pairingCodeManager.generate()
        activePairingCode = state.code
        pairingRemainingSeconds = state.remainingSeconds()
        startPairingCountdownTimer()
        discovery.broadcastBeaconNow()
        AppLogger.shared.info("PeerLink 已开启 6 位一次性配对码（5 分钟有效）", category: .peer)
    }

    func closePairingCode() {
        pairingCodeManager.invalidate()
        activePairingCode = nil
        pairingRemainingSeconds = 0
        pairingCountdownTimer?.invalidate()
        pairingCountdownTimer = nil
        discovery.broadcastBeaconNow()
    }

    func pairWithHost(_ host: PeerDiscoveredHost, code: String) {
        pairWithAddress(
            ip: host.activeEndpoint.ip,
            ctrlPort: host.activeEndpoint.ctrlPort,
            bulkPort: host.activeEndpoint.bulkPort,
            code: code
        )
    }

    func pairWithAddress(
        ip: String,
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        code: String
    ) {
        let trimmedIP = ip.trimmingCharacters(in: .whitespacesAndNewlines)
        guard LanScanner.parseIPv4(trimmedIP) != nil else {
            pairingError = "请输入有效的对端 IPv4 地址"
            return
        }
        let digits = code.filter(\.isNumber)
        guard digits.count == 6 else {
            pairingError = "请输入完整的 6 位数字配对码"
            return
        }
        pairingError = nil
        isPairingInProgress = true

        connection.connectPair(
            ip: trimmedIP,
            ctrlPort: ctrlPort,
            bulkPort: bulkPort,
            sixDigitCode: digits
        ) { [weak self] result in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isPairingInProgress = false
                switch result {
                case .success(let record):
                    self.pairedPeer = record
                    self.pairingError = nil
                    self.closePairingCode()
                    self.onSessionAuthenticated()
                case .failure(let error):
                    self.pairingError = Self.localizedHandshakeError(error)
                }
            }
        }
    }

    func reconnectNow() {
        guard let host = pairedDiscoveredHost else { return }
        dialResume(to: host.activeEndpoint)
    }

    func unpair() {
        closePairingCode()
        connection.disconnectActiveSessions()
        identityStore.clearPairedPeer()
        pairedPeer = nil
        peerTopology = nil
        sharedLayout = nil
        matchedDdcMonitors = []
        pairingError = nil
        linkStatus = .unpaired
        AppLogger.shared.info("PeerLink 已解除对端配对并清除信任凭据与共享布局", category: .peer)
    }

    // MARK: - 拓扑构建、布局同步与跨机 DDC 匹配

    func updateLocalTopology(
        systemDisplays: [SystemDisplayInfo],
        externalControllers: [ExternalDisplayController]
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
            displays: descriptors
        )

        let topologyChanged = (topology != localTopology)
        localTopology = topology
        rebuildLocalDdcIdentitiesAndMatch()
        ensureDefaultLayoutIfNeeded(broadcastIfCreated: false)

        if topologyChanged && isConnected {
            _ = connection.sendControlJSON(msgType: .topologyHello, value: topology)
        }
    }

    func updateSharedAdjacency(
        anchorDisplayKey: String,
        peerDisplayKey: String,
        edgeOnAnchor: PeerScreenEdge,
        offsetMm: Double
    ) {
        guard let peerId = pairedPeer?.peerHostId ?? peerTopology?.hostId else { return }
        let roundedOffset = (offsetMm * 10.0).rounded() / 10.0
        let adjacency = PeerScreenAdjacency(
            anchorHostId: identityStore.hostId,
            anchorDisplayKey: anchorDisplayKey,
            peerHostId: peerId,
            peerDisplayKey: peerDisplayKey,
            edgeOnAnchor: edgeOnAnchor,
            offsetMm: roundedOffset
        )
        let nextRev = PeerLayoutEngine.nextRevision(local: sharedLayout)
        let layout = SharedPeerLayout(
            revision: nextRev,
            updatedByHostId: identityStore.hostId,
            updatedAtMs: PeerLayoutEngine.currentEpochMs(),
            adjacency: adjacency
        )
        sharedLayout = layout
        identityStore.saveSharedLayout(layout)
        if isConnected {
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: layout)
        }
    }

    func resetLayoutToDefault() {
        guard let anchorDisp = preferredLocalAnchorDisplay(),
              let peerTopo = peerTopology,
              let peerDisp = preferredPeerDisplay(in: peerTopo) else {
            return
        }
        let def = PeerLayoutEngine.defaultAdjacency(
            anchorHostId: identityStore.hostId,
            anchorDisplay: anchorDisp,
            peerHostId: peerTopo.hostId,
            peerDisplay: peerDisp
        )
        updateSharedAdjacency(
            anchorDisplayKey: def.anchorDisplayKey,
            peerDisplayKey: def.peerDisplayKey,
            edgeOnAnchor: def.edgeOnAnchor,
            offsetMm: def.offsetMm
        )
    }

    func preferredLocalAnchorDisplay() -> PeerDisplayDescriptor? {
        guard let topo = localTopology else { return nil }
        let active = topo.displays.filter(\.isActive)
        if let ext = active.first(where: { $0.pnpId != "" && $0.boundsX == 0 && $0.boundsY == 0 }) {
            return ext
        }
        return active.first ?? topo.displays.first
    }

    func preferredPeerDisplay(in peerTopo: PeerHostTopology) -> PeerDisplayDescriptor? {
        let active = peerTopo.displays.filter(\.isActive)
        return active.first(where: { $0.boundsX == 0 && $0.boundsY == 0 })
            ?? active.first
            ?? peerTopo.displays.first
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
            showRelayNotice("对端未连接，无法发起 DDC 接力切源", isError: true)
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
            showRelayNotice("已请求 \(peerName) 切换「\(displayLabel)」信号源…", isError: false)
        } else {
            showRelayNotice("发送 DDC 接力指令失败", isError: true)
        }
        return sent
    }

    @discardableResult
    func pullBackMonitorToLocal(_ match: PeerMatchedDdcMonitor) -> Bool {
        guard let localCode = match.local.anchoredLocalVcp60, localCode != 0 else {
            showRelayNotice("未记录「\(match.local.displayName)」的本机输入口，请先在接回本机时探测一次", isError: true)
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

        connection.onStatusChanged = { [weak self] status in
            Task { @MainActor [weak self] in
                self?.handleConnectionStatusChanged(status)
            }
        }

        connection.onPaired = { [weak self] record in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.pairedPeer = record
                self.closePairingCode()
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
            guard let layout = try? JSONDecoder().decode(SharedPeerLayout.self, from: payload) else { return }
            Task { @MainActor [weak self] in
                self?.handleIncomingSharedLayout(layout)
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

    private func handleConnectionStatusChanged(_ status: PeerLinkStatus) {
        let wasConnected = isConnected
        linkStatus = status
        pairedPeer = identityStore.pairedPeer

        if isConnected && !wasConnected {
            onSessionAuthenticated()
        }
    }

    private func onSessionAuthenticated() {
        if let topo = localTopology {
            _ = connection.sendControlJSON(msgType: .topologyHello, value: topo)
        }
        if let layout = sharedLayout {
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: layout)
        }
    }

    private func handleDiscoveredHostsChanged(_ hosts: [PeerDiscoveredHost]) {
        discoveredHosts = hosts
        maybeAutoConnectPairedPeer()
    }

    private func handleEndpointSwitched(hostId: String, endpoint: PeerEndpointCandidate) {
        guard let peer = pairedPeer, peer.peerHostId == hostId else { return }
        // 若当前已连接但活动 IP 落后于新胜出端点（例如刚插上网线切换至 169.254.x.x），平滑重拨升级链路
        if let activeIP = connection.activeControlRemoteIP, activeIP != endpoint.ip {
            AppLogger.shared.info("PeerLink 检测到更优链路 \(endpoint.ip)（原 \(activeIP)），执行平滑切换", category: .peer)
            dialResume(to: endpoint)
        } else if !isConnected {
            maybeAutoConnectPairedPeer()
        }
    }

    private func maybeAutoConnectPairedPeer() {
        guard isStarted,
              !isPairingInProgress,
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
        dialResume(to: host.activeEndpoint)
    }

    private func dialResume(to endpoint: PeerEndpointCandidate) {
        lastAutoDialAttemptAt = Date()
        connection.connectResume(
            ip: endpoint.ip,
            ctrlPort: endpoint.ctrlPort,
            bulkPort: endpoint.bulkPort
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
        if var peer = pairedPeer, peer.peerHostId == topo.hostId, peer.peerHostName != topo.hostName {
            peer.peerHostName = topo.hostName
            identityStore.savePairedPeer(peer)
            pairedPeer = peer
        }
        rebuildLocalDdcIdentitiesAndMatch()
        ensureDefaultLayoutIfNeeded(broadcastIfCreated: true)
    }

    private func handleIncomingSharedLayout(_ remote: SharedPeerLayout) {
        let resolved = PeerLayoutEngine.resolveConflict(local: sharedLayout, remote: remote)
        if resolved != sharedLayout {
            sharedLayout = resolved
            identityStore.saveSharedLayout(resolved)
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
            showRelayNotice("已通过双机接力完成信号源切换", isError: false)
        } else {
            showRelayNotice("对端 DDC 切源接力失败：\(ack.error ?? "未找到匹配显示器")", isError: true)
        }
    }

    private func rebuildLocalDdcIdentitiesAndMatch() {
        var identities: [LocalDdcMonitorIdentity] = []
        var seenDisplayKeys = Set<String>()
        var seenPnpSerial = Set<String>()

        // 1. 当前活跃/在线的非智能外接屏控制器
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

        // 2. DdcSettingsStore 中已记忆但当前切离/离线的历史 DDC 显示器（用于「切回本机（经对端接力）」）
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

    private func ensureDefaultLayoutIfNeeded(broadcastIfCreated: Bool) {
        guard sharedLayout == nil,
              let localAnchor = preferredLocalAnchorDisplay(),
              let peerTopo = peerTopology,
              let peerPrimary = preferredPeerDisplay(in: peerTopo) else {
            return
        }
        let initial = PeerLayoutEngine.defaultLayout(
            anchorHostId: identityStore.hostId,
            anchorDisplay: localAnchor,
            peerHostId: peerTopo.hostId,
            peerDisplay: peerPrimary
        )
        sharedLayout = initial
        identityStore.saveSharedLayout(initial)
        if broadcastIfCreated && isConnected {
            _ = connection.sendControlJSON(msgType: .sharedLayoutSync, value: initial)
        }
    }

    private func startPairingCountdownTimer() {
        pairingCountdownTimer?.invalidate()
        let timer = Timer(timeInterval: 1.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if let state = self.pairingCodeManager.activeState {
                    self.activePairingCode = state.code
                    self.pairingRemainingSeconds = state.remainingSeconds()
                } else {
                    self.closePairingCode()
                }
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        pairingCountdownTimer = timer
    }

    private func startAutoReconnectTimer() {
        autoReconnectTimer?.invalidate()
        let timer = Timer(timeInterval: 2.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.maybeAutoConnectPairedPeer()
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

    private static func localizedHandshakeError(_ error: Error) -> String {
        if let cryptoErr = error as? PeerCryptoError {
            switch cryptoErr {
            case .invalidPairingCode:
                return "请输入 6 位数字配对码"
            case .authenticationFailed:
                return "配对码不匹配，请核对对端显示的 6 位数字"
            case .pairingClosedOrUnpaired:
                return "对端未开启配对码或配对码已过期"
            case .handshakeRejected(let msg) where msg.contains("unpaired_or_closed"):
                return "对端未开启配对码，请先在对端点击「展示 6 位配对码」"
            case .untrustedPeerIdentity, .signatureVerificationFailed:
                return "对端身份签名校验未通过"
            default:
                return "握手校验失败：\(cryptoErr.description)"
            }
        }
        if let sockErr = error as? PeerSocketError {
            switch sockErr {
            case .connectTimedOut(let ip, _):
                return "连接 \(ip) 超时，请确认两台设备在同一局域网或网线直连已就绪"
            case .connectFailed(let ip, _, _):
                return "无法连接到 \(ip)，请确认对端 MiDisplay 已运行且防火墙未拦截 49528 端口"
            default:
                return "网络连接失败：\(sockErr.description)"
            }
        }
        return "配对失败：\(error.localizedDescription)"
    }
}
