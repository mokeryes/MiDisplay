import Foundation
import Darwin

/// 局域网无线 ADB（默认 5555 端口）快速发现器：
/// - 通过 `getifaddrs` 读取本机活跃私有 IPv4 网卡及掩码，计算所在 `/24` 网段候选主机
/// - 使用非阻塞 POSIX `socket` + `fcntl(O_NONBLOCK)` + `poll` 并发探测（最大并发 64，单连接超时 350ms）
enum LanScanner {
    static let defaultAdbPort: UInt16 = 5555
    static let defaultMaxConcurrency: Int = 64
    static let defaultTimeoutMs: Int = 350

    struct InterfaceAddress: Equatable {
        let name: String
        let ipv4: String
        let netmask: String
    }

    // MARK: - IPv4 纯函数计算（便于单元测试覆盖）

    /// 解析点分十进制 IPv4 字符串为主机字节序 UInt32（严格校验 4 段 0...255 十进制数字）
    static func parseIPv4(_ raw: String) -> UInt32? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        let parts = trimmed.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 4 else { return nil }
        var value: UInt32 = 0
        for part in parts {
            guard !part.isEmpty,
                  part.count <= 3,
                  part.allSatisfy({ $0 >= "0" && $0 <= "9" }),
                  !(part.count > 1 && part.first == "0"),
                  let octet = UInt8(part) else {
                return nil
            }
            value = (value << 8) | UInt32(octet)
        }
        return value
    }

    static func formatIPv4(_ value: UInt32) -> String {
        let a = (value >> 24) & 0xFF
        let b = (value >> 16) & 0xFF
        let c = (value >> 8) & 0xFF
        let d = value & 0xFF
        return "\(a).\(b).\(c).\(d)"
    }

    /// 判断是否为 RFC 1918 私有局域网 IPv4 地址（10.0.0.0/8、172.16.0.0/12、192.168.0.0/16）
    static func isPrivateIPv4(_ value: UInt32) -> Bool {
        if (value & 0xFF00_0000) == 0x0A00_0000 { return true } // 10.x.x.x
        if (value & 0xFFF0_0000) == 0xAC10_0000 { return true } // 172.16.0.0 - 172.31.255.255
        if (value & 0xFFFF_0000) == 0xC0A8_0000 { return true } // 192.168.x.x
        return false
    }

    /// 校验子网掩码是否为合法的连续前缀掩码（非全 0）
    static func isValidNetmask(_ mask: UInt32) -> Bool {
        guard mask != 0 else { return false }
        let inverted = ~mask
        return (inverted & (inverted &+ 1)) == 0
    }

    /// 根据本机 IPv4 与子网掩码生成待扫描的局域网主机 IP 列表（升序）：
    /// - 仅接受 RFC 1918 私有 IPv4 网段与合法连续子网掩码（自动过滤回环、链路本地、公网与非法地址）
    /// - 若掩码宽于 `/24`（如 `/16`、`/8`），收敛到本机所在 `/24` 的 `.1`..`.254`；若掩码窄于 `/24` 则按真实子网可用主机计算
    /// - 自动排除网络地址、广播地址与本机自身 IP
    static func candidateHosts(ipv4: String, netmask: String) -> [String] {
        guard let ip = parseIPv4(ipv4),
              isPrivateIPv4(ip),
              let mask = parseIPv4(netmask),
              isValidNetmask(mask) else {
            return []
        }

        // 掩码宽于 /24 时截断为 /24（0xFFFFFF00），窄于 /24 时保留原掩码
        let effectiveMask = mask | 0xFFFF_FF00
        let network = ip & effectiveMask
        let broadcast = network | ~effectiveMask
        guard broadcast > network + 1 else { return [] }

        let firstHost = network + 1
        let lastHost = broadcast - 1
        var hosts: [String] = []
        hosts.reserveCapacity(Int(lastHost - firstHost))
        var current = firstHost
        while current <= lastHost {
            if current != ip {
                hosts.append(formatIPv4(current))
            }
            current += 1
        }
        return hosts
    }

    // MARK: - 网卡枚举

    /// 获取本机活跃的非回环、非点对点私有 IPv4 网卡列表（物理 `en*` 网卡优先）
    static func activePrivateInterfaces() -> [InterfaceAddress] {
        var firstAddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&firstAddr) == 0, let head = firstAddr else {
            return []
        }
        defer { Darwin.freeifaddrs(head) }

        var interfaces: [InterfaceAddress] = []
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
            guard isPrivateIPv4(ipVal), isValidNetmask(maskVal) else { continue }

            let name = String(cString: ifa.ifa_name)
            interfaces.append(InterfaceAddress(
                name: name,
                ipv4: formatIPv4(ipVal),
                netmask: formatIPv4(maskVal)
            ))
        }

        // 优先扫描物理网卡 en*（Wi-Fi / 以太网），保持稳定顺序
        return interfaces.sorted { lhs, rhs in
            let lEn = lhs.name.hasPrefix("en")
            let rEn = rhs.name.hasPrefix("en")
            if lEn != rEn { return lEn }
            return lhs.name < rhs.name
        }
    }

    // MARK: - 非阻塞 POSIX TCP 扫描

    private struct InFlightSocket {
        let fd: Int32
        let ip: String
        let ipValue: UInt32
        let deadlineMs: UInt64
    }

    private static func uptimeMilliseconds() -> UInt64 {
        DispatchTime.now().uptimeNanoseconds / 1_000_000
    }

    /// 并发探测给定 IPv4 主机列表的目标 TCP 端口，按 IP 数值升序返回开放端口的 `"<ip>:<port>"` 列表
    static func probeHosts(
        _ hosts: [String],
        port: UInt16 = defaultAdbPort,
        maxConcurrency: Int = defaultMaxConcurrency,
        timeoutMs: Int = defaultTimeoutMs
    ) -> [String] {
        guard port > 0 else { return [] }
        let concurrency = max(1, min(maxConcurrency, 128))
        let timeout = UInt64(max(20, timeoutMs))

        var targets: [(ip: String, ipValue: UInt32)] = []
        var seen = Set<UInt32>()
        targets.reserveCapacity(hosts.count)
        for host in hosts {
            if let val = parseIPv4(host), seen.insert(val).inserted {
                targets.append((formatIPv4(val), val))
            }
        }
        guard !targets.isEmpty else { return [] }

        var nextIndex = 0
        var inFlight: [InFlightSocket] = []
        inFlight.reserveCapacity(concurrency)
        var openHosts: [(ip: String, ipValue: UInt32)] = []

        while nextIndex < targets.count || !inFlight.isEmpty {
            let nowStart = uptimeMilliseconds()
            while inFlight.count < concurrency && nextIndex < targets.count {
                let target = targets[nextIndex]
                nextIndex += 1

                let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
                guard fd >= 0 else { break }

                var one: Int32 = 1
                _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))

                let flags = Darwin.fcntl(fd, F_GETFL, 0)
                guard flags >= 0, Darwin.fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 else {
                    Darwin.close(fd)
                    continue
                }

                var sin = sockaddr_in()
                sin.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                sin.sin_family = sa_family_t(AF_INET)
                sin.sin_port = port.bigEndian
                sin.sin_addr = in_addr(s_addr: target.ipValue.bigEndian)

                let rc = withUnsafePointer(to: &sin) { ptr in
                    ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                        Darwin.connect(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                    }
                }

                if rc == 0 {
                    openHosts.append(target)
                    Darwin.close(fd)
                } else if errno == EINPROGRESS {
                    inFlight.append(InFlightSocket(
                        fd: fd,
                        ip: target.ip,
                        ipValue: target.ipValue,
                        deadlineMs: nowStart + timeout
                    ))
                } else {
                    Darwin.close(fd)
                }
            }

            guard !inFlight.isEmpty else { continue }

            let nowBeforePoll = uptimeMilliseconds()
            let earliestDeadline = inFlight.map(\.deadlineMs).min() ?? nowBeforePoll
            let waitMs: Int32 = earliestDeadline > nowBeforePoll
                ? Int32(min(earliestDeadline - nowBeforePoll, UInt64(timeout)))
                : 1

            var pollFds = inFlight.map {
                pollfd(fd: $0.fd, events: Int16(POLLOUT), revents: 0)
            }
            let pollRc = Darwin.poll(&pollFds, nfds_t(pollFds.count), waitMs)
            if pollRc < 0 && errno == EINTR {
                continue
            }

            let nowAfterPoll = uptimeMilliseconds()
            var remaining: [InFlightSocket] = []
            remaining.reserveCapacity(inFlight.count)

            for (idx, item) in inFlight.enumerated() {
                let revents = pollFds[idx].revents
                if revents != 0 {
                    var soError: Int32 = 0
                    var optLen = socklen_t(MemoryLayout<Int32>.size)
                    let gotOpt = Darwin.getsockopt(item.fd, SOL_SOCKET, SO_ERROR, &soError, &optLen) == 0
                    if gotOpt && soError == 0 && (revents & Int16(POLLERR | POLLNVAL)) == 0 {
                        openHosts.append((item.ip, item.ipValue))
                    }
                    Darwin.close(item.fd)
                } else if nowAfterPoll >= item.deadlineMs {
                    Darwin.close(item.fd)
                } else {
                    remaining.append(item)
                }
            }
            inFlight = remaining
        }

        return openHosts
            .sorted { $0.ipValue < $1.ipValue }
            .map { "\($0.ip):\(port)" }
    }

    /// 扫描本机所有活跃私有 IPv4 网段（最多取前 3 个不同 `/24` 子网，防止虚拟机网桥拖慢），返回开放 5555 端口的 `"<ip>:5555"` 列表
    static func scanAdbMonitors(
        port: UInt16 = defaultAdbPort,
        maxConcurrency: Int = defaultMaxConcurrency,
        timeoutMs: Int = defaultTimeoutMs
    ) -> [String] {
        let interfaces = activePrivateInterfaces()
        guard !interfaces.isEmpty else { return [] }

        var allHosts: [String] = []
        var visitedSubnets = Set<UInt32>()
        var selfIPs = Set<String>()
        for iface in interfaces {
            selfIPs.insert(iface.ipv4)
        }

        for iface in interfaces {
            guard let ip = parseIPv4(iface.ipv4) else { continue }
            let subnet24 = ip & 0xFFFF_FF00
            guard visitedSubnets.insert(subnet24).inserted else { continue }
            for host in candidateHosts(ipv4: iface.ipv4, netmask: iface.netmask) where !selfIPs.contains(host) {
                allHosts.append(host)
            }
            if visitedSubnets.count >= 3 { break }
        }

        return probeHosts(allHosts, port: port, maxConcurrency: maxConcurrency, timeoutMs: timeoutMs)
    }
}
