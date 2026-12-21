import Foundation
import Darwin
import SystemConfiguration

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

    struct PhysicalInterfaceEndpoint: Equatable, Hashable, Sendable {
        let interfaceName: String
        let ifIndex: UInt32
        let ip: String          // 裸 IP，不含 "%scope"
        let family: String      // "ipv4" | "ipv6"
        let isWired: Bool
        let isLinkLocal: Bool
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

    /// 判断是否为 IPv4 Link-Local 地址（169.254.0.0/16）
    static func isLinkLocalIPv4Value(_ value: UInt32) -> Bool {
        (value & 0xFFFF_0000) == 0xA9FE_0000
    }

    /// 剥离 IPv6 IPv4-mapped 前缀（如 `"::ffff:192.168.3.53"` -> `"192.168.3.53"`）
    static func stripIPv4MappedPrefix(_ raw: String) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return "" }
        let (addrPart, _) = splitScopedIP(trimmed)
        let lower = addrPart.lowercased()
        if lower.hasPrefix("::ffff:") {
            let suffix = String(addrPart.dropFirst(7))
            if let v4 = parseIPv4(suffix) {
                return formatIPv4(v4)
            }
        }
        if let in6 = parseIPv6(addrPart), let mappedV4 = extractIPv4Mapped(from: in6) {
            return formatIPv4(mappedV4)
        }
        return trimmed
    }

    /// 拆分可能带作用域的 IP 字符串（如 `"fe80::1%en8"` -> `("fe80::1", "en8")`）
    static func splitScopedIP(_ raw: String) -> (address: String, scope: String?) {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let pctIdx = trimmed.firstIndex(of: "%") else {
            return (trimmed, nil)
        }
        let address = String(trimmed[..<pctIdx]).trimmingCharacters(in: .whitespacesAndNewlines)
        let after = trimmed.index(after: pctIdx)
        let scope = String(trimmed[after...]).trimmingCharacters(in: .whitespacesAndNewlines)
        return (address, scope.isEmpty ? nil : scope)
    }

    /// 解析 IPv6 字符串（允许带 `%scope`，解析前自动剥离作用域）为 `in6_addr`
    static func parseIPv6(_ raw: String) -> in6_addr? {
        let (addr, _) = splitScopedIP(raw)
        guard !addr.isEmpty, addr.contains(":") else { return nil }
        var in6 = in6_addr()
        let rc = addr.withCString { cstr in
            Darwin.inet_pton(AF_INET6, cstr, &in6)
        }
        return rc == 1 ? in6 : nil
    }

    /// 将 `in6_addr` 格式化为标准压缩小写 IPv6 字符串
    static func formatIPv6(_ addr: in6_addr) -> String {
        var copy = addr
        var buf = [CChar](repeating: 0, count: Int(INET6_ADDRSTRLEN))
        guard Darwin.inet_ntop(AF_INET6, &copy, &buf, socklen_t(INET6_ADDRSTRLEN)) != nil else {
            return ""
        }
        return String(cString: buf).lowercased()
    }

    /// 从 `in6_addr` 读取前两字节并判定是否属于 `fe80::/10` 链路本地地址
    static func isIPv6LinkLocalAddr(_ addr: in6_addr) -> Bool {
        withUnsafeBytes(of: addr) { raw in
            guard raw.count >= 2 else { return false }
            return raw[0] == 0xFE && (raw[1] & 0xC0) == 0x80
        }
    }

    /// 若 `in6_addr` 为 IPv4-mapped（`::ffff:0:0/96`），提取主机字节序 IPv4 `UInt32`
    static func extractIPv4Mapped(from addr: in6_addr) -> UInt32? {
        withUnsafeBytes(of: addr) { raw in
            guard raw.count == 16 else { return nil }
            for i in 0..<10 where raw[i] != 0 {
                return nil
            }
            guard raw[10] == 0xFF && raw[11] == 0xFF else { return nil }
            return (UInt32(raw[12]) << 24)
                | (UInt32(raw[13]) << 16)
                | (UInt32(raw[14]) << 8)
                | UInt32(raw[15])
        }
    }

    /// 清除 Darwin/KAME 在 `getifaddrs` 中嵌入到 `fe80::/10` 第 2~3 字节的 scope ID，并返回提取出的 embedded scope ID（若有）
    static func clearEmbeddedIPv6Scope(in addr: in6_addr) -> (clean: in6_addr, embeddedScopeId: UInt32) {
        guard isIPv6LinkLocalAddr(addr) else {
            return (addr, 0)
        }
        var copy = addr
        var embedded: UInt32 = 0
        withUnsafeMutableBytes(of: &copy) { raw in
            guard raw.count >= 4 else { return }
            embedded = (UInt32(raw[2]) << 8) | UInt32(raw[3])
            raw[2] = 0
            raw[3] = 0
        }
        return (copy, embedded)
    }

    /// 校验是否为合法 IPv6 字符串（允许附带合法 `%scope`）
    static func isValidIPv6(_ raw: String) -> Bool {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return false }
        if let pctIdx = trimmed.firstIndex(of: "%") {
            let after = trimmed.index(after: pctIdx)
            let scope = String(trimmed[after...])
            guard !scope.isEmpty,
                  !scope.contains("%"),
                  scope.allSatisfy({ $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "-" || $0 == "_" || $0 == ".") }) else {
                return false
            }
            let addr = String(trimmed[..<pctIdx])
            return parseIPv6(addr) != nil
        }
        return parseIPv6(trimmed) != nil
    }

    /// 判断是否为 IPv6 Link-Local（`fe80::/10`，允许带 `%scope`）
    static func isIPv6LinkLocal(_ raw: String) -> Bool {
        guard let in6 = parseIPv6(raw) else { return false }
        return isIPv6LinkLocalAddr(in6)
    }

    /// 判断是否为 Link-Local 地址（同时匹配 IPv4 `169.254.0.0/16` 与 IPv6 `fe80::/10`，兼容 `::ffff:` 与 `%scope`）
    static func isLinkLocalAddress(_ raw: String) -> Bool {
        let stripped = stripIPv4MappedPrefix(raw)
        let (bare, _) = splitScopedIP(stripped)
        if let v4 = parseIPv4(bare) {
            return isLinkLocalIPv4Value(v4)
        }
        return isIPv6LinkLocal(bare)
    }

    /// 判断是否为合法主机 IP（支持 IPv4 与 IPv6，IPv6 可带 `%scope`）
    static func isValidHostIP(_ raw: String) -> Bool {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return false }
        if parseIPv4(trimmed) != nil { return true }
        return isValidIPv6(trimmed)
    }

    /// 用于 UI 单行紧凑展示的 IP 格式化：
    /// - 剥离 `::ffff:` 与 `%scope`
    /// - IPv4 原样返回
    /// - 超过 20 字符的 IPv6 缩略为 `fe80::...xxxx`（或 `首段:...末段`），防止撑破单行卡片
    static func formatCompactDisplayIP(_ raw: String) -> String {
        let stripped = stripIPv4MappedPrefix(raw)
        let (bare, _) = splitScopedIP(stripped)
        guard !bare.isEmpty else { return "" }
        if let v4 = parseIPv4(bare) {
            return formatIPv4(v4)
        }
        guard let in6 = parseIPv6(bare) else {
            return bare
        }
        let canonical = formatIPv6(in6)
        if canonical.count <= 20 {
            return canonical
        }
        let segments = canonical.split(separator: ":", omittingEmptySubsequences: true)
        let tail = segments.last.map(String.init) ?? String(canonical.suffix(4))
        if canonical.hasPrefix("fe80::") {
            return "fe80::...\(tail)"
        }
        let head = segments.first.map(String.init) ?? String(canonical.prefix(4))
        return "\(head):...:\(tail)"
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

    private static let physicalEndpointsCacheLock = NSLock()
    private static var cachedWiredByBSDName: [String: Bool] = [:]
    private static var cachedWiredByBSDNameUptime: TimeInterval = -1000
    private static var cachedPhysicalEndpoints: [PhysicalInterfaceEndpoint] = []
    private static var cachedPhysicalEndpointsUptime: TimeInterval = -1000

    /// 枚举本机所有活跃物理网卡（仅物理以太网含拓展坞网卡如 `en8` 与 Wi-Fi，严格排除 `bridge*`/`anpi*`/`utun*`/`awdl*`/`llw*`/`lo*`）
    /// 的有效单播 IPv4（RFC 1918 + 169.254.1.0..169.254.254.255）与 IPv6 Link-Local（`fe80::`）端点清单。
    /// 排序优先级：有线 IPv6 `fe80::` > 有线 IPv4 Link-Local > 有线 IPv4 LAN > Wi-Fi IPv4 > Wi-Fi IPv6 `fe80::`。
    static func activePhysicalInterfaceEndpoints() -> [PhysicalInterfaceEndpoint] {
        let now = ProcessInfo.processInfo.systemUptime
        physicalEndpointsCacheLock.lock()
        if now - cachedPhysicalEndpointsUptime < 3.0 {
            let hit = cachedPhysicalEndpoints
            physicalEndpointsCacheLock.unlock()
            return hit
        }
        let wiredByBSDName: [String: Bool]
        if now - cachedWiredByBSDNameUptime < 15.0 {
            wiredByBSDName = cachedWiredByBSDName
            physicalEndpointsCacheLock.unlock()
        } else {
            physicalEndpointsCacheLock.unlock()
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
            physicalEndpointsCacheLock.lock()
            cachedWiredByBSDName = map
            cachedWiredByBSDNameUptime = now
            physicalEndpointsCacheLock.unlock()
            wiredByBSDName = map
        }

        var firstAddr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&firstAddr) == 0, let head = firstAddr else {
            return []
        }
        defer { Darwin.freeifaddrs(head) }

        var endpoints: [PhysicalInterfaceEndpoint] = []
        var seen = Set<String>()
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
                  let namePtr = ifa.ifa_name else {
                continue
            }

            let name = String(cString: namePtr)
            guard !isVirtualOrTunnelInterfaceName(name) else { continue }

            let family = addrPtr.pointee.sa_family
            let ifIndex = Darwin.if_nametoindex(name)

            if family == sa_family_t(AF_INET) {
                var sin = sockaddr_in()
                memcpy(&sin, addrPtr, MemoryLayout<sockaddr_in>.size)
                let ipVal = UInt32(bigEndian: sin.sin_addr.s_addr)
                let isLLHost = ipVal >= 0xA9FE_0100 && ipVal <= 0xA9FE_FEFF
                guard isPrivateIPv4(ipVal) || isLLHost else { continue }

                let isWired: Bool
                if let known = wiredByBSDName[name] {
                    isWired = known
                } else {
                    isWired = isLLHost && name.hasPrefix("en")
                }

                let ipStr = formatIPv4(ipVal)
                let dedupKey = "\(name)|ipv4|\(ipStr)"
                guard seen.insert(dedupKey).inserted else { continue }
                endpoints.append(PhysicalInterfaceEndpoint(
                    interfaceName: name,
                    ifIndex: ifIndex,
                    ip: ipStr,
                    family: "ipv4",
                    isWired: isWired,
                    isLinkLocal: isLLHost
                ))
            } else if family == sa_family_t(AF_INET6) {
                var sin6 = sockaddr_in6()
                memcpy(&sin6, addrPtr, MemoryLayout<sockaddr_in6>.size)
                guard isIPv6LinkLocalAddr(sin6.sin6_addr) else { continue }
                let (cleanAddr, _) = clearEmbeddedIPv6Scope(in: sin6.sin6_addr)
                let ipStr = formatIPv6(cleanAddr)
                guard !ipStr.isEmpty else { continue }

                // 物理接口必须是 SCNetworkInterface 识别出的 Ethernet 或 Wi-Fi（或 fallback en*）
                let isWired: Bool
                if let known = wiredByBSDName[name] {
                    isWired = known
                } else if name.hasPrefix("en") {
                    isWired = false
                } else {
                    continue
                }

                let dedupKey = "\(name)|ipv6|\(ipStr)"
                guard seen.insert(dedupKey).inserted else { continue }
                endpoints.append(PhysicalInterfaceEndpoint(
                    interfaceName: name,
                    ifIndex: ifIndex,
                    ip: ipStr,
                    family: "ipv6",
                    isWired: isWired,
                    isLinkLocal: true
                ))
            }
        }

        let sorted = endpoints.sorted { lhs, rhs in
            let lRank = physicalEndpointRank(lhs)
            let rRank = physicalEndpointRank(rhs)
            if lRank != rRank { return lRank < rRank }
            if lhs.interfaceName != rhs.interfaceName { return lhs.interfaceName < rhs.interfaceName }
            return lhs.ip < rhs.ip
        }
        physicalEndpointsCacheLock.lock()
        cachedPhysicalEndpoints = sorted
        cachedPhysicalEndpointsUptime = now
        physicalEndpointsCacheLock.unlock()
        return sorted
    }

    private static func physicalEndpointRank(_ ep: PhysicalInterfaceEndpoint) -> Int {
        if ep.isWired {
            if ep.family == "ipv6" && ep.isLinkLocal { return 0 }
            if ep.family == "ipv4" && ep.isLinkLocal { return 1 }
            return 2
        } else {
            if ep.family == "ipv4" { return 3 }
            return 4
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
