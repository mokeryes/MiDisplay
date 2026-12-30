import CoreWLAN
import Darwin
import Foundation
import SystemConfiguration

// MARK: - 局域网协同控制链路诊断（Wi-Fi 5GHz / AWDL 跳频冲突检测 + 单调控制 RTT 抖动统计）

enum PeerTransportKind: String, Equatable, Sendable {
    case wired = "wired"
    case wifi = "wifi"
    case unknown = "unknown"

    static func parse(_ raw: String?) -> PeerTransportKind {
        guard let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
              !trimmed.isEmpty else {
            return .unknown
        }
        return PeerTransportKind(rawValue: trimmed) ?? .unknown
    }
}

typealias PeerTransportType = PeerTransportKind

enum PeerWifiChannelBand: String, Equatable, Sendable {
    case band2GHz = "2.4GHz"
    case band5GHz = "5GHz"
    case band6GHz = "6GHz"
    case unknown = "unknown"
}

struct PeerWifiSnapshot: Equatable, Sendable {
    let interfaceName: String?
    let powerOn: Bool
    let channelNumber: Int?
    let channelBand: PeerWifiChannelBand
    let channelWidthMHz: Int?
    let countryCode: String?
    let rssiDbm: Int?
    let txRateMbps: Double?
    let awdlUpAndRunning: Bool

    var diagnosticSummary: String {
        let iface = interfaceName ?? "wifi"
        let ch = channelNumber.map(String.init) ?? "-"
        let width = channelWidthMHz.map { "/\($0)MHz" } ?? ""
        let rssi = rssiDbm.map { " rssi=\($0)dBm" } ?? ""
        let tx = txRateMbps.map { String(format: " tx=%.0fMbps", $0) } ?? ""
        let awdl = awdlUpAndRunning ? "up" : "down"
        return "\(iface) ch=\(ch)/\(channelBand.rawValue)\(width)\(rssi)\(tx) awdl0=\(awdl)"
    }
}

public struct PeerRttStats: Equatable, Sendable {
    public let sampleCount: Int
    public let latestMs: Int
    public let medianMs: Int
    public let maxMs: Int
    public let spikeCount: Int

    public static let empty = PeerRttStats()

    public init(
        sampleCount: Int = 0,
        latestMs: Int = 0,
        medianMs: Int = 0,
        maxMs: Int = 0,
        spikeCount: Int = 0
    ) {
        self.sampleCount = max(0, sampleCount)
        self.latestMs = max(0, latestMs)
        self.medianMs = max(0, medianMs)
        self.maxMs = max(0, maxMs)
        self.spikeCount = max(0, spikeCount)
    }
}

struct PeerRttTracker: Equatable, Sendable {
    let capacity: Int
    let spikeThresholdMs: Int
    private(set) var samplesMs: [Int] = []

    init(capacity: Int = 16, spikeThresholdMs: Int = 25) {
        self.capacity = max(1, capacity)
        self.spikeThresholdMs = max(1, spikeThresholdMs)
    }

    mutating func record(rttMs: Int) {
        let clamped = min(max(0, rttMs), 5000)
        samplesMs.append(clamped)
        if samplesMs.count > capacity {
            samplesMs.removeFirst(samplesMs.count - capacity)
        }
    }

    mutating func reset() {
        samplesMs.removeAll()
    }

    var latestMs: Int? {
        samplesMs.last
    }

    var medianMs: Int? {
        guard !samplesMs.isEmpty else { return nil }
        let sorted = samplesMs.sorted()
        return sorted[sorted.count / 2]
    }

    var maxMs: Int? {
        samplesMs.max()
    }

    var spikeCount: Int {
        samplesMs.reduce(0) { $0 + ($1 >= spikeThresholdMs ? 1 : 0) }
    }

    var stats: PeerRttStats {
        PeerRttStats(
            sampleCount: samplesMs.count,
            latestMs: latestMs ?? 0,
            medianMs: medianMs ?? 0,
            maxMs: maxMs ?? 0,
            spikeCount: spikeCount
        )
    }

    var diagnosticSummary: String {
        guard let median = medianMs, let peak = maxMs else {
            return "n/a"
        }
        return "median=\(median)ms max=\(peak)ms spikes=\(spikeCount)/\(samplesMs.count)"
    }
}

enum PeerLinkAdvisoryKind: Equatable, Sendable {
    case none
    case wifiAwdlChannelConflict(currentChannel: Int, recommendedChannel: Int)
    case highControlJitter(maxRttMs: Int, spikeCount: Int, sampleCount: Int)
}

struct PeerLinkAdvisory: Equatable, Sendable {
    let kind: PeerLinkAdvisoryKind
    let title: String
    let suggestion: String

    static let none = PeerLinkAdvisory(kind: .none, title: "", suggestion: "")

    var isWarning: Bool {
        kind != .none
    }

    var diagnosticTag: String {
        switch kind {
        case .none:
            return "ok"
        case .wifiAwdlChannelConflict(let current, let recommended):
            return "wifiAwdlChannelConflict(\(current)->\(recommended))"
        case .highControlJitter(let maxRttMs, let spikes, let total):
            return "highControlJitter(max=\(maxRttMs)ms,spikes=\(spikes)/\(total))"
        }
    }
}

struct PeerLinkDiagnosticReport: Equatable, Sendable {
    let transport: PeerTransportKind
    let activeInterfaceName: String?
    let localIP: String?
    let remoteIP: String?
    let isLinkLocal: Bool
    let peerTransport: PeerTransportKind
    let peerLinkLocal: Bool
    let wifi: PeerWifiSnapshot?
    let rttSummary: String
    public let rttStats: PeerRttStats
    let advisory: PeerLinkAdvisory
    let peerSupportsSymmetricV2: Bool
    let clockSyncSynchronized: Bool
    let clockSyncMinRttUs: Int64?
    let clockSyncEpsilonUs: Int64?

    init(
        transport: PeerTransportKind,
        activeInterfaceName: String?,
        localIP: String? = nil,
        remoteIP: String? = nil,
        isLinkLocal: Bool = false,
        peerTransport: PeerTransportKind = .unknown,
        peerLinkLocal: Bool = false,
        wifi: PeerWifiSnapshot?,
        rttSummary: String,
        rttStats: PeerRttStats = .empty,
        advisory: PeerLinkAdvisory,
        peerSupportsSymmetricV2: Bool = false,
        clockSyncSynchronized: Bool = false,
        clockSyncMinRttUs: Int64? = nil,
        clockSyncEpsilonUs: Int64? = nil
    ) {
        self.transport = transport
        self.activeInterfaceName = activeInterfaceName
        self.localIP = localIP
        self.remoteIP = remoteIP
        self.isLinkLocal = isLinkLocal
        self.peerTransport = peerTransport
        self.peerLinkLocal = peerLinkLocal
        self.wifi = wifi
        self.rttSummary = rttSummary
        self.rttStats = rttStats
        self.advisory = advisory
        self.peerSupportsSymmetricV2 = peerSupportsSymmetricV2
        self.clockSyncSynchronized = clockSyncSynchronized
        self.clockSyncMinRttUs = clockSyncMinRttUs
        self.clockSyncEpsilonUs = clockSyncEpsilonUs
    }

    static let empty = PeerLinkDiagnosticReport(
        transport: .unknown,
        activeInterfaceName: nil,
        localIP: nil,
        remoteIP: nil,
        isLinkLocal: false,
        peerTransport: .unknown,
        peerLinkLocal: false,
        wifi: nil,
        rttSummary: "n/a",
        rttStats: .empty,
        advisory: .none
    )

    var displayTransportLabel: String {
        PeerLinkDiagnosticsEvaluator.transportDisplay(
            localTransport: transport,
            remoteTransport: peerTransport,
            isLinkLocal: isLinkLocal || peerLinkLocal
        ).label
    }

    var displayTransportSymbol: String {
        PeerLinkDiagnosticsEvaluator.transportDisplay(
            localTransport: transport,
            remoteTransport: peerTransport,
            isLinkLocal: isLinkLocal || peerLinkLocal
        ).symbol
    }

    var connectionMetadataLine: String? {
        let rawRemote = remoteIP?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let rawLocal = localIP?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        if rawRemote.isEmpty && rawLocal.isEmpty && transport == .unknown && peerTransport == .unknown {
            return nil
        }
        let displayRemote = rawRemote.isEmpty ? "" : LanScanner.formatCompactDisplayIP(rawRemote)
        let displayLocal = rawLocal.isEmpty ? "" : LanScanner.formatCompactDisplayIP(rawLocal)
        var segments: [String] = [displayTransportLabel]
        if !displayRemote.isEmpty {
            segments.append("对端 \(displayRemote)")
        }
        if !displayLocal.isEmpty {
            segments.append("本机 \(displayLocal)")
        }
        return segments.joined(separator: " · ")
    }

    func formattedSummary(statusLabel: String, kvmStateLabel: String = "symmetric") -> String {
        let transportDesc: String
        switch transport {
        case .wifi:
            if let wifi {
                transportDesc = "wifi(\(wifi.diagnosticSummary))"
            } else {
                transportDesc = "wifi(\(activeInterfaceName ?? "en0"))"
            }
        case .wired:
            transportDesc = "wired(\(activeInterfaceName ?? "eth"))"
        case .unknown:
            if let wifi, wifi.powerOn {
                transportDesc = "unknown(\(wifi.diagnosticSummary))"
            } else {
                transportDesc = "unknown"
            }
        }
        let clockDesc: String
        if clockSyncSynchronized, let minRtt = clockSyncMinRttUs, let eps = clockSyncEpsilonUs {
            clockDesc = "minRtt=\(minRtt)us/eps=\(eps)us"
        } else {
            let eps = clockSyncEpsilonUs ?? PeerClockSync.bootstrapEpsilonUs
            clockDesc = "unsynced(eps=\(eps)us)"
        }
        return "status=\(statusLabel), kvm=\(kvmStateLabel), symV2=\(peerSupportsSymmetricV2), clock=\(clockDesc), transport=\(transportDesc), rtt=\(rttSummary), advisory=\(advisory.diagnosticTag)"
    }
}

/// 选择性 UI 刷新去重门控：
/// 内部状态 / Rust 桥接 / 回调始终实时同步；仅当 UI 可见字段变化，或诊断页可见且中位 RTT 变化 >= 2.0ms 且间隔 >= 3.0s 时才触发 `objectWillChange`。
struct PeerLinkDiagnosticsUiChangeGate: Equatable, Sendable {
    static let rttNotifyMinIntervalSeconds: TimeInterval = 3.0
    static let rttNotifyMinDeltaMs: Double = 2.0

    private var lastNotifiedMedianRttMs: Double?
    private var lastRttOnlyNotifyUptime: TimeInterval = -.infinity

    init() {}

    private static func effectiveRttMs(for report: PeerLinkDiagnosticReport) -> Double? {
        if report.rttStats.sampleCount > 0 {
            return Double(report.rttStats.medianMs)
        }
        return report.clockSyncMinRttUs.map { Double($0) / 1000.0 }
    }

    mutating func shouldNotifyUi(
        previous: PeerLinkDiagnosticReport,
        current: PeerLinkDiagnosticReport,
        isDiagnosticsUiVisible: Bool,
        nowUptime: TimeInterval
    ) -> Bool {
        let substantiveChanged =
            previous.transport != current.transport
            || previous.activeInterfaceName != current.activeInterfaceName
            || previous.localIP != current.localIP
            || previous.remoteIP != current.remoteIP
            || previous.isLinkLocal != current.isLinkLocal
            || previous.peerTransport != current.peerTransport
            || previous.peerLinkLocal != current.peerLinkLocal
            || previous.advisory != current.advisory
            || previous.peerSupportsSymmetricV2 != current.peerSupportsSymmetricV2
            || previous.clockSyncSynchronized != current.clockSyncSynchronized
            || previous.connectionMetadataLine != current.connectionMetadataLine

        let currentRttMs = Self.effectiveRttMs(for: current)
        if substantiveChanged {
            lastNotifiedMedianRttMs = currentRttMs
            lastRttOnlyNotifyUptime = nowUptime
            return true
        }

        guard isDiagnosticsUiVisible else {
            return false
        }

        guard (nowUptime - lastRttOnlyNotifyUptime) >= Self.rttNotifyMinIntervalSeconds else {
            return false
        }

        let rttChangedSignificantly: Bool
        if let prev = lastNotifiedMedianRttMs, let cur = currentRttMs {
            rttChangedSignificantly = abs(cur - prev) >= Self.rttNotifyMinDeltaMs
        } else {
            rttChangedSignificantly = (lastNotifiedMedianRttMs == nil && currentRttMs != nil)
        }

        guard rttChangedSignificantly else {
            return false
        }

        lastNotifiedMedianRttMs = currentRttMs
        lastRttOnlyNotifyUptime = nowUptime
        return true
    }

    mutating func reset() {
        lastNotifiedMedianRttMs = nil
        lastRttOnlyNotifyUptime = -.infinity
    }
}

enum PeerLinkDiagnosticsEvaluator {
    /// 欧洲 / 英国 / 日本等 ETSI 监管区域 Apple AWDL 5GHz 社交信道为 44；中国 / 北美 / 亚太等区域为 149。
    private static let awdlChannel44Regions: Set<String> = [
        "AT", "BE", "BG", "CH", "CY", "CZ", "DE", "DK", "EE", "ES",
        "FI", "FR", "GB", "GR", "HR", "HU", "IE", "IN", "IS", "IT",
        "JP", "LI", "LT", "LU", "LV", "MT", "NL", "NO", "PL", "PT",
        "RO", "RU", "SE", "SI", "SK", "TR", "UA", "UK", "ZA",
    ]

    static func recommendedAwdlSocialChannel(regionCode: String?) -> Int {
        guard let raw = regionCode?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased(),
              !raw.isEmpty else {
            return 149
        }
        return awdlChannel44Regions.contains(raw) ? 44 : 149
    }

    static func isLinkLocalIPv4(_ ip: String?) -> Bool {
        guard let ip else { return false }
        let stripped = LanScanner.stripIPv4MappedPrefix(ip)
        guard let val = LanScanner.parseIPv4(stripped) else { return false }
        return (val & 0xFFFF_0000) == 0xA9FE_0000
    }

    static func isLinkLocalAddress(_ ip: String?) -> Bool {
        guard let ip else { return false }
        return LanScanner.isLinkLocalAddress(ip)
    }

    /// 双端统一的异构连接介质文案与单色 SF Symbol 映射
    static func transportDisplay(
        localTransport: PeerTransportKind,
        remoteTransport: PeerTransportKind,
        isLinkLocal: Bool
    ) -> (label: String, symbol: String) {
        switch (localTransport, remoteTransport) {
        case (.wired, .wifi):
            return ("本机有线/对端无线", "cable.connector")
        case (.wifi, .wired):
            return ("本机无线/对端有线", "wifi")
        case (.wired, .wired), (.wired, .unknown):
            return (isLinkLocal ? "有线直连" : "有线连接", "cable.connector")
        case (.wifi, .wifi), (.wifi, .unknown):
            return ("无线连接", "wifi")
        case (.unknown, .wired):
            return ("有线连接", "cable.connector")
        case (.unknown, .wifi):
            return ("无线连接", "wifi")
        case (.unknown, .unknown):
            return ("局域网连接", "network")
        }
    }

    static func resolveTransportKind(
        localInterfaceName: String?,
        wifiInterfaceName: String?,
        remoteIP: String?,
        localInterfaceTransportHint: PeerTransportKind? = nil
    ) -> PeerTransportKind {
        let local = localInterfaceName?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let wifi = wifiInterfaceName?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""

        if !local.isEmpty {
            if let hint = localInterfaceTransportHint, hint != .unknown {
                return hint
            }
            if !wifi.isEmpty {
                if local == wifi {
                    return .wifi
                }
                if local != "lo0" {
                    return .wired
                }
            }
        }
        if isLinkLocalAddress(remoteIP) {
            return .wired
        }
        if !wifi.isEmpty && local.isEmpty {
            return .wifi
        }
        return .unknown
    }

    static func evaluate(
        transport: PeerTransportKind,
        wifi: PeerWifiSnapshot?,
        rtt: PeerRttTracker,
        fallbackRegionCode: String? = nil
    ) -> PeerLinkAdvisory {
        if transport == .wifi,
           let wifi,
           wifi.powerOn,
           wifi.channelBand == .band5GHz,
           let currentChannel = wifi.channelNumber,
           wifi.awdlUpAndRunning {
            let region = (wifi.countryCode?.isEmpty == false) ? wifi.countryCode : fallbackRegionCode
            let recommended = recommendedAwdlSocialChannel(regionCode: region)
            if currentChannel != recommended {
                return PeerLinkAdvisory(
                    kind: .wifiAwdlChannelConflict(currentChannel: currentChannel, recommendedChannel: recommended),
                    title: "Wi-Fi 信道 \(currentChannel) 存在系统跳频干扰",
                    suggestion: "建议改 5GHz 信道 \(recommended) 或有线连接"
                )
            }
        }

        if rtt.samplesMs.count >= 4,
           rtt.spikeCount >= 3,
           let maxRtt = rtt.maxMs,
           maxRtt >= 40 {
            return PeerLinkAdvisory(
                kind: .highControlJitter(maxRttMs: maxRtt, spikeCount: rtt.spikeCount, sampleCount: rtt.samplesMs.count),
                title: "局域网控制延迟波动较高（峰值 \(maxRtt)ms）",
                suggestion: "建议有线连接"
            )
        }

        return .none
    }
}

enum PeerLinkSystemProbe {
    static func currentRegionCode() -> String? {
        Locale.current.region?.identifier
    }

    static func isAwdlUpAndRunning() -> Bool {
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&ifaddr) == 0, let first = ifaddr else {
            return false
        }
        defer { Darwin.freeifaddrs(first) }

        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let current = cursor {
            if let namePtr = current.pointee.ifa_name,
               String(cString: namePtr) == "awdl0" {
                let flags = Int32(current.pointee.ifa_flags)
                if (flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING) {
                    return true
                }
            }
            cursor = current.pointee.ifa_next
        }
        return false
    }

    static func probeWifiSnapshot() -> PeerWifiSnapshot? {
        guard let iface = CWWiFiClient.shared().interface() else {
            return nil
        }
        let channel = iface.wlanChannel()
        let band: PeerWifiChannelBand
        if let channel {
            switch channel.channelBand {
            case .band2GHz: band = .band2GHz
            case .band5GHz: band = .band5GHz
            case .band6GHz: band = .band6GHz
            default: band = .unknown
            }
        } else {
            band = .unknown
        }

        let widthMHz: Int?
        if let channel {
            switch channel.channelWidth {
            case .width20MHz: widthMHz = 20
            case .width40MHz: widthMHz = 40
            case .width80MHz: widthMHz = 80
            case .width160MHz: widthMHz = 160
            default: widthMHz = nil
            }
        } else {
            widthMHz = nil
        }

        let powerOn = iface.powerOn()
        let rssi = powerOn ? iface.rssiValue() : 0
        let txRate = powerOn ? iface.transmitRate() : 0

        return PeerWifiSnapshot(
            interfaceName: iface.interfaceName,
            powerOn: powerOn,
            channelNumber: channel?.channelNumber,
            channelBand: band,
            channelWidthMHz: widthMHz,
            countryCode: iface.countryCode(),
            rssiDbm: rssi != 0 ? rssi : nil,
            txRateMbps: txRate > 0 ? txRate : nil,
            awdlUpAndRunning: isAwdlUpAndRunning()
        )
    }

    private static let transportCacheLock = NSLock()
    private static var cachedTransportByBSDName: [String: PeerTransportKind] = [:]
    private static var cachedTransportUptime: TimeInterval = -1000

    /// 通过 SystemConfiguration 同步识别 BSD 网卡的物理介质类型（Wi-Fi vs 有线），杜绝刚建连时尚无 Wi-Fi 快照的误判。
    static func interfaceTransportKind(forBSDName bsdName: String?) -> PeerTransportKind? {
        guard let name = bsdName?.trimmingCharacters(in: .whitespacesAndNewlines),
              !name.isEmpty else {
            return nil
        }
        let now = ProcessInfo.processInfo.systemUptime
        transportCacheLock.lock()
        if now - cachedTransportUptime < 15.0 {
            let hit = cachedTransportByBSDName[name]
            transportCacheLock.unlock()
            return hit
        }
        transportCacheLock.unlock()

        var map: [String: PeerTransportKind] = [:]
        if let list = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] {
            for iface in list {
                guard let ifaceName = SCNetworkInterfaceGetBSDName(iface) as String?,
                      let type = SCNetworkInterfaceGetInterfaceType(iface) as String? else {
                    continue
                }
                if type == (kSCNetworkInterfaceTypeIEEE80211 as String) {
                    map[ifaceName] = .wifi
                } else if type == (kSCNetworkInterfaceTypeEthernet as String) {
                    map[ifaceName] = .wired
                }
            }
        }
        transportCacheLock.lock()
        cachedTransportByBSDName = map
        cachedTransportUptime = now
        transportCacheLock.unlock()
        return map[name]
    }

    static func interfaceName(forIfIndex ifIndex: UInt32) -> String? {
        guard ifIndex > 0 else { return nil }
        var buf = [CChar](repeating: 0, count: Int(IF_NAMESIZE) + 1)
        guard Darwin.if_indextoname(ifIndex, &buf) != nil else { return nil }
        let name = String(cString: buf).trimmingCharacters(in: .whitespacesAndNewlines)
        return name.isEmpty ? nil : name
    }

    private static func findIPv4InterfaceName(forNetworkOrderIP targetIp: UInt32) -> String? {
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&ifaddr) == 0, let first = ifaddr else {
            return nil
        }
        defer { Darwin.freeifaddrs(first) }

        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let current = cursor {
            if let sa = current.pointee.ifa_addr,
               sa.pointee.sa_family == UInt8(AF_INET),
               let namePtr = current.pointee.ifa_name {
                let sin = sa.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { $0.pointee }
                if sin.sin_addr.s_addr == targetIp {
                    return String(cString: namePtr)
                }
            }
            cursor = current.pointee.ifa_next
        }
        return nil
    }

    private static func findIPv6InterfaceName(forCleanIPv6 targetIP: String) -> String? {
        var ifaddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&ifaddr) == 0, let first = ifaddr else {
            return nil
        }
        defer { Darwin.freeifaddrs(first) }

        var cursor: UnsafeMutablePointer<ifaddrs>? = first
        while let current = cursor {
            if let sa = current.pointee.ifa_addr,
               sa.pointee.sa_family == UInt8(AF_INET6),
               let namePtr = current.pointee.ifa_name {
                var sin6 = sockaddr_in6()
                memcpy(&sin6, sa, MemoryLayout<sockaddr_in6>.size)
                let (clean, _) = LanScanner.clearEmbeddedIPv6Scope(in: sin6.sin6_addr)
                if LanScanner.formatIPv6(clean) == targetIP {
                    return String(cString: namePtr)
                }
            }
            cursor = current.pointee.ifa_next
        }
        return nil
    }

    static func localEndpointInfo(forSocketFd fd: Int32) -> (interfaceName: String?, localIP: String?) {
        guard fd >= 0 else { return (nil, nil) }
        var storage = sockaddr_storage()
        var addrLen = socklen_t(MemoryLayout<sockaddr_storage>.size)
        let rc = withUnsafeMutablePointer(to: &storage) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.getsockname(fd, saPtr, &addrLen)
            }
        }
        guard rc == 0 else {
            return (nil, nil)
        }

        if storage.ss_family == sa_family_t(AF_INET) {
            var localAddr = sockaddr_in()
            memcpy(&localAddr, &storage, MemoryLayout<sockaddr_in>.size)
            let targetIp = localAddr.sin_addr.s_addr
            guard targetIp != 0 else { return (nil, nil) }
            let localIP = LanScanner.formatIPv4(UInt32(bigEndian: targetIp))
            return (findIPv4InterfaceName(forNetworkOrderIP: targetIp), localIP)
        }

        if storage.ss_family == sa_family_t(AF_INET6) {
            var localAddr6 = sockaddr_in6()
            memcpy(&localAddr6, &storage, MemoryLayout<sockaddr_in6>.size)

            // IPv4-mapped IPv6（::ffff:x.x.x.x）自动转回 IPv4 并按原逻辑反查接口
            if let mappedV4 = LanScanner.extractIPv4Mapped(from: localAddr6.sin6_addr) {
                let localIP = LanScanner.formatIPv4(mappedV4)
                let netOrder = mappedV4.bigEndian
                return (findIPv4InterfaceName(forNetworkOrderIP: netOrder), localIP)
            }

            let (cleanAddr, embeddedScope) = LanScanner.clearEmbeddedIPv6Scope(in: localAddr6.sin6_addr)
            let localIP = LanScanner.formatIPv6(cleanAddr)
            guard !localIP.isEmpty, localIP != "::" else {
                return (nil, nil)
            }

            let scopeId = localAddr6.sin6_scope_id != 0 ? localAddr6.sin6_scope_id : embeddedScope
            if let iface = interfaceName(forIfIndex: scopeId) {
                return (iface, localIP)
            }
            return (findIPv6InterfaceName(forCleanIPv6: localIP), localIP)
        }

        return (nil, nil)
    }

    static func localInterfaceName(forSocketFd fd: Int32) -> String? {
        localEndpointInfo(forSocketFd: fd).interfaceName
    }
}
