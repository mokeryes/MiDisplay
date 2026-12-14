import Foundation
import Darwin

/// 局域网无线 ADB（默认 5555 端口）快速发现器：
/// - 通过 `getifaddrs` 读取本机活跃私有 IPv4 网卡及掩码，计算所在 `/24` 网段候选主机
/// - 使用非阻塞 POSIX `socket` + `fcntl(O_NONBLOCK)` + `poll` 并发探测（最大并发 64，单连接超时 350ms）
enum LanScanner {
    static let defaultAdbPort: UInt16 = 5555
    static let defaultMaxConcurrency: Int = 64
    static let defaultTimeoutMs: Int = 350

    // Android ADB 传输层协议常量（与 windows/LanScanner.h 对齐）
    static let adbCmdCnxn: UInt32 = 0x4E58_4E43 // 'CNXN'
    static let adbCmdAuth: UInt32 = 0x4854_5541 // 'AUTH'
    static let adbCmdStls: UInt32 = 0x534C_5453 // 'STLS'
    static let adbVersion: UInt32 = 0x0100_0000
    static let adbMaxPayload: UInt32 = 4096
    static let adbHeaderSize: Int = 24

    struct InterfaceAddress: Equatable {
        let name: String
        let ipv4: String
        let netmask: String
    }

    // MARK: - 虚拟/隧道/桥接网卡过滤与 ADB CNXN 协议帧工具（纯函数，便于单测）

    /// 过滤 macOS 虚拟/隧道/桥接/代理网卡前缀（如 `utun`, `awdl`, `llw`, `bridge`, `vmenet`, `vmnet`, `vboxnet`, `docker`, `lo`, `gif`, `stf`, `anpi`）
    static func isVirtualOrTunnelInterfaceName(_ name: String) -> Bool {
        let lower = name.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !lower.isEmpty else { return true }
        let blockedPrefixes = [
            "utun", "awdl", "llw", "bridge", "vmenet", "vmnet", "vboxnet",
            "docker", "lo", "gif", "stf", "anpi", "feth", "tun", "tap", "wg",
            "tailscale", "zt", "ap",
        ]
        for prefix in blockedPrefixes {
            if lower == prefix { return true }
            if lower.hasPrefix(prefix) {
                if prefix.count <= 2 {
                    let nextIdx = lower.index(lower.startIndex, offsetBy: prefix.count)
                    let nextChar = lower[nextIdx]
                    if nextChar.isNumber || !nextChar.isLetter {
                        return true
                    }
                } else {
                    return true
                }
            }
        }
        return false
    }

    private static func appendLe32(_ value: UInt32, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    private static func readLe32(from data: Data, offset: Int) -> UInt32 {
        let b0 = UInt32(data[data.startIndex + offset])
        let b1 = UInt32(data[data.startIndex + offset + 1]) << 8
        let b2 = UInt32(data[data.startIndex + offset + 2]) << 16
        let b3 = UInt32(data[data.startIndex + offset + 3]) << 24
        return b0 | b1 | b2 | b3
    }

    /// 构造标准 ADB `CNXN` 握手包（24 字节头 `0x4e584e43` + `"host::\0"` 7 字节负载）
    static func buildAdbCnxnPacket() -> Data {
        let banner = Array("host::\0".utf8)
        let payloadLen = UInt32(banner.count)
        let checksum = banner.reduce(UInt32(0)) { $0 &+ UInt32($1) }
        var packet = Data()
        packet.reserveCapacity(adbHeaderSize + banner.count)
        appendLe32(adbCmdCnxn, to: &packet)
        appendLe32(adbVersion, to: &packet)
        appendLe32(adbMaxPayload, to: &packet)
        appendLe32(payloadLen, to: &packet)
        appendLe32(checksum, to: &packet)
        appendLe32(adbCmdCnxn ^ 0xFFFF_FFFF, to: &packet)
        packet.append(contentsOf: banner)
        return packet
    }

    /// 校验响应前 4 字节是否为合法 ADB 握手响应命令（`CNXN` / `AUTH` / `STLS`）
    static func isValidAdbResponseCommand(_ data: Data) -> Bool {
        guard data.count >= 4 else { return false }
        let cmd = readLe32(from: data, offset: 0)
        return cmd == adbCmdCnxn || cmd == adbCmdAuth || cmd == adbCmdStls
    }

    /// 校验对端首包 24 字节是否为合法 Android `adbd` 协议帧头（`CNXN` / `AUTH` / `STLS` 且 `magic == cmd ^ 0xFFFFFFFF`）
    static func isValidAdbPacketHeader(_ data: Data) -> Bool {
        guard data.count >= adbHeaderSize else { return false }
        let cmd = readLe32(from: data, offset: 0)
        guard cmd == adbCmdCnxn || cmd == adbCmdAuth || cmd == adbCmdStls else {
            return false
        }
        let dataLen = readLe32(from: data, offset: 12)
        let magic = readLe32(from: data, offset: 20)
        guard magic == (cmd ^ 0xFFFF_FFFF), dataLen <= 1_048_576 else {
            return false
        }
        return true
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
            guard !isVirtualOrTunnelInterfaceName(name) else { continue }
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

    // MARK: - 非阻塞 POSIX TCP 扫描 + 可选 ADB CNXN 协议握手校验

    private enum SocketStage {
        case connecting
        case sendingHandshake(sent: Int)
        case readingHandshake(buffer: Data)
    }

    private struct InFlightSocket {
        let fd: Int32
        let ip: String
        let ipValue: UInt32
        var deadlineMs: UInt64
        var stage: SocketStage
    }

    private static func uptimeMilliseconds() -> UInt64 {
        DispatchTime.now().uptimeNanoseconds / 1_000_000
    }

    /// 并发探测给定 IPv4 主机列表的目标 TCP 端口，按 IP 数值升序返回开放端口的 `"<ip>:<port>"` 列表。
    /// - Parameter verifyAdbHandshake: 为 `true` 时，TCP 连上后发送 ADB `CNXN` 握手包并校验响应 24 字节帧头（`CNXN`/`AUTH`/`STLS`），
    ///   剔除开放 5555 端口的非 ADB 服务及代理 TUN 伪造连接；默认 `false` 以保留纯端口探测高速单测钩子。
    static func probeHosts(
        _ hosts: [String],
        port: UInt16 = defaultAdbPort,
        maxConcurrency: Int = defaultMaxConcurrency,
        timeoutMs: Int = defaultTimeoutMs,
        verifyAdbHandshake: Bool = false
    ) -> [String] {
        guard port > 0 else { return [] }
        let concurrency = max(1, min(maxConcurrency, 128))
        let timeout = UInt64(max(20, timeoutMs))
        let handshakeTimeout = UInt64(max(120, min(timeoutMs, 500)))
        let cnxnPacket = verifyAdbHandshake ? buildAdbCnxnPacket() : Data()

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

        func startHandshake(_ item: InFlightSocket, now: UInt64) -> InFlightSocket? {
            var next = item
            next.deadlineMs = now + handshakeTimeout
            let sent = cnxnPacket.withUnsafeBytes { rawBuf -> Int in
                guard let base = rawBuf.baseAddress else { return -1 }
                return Darwin.send(next.fd, base, cnxnPacket.count, 0)
            }
            if sent == cnxnPacket.count {
                next.stage = .readingHandshake(buffer: Data())
                return next
            } else if sent > 0 {
                next.stage = .sendingHandshake(sent: sent)
                return next
            } else if errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR {
                next.stage = .sendingHandshake(sent: 0)
                return next
            } else {
                Darwin.close(next.fd)
                return nil
            }
        }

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
                    if verifyAdbHandshake {
                        let candidate = InFlightSocket(
                            fd: fd,
                            ip: target.ip,
                            ipValue: target.ipValue,
                            deadlineMs: nowStart + handshakeTimeout,
                            stage: .sendingHandshake(sent: 0)
                        )
                        if let active = startHandshake(candidate, now: nowStart) {
                            inFlight.append(active)
                        }
                    } else {
                        openHosts.append(target)
                        Darwin.close(fd)
                    }
                } else if errno == EINPROGRESS {
                    inFlight.append(InFlightSocket(
                        fd: fd,
                        ip: target.ip,
                        ipValue: target.ipValue,
                        deadlineMs: nowStart + timeout,
                        stage: .connecting
                    ))
                } else {
                    Darwin.close(fd)
                }
            }

            guard !inFlight.isEmpty else { continue }

            let nowBeforePoll = uptimeMilliseconds()
            let earliestDeadline = inFlight.map(\.deadlineMs).min() ?? nowBeforePoll
            let maxWait = max(timeout, handshakeTimeout)
            let waitMs: Int32 = earliestDeadline > nowBeforePoll
                ? Int32(min(earliestDeadline - nowBeforePoll, maxWait))
                : 1

            var pollFds = inFlight.map { item -> pollfd in
                let ev: Int16
                switch item.stage {
                case .connecting, .sendingHandshake:
                    ev = Int16(POLLOUT)
                case .readingHandshake:
                    ev = Int16(POLLIN)
                }
                return pollfd(fd: item.fd, events: ev, revents: 0)
            }
            let pollRc = Darwin.poll(&pollFds, nfds_t(pollFds.count), waitMs)
            if pollRc < 0 && errno == EINTR {
                continue
            }

            let nowAfterPoll = uptimeMilliseconds()
            var remaining: [InFlightSocket] = []
            remaining.reserveCapacity(inFlight.count)

            for (idx, var item) in inFlight.enumerated() {
                let revents = pollFds[idx].revents
                if revents == 0 {
                    if nowAfterPoll >= item.deadlineMs {
                        Darwin.close(item.fd)
                    } else {
                        remaining.append(item)
                    }
                    continue
                }

                switch item.stage {
                case .connecting:
                    var soError: Int32 = 0
                    var optLen = socklen_t(MemoryLayout<Int32>.size)
                    let gotOpt = Darwin.getsockopt(item.fd, SOL_SOCKET, SO_ERROR, &soError, &optLen) == 0
                    if gotOpt && soError == 0 && (revents & Int16(POLLERR | POLLNVAL)) == 0 {
                        if verifyAdbHandshake {
                            if let next = startHandshake(item, now: nowAfterPoll) {
                                remaining.append(next)
                            }
                        } else {
                            openHosts.append((item.ip, item.ipValue))
                            Darwin.close(item.fd)
                        }
                    } else {
                        Darwin.close(item.fd)
                    }

                case .sendingHandshake(let alreadySent):
                    if (revents & Int16(POLLERR | POLLHUP | POLLNVAL)) != 0 {
                        Darwin.close(item.fd)
                        continue
                    }
                    let left = cnxnPacket.count - alreadySent
                    let written = cnxnPacket.withUnsafeBytes { rawBuf -> Int in
                        guard let base = rawBuf.baseAddress else { return -1 }
                        return Darwin.send(item.fd, base.advanced(by: alreadySent), left, 0)
                    }
                    if written > 0 {
                        let totalSent = alreadySent + written
                        if totalSent >= cnxnPacket.count {
                            item.stage = .readingHandshake(buffer: Data())
                            remaining.append(item)
                        } else if nowAfterPoll < item.deadlineMs {
                            item.stage = .sendingHandshake(sent: totalSent)
                            remaining.append(item)
                        } else {
                            Darwin.close(item.fd)
                        }
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && nowAfterPoll < item.deadlineMs {
                        remaining.append(item)
                    } else {
                        Darwin.close(item.fd)
                    }

                case .readingHandshake(var buffer):
                    if (revents & Int16(POLLERR | POLLNVAL)) != 0 {
                        Darwin.close(item.fd)
                        continue
                    }
                    var chunk = [UInt8](repeating: 0, count: adbHeaderSize - buffer.count)
                    let n = Darwin.recv(item.fd, &chunk, chunk.count, 0)
                    if n > 0 {
                        buffer.append(contentsOf: chunk[0..<n])
                        if buffer.count >= 4 && !isValidAdbResponseCommand(buffer) {
                            Darwin.close(item.fd)
                        } else if buffer.count >= adbHeaderSize {
                            if isValidAdbPacketHeader(buffer) {
                                openHosts.append((item.ip, item.ipValue))
                            }
                            Darwin.close(item.fd)
                        } else if nowAfterPoll < item.deadlineMs {
                            item.stage = .readingHandshake(buffer: buffer)
                            remaining.append(item)
                        } else {
                            Darwin.close(item.fd)
                        }
                    } else if n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && nowAfterPoll < item.deadlineMs {
                        item.stage = .readingHandshake(buffer: buffer)
                        remaining.append(item)
                    } else {
                        Darwin.close(item.fd)
                    }
                }
            }
            inFlight = remaining
        }

        return openHosts
            .sorted { $0.ipValue < $1.ipValue }
            .map { "\($0.ip):\(port)" }
    }

    /// 扫描本机所有活跃私有 IPv4 网段（最多取前 3 个不同 `/24` 子网，已过滤虚拟/隧道/桥接网卡），
    /// 默认启用 ADB `CNXN` 协议握手校验，返回确认开放 ADB 服务的 `"<ip>:5555"` 列表
    static func scanAdbMonitors(
        port: UInt16 = defaultAdbPort,
        maxConcurrency: Int = defaultMaxConcurrency,
        timeoutMs: Int = defaultTimeoutMs,
        verifyAdbHandshake: Bool = true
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

        return probeHosts(
            allHosts,
            port: port,
            maxConcurrency: maxConcurrency,
            timeoutMs: timeoutMs,
            verifyAdbHandshake: verifyAdbHandshake
        )
    }
}
