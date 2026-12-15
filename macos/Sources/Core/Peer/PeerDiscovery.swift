import Darwin
import Foundation
import SystemConfiguration

// MARK: - 1. 物理网卡枚举与 IPv4 资格判定（RFC 1918 + 169.254.0.0/16 Link-Local）

struct PeerInterfaceInfo: Equatable, Hashable, Sendable {
    let name: String
    let ipv4: String
    let netmask: String
    let broadcastIPv4: String
    let isLinkLocal: Bool
    let isWiredHint: Bool
}

enum PeerNetworkInterfaces {
    /// IPv4 Link-Local 有效主机范围：`169.254.1.0` .. `169.254.254.255`（Wire Contract 1.1）
    static func isLinkLocalIPv4(_ value: UInt32) -> Bool {
        value >= 0xA9FE_0100 && value <= 0xA9FE_FEFF
    }

    /// 放行两类物理网卡 IPv4 地址：直连网线 `169.254.x.x` 与标准 RFC 1918 私有局域网
    static func isEligiblePeerIPv4(_ value: UInt32) -> Bool {
        isLinkLocalIPv4(value) || LanScanner.isPrivateIPv4(value)
    }

    static func computeBroadcastIPv4(ipv4: UInt32, netmask: UInt32) -> UInt32 {
        (ipv4 & netmask) | ~netmask
    }

    /// 纯函数过滤与排序：剔除虚拟/隧道/VPN 网卡、公网/回环地址与非法掩码；排序优先直连网线 > 有线局域网 > Wi-Fi。
    static func filterEligibleInterfaces(_ candidates: [PeerInterfaceInfo]) -> [PeerInterfaceInfo] {
        var result: [PeerInterfaceInfo] = []
        var seen = Set<String>()
        for item in candidates {
            guard !LanScanner.isVirtualOrTunnelInterfaceName(item.name),
                  let ipVal = LanScanner.parseIPv4(item.ipv4),
                  let maskVal = LanScanner.parseIPv4(item.netmask),
                  isEligiblePeerIPv4(ipVal),
                  LanScanner.isValidNetmask(maskVal) else {
                continue
            }
            let dedupKey = "\(item.name)|\(item.ipv4)"
            guard seen.insert(dedupKey).inserted else { continue }
            let linkLocal = isLinkLocalIPv4(ipVal)
            let broadcast = LanScanner.formatIPv4(computeBroadcastIPv4(ipv4: ipVal, netmask: maskVal))
            result.append(PeerInterfaceInfo(
                name: item.name,
                ipv4: LanScanner.formatIPv4(ipVal),
                netmask: LanScanner.formatIPv4(maskVal),
                broadcastIPv4: broadcast,
                isLinkLocal: linkLocal,
                isWiredHint: item.isWiredHint
            ))
        }
        return result.sorted { lhs, rhs in
            let lScore = (lhs.isLinkLocal && lhs.isWiredHint ? 3 : (lhs.isWiredHint ? 2 : (lhs.isLinkLocal ? 1 : 0)))
            let rScore = (rhs.isLinkLocal && rhs.isWiredHint ? 3 : (rhs.isWiredHint ? 2 : (rhs.isLinkLocal ? 1 : 0)))
            if lScore != rScore { return lScore > rScore }
            if lhs.name != rhs.name { return lhs.name < rhs.name }
            return lhs.ipv4 < rhs.ipv4
        }
    }

    /// 通过 `SystemConfiguration` 区分本机 `en*` 物理网卡是有线以太网还是 Wi-Fi
    private static func wiredInterfaceHints() -> [String: Bool] {
        var map: [String: Bool] = [:]
        guard let list = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] else {
            return map
        }
        for iface in list {
            guard let bsdName = SCNetworkInterfaceGetBSDName(iface) as String?,
                  let type = SCNetworkInterfaceGetInterfaceType(iface) as String? else {
                continue
            }
            if type == (kSCNetworkInterfaceTypeIEEE80211 as String) {
                map[bsdName] = false
            } else if type == (kSCNetworkInterfaceTypeEthernet as String) {
                map[bsdName] = true
            }
        }
        return map
    }

    /// 枚举本机全部活跃物理网卡（含 `169.254.x.x` 网线直连与 RFC 1918 局域网）
    static func activeEligibleInterfaces() -> [PeerInterfaceInfo] {
        var firstAddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&firstAddr) == 0, let head = firstAddr else {
            return []
        }
        defer { Darwin.freeifaddrs(head) }

        let wiredHints = wiredInterfaceHints()
        var rawCandidates: [PeerInterfaceInfo] = []
        var cursor: UnsafeMutablePointer<ifaddrs>? = head
        while let ptr = cursor {
            let ifa = ptr.pointee
            cursor = ifa.ifa_next

            let flags = Int32(bitPattern: ifa.ifa_flags)
            guard (flags & IFF_UP) != 0,
                  (flags & IFF_RUNNING) != 0,
                  (flags & IFF_LOOPBACK) == 0,
                  (flags & IFF_POINTOPOINT) == 0,
                  let addrPtr = ifa.ifa_addr,
                  let maskPtr = ifa.ifa_netmask,
                  addrPtr.pointee.sa_family == sa_family_t(AF_INET),
                  maskPtr.pointee.sa_family == sa_family_t(AF_INET) else {
                continue
            }

            var sinAddr = sockaddr_in()
            var sinMask = sockaddr_in()
            memcpy(&sinAddr, addrPtr, MemoryLayout<sockaddr_in>.size)
            memcpy(&sinMask, maskPtr, MemoryLayout<sockaddr_in>.size)

            let ipVal = UInt32(bigEndian: sinAddr.sin_addr.s_addr)
            let maskVal = UInt32(bigEndian: sinMask.sin_addr.s_addr)
            let name = String(cString: ifa.ifa_name)
            let isLinkLocal = isLinkLocalIPv4(ipVal)
            let isWired: Bool
            if let known = wiredHints[name] {
                isWired = known
            } else {
                // 未在 SCNetworkInterface 找到时：169.254 链路本地在物理 en* 上通常是直连网线/USB-C 网卡
                isWired = isLinkLocal && name.hasPrefix("en")
            }

            rawCandidates.append(PeerInterfaceInfo(
                name: name,
                ipv4: LanScanner.formatIPv4(ipVal),
                netmask: LanScanner.formatIPv4(maskVal),
                broadcastIPv4: LanScanner.formatIPv4(computeBroadcastIPv4(ipv4: ipVal, netmask: maskVal)),
                isLinkLocal: isLinkLocal,
                isWiredHint: isWired
            ))
        }

        return filterEligibleInterfaces(rawCandidates)
    }
}

// MARK: - 2. 候选端点 RTT EWMA 评分与迟滞切换算法（Wire Contract 1.3，纯状态机可单测）

struct PeerEndpointCandidate: Equatable, Sendable {
    let ip: String
    var ctrlPort: UInt16
    var bulkPort: UInt16
    var isLinkLocal: Bool
    var isWiredHint: Bool
    var ewmaRttUs: Double?
    var consecutiveHealthyProbes: Int
    var lastSeenMs: Int64
    var isFailed: Bool

    /// 有效路由代价（微秒等价，越低越优；遵循 Wire Contract 1.3）
    var effectiveCostUs: Double {
        var cost = ewmaRttUs ?? 50_000.0
        if isLinkLocal && isWiredHint {
            cost -= 500.0
        } else if isWiredHint {
            cost -= 200.0
        }
        return cost
    }
}

struct PeerEndpointSelector: Equatable, Sendable {
    static let staleTimeoutMs: Int64 = 2500
    static let hysteresisMarginUs: Double = 300.0
    static let requiredHealthyProbesToPreempt: Int = 2
    static let ewmaAlpha: Double = 0.3

    private(set) var candidatesByIp: [String: PeerEndpointCandidate] = [:]
    private(set) var activeEndpointIp: String?

    var activeEndpoint: PeerEndpointCandidate? {
        guard let ip = activeEndpointIp else { return nil }
        return candidatesByIp[ip]
    }

    mutating func recordBeacon(
        ip: String,
        ctrlPort: UInt16,
        bulkPort: UInt16,
        isLinkLocal: Bool,
        isWiredHint: Bool,
        nowMs: Int64
    ) {
        let inferredLinkLocal = isLinkLocal || (LanScanner.parseIPv4(ip).map(PeerNetworkInterfaces.isLinkLocalIPv4) ?? false)
        if var existing = candidatesByIp[ip] {
            existing.ctrlPort = ctrlPort
            existing.bulkPort = bulkPort
            existing.isLinkLocal = inferredLinkLocal
            existing.isWiredHint = isWiredHint
            existing.lastSeenMs = nowMs
            existing.isFailed = false
            candidatesByIp[ip] = existing
        } else {
            candidatesByIp[ip] = PeerEndpointCandidate(
                ip: ip,
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: inferredLinkLocal,
                isWiredHint: isWiredHint,
                ewmaRttUs: nil,
                consecutiveHealthyProbes: 0,
                lastSeenMs: nowMs,
                isFailed: false
            )
        }
    }

    mutating func recordRttSample(ip: String, rttUs: Double, nowMs: Int64) {
        let clamped = max(10.0, rttUs)
        guard var existing = candidatesByIp[ip] else { return }
        if let prev = existing.ewmaRttUs {
            existing.ewmaRttUs = (1.0 - Self.ewmaAlpha) * prev + Self.ewmaAlpha * clamped
        } else {
            existing.ewmaRttUs = clamped
        }
        existing.consecutiveHealthyProbes += 1
        existing.lastSeenMs = nowMs
        existing.isFailed = false
        candidatesByIp[ip] = existing
    }

    mutating func markFailed(ip: String) {
        guard var existing = candidatesByIp[ip] else { return }
        existing.isFailed = true
        existing.consecutiveHealthyProbes = 0
        candidatesByIp[ip] = existing
    }

    mutating func pruneStale(nowMs: Int64, maxRetentionMs: Int64 = 15_000) {
        candidatesByIp = candidatesByIp.filter { nowMs - $0.value.lastSeenMs <= maxRetentionMs }
        if let active = activeEndpointIp, candidatesByIp[active] == nil {
            activeEndpointIp = nil
        }
    }

    /// 依据迟滞规则评估并选择当前最优端点。
    /// - 返回 `(endpoint, switched)`：`switched == true` 表示活动端点发生了变化（例如网线插拔切换）。
    @discardableResult
    mutating func selectEndpoint(nowMs: Int64) -> (endpoint: PeerEndpointCandidate?, switched: Bool) {
        let healthy = candidatesByIp.values.filter {
            !$0.isFailed && (nowMs - $0.lastSeenMs) <= Self.staleTimeoutMs
        }
        let sortedHealthy = healthy.sorted { lhs, rhs in
            if abs(lhs.effectiveCostUs - rhs.effectiveCostUs) > 0.001 {
                return lhs.effectiveCostUs < rhs.effectiveCostUs
            }
            return lhs.ip < rhs.ip
        }

        // 1. 当前无活动端点，或当前活动端点已失效 / 超时（> 2500ms） -> 立即切换至最优健康端点
        let currentActive: PeerEndpointCandidate? = activeEndpointIp.flatMap { candidatesByIp[$0] }
        let activeIsHealthy = currentActive.map {
            !$0.isFailed && (nowMs - $0.lastSeenMs) <= Self.staleTimeoutMs
        } ?? false

        if !activeIsHealthy {
            let next = sortedHealthy.first
            let changed = next?.ip != activeEndpointIp
            activeEndpointIp = next?.ip
            return (next, changed)
        }

        guard let active = currentActive else {
            return (nil, false)
        }

        // 2. 当前活动端点仍健康 -> 仅当候选端点连续 >= 2 次探测健康且 cost + 300us < activeCost 时抢占切换
        let activeCost = active.effectiveCostUs
        for candidate in sortedHealthy where candidate.ip != active.ip {
            if candidate.consecutiveHealthyProbes >= Self.requiredHealthyProbesToPreempt
                && (candidate.effectiveCostUs + Self.hysteresisMarginUs) < activeCost {
                activeEndpointIp = candidate.ip
                return (candidate, true)
            }
        }

        return (active, false)
    }

    /// 确定性自动重连发起方判定（Wire Contract 1.3）：
    /// 字典序较小的 `hostId` 主动发起 TCP `resume`；若已发现超过 2500ms 仍未收到对方连入则允许兜底反拨。
    static func shouldInitiateResume(
        localHostId: String,
        peerHostId: String,
        elapsedSinceDiscoveredMs: Int64
    ) -> Bool {
        if localHostId.lowercased() < peerHostId.lowercased() {
            return true
        }
        return elapsedSinceDiscoveredMs >= staleTimeoutMs
    }
}

// MARK: - 3. 发现到的局域网/直连主机摘要

struct PeerDiscoveredHost: Equatable, Identifiable, Sendable {
    let hostId: String
    let hostName: String
    let os: String
    let idFingerprint: String
    let pairingOpen: Bool
    let activeEndpoint: PeerEndpointCandidate
    let allEndpoints: [PeerEndpointCandidate]
    let firstSeenMs: Int64
    let lastSeenMs: Int64

    var id: String { hostId }

    var isDirectLinkLocal: Bool {
        activeEndpoint.isLinkLocal
    }

    var isWired: Bool {
        activeEndpoint.isWiredHint
    }

    var rttMs: Double? {
        activeEndpoint.ewmaRttUs.map { $0 / 1000.0 }
    }

    var formattedLinkBadge: String {
        let linkKind: String
        if isDirectLinkLocal {
            linkKind = "网线直连"
        } else if isWired {
            linkKind = "有线局域网"
        } else {
            linkKind = "局域网"
        }
        if let rtt = rttMs {
            if rtt < 1.0 {
                return String(format: "%@ %.1fms", linkKind, max(0.1, rtt))
            }
            return String(format: "%@ %.0fms", linkKind, rtt.rounded())
        }
        return linkKind
    }
}

// MARK: - 4. UDP Port 49527 广播发现与单播 RTT 探测服务

final class PeerDiscoveryService {
    private struct TrackedPeer {
        var hostId: String
        var hostName: String
        var os: String
        var idFingerprint: String
        var pairingOpen: Bool
        var firstSeenMs: Int64
        var lastSeenMs: Int64
        var selector: PeerEndpointSelector
    }

    private let localHostId: String
    private let localHostNameProvider: () -> String
    private let localIdFingerprint: String
    private let ctrlPortProvider: () -> UInt16
    private let bulkPortProvider: () -> UInt16
    private let pairingOpenProvider: () -> Bool
    private let udpPort: UInt16

    private let queue = DispatchQueue(label: "com.midisplay.peer.discovery", qos: .utility)
    private var socketFd: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var timerSource: DispatchSourceTimer?
    private var isRunning = false
    private var probeSeq: UInt32 = 0
    private var pendingProbes: [UInt32: (ip: String, hostId: String, sentUs: Int64)] = [:]
    private var peersByHostId: [String: TrackedPeer] = [:]

    var onDiscoveredHostsChanged: (([PeerDiscoveredHost]) -> Void)?
    var onEndpointSwitched: ((String, PeerEndpointCandidate) -> Void)?

    init(
        localHostId: String,
        localHostNameProvider: @escaping () -> String,
        localIdFingerprint: String,
        ctrlPortProvider: @escaping () -> UInt16,
        bulkPortProvider: @escaping () -> UInt16,
        pairingOpenProvider: @escaping () -> Bool,
        udpPort: UInt16 = PeerWireConstants.udpDiscoveryPort
    ) {
        self.localHostId = localHostId
        self.localHostNameProvider = localHostNameProvider
        self.localIdFingerprint = localIdFingerprint
        self.ctrlPortProvider = ctrlPortProvider
        self.bulkPortProvider = bulkPortProvider
        self.pairingOpenProvider = pairingOpenProvider
        self.udpPort = udpPort
    }

    deinit {
        stop()
    }

    func start() {
        queue.async { [weak self] in
            self?.startLocked()
        }
    }

    func stop() {
        queue.sync {
            stopLocked()
        }
    }

    /// 立即广播一次 Beacon（例如开启/关闭 6 位配对码时调用）
    func broadcastBeaconNow() {
        queue.async { [weak self] in
            self?.sendBeaconsLocked()
        }
    }

    /// 通知发现器某个端点已发生 TCP 连接失败或心跳超时，立即触发故障转移选路
    func markEndpointFailed(hostId: String, ip: String) {
        queue.async { [weak self] in
            guard let self, var peer = self.peersByHostId[hostId] else { return }
            let nowMs = PeerLayoutEngine.currentEpochMs()
            peer.selector.markFailed(ip: ip)
            let selection = peer.selector.selectEndpoint(nowMs: nowMs)
            self.peersByHostId[hostId] = peer
            if selection.switched, let next = selection.endpoint {
                self.onEndpointSwitched?(hostId, next)
            }
            self.publishSnapshotLocked(nowMs: nowMs)
        }
    }

    func currentDiscoveredHosts() -> [PeerDiscoveredHost] {
        queue.sync {
            makeSnapshotLocked(nowMs: PeerLayoutEngine.currentEpochMs())
        }
    }

    private func startLocked() {
        guard !isRunning else { return }
        let fd = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
        guard fd >= 0 else {
            AppLogger.shared.error("PeerDiscovery 创建 UDP socket 失败: errno=\(errno)", category: .peer)
            return
        }

        var one: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

        let flags = Darwin.fcntl(fd, F_GETFL, 0)
        if flags >= 0 {
            _ = Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK)
        }

        var bindAddr = sockaddr_in()
        bindAddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        bindAddr.sin_family = sa_family_t(AF_INET)
        bindAddr.sin_port = udpPort.bigEndian
        bindAddr.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)

        let bindRc = withUnsafePointer(to: &bindAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        if bindRc != 0 {
            AppLogger.shared.warning("PeerDiscovery 绑定 UDP:\(udpPort) 失败: errno=\(errno)", category: .peer)
            Darwin.close(fd)
            return
        }

        socketFd = fd
        isRunning = true

        let reader = DispatchSource.makeReadSource(fileDescriptor: fd, queue: queue)
        reader.setEventHandler { [weak self] in
            self?.drainIncomingDatagramsLocked()
        }
        reader.resume()
        readSource = reader

        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .milliseconds(150), repeating: .seconds(2), leeway: .milliseconds(100))
        timer.setEventHandler { [weak self] in
            self?.tickLocked()
        }
        timer.resume()
        timerSource = timer

        AppLogger.shared.info("PeerDiscovery 已启动，监听 UDP:\(udpPort)", category: .peer)
    }

    private func stopLocked() {
        guard isRunning else { return }
        isRunning = false
        timerSource?.cancel()
        timerSource = nil
        readSource?.cancel()
        readSource = nil
        if socketFd >= 0 {
            Darwin.close(socketFd)
            socketFd = -1
        }
        pendingProbes.removeAll()
    }

    private func tickLocked() {
        guard isRunning, socketFd >= 0 else { return }
        let nowMs = PeerLayoutEngine.currentEpochMs()
        sendBeaconsLocked()
        sendRttProbesLocked(nowMs: nowMs)
        prunePeersLocked(nowMs: nowMs)
    }

    private func sendBeaconsLocked() {
        guard socketFd >= 0 else { return }
        let interfaces = PeerNetworkInterfaces.activeEligibleInterfaces()
        let nowMs = PeerLayoutEngine.currentEpochMs()
        let hostName = localHostNameProvider()
        let ctrlPort = ctrlPortProvider()
        let bulkPort = bulkPortProvider()
        let pairingOpen = pairingOpenProvider()

        var sentTargets = Set<String>()
        for iface in interfaces {
            let packet = PeerBeaconPacket(
                hostId: localHostId,
                hostName: hostName,
                os: "macos",
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: iface.isLinkLocal,
                isWiredHint: iface.isWiredHint,
                pairingOpen: pairingOpen,
                idFingerprint: localIdFingerprint,
                tsMs: nowMs
            )
            guard let wire = try? PeerUdpCodec.encode(packet) else { continue }
            if sentTargets.insert(iface.broadcastIPv4).inserted {
                sendDatagramLocked(wire, toIP: iface.broadcastIPv4, port: udpPort, bindSourceIP: iface.ipv4)
            }
            sendDatagramLocked(wire, toIP: "255.255.255.255", port: udpPort, bindSourceIP: iface.ipv4)
        }

        if interfaces.isEmpty {
            let fallback = PeerBeaconPacket(
                hostId: localHostId,
                hostName: hostName,
                os: "macos",
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: false,
                isWiredHint: false,
                pairingOpen: pairingOpen,
                idFingerprint: localIdFingerprint,
                tsMs: nowMs
            )
            if let wire = try? PeerUdpCodec.encode(fallback) {
                sendDatagramLocked(wire, toIP: "255.255.255.255", port: udpPort, bindSourceIP: nil)
            }
        }
    }

    private func sendRttProbesLocked(nowMs: Int64) {
        guard socketFd >= 0 else { return }
        let nowUs = Self.monotonicMicros()
        // 清理超时未响应的探针记录
        pendingProbes = pendingProbes.filter { nowUs - $0.value.sentUs <= 6_000_000 }

        for (hostId, peer) in peersByHostId {
            for candidate in peer.selector.candidatesByIp.values {
                guard nowMs - candidate.lastSeenMs <= 10_000 else { continue }
                probeSeq &+= 1
                let seq = probeSeq
                pendingProbes[seq] = (ip: candidate.ip, hostId: hostId, sentUs: nowUs)
                let ping = PeerRttProbePacket(
                    kind: "ping",
                    hostId: localHostId,
                    seq: seq,
                    sentUs: nowUs
                )
                if let wire = try? PeerUdpCodec.encode(ping) {
                    sendDatagramLocked(wire, toIP: candidate.ip, port: udpPort, bindSourceIP: nil)
                }
            }
        }
    }

    private func sendDatagramLocked(_ data: Data, toIP ip: String, port: UInt16, bindSourceIP: String?) {
        guard socketFd >= 0, let ipVal = LanScanner.parseIPv4(ip) else { return }

        // 对 169.254.x.x / 255.255.255.255 定向广播时，使用临时绑源 IP 或直接用主 socket 发送
        var targetFd = socketFd
        var tempFd: Int32 = -1
        if let srcIp = bindSourceIP, let srcVal = LanScanner.parseIPv4(srcIp) {
            let fd = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
            if fd >= 0 {
                var one: Int32 = 1
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, socklen_t(MemoryLayout<Int32>.size))
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
                var srcAddr = sockaddr_in()
                srcAddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                srcAddr.sin_family = sa_family_t(AF_INET)
                srcAddr.sin_port = 0
                srcAddr.sin_addr = in_addr(s_addr: srcVal.bigEndian)
                let rc = withUnsafePointer(to: &srcAddr) { ptr in
                    ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                        Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
                if rc == 0 {
                    tempFd = fd
                    targetFd = fd
                } else {
                    Darwin.close(fd)
                }
            }
        }
        defer {
            if tempFd >= 0 {
                Darwin.close(tempFd)
            }
        }

        var dst = sockaddr_in()
        dst.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        dst.sin_family = sa_family_t(AF_INET)
        dst.sin_port = port.bigEndian
        dst.sin_addr = in_addr(s_addr: ipVal.bigEndian)

        data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            _ = withUnsafePointer(to: &dst) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.sendto(targetFd, base, data.count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }
    }

    private func drainIncomingDatagramsLocked() {
        guard socketFd >= 0 else { return }
        var buffer = [UInt8](repeating: 0, count: 1024)
        var changed = false
        let nowMs = PeerLayoutEngine.currentEpochMs()

        while true {
            var srcAddr = sockaddr_in()
            var srcLen = socklen_t(MemoryLayout<sockaddr_in>.size)
            let received = withUnsafeMutablePointer(to: &srcAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.recvfrom(socketFd, &buffer, buffer.count, 0, saPtr, &srcLen)
                }
            }
            if received <= 0 {
                break
            }
            let senderIpVal = UInt32(bigEndian: srcAddr.sin_addr.s_addr)
            let senderIp = LanScanner.formatIPv4(senderIpVal)
            let senderPort = UInt16(bigEndian: srcAddr.sin_port)
            let data = Data(buffer[0..<received])
            guard let packet = try? PeerUdpCodec.decode(data) else { continue }

            switch packet {
            case .beacon(let beacon):
                guard beacon.hostId != localHostId, !beacon.hostId.isEmpty else { continue }
                var peer = peersByHostId[beacon.hostId] ?? TrackedPeer(
                    hostId: beacon.hostId,
                    hostName: beacon.hostName,
                    os: beacon.os,
                    idFingerprint: beacon.idFingerprint,
                    pairingOpen: beacon.pairingOpen,
                    firstSeenMs: nowMs,
                    lastSeenMs: nowMs,
                    selector: PeerEndpointSelector()
                )
                peer.hostName = beacon.hostName
                peer.os = beacon.os
                peer.idFingerprint = beacon.idFingerprint
                peer.pairingOpen = beacon.pairingOpen
                peer.lastSeenMs = nowMs
                peer.selector.recordBeacon(
                    ip: senderIp,
                    ctrlPort: beacon.ctrlPort,
                    bulkPort: beacon.bulkPort,
                    isLinkLocal: beacon.isLinkLocal || PeerNetworkInterfaces.isLinkLocalIPv4(senderIpVal),
                    isWiredHint: beacon.isWiredHint,
                    nowMs: nowMs
                )
                let sel = peer.selector.selectEndpoint(nowMs: nowMs)
                peersByHostId[beacon.hostId] = peer
                if sel.switched, let ep = sel.endpoint {
                    onEndpointSwitched?(beacon.hostId, ep)
                }
                changed = true

            case .rttProbe(let probe):
                guard probe.hostId != localHostId else { continue }
                if probe.kind == "ping" {
                    let pong = PeerRttProbePacket(
                        kind: "pong",
                        hostId: localHostId,
                        seq: probe.seq,
                        sentUs: probe.sentUs
                    )
                    if let wire = try? PeerUdpCodec.encode(pong) {
                        sendDatagramLocked(wire, toIP: senderIp, port: senderPort > 0 ? senderPort : udpPort, bindSourceIP: nil)
                    }
                } else if probe.kind == "pong" {
                    let nowUs = Self.monotonicMicros()
                    if let pending = pendingProbes.removeValue(forKey: probe.seq),
                       var peer = peersByHostId[pending.hostId] {
                        let rttUs = Double(max(10, nowUs - pending.sentUs))
                        peer.lastSeenMs = nowMs
                        peer.selector.recordRttSample(ip: pending.ip, rttUs: rttUs, nowMs: nowMs)
                        let sel = peer.selector.selectEndpoint(nowMs: nowMs)
                        peersByHostId[pending.hostId] = peer
                        if sel.switched, let ep = sel.endpoint {
                            onEndpointSwitched?(pending.hostId, ep)
                        }
                        changed = true
                    }
                }
            }
        }

        if changed {
            publishSnapshotLocked(nowMs: nowMs)
        }
    }

    private func prunePeersLocked(nowMs: Int64) {
        let beforeCount = peersByHostId.count
        var updated: [String: TrackedPeer] = [:]
        for (hostId, var peer) in peersByHostId {
            peer.selector.pruneStale(nowMs: nowMs, maxRetentionMs: 12_000)
            if !peer.selector.candidatesByIp.isEmpty && (nowMs - peer.lastSeenMs) <= 12_000 {
                let sel = peer.selector.selectEndpoint(nowMs: nowMs)
                updated[hostId] = peer
                if sel.switched, let ep = sel.endpoint {
                    onEndpointSwitched?(hostId, ep)
                }
            }
        }
        peersByHostId = updated
        if beforeCount != peersByHostId.count || !peersByHostId.isEmpty {
            publishSnapshotLocked(nowMs: nowMs)
        }
    }

    private func makeSnapshotLocked(nowMs: Int64) -> [PeerDiscoveredHost] {
        var hosts: [PeerDiscoveredHost] = []
        for var peer in peersByHostId.values {
            let sel = peer.selector.selectEndpoint(nowMs: nowMs)
            guard let active = sel.endpoint ?? peer.selector.candidatesByIp.values.first else {
                continue
            }
            let all = peer.selector.candidatesByIp.values.sorted { $0.effectiveCostUs < $1.effectiveCostUs }
            hosts.append(PeerDiscoveredHost(
                hostId: peer.hostId,
                hostName: peer.hostName,
                os: peer.os,
                idFingerprint: peer.idFingerprint,
                pairingOpen: peer.pairingOpen,
                activeEndpoint: active,
                allEndpoints: all,
                firstSeenMs: peer.firstSeenMs,
                lastSeenMs: peer.lastSeenMs
            ))
        }
        return hosts.sorted { lhs, rhs in
            if lhs.isDirectLinkLocal != rhs.isDirectLinkLocal { return lhs.isDirectLinkLocal }
            if lhs.hostName != rhs.hostName { return lhs.hostName < rhs.hostName }
            return lhs.hostId < rhs.hostId
        }
    }

    private func publishSnapshotLocked(nowMs: Int64) {
        let snapshot = makeSnapshotLocked(nowMs: nowMs)
        onDiscoveredHostsChanged?(snapshot)
    }

    private static func monotonicMicros() -> Int64 {
        Int64(DispatchTime.now().uptimeNanoseconds / 1_000)
    }
}
