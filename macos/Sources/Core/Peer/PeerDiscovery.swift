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
    /// IPv4 Link-Local 有效主机范围：`169.254.1.0` .. `169.254.254.255`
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

    /// 匹配与目标 IPv4 同网段的本机物理网卡（`(target & mask) == (iface & mask)`，优先有线/直连）。
    static func matchingSourceInterface(
        forTargetIP targetIP: String,
        among interfaces: [PeerInterfaceInfo]
    ) -> PeerInterfaceInfo? {
        guard let targetVal = LanScanner.parseIPv4(targetIP) else { return nil }
        var best: PeerInterfaceInfo?
        var bestScore = -1
        for iface in interfaces {
            guard let ipVal = LanScanner.parseIPv4(iface.ipv4),
                  let maskVal = LanScanner.parseIPv4(iface.netmask),
                  LanScanner.isValidNetmask(maskVal) else {
                continue
            }
            if (targetVal & maskVal) == (ipVal & maskVal) {
                let score = (iface.isLinkLocal && iface.isWiredHint ? 3 : (iface.isWiredHint ? 2 : (iface.isLinkLocal ? 1 : 0)))
                if score > bestScore {
                    bestScore = score
                    best = iface
                }
            }
        }
        return best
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

    private static let interfaceCacheLock = NSLock()
    private static var cachedWiredHints: [String: Bool] = [:]
    private static var cachedWiredHintsUptime: TimeInterval = -1000
    private static var cachedActiveInterfaces: [PeerInterfaceInfo] = []
    private static var cachedActiveInterfacesUptime: TimeInterval = -1000

    private static func wiredInterfaceHints() -> [String: Bool] {
        let now = ProcessInfo.processInfo.systemUptime
        interfaceCacheLock.lock()
        if now - cachedWiredHintsUptime < 15.0 {
            let hit = cachedWiredHints
            interfaceCacheLock.unlock()
            return hit
        }
        interfaceCacheLock.unlock()

        var map: [String: Bool] = [:]
        if let list = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] {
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
        }

        interfaceCacheLock.lock()
        cachedWiredHints = map
        cachedWiredHintsUptime = now
        interfaceCacheLock.unlock()
        return map
    }

    static func activeEligibleInterfaces() -> [PeerInterfaceInfo] {
        let now = ProcessInfo.processInfo.systemUptime
        interfaceCacheLock.lock()
        if now - cachedActiveInterfacesUptime < 3.0 {
            let hit = cachedActiveInterfaces
            interfaceCacheLock.unlock()
            return hit
        }
        interfaceCacheLock.unlock()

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

        let filtered = filterEligibleInterfaces(rawCandidates)
        interfaceCacheLock.lock()
        cachedActiveInterfaces = filtered
        cachedActiveInterfacesUptime = now
        interfaceCacheLock.unlock()
        return filtered
    }
}

// MARK: - 1.5 主动 /24 子网 TCP 49528 极速并发扫描器（Contract Section 1.2）

enum PeerSubnetScanner {
    static let maxConcurrency: Int = 32
    static let probeTimeoutMs: Int = 250

    struct ScanTarget: Equatable, Sendable {
        let ip: String
        let isWiredHint: Bool
    }

    /// 枚举每个符合条件的 RFC 1918 物理网卡所在的 `/24` 网段主机（`.1 .. .254`），自动跳过本机 IP 并去重。
    static func enumerateScanTargets(interfaces: [PeerInterfaceInfo]) -> [ScanTarget] {
        let localIps = Set(interfaces.map(\.ipv4))
        var seen = Set<String>()
        var targets: [ScanTarget] = []

        for iface in interfaces {
            guard !iface.isLinkLocal,
                  let ipVal = LanScanner.parseIPv4(iface.ipv4),
                  LanScanner.isPrivateIPv4(ipVal) else {
                continue
            }
            let prefix = ipVal & 0xFFFF_FF00
            for host in UInt32(1)...UInt32(254) {
                let candidateIp = LanScanner.formatIPv4(prefix | host)
                guard !localIps.contains(candidateIp), seen.insert(candidateIp).inserted else {
                    continue
                }
                targets.append(ScanTarget(ip: candidateIp, isWiredHint: iface.isWiredHint))
            }
        }
        return targets
    }

    /// 向单个 `ip:port` 发送 `"MDH2"` `probe_hello` 并读取 `probe_ack`（用于子网扫描与手动 IP 探测）。
    static func probeHost(
        ip: String,
        port: UInt16 = PeerWireConstants.controlPort,
        localHostId: String,
        localHostName: String,
        localCtrlPort: UInt16,
        localBulkPort: UInt16,
        timeoutMs: Int = probeTimeoutMs
    ) -> PeerProbeAck? {
        guard let fd = try? PeerSocketHelpers.connectTcp(
            ip: ip,
            port: port,
            timeoutMs: timeoutMs,
            noDelay: true,
            bufferSize: nil
        ) else {
            return nil
        }
        defer { Darwin.close(fd) }

        let hello = PeerProbeHello(
            hostId: localHostId,
            hostName: localHostName,
            os: "macos",
            ctrlPort: localCtrlPort,
            bulkPort: localBulkPort,
            tsMs: PeerLayoutEngine.currentEpochMs()
        )
        guard let wire = try? PeerHandshakeFraming.encode(hello),
              PeerSocketHelpers.sendAll(fd: fd, data: wire) else {
            return nil
        }

        var decoder = PeerHandshakeFrameDecoder()
        guard let ackData = try? PeerSocketHelpers.readHandshakeFrame(fd: fd, decoder: &decoder, timeoutMs: timeoutMs),
              let ack = try? JSONDecoder().decode(PeerProbeAck.self, from: ackData),
              ack.type == "probe_ack",
              ack.v == PeerWireConstants.protocolVersion,
              ack.ok,
              !ack.hostId.isEmpty,
              ack.hostId != localHostId else {
            return nil
        }
        return ack
    }
}

// MARK: - 2. 候选端点 RTT EWMA 评分与迟滞切换算法（纯状态机可单测）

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

    /// 严格介质分级：0 = 有线直连 (Link-Local) < 1 = 有线局域网 < 2 = 无线 / 未知
    var transportTier: Int {
        if isWiredHint && isLinkLocal { return 0 }
        if isWiredHint { return 1 }
        return 2
    }

    var isIPv6: Bool {
        ip.contains(":")
    }

    /// 有效路由代价（微秒等价，越低越优；同级内比较用，-500us 网线直连，-200us 有线局域网）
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
    static let staleTimeoutMs: Int64 = 6500
    static let resumeFallbackDelayMs: Int64 = 2500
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
        isWiredHint: Bool?,
        preserveWiredHint: Bool = false,
        nowMs: Int64
    ) {
        let inferredLinkLocal = isLinkLocal || LanScanner.isLinkLocalAddress(ip)
        if var existing = candidatesByIp[ip] {
            existing.ctrlPort = ctrlPort
            existing.bulkPort = bulkPort
            existing.isLinkLocal = inferredLinkLocal
            if inferredLinkLocal {
                existing.isWiredHint = true
            } else if let hint = isWiredHint {
                existing.isWiredHint = preserveWiredHint ? (existing.isWiredHint || hint) : hint
            }
            existing.lastSeenMs = nowMs
            existing.isFailed = false
            candidatesByIp[ip] = existing
        } else {
            candidatesByIp[ip] = PeerEndpointCandidate(
                ip: ip,
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: inferredLinkLocal,
                isWiredHint: (isWiredHint ?? false) || inferredLinkLocal,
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
        let (bareTarget, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(ip))
        for key in Array(candidatesByIp.keys) {
            let (bareKey, _) = LanScanner.splitScopedIP(LanScanner.stripIPv4MappedPrefix(key))
            if key == ip || (!bareTarget.isEmpty && bareKey == bareTarget) {
                if var existing = candidatesByIp[key] {
                    existing.isFailed = true
                    existing.consecutiveHealthyProbes = 0
                    candidatesByIp[key] = existing
                }
            }
        }
    }

    mutating func pruneStale(nowMs: Int64, maxRetentionMs: Int64 = 30_000) {
        candidatesByIp = candidatesByIp.filter { nowMs - $0.value.lastSeenMs <= maxRetentionMs }
        if let active = activeEndpointIp, candidatesByIp[active] == nil {
            activeEndpointIp = nil
        }
    }

    static func compareCandidates(_ lhs: PeerEndpointCandidate, _ rhs: PeerEndpointCandidate) -> Bool {
        if lhs.transportTier != rhs.transportTier {
            return lhs.transportTier < rhs.transportTier
        }
        if lhs.transportTier == 0 && lhs.ewmaRttUs == nil && rhs.ewmaRttUs == nil && lhs.isIPv6 != rhs.isIPv6 {
            return lhs.isIPv6
        }
        if abs(lhs.effectiveCostUs - rhs.effectiveCostUs) > 0.001 {
            return lhs.effectiveCostUs < rhs.effectiveCostUs
        }
        return lhs.ip < rhs.ip
    }

    @discardableResult
    mutating func selectEndpoint(nowMs: Int64) -> (endpoint: PeerEndpointCandidate?, switched: Bool) {
        let healthy = candidatesByIp.values.filter {
            !$0.isFailed && (nowMs - $0.lastSeenMs) <= Self.staleTimeoutMs
        }
        let sortedHealthy = healthy.sorted(by: Self.compareCandidates)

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

        let activeCost = active.effectiveCostUs
        for candidate in sortedHealthy where candidate.ip != active.ip {
            // 严格介质分级铁律：健康高优先级介质（有线直连/有线）绝不被低优先级（无线）抢占
            if candidate.transportTier > active.transportTier {
                continue
            }
            if candidate.transportTier < active.transportTier {
                if candidate.consecutiveHealthyProbes >= Self.requiredHealthyProbesToPreempt {
                    activeEndpointIp = candidate.ip
                    return (candidate, true)
                }
                continue
            }
            if candidate.consecutiveHealthyProbes >= Self.requiredHealthyProbesToPreempt
                && (candidate.effectiveCostUs + Self.hysteresisMarginUs) < activeCost {
                activeEndpointIp = candidate.ip
                return (candidate, true)
            }
        }

        return (active, false)
    }

    /// 确定性自动重连发起方判定：字典序较小的 `hostId` 主动发起连接；超过 2500ms 后允许兜底反拨。
    static func shouldInitiateResume(
        localHostId: String,
        peerHostId: String,
        elapsedSinceDiscoveredMs: Int64
    ) -> Bool {
        if localHostId.lowercased() < peerHostId.lowercased() {
            return true
        }
        return elapsedSinceDiscoveredMs >= resumeFallbackDelayMs
    }
}

// MARK: - 3. 发现到的局域网/直连主机摘要

struct PeerDiscoveredHost: Equatable, Identifiable, Sendable {
    let hostId: String
    let hostName: String
    let os: String // "macos" | "windows"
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

    var osDisplayLabel: String {
        os.lowercased() == "windows" ? "Windows" : "macOS"
    }

    private static func isEndpointSubstantivelyEqual(
        _ lhs: PeerEndpointCandidate,
        _ rhs: PeerEndpointCandidate
    ) -> Bool {
        lhs.ip == rhs.ip
            && lhs.ctrlPort == rhs.ctrlPort
            && lhs.bulkPort == rhs.bulkPort
            && lhs.isLinkLocal == rhs.isLinkLocal
            && lhs.isWiredHint == rhs.isWiredHint
            && lhs.isFailed == rhs.isFailed
    }

    /// 忽略纯保活心跳时间戳与 RTT 探测抖动（`lastSeenMs` / `ewmaRttUs` / `consecutiveHealthyProbes`），
    /// 仅在主机集合、身份、名称、OS、活跃端点或端点列表发生实质变化时返回 `true`。
    static func hasSubstantiveChange(
        from previous: [PeerDiscoveredHost],
        to current: [PeerDiscoveredHost]
    ) -> Bool {
        guard previous.count == current.count else { return true }
        for (prev, cur) in zip(previous, current) {
            if prev.hostId != cur.hostId
                || prev.hostName != cur.hostName
                || prev.os != cur.os
                || !isEndpointSubstantivelyEqual(prev.activeEndpoint, cur.activeEndpoint)
                || prev.allEndpoints.count != cur.allEndpoints.count {
                return true
            }
            for (prevEp, curEp) in zip(prev.allEndpoints, cur.allEndpoints) {
                if !isEndpointSubstantivelyEqual(prevEp, curEp) {
                    return true
                }
            }
        }
        return false
    }
}

// MARK: - 4. UDP Port 49527 广播/查询发现 + RTT 探测 + 主动 /24 TCP 49528 扫描服务

final class PeerDiscoveryService {
    static let discoveredHostRetentionMs: Int64 = 30_000

    private struct TrackedPeer {
        var hostId: String
        var hostName: String
        var os: String
        var firstSeenMs: Int64
        var lastSeenMs: Int64
        var selector: PeerEndpointSelector
    }

    private let localHostId: String
    private let localHostNameProvider: () -> String
    private let ctrlPortProvider: () -> UInt16
    private let bulkPortProvider: () -> UInt16
    private let udpPort: UInt16

    private let queue = DispatchQueue(label: "com.midisplay.peer.discovery", qos: .utility)
    private let scanQueue = DispatchQueue(label: "com.midisplay.peer.scanner", qos: .userInitiated, attributes: .concurrent)
    private var socketFd: Int32 = -1
    private var readSource: DispatchSourceRead?
    private var socketFdV6: Int32 = -1
    private var readSourceV6: DispatchSourceRead?
    private var joinedV6MulticastIfIndices = Set<UInt32>()
    private var timerSource: DispatchSourceTimer?
    private var beaconBroadcastEnabled = true
    private var isRunning = false
    private var isScanning = false
    private var probeSeq: UInt32 = 0
    private var pendingProbes: [UInt32: (ip: String, hostId: String, sentUs: Int64)] = [:]
    private var peersByHostId: [String: TrackedPeer] = [:]

    var onDiscoveredHostsChanged: (([PeerDiscoveredHost]) -> Void)?
    var onEndpointSwitched: ((String, PeerEndpointCandidate) -> Void)?
    var onScanningChanged: ((Bool) -> Void)?

    init(
        localHostId: String,
        localHostNameProvider: @escaping () -> String,
        ctrlPortProvider: @escaping () -> UInt16,
        bulkPortProvider: @escaping () -> UInt16,
        udpPort: UInt16 = PeerWireConstants.udpDiscoveryPort
    ) {
        self.localHostId = localHostId
        self.localHostNameProvider = localHostNameProvider
        self.ctrlPortProvider = ctrlPortProvider
        self.bulkPortProvider = bulkPortProvider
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

    func broadcastBeaconNow() {
        queue.async { [weak self] in
            self?.sendBeaconsLocked(kind: "beacon")
        }
    }

    /// 线程安全控制周期性 2s UDP 广播开关：关闭时取消 `timerSource` 仅保留被动 UDP 监听（0 Hz 定时器唤醒），
    /// 开启时立即补发一次 beacon 并恢复 2s 周期。
    func setBeaconBroadcastEnabled(_ enabled: Bool) {
        queue.async { [weak self] in
            self?.setBeaconBroadcastEnabledLocked(enabled)
        }
    }

    /// 只读查询当前周期性广播开关状态（供测试与诊断使用）。
    var isBeaconBroadcastEnabled: Bool {
        queue.sync { beaconBroadcastEnabled }
    }

    /// 主动发现：同时发送 UDP `"discover"` 广播（含 `169.254.255.255:49527`）与 32 并发 `/24` TCP `49528` 快速扫描。
    func scanNow() {
        queue.async { [weak self] in
            guard let self else { return }
            self.sendBeaconsLocked(kind: "discover", includeLinkLocalBroadcast: true)
            guard !self.isScanning else { return }
            self.isScanning = true
            self.onScanningChanged?(true)

            let interfaces = PeerNetworkInterfaces.activeEligibleInterfaces()
            let targets = PeerSubnetScanner.enumerateScanTargets(interfaces: interfaces)
            let localId = self.localHostId
            let localName = self.localHostNameProvider()
            let ctrlPort = self.ctrlPortProvider()
            let bulkPort = self.bulkPortProvider()

            self.scanQueue.async { [weak self] in
                guard let self else { return }
                let sem = DispatchSemaphore(value: PeerSubnetScanner.maxConcurrency)
                let group = DispatchGroup()

                for target in targets {
                    sem.wait()
                    group.enter()
                    self.scanQueue.async { [weak self] in
                        defer {
                            sem.signal()
                            group.leave()
                        }
                        guard let self else { return }
                        if let ack = PeerSubnetScanner.probeHost(
                            ip: target.ip,
                            port: PeerWireConstants.controlPort,
                            localHostId: localId,
                            localHostName: localName,
                            localCtrlPort: ctrlPort,
                            localBulkPort: bulkPort,
                            timeoutMs: PeerSubnetScanner.probeTimeoutMs
                        ) {
                            self.recordDiscoveredHost(
                                hostId: ack.hostId,
                                hostName: ack.hostName,
                                os: ack.os,
                                ip: target.ip,
                                ctrlPort: ack.ctrlPort,
                                bulkPort: ack.bulkPort,
                                isLinkLocal: false,
                                isWiredHint: target.isWiredHint ? true : nil
                            )
                        }
                    }
                }

                group.wait()
                self.queue.async { [weak self] in
                    guard let self else { return }
                    self.isScanning = false
                    self.onScanningChanged?(false)
                }
            }
        }
    }

    /// 双向发现写入接口：供 TCP 49528 扫描收到 `probe_ack` 及监听端收到 `probe_hello` 时立刻写入 `discoveredHosts`。
    /// 注意：纯 TCP 握手（`isWiredHint == nil` 或本地无线侧扫描）不会将已有已知有线端点的 `isWiredHint` 覆盖为 `false`。
    func recordDiscoveredHost(
        hostId: String,
        hostName: String,
        os: String,
        ip: String,
        ctrlPort: UInt16,
        bulkPort: UInt16,
        isLinkLocal: Bool? = nil,
        isWiredHint: Bool? = nil
    ) {
        guard !hostId.isEmpty, hostId != localHostId, !ip.isEmpty else { return }
        queue.async { [weak self] in
            guard let self else { return }
            let nowMs = PeerLayoutEngine.currentEpochMs()
            let (_, scopeIface) = LanScanner.splitScopedIP(ip)
            let linkLocal = isLinkLocal ?? LanScanner.isLinkLocalAddress(ip)
            let localMatchingIface = PeerNetworkInterfaces.matchingSourceInterface(
                forTargetIP: ip,
                among: PeerNetworkInterfaces.activeEligibleInterfaces()
            )
            let scopeTransport = PeerLinkSystemProbe.interfaceTransportKind(forBSDName: scopeIface)
            let effectiveWired: Bool? = (isWiredHint == true
                || linkLocal
                || localMatchingIface?.isWiredHint == true
                || scopeTransport == .wired)
                ? true
                : (scopeTransport == .wifi ? false : isWiredHint)
            self.upsertPeerLocked(
                hostId: hostId,
                hostName: hostName,
                os: os.lowercased(),
                ip: ip,
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: linkLocal,
                isWiredHint: effectiveWired,
                preserveWiredHint: true,
                nowMs: nowMs
            )
            self.publishSnapshotLocked(nowMs: nowMs)
        }
    }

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

        startIPv6MulticastSocketLocked()

        if beaconBroadcastEnabled {
            startBeaconTimerLocked()
        }

        AppLogger.shared.info("PeerDiscovery v2 已启动，监听 UDP:\(udpPort) (IPv4 + IPv6 ff02::1, beaconTimer=\(beaconBroadcastEnabled))", category: .peer)
    }

    private func startBeaconTimerLocked() {
        guard isRunning, timerSource == nil else { return }
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .milliseconds(150), repeating: .seconds(2), leeway: .milliseconds(500))
        timer.setEventHandler { [weak self] in
            self?.tickLocked()
        }
        timer.resume()
        timerSource = timer
    }

    private func setBeaconBroadcastEnabledLocked(_ enabled: Bool) {
        let wasEnabled = beaconBroadcastEnabled
        beaconBroadcastEnabled = enabled
        guard isRunning else { return }
        if enabled {
            startBeaconTimerLocked()
            if !wasEnabled {
                sendBeaconsLocked(kind: "beacon")
            }
        } else {
            timerSource?.cancel()
            timerSource = nil
        }
    }

    private func startIPv6MulticastSocketLocked() {
        let fd6 = Darwin.socket(AF_INET6, SOCK_DGRAM, 0)
        guard fd6 >= 0 else { return }

        var one: Int32 = 1
        var zero: Int32 = 0
        var hops: Int32 = 1
        _ = Darwin.setsockopt(fd6, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd6, SOL_SOCKET, SO_REUSEPORT, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd6, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd6, IPPROTO_IPV6, IPV6_V6ONLY, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd6, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &zero, socklen_t(MemoryLayout<Int32>.size))
        _ = Darwin.setsockopt(fd6, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, socklen_t(MemoryLayout<Int32>.size))

        let flags = Darwin.fcntl(fd6, F_GETFL, 0)
        if flags >= 0 {
            _ = Darwin.fcntl(fd6, F_SETFL, flags | O_NONBLOCK)
        }

        var bindAddr6 = sockaddr_in6()
        bindAddr6.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        bindAddr6.sin6_family = sa_family_t(AF_INET6)
        bindAddr6.sin6_port = udpPort.bigEndian
        bindAddr6.sin6_addr = in6_addr()

        let bindRc = withUnsafePointer(to: &bindAddr6) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(fd6, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
            }
        }
        guard bindRc == 0 else {
            AppLogger.shared.debug("PeerDiscovery 绑定 IPv6 UDP:\(udpPort) 失败: errno=\(errno)", category: .peer)
            Darwin.close(fd6)
            return
        }

        socketFdV6 = fd6
        joinedV6MulticastIfIndices.removeAll()
        refreshV6MulticastMembershipsLocked()

        let reader6 = DispatchSource.makeReadSource(fileDescriptor: fd6, queue: queue)
        reader6.setEventHandler { [weak self] in
            self?.drainIncomingDatagramsV6Locked()
        }
        reader6.resume()
        readSourceV6 = reader6
    }

    private func ensureJoinedV6MulticastLocked(ifIndex: UInt32) {
        guard socketFdV6 >= 0, ifIndex > 0 else { return }
        guard !joinedV6MulticastIfIndices.contains(ifIndex) else { return }
        guard let mcastAddr = LanScanner.parseIPv6("ff02::1") else { return }

        var mreq = ipv6_mreq(ipv6mr_multiaddr: mcastAddr, ipv6mr_interface: ifIndex)
        let rc = Darwin.setsockopt(
            socketFdV6,
            IPPROTO_IPV6,
            IPV6_JOIN_GROUP,
            &mreq,
            socklen_t(MemoryLayout<ipv6_mreq>.size)
        )
        if rc == 0 || errno == EADDRINUSE {
            joinedV6MulticastIfIndices.insert(ifIndex)
        }
    }

    private func refreshV6MulticastMembershipsLocked() {
        guard socketFdV6 >= 0 else { return }
        let wiredV6Ifaces = LanScanner.activePhysicalInterfaceEndpoints()
            .filter { $0.family == "ipv6" && $0.isLinkLocal && $0.isWired && $0.ifIndex > 0 }
        let activeSet = Set(wiredV6Ifaces.map(\.ifIndex))
        joinedV6MulticastIfIndices = joinedV6MulticastIfIndices.intersection(activeSet)
        for ep in wiredV6Ifaces {
            ensureJoinedV6MulticastLocked(ifIndex: ep.ifIndex)
        }
    }

    private func stopLocked() {
        guard isRunning else { return }
        isRunning = false
        timerSource?.cancel()
        timerSource = nil
        readSource?.cancel()
        readSource = nil
        readSourceV6?.cancel()
        readSourceV6 = nil
        if socketFd >= 0 {
            Darwin.close(socketFd)
            socketFd = -1
        }
        if socketFdV6 >= 0 {
            Darwin.close(socketFdV6)
            socketFdV6 = -1
        }
        joinedV6MulticastIfIndices.removeAll()
        pendingProbes.removeAll()
    }

    private func tickLocked() {
        guard isRunning, socketFd >= 0 else { return }
        let nowMs = PeerLayoutEngine.currentEpochMs()
        sendBeaconsLocked(kind: "beacon")
        sendRttProbesLocked(nowMs: nowMs)
        prunePeersLocked(nowMs: nowMs)
    }

    private func makeLocalBeaconPacket(kind: String, isLinkLocal: Bool, isWiredHint: Bool, nowMs: Int64) -> PeerBeaconPacket {
        PeerBeaconPacket(
            v: PeerWireConstants.protocolVersion,
            kind: kind,
            hostId: localHostId,
            hostName: localHostNameProvider(),
            os: "macos",
            ctrlPort: ctrlPortProvider(),
            bulkPort: bulkPortProvider(),
            isLinkLocal: isLinkLocal,
            isWiredHint: isWiredHint,
            tsMs: nowMs
        )
    }

    private func sendBeaconsLocked(kind: String, includeLinkLocalBroadcast: Bool = false) {
        guard socketFd >= 0 else { return }
        let interfaces = PeerNetworkInterfaces.activeEligibleInterfaces()
        let nowMs = PeerLayoutEngine.currentEpochMs()

        var sentTargets = Set<String>()
        for iface in interfaces {
            let packet = makeLocalBeaconPacket(
                kind: kind,
                isLinkLocal: iface.isLinkLocal,
                isWiredHint: iface.isWiredHint,
                nowMs: nowMs
            )
            guard let wire = try? PeerUdpCodec.encode(packet) else { continue }
            if sentTargets.insert(iface.broadcastIPv4).inserted {
                sendDatagramLocked(wire, toIP: iface.broadcastIPv4, port: udpPort, bindSourceIP: iface.ipv4, bindInterfaceName: iface.name)
            }
            sendDatagramLocked(wire, toIP: "255.255.255.255", port: udpPort, bindSourceIP: iface.ipv4, bindInterfaceName: iface.name)
        }

        if includeLinkLocalBroadcast && !sentTargets.contains("169.254.255.255") {
            let llPacket = makeLocalBeaconPacket(kind: kind, isLinkLocal: true, isWiredHint: true, nowMs: nowMs)
            if let wire = try? PeerUdpCodec.encode(llPacket) {
                sendDatagramLocked(wire, toIP: "169.254.255.255", port: udpPort, bindSourceIP: nil)
            }
        }

        if interfaces.isEmpty {
            let fallback = makeLocalBeaconPacket(kind: kind, isLinkLocal: false, isWiredHint: false, nowMs: nowMs)
            if let wire = try? PeerUdpCodec.encode(fallback) {
                sendDatagramLocked(wire, toIP: "255.255.255.255", port: udpPort, bindSourceIP: nil)
            }
        }

        // 物理有线口 IPv6 链路本地组播（ff02::1:49527），冷插无 Wi-Fi/DHCP 时也能 2 秒内发现对端 fe80::
        if socketFdV6 >= 0 {
            refreshV6MulticastMembershipsLocked()
            let wiredV6Ifaces = LanScanner.activePhysicalInterfaceEndpoints()
                .filter { $0.family == "ipv6" && $0.isLinkLocal && $0.isWired && $0.ifIndex > 0 }
            var sentV6Indices = Set<UInt32>()
            if !wiredV6Ifaces.isEmpty {
                let v6Packet = makeLocalBeaconPacket(kind: kind, isLinkLocal: true, isWiredHint: true, nowMs: nowMs)
                if let wire = try? PeerUdpCodec.encode(v6Packet) {
                    for ep in wiredV6Ifaces where sentV6Indices.insert(ep.ifIndex).inserted {
                        sendMulticastV6Locked(wire, port: udpPort, ifIndex: ep.ifIndex)
                    }
                }
            }
        }
    }

    private func sendRttProbesLocked(nowMs: Int64) {
        guard socketFd >= 0 || socketFdV6 >= 0 else { return }
        let nowUs = Self.monotonicMicros()
        pendingProbes = pendingProbes.filter { nowUs - $0.value.sentUs <= 6_000_000 }
        let interfaces = PeerNetworkInterfaces.activeEligibleInterfaces()

        for (hostId, peer) in peersByHostId {
            for candidate in peer.selector.candidatesByIp.values {
                guard nowMs - candidate.lastSeenMs <= Self.discoveredHostRetentionMs else { continue }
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
                    if candidate.isIPv6 {
                        let (_, scope) = LanScanner.splitScopedIP(candidate.ip)
                        let scopeIdx = PeerSocketHelpers.resolveInterfaceIndex(scope)
                        sendDatagramV6Locked(wire, toIP: candidate.ip, port: udpPort, scopeInterfaceIndex: scopeIdx)
                    } else {
                        let matchingIface = PeerNetworkInterfaces.matchingSourceInterface(
                            forTargetIP: candidate.ip,
                            among: interfaces
                        )
                        sendDatagramLocked(
                            wire,
                            toIP: candidate.ip,
                            port: udpPort,
                            bindSourceIP: matchingIface?.ipv4,
                            bindInterfaceName: matchingIface?.name
                        )
                    }
                }
            }
        }
    }

    private func sendMulticastV6Locked(_ data: Data, port: UInt16, ifIndex: UInt32) {
        guard socketFdV6 >= 0, ifIndex > 0, let mcastAddr = LanScanner.parseIPv6("ff02::1") else { return }
        var mcastIf = ifIndex
        guard Darwin.setsockopt(socketFdV6, IPPROTO_IPV6, IPV6_MULTICAST_IF, &mcastIf, socklen_t(MemoryLayout<UInt32>.size)) == 0 else {
            return
        }
        var dst = sockaddr_in6()
        dst.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        dst.sin6_family = sa_family_t(AF_INET6)
        dst.sin6_port = port.bigEndian
        dst.sin6_addr = mcastAddr
        dst.sin6_scope_id = ifIndex

        data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            _ = withUnsafePointer(to: &dst) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.sendto(socketFdV6, base, data.count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        }
    }

    private func sendDatagramV6Locked(_ data: Data, toIP ip: String, port: UInt16, scopeInterfaceIndex: UInt32) {
        guard socketFdV6 >= 0 else { return }
        let (bare, scope) = LanScanner.splitScopedIP(ip)
        guard let in6Addr = LanScanner.parseIPv6(bare) else { return }
        let resolvedScopeIdx = scopeInterfaceIndex > 0 ? scopeInterfaceIndex : PeerSocketHelpers.resolveInterfaceIndex(scope)
        if LanScanner.isIPv6LinkLocalAddr(in6Addr) && resolvedScopeIdx == 0 {
            return
        }

        var boundApplied = false
        if resolvedScopeIdx > 0 {
            var idx = resolvedScopeIdx
            if Darwin.setsockopt(socketFdV6, IPPROTO_IPV6, IPV6_BOUND_IF, &idx, socklen_t(MemoryLayout<UInt32>.size)) == 0 {
                boundApplied = true
            }
        }
        defer {
            if boundApplied {
                var zeroIf: UInt32 = 0
                _ = Darwin.setsockopt(socketFdV6, IPPROTO_IPV6, IPV6_BOUND_IF, &zeroIf, socklen_t(MemoryLayout<UInt32>.size))
            }
        }

        var dst = sockaddr_in6()
        dst.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
        dst.sin6_family = sa_family_t(AF_INET6)
        dst.sin6_port = port.bigEndian
        dst.sin6_addr = in6Addr
        dst.sin6_scope_id = resolvedScopeIdx

        data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            _ = withUnsafePointer(to: &dst) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.sendto(socketFdV6, base, data.count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in6>.size))
                }
            }
        }
    }

    private func sendDatagramLocked(
        _ data: Data,
        toIP ip: String,
        port: UInt16,
        bindSourceIP: String?,
        bindInterfaceName: String? = nil
    ) {
        guard socketFd >= 0, let ipVal = LanScanner.parseIPv4(ip) else { return }

        var targetFd = socketFd
        var tempFd: Int32 = -1
        var boundIfAppliedOnMainSocket = false

        // 优先在监听主 socket 上临时设置 IP_BOUND_IF 强制从同网段接口发出：
        // 既避免多网卡/169.254 错路由到 Wi-Fi en0，又保持源端口为 udpPort(49527) 让对端 pong/beacon 回复直达本 socket。
        if let ifaceName = bindInterfaceName, !ifaceName.isEmpty {
            var ifIndex = Darwin.if_nametoindex(ifaceName)
            if ifIndex > 0,
               Darwin.setsockopt(socketFd, IPPROTO_IP, IP_BOUND_IF, &ifIndex, socklen_t(MemoryLayout<UInt32>.size)) == 0 {
                boundIfAppliedOnMainSocket = true
            }
        }

        if !boundIfAppliedOnMainSocket, let srcIp = bindSourceIP, let srcVal = LanScanner.parseIPv4(srcIp) {
            let fd = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
            if fd >= 0 {
                var one: Int32 = 1
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, socklen_t(MemoryLayout<Int32>.size))
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, socklen_t(MemoryLayout<Int32>.size))
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
                var srcAddr = sockaddr_in()
                srcAddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                srcAddr.sin_family = sa_family_t(AF_INET)
                srcAddr.sin_port = udpPort.bigEndian
                srcAddr.sin_addr = in_addr(s_addr: srcVal.bigEndian)
                var rc = withUnsafePointer(to: &srcAddr) { ptr in
                    ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                        Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }
                if rc != 0 {
                    srcAddr.sin_port = 0
                    rc = withUnsafePointer(to: &srcAddr) { ptr in
                        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                            Darwin.bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                        }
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
            if boundIfAppliedOnMainSocket {
                var zeroIf: UInt32 = 0
                _ = Darwin.setsockopt(socketFd, IPPROTO_IP, IP_BOUND_IF, &zeroIf, socklen_t(MemoryLayout<UInt32>.size))
            }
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
                let isLL = beacon.isLinkLocal || PeerNetworkInterfaces.isLinkLocalIPv4(senderIpVal)
                let matchingIface = PeerNetworkInterfaces.matchingSourceInterface(
                    forTargetIP: senderIp,
                    among: PeerNetworkInterfaces.activeEligibleInterfaces()
                )
                upsertPeerLocked(
                    hostId: beacon.hostId,
                    hostName: beacon.hostName,
                    os: beacon.os,
                    ip: senderIp,
                    ctrlPort: beacon.ctrlPort,
                    bulkPort: beacon.bulkPort,
                    isLinkLocal: isLL,
                    isWiredHint: beacon.isWiredHint || isLL || (matchingIface?.isWiredHint == true),
                    preserveWiredHint: false,
                    nowMs: nowMs
                )
                changed = true

            case .discover(let query):
                guard query.hostId != localHostId, !query.hostId.isEmpty else { continue }
                let isLL = query.isLinkLocal || PeerNetworkInterfaces.isLinkLocalIPv4(senderIpVal)
                let matchingIface = PeerNetworkInterfaces.matchingSourceInterface(
                    forTargetIP: senderIp,
                    among: PeerNetworkInterfaces.activeEligibleInterfaces()
                )
                let isWired = query.isWiredHint || isLL || (matchingIface?.isWiredHint == true)
                upsertPeerLocked(
                    hostId: query.hostId,
                    hostName: query.hostName,
                    os: query.os,
                    ip: senderIp,
                    ctrlPort: query.ctrlPort,
                    bulkPort: query.bulkPort,
                    isLinkLocal: isLL,
                    isWiredHint: isWired,
                    preserveWiredHint: false,
                    nowMs: nowMs
                )
                changed = true
                // 立即单播回复本机 beacon 给查询者（优先从同网段接口发出）
                let reply = makeLocalBeaconPacket(
                    kind: "beacon",
                    isLinkLocal: isLL,
                    isWiredHint: isWired,
                    nowMs: nowMs
                )
                if let wire = try? PeerUdpCodec.encode(reply) {
                    sendDatagramLocked(
                        wire,
                        toIP: senderIp,
                        port: senderPort > 0 ? senderPort : udpPort,
                        bindSourceIP: matchingIface?.ipv4,
                        bindInterfaceName: matchingIface?.name
                    )
                }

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
                        let matchingIface = PeerNetworkInterfaces.matchingSourceInterface(
                            forTargetIP: senderIp,
                            among: PeerNetworkInterfaces.activeEligibleInterfaces()
                        )
                        sendDatagramLocked(
                            wire,
                            toIP: senderIp,
                            port: senderPort > 0 ? senderPort : udpPort,
                            bindSourceIP: matchingIface?.ipv4,
                            bindInterfaceName: matchingIface?.name
                        )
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

    private func drainIncomingDatagramsV6Locked() {
        guard socketFdV6 >= 0 else { return }
        var buffer = [UInt8](repeating: 0, count: 1024)
        var changed = false
        let nowMs = PeerLayoutEngine.currentEpochMs()

        while true {
            var srcAddr = sockaddr_in6()
            var srcLen = socklen_t(MemoryLayout<sockaddr_in6>.size)
            let received = withUnsafeMutablePointer(to: &srcAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    Darwin.recvfrom(socketFdV6, &buffer, buffer.count, 0, saPtr, &srcLen)
                }
            }
            if received <= 0 {
                break
            }

            let (cleanAddr, embeddedScope) = LanScanner.clearEmbeddedIPv6Scope(in: srcAddr.sin6_addr)
            let bareIP = LanScanner.formatIPv6(cleanAddr)
            guard !bareIP.isEmpty else { continue }
            let scopeId = srcAddr.sin6_scope_id != 0 ? srcAddr.sin6_scope_id : embeddedScope
            let ifaceName = PeerLinkSystemProbe.interfaceName(forIfIndex: scopeId)
            if let ifaceName, LanScanner.isVirtualOrTunnelInterfaceName(ifaceName) {
                continue
            }

            let isLL = LanScanner.isIPv6LinkLocalAddr(cleanAddr)
            let senderEndpointIP: String
            if isLL, let ifaceName, !ifaceName.isEmpty {
                senderEndpointIP = "\(bareIP)%\(ifaceName)"
            } else {
                senderEndpointIP = bareIP
            }
            let senderPort = UInt16(bigEndian: srcAddr.sin6_port)
            let data = Data(buffer[0..<received])
            guard let packet = try? PeerUdpCodec.decode(data) else { continue }

            let ifaceTransport = PeerLinkSystemProbe.interfaceTransportKind(forBSDName: ifaceName)

            switch packet {
            case .beacon(let beacon):
                guard beacon.hostId != localHostId, !beacon.hostId.isEmpty else { continue }
                let isWired = (ifaceTransport == .wired) || (ifaceTransport == nil && (beacon.isWiredHint || isLL))
                upsertPeerLocked(
                    hostId: beacon.hostId,
                    hostName: beacon.hostName,
                    os: beacon.os,
                    ip: senderEndpointIP,
                    ctrlPort: beacon.ctrlPort,
                    bulkPort: beacon.bulkPort,
                    isLinkLocal: isLL || beacon.isLinkLocal,
                    isWiredHint: isWired,
                    preserveWiredHint: false,
                    nowMs: nowMs
                )
                changed = true

            case .discover(let query):
                guard query.hostId != localHostId, !query.hostId.isEmpty else { continue }
                let isWired = (ifaceTransport == .wired) || (ifaceTransport == nil && (query.isWiredHint || isLL))
                upsertPeerLocked(
                    hostId: query.hostId,
                    hostName: query.hostName,
                    os: query.os,
                    ip: senderEndpointIP,
                    ctrlPort: query.ctrlPort,
                    bulkPort: query.bulkPort,
                    isLinkLocal: isLL || query.isLinkLocal,
                    isWiredHint: isWired,
                    preserveWiredHint: false,
                    nowMs: nowMs
                )
                changed = true
                let reply = makeLocalBeaconPacket(
                    kind: "beacon",
                    isLinkLocal: isLL,
                    isWiredHint: isWired,
                    nowMs: nowMs
                )
                if let wire = try? PeerUdpCodec.encode(reply) {
                    sendDatagramV6Locked(
                        wire,
                        toIP: senderEndpointIP,
                        port: senderPort > 0 ? senderPort : udpPort,
                        scopeInterfaceIndex: scopeId
                    )
                }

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
                        sendDatagramV6Locked(
                            wire,
                            toIP: senderEndpointIP,
                            port: senderPort > 0 ? senderPort : udpPort,
                            scopeInterfaceIndex: scopeId
                        )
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

    private func upsertPeerLocked(
        hostId: String,
        hostName: String,
        os: String,
        ip: String,
        ctrlPort: UInt16,
        bulkPort: UInt16,
        isLinkLocal: Bool,
        isWiredHint: Bool?,
        preserveWiredHint: Bool = false,
        nowMs: Int64
    ) {
        var peer = peersByHostId[hostId] ?? TrackedPeer(
            hostId: hostId,
            hostName: hostName,
            os: os.lowercased(),
            firstSeenMs: nowMs,
            lastSeenMs: nowMs,
            selector: PeerEndpointSelector()
        )
        if !hostName.isEmpty { peer.hostName = hostName }
        if !os.isEmpty { peer.os = os.lowercased() }
        peer.lastSeenMs = nowMs
        peer.selector.recordBeacon(
            ip: ip,
            ctrlPort: ctrlPort,
            bulkPort: bulkPort,
            isLinkLocal: isLinkLocal,
            isWiredHint: isWiredHint,
            preserveWiredHint: preserveWiredHint,
            nowMs: nowMs
        )
        let sel = peer.selector.selectEndpoint(nowMs: nowMs)
        peersByHostId[hostId] = peer
        if sel.switched, let ep = sel.endpoint {
            onEndpointSwitched?(hostId, ep)
        }
    }

    private func prunePeersLocked(nowMs: Int64) {
        let beforeCount = peersByHostId.count
        var updated: [String: TrackedPeer] = [:]
        for (hostId, var peer) in peersByHostId {
            peer.selector.pruneStale(nowMs: nowMs, maxRetentionMs: Self.discoveredHostRetentionMs)
            if !peer.selector.candidatesByIp.isEmpty && (nowMs - peer.lastSeenMs) <= Self.discoveredHostRetentionMs {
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
            let all = peer.selector.candidatesByIp.values.sorted { lhs, rhs in
                if lhs.transportTier != rhs.transportTier {
                    return lhs.transportTier < rhs.transportTier
                }
                if abs(lhs.effectiveCostUs - rhs.effectiveCostUs) > 0.001 {
                    return lhs.effectiveCostUs < rhs.effectiveCostUs
                }
                return lhs.lastSeenMs > rhs.lastSeenMs
            }
            guard let active = sel.endpoint ?? all.first else {
                continue
            }
            hosts.append(PeerDiscoveredHost(
                hostId: peer.hostId,
                hostName: peer.hostName,
                os: peer.os,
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
