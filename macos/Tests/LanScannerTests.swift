import Foundation
import Darwin

private struct LanScannerAssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func lanExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw LanScannerAssertionFailure(description: message)
    }
}

private func lanExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw LanScannerAssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

func runLanScannerTests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        total += 1
        do {
            try body()
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("LanScanner:")

    check("candidateHosts：标准 /24 私有 IPv4 网段生成 253 个升序主机并排除本机 IP") {
        let c192 = LanScanner.candidateHosts(ipv4: "192.168.3.160", netmask: "255.255.255.0")
        try lanExpectEqual(c192.count, 253)
        try lanExpectEqual(c192.first, "192.168.3.1")
        try lanExpectEqual(c192.last, "192.168.3.254")
        try lanExpect(!c192.contains("192.168.3.160"), "应排除本机自身 IP")
        try lanExpect(!c192.contains("192.168.3.0"), "应排除网络地址")
        try lanExpect(!c192.contains("192.168.3.255"), "应排除广播地址")

        // 本机为 .1 与 .254 边界值
        let c10 = LanScanner.candidateHosts(ipv4: "10.0.8.1", netmask: "255.255.255.0")
        try lanExpectEqual(c10.count, 253)
        try lanExpectEqual(c10.first, "10.0.8.2")
        try lanExpectEqual(c10.last, "10.0.8.254")

        let c172Start = LanScanner.candidateHosts(ipv4: "172.16.0.254", netmask: "255.255.255.0")
        try lanExpectEqual(c172Start.count, 253)
        try lanExpectEqual(c172Start.first, "172.16.0.1")
        try lanExpectEqual(c172Start.last, "172.16.0.253")

        let c172End = LanScanner.candidateHosts(ipv4: "172.31.255.99", netmask: "255.255.255.0")
        try lanExpectEqual(c172End.count, 253)
        try lanExpect(!c172End.contains("172.31.255.99"), "应排除 172.31 段本机 IP")
    }

    check("candidateHosts：宽掩码 /16 与 /8 自动收敛到本机所在 /24 网段，窄掩码按实际子网计算") {
        let slash16 = LanScanner.candidateHosts(ipv4: "10.20.30.40", netmask: "255.255.0.0")
        try lanExpectEqual(slash16.count, 253)
        try lanExpectEqual(slash16.first, "10.20.30.1")
        try lanExpectEqual(slash16.last, "10.20.30.254")
        try lanExpect(!slash16.contains("10.20.30.40"), "宽掩码截断后仍排除本机 IP")

        let slash8 = LanScanner.candidateHosts(ipv4: "10.1.2.3", netmask: "255.0.0.0")
        try lanExpectEqual(slash8.count, 253)
        try lanExpectEqual(slash8.first, "10.1.2.1")
        try lanExpectEqual(slash8.last, "10.1.2.254")

        // 窄于 /24（如 /25 = 255.255.255.128）仅扫描所属半段
        let slash25Upper = LanScanner.candidateHosts(ipv4: "192.168.1.200", netmask: "255.255.255.128")
        try lanExpectEqual(slash25Upper.count, 125)
        try lanExpectEqual(slash25Upper.first, "192.168.1.129")
        try lanExpectEqual(slash25Upper.last, "192.168.1.254")
        try lanExpect(!slash25Upper.contains("192.168.1.200"), "应排除本机 IP")

        // /31 与 /32 无可扫描邻居主机
        try lanExpectEqual(LanScanner.candidateHosts(ipv4: "192.168.1.10", netmask: "255.255.255.254"), [])
        try lanExpectEqual(LanScanner.candidateHosts(ipv4: "192.168.1.10", netmask: "255.255.255.255"), [])
    }

    check("candidateHosts：严格过滤回环、链路本地、公网、172 越界与非法格式/掩码") {
        let rejectedPairs: [(String, String)] = [
            ("127.0.0.1", "255.0.0.0"),           // 回环地址
            ("169.254.12.34", "255.255.0.0"),     // 链路本地
            ("172.15.255.10", "255.255.255.0"),   // 172.16/12 下界外
            ("172.32.0.10", "255.255.255.0"),     // 172.16/12 上界外
            ("100.64.0.8", "255.255.255.0"),      // CGNAT（非私有局域网）
            ("8.8.8.8", "255.255.255.0"),         // 公网地址
            ("192.169.1.5", "255.255.255.0"),     // 非 192.168
            ("0.0.0.0", "255.255.255.0"),         // 全 0
            ("", "255.255.255.0"),                // 空串
            ("192.168.1", "255.255.255.0"),       // 段数不足
            ("192.168.1.256", "255.255.255.0"),   // 越界段
            ("192.168.01.5", "255.255.255.0"),    // 前导 0 歧义八进制格式
            ("192.168.1.5:5555", "255.255.255.0"),// 含端口
            ("192.168.1.5", "0.0.0.0"),           // 全 0 掩码
            ("192.168.1.5", "255.0.255.0"),       // 非连续掩码
            ("192.168.1.5", "255.255.255.3"),     // 非连续掩码
            ("192.168.1.5", "invalid"),           // 非法掩码文本
        ]
        for (ip, mask) in rejectedPairs {
            try lanExpectEqual(
                LanScanner.candidateHosts(ipv4: ip, netmask: mask),
                [],
                "应拒绝 (\(ip), \(mask))"
            )
        }
    }

    check("probeHosts：非阻塞 POSIX socket + poll 能准确识别开放端口、忽略关闭端口并去重") {
        let listenFd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        try lanExpect(listenFd >= 0, "无法创建本地测试监听 socket")
        defer { Darwin.close(listenFd) }

        var reuse: Int32 = 1
        _ = Darwin.setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &reuse, socklen_t(MemoryLayout<Int32>.size))

        var sin = sockaddr_in()
        sin.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        sin.sin_family = sa_family_t(AF_INET)
        sin.sin_port = 0
        sin.sin_addr = in_addr(s_addr: UInt32(0x7F00_0001).bigEndian)

        let bindRc = withUnsafePointer(to: &sin) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(listenFd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        try lanExpectEqual(bindRc, 0, "本地回环监听 bind 应成功")
        try lanExpectEqual(Darwin.listen(listenFd, 8), 0, "listen 应成功")

        var boundAddr = sockaddr_in()
        var boundLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        let nameRc = withUnsafeMutablePointer(to: &boundAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.getsockname(listenFd, saPtr, &boundLen)
            }
        }
        try lanExpectEqual(nameRc, 0, "getsockname 应成功")
        let openPort = UInt16(bigEndian: boundAddr.sin_port)
        try lanExpect(openPort > 0, "应分配到有效临时端口")

        // 命中开放端口，且重复 IP 只返回一次
        let hit = LanScanner.probeHosts(["127.0.0.1", "127.0.0.1", "invalid"], port: openPort, maxConcurrency: 8, timeoutMs: 200)
        try lanExpectEqual(hit, ["127.0.0.1:\(openPort)"])

        // 分配另一个绑定后立即关闭的端口，确认 ECONNREFUSED 不会被误判为开放
        let closedFd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        try lanExpect(closedFd >= 0, "无法创建第二个测试 socket")
        var sinClosed = sin
        _ = withUnsafePointer(to: &sinClosed) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.bind(closedFd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        var closedAddr = sockaddr_in()
        var closedLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &closedAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.getsockname(closedFd, saPtr, &closedLen)
            }
        }
        let closedPort = UInt16(bigEndian: closedAddr.sin_port)
        Darwin.close(closedFd)

        let miss = LanScanner.probeHosts(["127.0.0.1"], port: closedPort, maxConcurrency: 8, timeoutMs: 200)
        try lanExpectEqual(miss, [])
    }

    check("双栈 IP 工具函数：IPv4-mapped 剥离、%scope 拆分、IPv6/Link-Local 校验与紧凑展示") {
        try lanExpectEqual(LanScanner.stripIPv4MappedPrefix("::ffff:192.168.3.53"), "192.168.3.53")
        try lanExpectEqual(LanScanner.stripIPv4MappedPrefix("::FFFF:10.10.10.1"), "10.10.10.1")
        try lanExpectEqual(LanScanner.stripIPv4MappedPrefix("::ffff:c0a8:0335"), "192.168.3.53")
        try lanExpectEqual(LanScanner.stripIPv4MappedPrefix("fe80::1%en8"), "fe80::1%en8")
        try lanExpectEqual(LanScanner.stripIPv4MappedPrefix("192.168.3.10"), "192.168.3.10")

        let s1 = LanScanner.splitScopedIP("fe80::cd7:3884:9aec:e673%en8")
        try lanExpectEqual(s1.address, "fe80::cd7:3884:9aec:e673")
        try lanExpectEqual(s1.scope, "en8")
        let s2 = LanScanner.splitScopedIP("192.168.3.10")
        try lanExpectEqual(s2.address, "192.168.3.10")
        try lanExpectEqual(s2.scope, nil)

        try lanExpect(LanScanner.isValidIPv6("fe80::cd7:3884:9aec:e673"), "bare fe80 valid")
        try lanExpect(LanScanner.isValidIPv6("fe80::cd7:3884:9aec:e673%en8"), "scoped fe80 valid")
        try lanExpect(LanScanner.isValidIPv6("::1"), "::1 valid")
        try lanExpect(!LanScanner.isValidIPv6("fe80::1%"), "trailing empty scope invalid")
        try lanExpect(!LanScanner.isValidIPv6("192.168.3.10"), "IPv4 not IPv6")
        try lanExpect(!LanScanner.isValidIPv6("not-an-ip"), "garbage not IPv6")

        try lanExpect(LanScanner.isIPv6LinkLocal("fe80::1"), "fe80::1 is link-local")
        try lanExpect(LanScanner.isIPv6LinkLocal("febf::abcd%en8"), "febf::/10 is link-local")
        try lanExpect(!LanScanner.isIPv6LinkLocal("fc00::1"), "ULA not link-local")
        try lanExpect(!LanScanner.isIPv6LinkLocal("2001:db8::1"), "global not link-local")

        try lanExpect(LanScanner.isLinkLocalAddress("169.254.42.10"), "169.254 is link-local")
        try lanExpect(LanScanner.isLinkLocalAddress("::ffff:169.254.42.10"), "v4-mapped 169.254 is link-local")
        try lanExpect(LanScanner.isLinkLocalAddress("fe80::cd7:3884:9aec:e673%en8"), "scoped fe80 is link-local")
        try lanExpect(!LanScanner.isLinkLocalAddress("192.168.3.53"), "LAN IPv4 not link-local")
        try lanExpect(!LanScanner.isLinkLocalAddress("10.10.10.1"), "10.x not link-local")

        try lanExpect(LanScanner.isValidHostIP("192.168.3.53"), "valid IPv4")
        try lanExpect(LanScanner.isValidHostIP("fe80::1%en8"), "valid scoped IPv6")
        try lanExpect(LanScanner.isValidHostIP("::1"), "valid IPv6")
        try lanExpect(!LanScanner.isValidHostIP(""), "empty invalid")
        try lanExpect(!LanScanner.isValidHostIP("192.168.3.999"), "out-of-range IPv4 invalid")

        try lanExpectEqual(LanScanner.formatCompactDisplayIP("192.168.3.53"), "192.168.3.53")
        try lanExpectEqual(LanScanner.formatCompactDisplayIP("::ffff:192.168.3.53"), "192.168.3.53")
        try lanExpectEqual(LanScanner.formatCompactDisplayIP("fe80::1%en8"), "fe80::1")
        try lanExpectEqual(LanScanner.formatCompactDisplayIP("fe80::cd7:3884:9aec:e673%en8"), "fe80::...e673")
        try lanExpectEqual(LanScanner.formatCompactDisplayIP("2001:db8:85a3:1234:5678:8a2e:370:7334"), "2001:...:7334")
    }

    check("网卡过滤与活跃物理接口枚举：严格排除 bridge/anpi/utun/awdl/llw/lo 且裸 IP 不含 %scope") {
        for blocked in ["bridge0", "bridge100", "anpi0", "anpi1", "utun4", "awdl0", "llw0", "lo0"] {
            try lanExpect(LanScanner.isVirtualOrTunnelInterfaceName(blocked), "\(blocked) 必须被过滤")
        }
        for allowed in ["en0", "en5", "en8"] {
            try lanExpect(!LanScanner.isVirtualOrTunnelInterfaceName(allowed), "\(allowed) 应放行")
        }
        let activeEndpoints = LanScanner.activePhysicalInterfaceEndpoints()
        for ep in activeEndpoints {
            try lanExpect(!LanScanner.isVirtualOrTunnelInterfaceName(ep.interfaceName), "枚举结果不得含虚拟接口 \(ep.interfaceName)")
            try lanExpect(!ep.ip.contains("%"), "上报用裸 IP 不得含 %scope: \(ep.ip)")
            try lanExpect(ep.family == "ipv4" || ep.family == "ipv6", "family 必须为 ipv4 或 ipv6")
        }
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 LanScanner 单元测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 LanScanner 测试失败\n", stderr)
        exit(1)
    }
}
