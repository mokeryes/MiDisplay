import Darwin
import Foundation

private struct Wave1AssertionFailure: Error, CustomStringConvertible {
    let description: String
}

private func w1Expect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw Wave1AssertionFailure(description: message)
    }
}

private func w1ExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw Wave1AssertionFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func w1MakeAdbHeader(cmd: UInt32, arg0: UInt32 = 1, arg1: UInt32 = 0, dataLen: UInt32 = 0, checksum: UInt32 = 0) -> Data {
    var data = Data()
    func appendLe(_ v: UInt32) {
        var le = v.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }
    appendLe(cmd)
    appendLe(arg0)
    appendLe(arg1)
    appendLe(dataLen)
    appendLe(checksum)
    appendLe(cmd ^ 0xFFFF_FFFF)
    return data
}

/// 启动一个一次性本地 TCP 模拟服务端，在后台线程 accept 一次连接并按需回包，返回监听端口与关闭句柄。
private func w1StartLoopbackServer(responseBytes: Data?, readRequestFirst: Bool = false) throws -> (port: UInt16, close: () -> Void) {
    let listenFd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
    guard listenFd >= 0 else {
        throw Wave1AssertionFailure(description: "无法创建模拟监听 socket")
    }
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
    guard bindRc == 0, Darwin.listen(listenFd, 4) == 0 else {
        Darwin.close(listenFd)
        throw Wave1AssertionFailure(description: "模拟监听 bind/listen 失败")
    }

    var boundAddr = sockaddr_in()
    var boundLen = socklen_t(MemoryLayout<sockaddr_in>.size)
    let nameRc = withUnsafeMutablePointer(to: &boundAddr) { ptr in
        ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
            Darwin.getsockname(listenFd, saPtr, &boundLen)
        }
    }
    guard nameRc == 0 else {
        Darwin.close(listenFd)
        throw Wave1AssertionFailure(description: "getsockname 失败")
    }
    let port = UInt16(bigEndian: boundAddr.sin_port)

    DispatchQueue.global(qos: .userInitiated).async {
        var clientAddr = sockaddr_in()
        var clientLen = socklen_t(MemoryLayout<sockaddr_in>.size)
        let clientFd = withUnsafeMutablePointer(to: &clientAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                Darwin.accept(listenFd, saPtr, &clientLen)
            }
        }
        guard clientFd >= 0 else { return }
        defer { Darwin.close(clientFd) }

        if readRequestFirst {
            var buf = [UInt8](repeating: 0, count: 64)
            _ = Darwin.recv(clientFd, &buf, buf.count, 0)
        }
        if let responseBytes {
            responseBytes.withUnsafeBytes { rawBuf in
                if let base = rawBuf.baseAddress {
                    _ = Darwin.send(clientFd, base, responseBytes.count, 0)
                }
            }
            // 短暂保活避免内核在客户端读完前发 RST
            usleep(30_000)
        } else {
            // 静默连接：保持打开直到探测端超时关闭
            usleep(350_000)
        }
    }

    return (port, { Darwin.close(listenFd) })
}

func runWave1CoreProtocolTests() {
    setbuf(stdout, nil)
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("Wave1CoreProtocol:")

    // MARK: - #01 默认物理输入源剔除幽灵 USB-C (30) + 动态 inputs 协议

    check("#01 SourceItem & InputSource 默认剔除幽灵 USB-C (30)，并支持动态 inputs 扩展") {
        try w1ExpectEqual(SourceItem.defaultPhysicalIds, [29, 23, 24])
        try w1ExpectEqual(SourceItem.defaultPhysical.map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.defaultSupported.map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.allIncludingUsbC.map(\.id), [29, 23, 24, 30])

        try w1ExpectEqual(SourceItem.items(for: nil).map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.items(for: []).map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.items(for: [999]).map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.items(for: [23, 24, 29]).map(\.id), [29, 23, 24])
        try w1ExpectEqual(SourceItem.items(for: [23, 24, 29, 30]).map(\.id), [29, 23, 24, 30])
        try w1ExpectEqual(SourceItem.filtered(supportedIds: [29, 30]).map(\.id), [29, 30])

        try w1ExpectEqual(InputSource.defaultSupportedCases, [.dp, .hdmi1, .hdmi2])
        try w1ExpectEqual(InputSource.supportedCases(for: nil), [.dp, .hdmi1, .hdmi2])
        try w1ExpectEqual(InputSource.supportedCases(for: []), [.dp, .hdmi1, .hdmi2])
        try w1ExpectEqual(InputSource.supportedCases(for: [23, 24, 29]), [.dp, .hdmi1, .hdmi2])
        try w1ExpectEqual(InputSource.supportedCases(for: [23, 24, 29, 30]), [.dp, .hdmi1, .hdmi2, .usbc])

        // BLE Response 解码 "inputs" 并过滤非法 ID、去重
        let respWithInputs = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29,"inputs":[23,24,29,99,23]}"#.utf8
        ))
        try w1ExpectEqual(respWithInputs.supportedInputs, [23, 24, 29])

        let respWithUsbC = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":30,"inputs":[23,24,29,30]}"#.utf8
        ))
        try w1ExpectEqual(respWithUsbC.supportedInputs, [23, 24, 29, 30])

        let respLegacy = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29}"#.utf8
        ))
        try w1ExpectEqual(respLegacy.supportedInputs, nil)
    }

    // MARK: - #03 BLE STATE 解析 portHosts（含 hostId）防 45s TTL 重启自锁

    check("#03 BleProtocol.Response 解析 portHosts 与 ports 中的 os:hostId，并构建带 hostId 的租约") {
        let withPortHosts = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29,"ports":{"23":"win","29":"mac"},"portHosts":{"23":"win:WIN00001","29":"mac:0DDC4E64"},"plugged":[23,29]}"#.utf8
        ))
        try w1ExpectEqual(withPortHosts.ports, [23: .win, 29: .mac])
        try w1ExpectEqual(withPortHosts.portHostLeases, [
            PortHostLease(port: 23, os: .win, hostId: "WIN00001"),
            PortHostLease(port: 29, os: .mac, hostId: "0DDC4E64"),
        ])
        try w1ExpectEqual(PortHostSync.leases(from: withPortHosts), withPortHosts.portHostLeases)

        // 兼容 "ports" 值本身携带 ":<hostId>"
        let embeddedInPorts = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":23,"ports":{"23":"mac:0DDC4E64","29":"win:B1C2D3E4"}}"#.utf8
        ))
        try w1ExpectEqual(embeddedInPorts.ports, [23: .mac, 29: .win])
        try w1ExpectEqual(embeddedInPorts.portHostLeases, [
            PortHostLease(port: 23, os: .mac, hostId: "0DDC4E64"),
            PortHostLease(port: 29, os: .win, hostId: "B1C2D3E4"),
        ])

        // 仅返回 "portHosts" 未返回 "ports" 也能无缝填充 ports 和 portHostLeases
        let onlyPortHosts = try BleProtocol.Response.decode(Data(
            #"{"ok":true,"cmd":"STATE","source":29,"portHosts":{"29":"mac:0DDC4E64"}}"#.utf8
        ))
        try w1ExpectEqual(onlyPortHosts.ports, [29: .mac])
        try w1ExpectEqual(onlyPortHosts.portHostLeases, [
            PortHostLease(port: 29, os: .mac, hostId: "0DDC4E64"),
        ])
    }

    check("#03 重启 45s TTL 内本机残留租约不被排除，且 supportedPorts 默认剔除幽灵 30") {
        let macId = "0DDC4E64"
        let leases = [
            PortHostLease(port: 29, os: .mac, hostId: macId),
            PortHostLease(port: 23, os: .win, hostId: "WIN00001"),
        ]
        // Mac 刚重启（lockedLocalPort == nil），显示器当前切在 Windows 的 23 上：
        // 29 上的租约 hostId == macId，绝不能排除自己 -> 唯一剩余 29，立即重新锁定 29！
        let out = PortHostAttributionEngine.evaluate(.init(
            localHostId: macId,
            localOS: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 23,
            lockedLocalPort: nil,
            rawLeases: leases,
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(out.lockedLocalPort, 29)
        try w1ExpectEqual(out.action, .claim(source: 29))
        try w1ExpectEqual(out.portHosts, [23: .win, 29: .mac])

        // 若此前误锁在幽灵端口 30，在支持端口为 [29, 23, 24] 时会立即放弃 30 并修正为 29
        let dropGhost = PortHostAttributionEngine.evaluate(.init(
            localHostId: macId,
            localOS: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: 30,
            rawLeases: [],
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(dropGhost.lockedLocalPort, 29)
        try w1ExpectEqual(dropGhost.action, .claim(source: 29))
        try w1Expect(dropGhost.lockChanged, "丢弃幽灵 30 改锁 29 应标记 lockChanged")
    }

    // MARK: - #02 USB-C / DP 转 HDMI 转接线端口归属候选放宽

    check("#02 竖屏实机场景：DP(29) 被 Mac 占用，Windows 经 Type-C 转 HDMI 接 23 上报 dp -> 确定性归属 23") {
        let winId = "WIN88990"
        let macLease = PortHostLease(port: 29, os: .mac, hostId: "0DDC4E64")

        // 严格 DP 候选 [29] 已被 Mac 占用 -> 回退到已插线的 HDMI 候选 [23, 24] 排除未插线 24 -> 唯一剩余 23
        let winOut = PortHostAttributionEngine.evaluate(.init(
            localHostId: winId,
            localOS: .win,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: nil,
            rawLeases: [macLease],
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(winOut.lockedLocalPort, 23)
        try w1ExpectEqual(winOut.action, .claim(source: 23))
        try w1ExpectEqual(winOut.portHosts, [29: .mac, 23: .win])

        // 下一轮 tick 保持粘滞锁定 23（Rule 2）
        let winSticky = PortHostAttributionEngine.evaluate(.init(
            localHostId: winId,
            localOS: .win,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: 23,
            rawLeases: [macLease, PortHostLease(port: 23, os: .win, hostId: winId)],
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(winSticky.lockedLocalPort, 23)
        try w1ExpectEqual(winSticky.action, .claim(source: 23))
        try w1Expect(!winSticky.lockChanged, "粘滞保持 23 不应触发 lockChanged")

        // 拔掉 23 线后立即解除锁定并 clear
        let winUnplug = PortHostAttributionEngine.evaluate(.init(
            localHostId: winId,
            localOS: .win,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: 23,
            rawLeases: [macLease, PortHostLease(port: 23, os: .win, hostId: winId)],
            pluggedPorts: [29],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(winUnplug.lockedLocalPort, nil)
        try w1ExpectEqual(winUnplug.action, .clear)

        // 双 HDMI 均插线且 DP 29 未插线，当前显示 HDMI 2 (24) -> Rule 3a 锁定 24
        let dualHdmiAdapter = PortHostAttributionEngine.evaluate(.init(
            localHostId: winId,
            localOS: .win,
            linkedTransport: .connected(.dp),
            currentSource: 24,
            lockedLocalPort: nil,
            rawLeases: [],
            pluggedPorts: [23, 24],
            supportedPorts: PortHostSync.defaultSupportedPorts
        ))
        try w1ExpectEqual(dualHdmiAdapter.lockedLocalPort, 24)
        try w1ExpectEqual(dualHdmiAdapter.action, .claim(source: 24))
    }

    // MARK: - #04 TransportRouter BLE 优先粘性与迟滞路由

    check("#04 TransportRouter.selectSticky：常规 44~95ms BLE 对比 14~21ms ADB 稳守蓝牙，仅严重退化才切 ADB 并具备迟滞") {
        let bleIdle = TransportHealth(configured: true, online: true, latencyMs: 95)
        let adbLan = TransportHealth(configured: true, online: true, latencyMs: 14)
        let sticky1 = TransportRouter.selectSticky(bluetooth: bleIdle, adb: adbLan)
        try w1ExpectEqual(sticky1.primary, .bluetooth)
        try w1ExpectEqual(sticky1.standbyOnline, .adb)

        // BLE 44ms vs ADB 21ms 仍稳守蓝牙
        let sticky2 = TransportRouter.selectSticky(
            bluetooth: TransportHealth(configured: true, online: true, latencyMs: 44),
            adb: TransportHealth(configured: true, online: true, latencyMs: 21)
        )
        try w1ExpectEqual(sticky2.primary, .bluetooth)

        // BLE 严重退化（400ms > 350ms 且 20 + 150 < 400）切至 ADB
        let degradedBle = TransportHealth(configured: true, online: true, latencyMs: 400)
        let degraded = TransportRouter.selectSticky(bluetooth: degradedBle, adb: TransportHealth(configured: true, online: true, latencyMs: 20))
        try w1ExpectEqual(degraded.primary, .adb)
        try w1ExpectEqual(degraded.standbyOnline, .bluetooth)

        // BLE 与 ADB 同样慢（400ms vs 300ms，不满足 adbMs + 150 < bleMs）不无谓切换
        let bothSlow = TransportRouter.selectSticky(
            bluetooth: degradedBle,
            adb: TransportHealth(configured: true, online: true, latencyMs: 300)
        )
        try w1ExpectEqual(bothSlow.primary, .bluetooth)

        // 迟滞保持：当前已在 ADB，BLE 降回 300ms（仍 > 250ms 恢复阈值）继续保持 ADB；降到 200ms 切回蓝牙
        let holdAdb = TransportRouter.selectSticky(
            bluetooth: TransportHealth(configured: true, online: true, latencyMs: 300),
            adb: TransportHealth(configured: true, online: true, latencyMs: 20),
            currentPrimary: .adb
        )
        try w1ExpectEqual(holdAdb.primary, .adb)

        let recoverBle = TransportRouter.selectSticky(
            bluetooth: TransportHealth(configured: true, online: true, latencyMs: 200),
            adb: TransportHealth(configured: true, online: true, latencyMs: 20),
            currentPrimary: .adb
        )
        try w1ExpectEqual(recoverBle.primary, .bluetooth)

        // EWMA 平滑抑制单次毛刺：多次正常后出现一次 500ms 尖峰仍稳守蓝牙
        var smoothedBle = TransportHealth(configured: true, online: true)
        smoothedBle.recordLatencySample(45)
        smoothedBle.recordLatencySample(50)
        smoothedBle.recordLatencySample(500) // EWMA ~ 184ms <= 350ms
        try w1Expect((smoothedBle.smoothedLatencyMs ?? 999) < 250, "EWMA 应平滑单次毛刺")
        let spikeResilient = TransportRouter.selectSticky(bluetooth: smoothedBle, adb: adbLan)
        try w1ExpectEqual(spikeResilient.primary, .bluetooth)

        // 显式故障转移逻辑不变
        let failover = TransportRouter.selectSticky(bluetooth: bleIdle, adb: adbLan, failedPrimary: .bluetooth)
        try w1ExpectEqual(failover.primary, .adb)
        try w1ExpectEqual(failover.standbyOnline, nil)
    }

    // MARK: - #12-Core BleClient 退避重连判定

    check("#12-Core BleManager.shouldInterruptForReconnect 仅唤醒退避/扫描/等待会话，绝不打断已在线或握手中会话") {
        try w1Expect(BleManager.shouldInterruptForReconnect(status: .retrying), "retrying 应立即打断退避")
        try w1Expect(BleManager.shouldInterruptForReconnect(status: .scanning), "scanning 应重启可能过期的扫描")
        try w1Expect(BleManager.shouldInterruptForReconnect(status: .waiting), "waiting 应尝试重连")
        try w1Expect(BleManager.shouldInterruptForReconnect(status: .stopped), "stopped 应尝试重连")

        try w1Expect(!BleManager.shouldInterruptForReconnect(status: .ready), "ready 绝不打断")
        try w1Expect(!BleManager.shouldInterruptForReconnect(status: .connecting), "connecting 绝不打断")
        try w1Expect(!BleManager.shouldInterruptForReconnect(status: .authenticating), "authenticating 绝不打断")
        try w1Expect(!BleManager.shouldInterruptForReconnect(status: .authFailed), "authFailed 不可盲目重试")
        try w1Expect(!BleManager.shouldInterruptForReconnect(status: .invalidToken), "invalidToken 不可盲目重试")

        // 空会话调用安全无副作用
        let mgr = BleManager()
        mgr.reconnectAllIfNeeded()
        mgr.reconnectIfNeeded(monitorId: UUID())
    }

    // MARK: - #13-Core TopologyRebuildEngine 过滤普通非智能外接屏计数干扰

    check("#13-Core DisplayTransportInspector 扣除普通非智能外接屏（如 0x27B2），防止污染链路计数与拓扑快照") {
        // 无任何智能屏在线，但接了 1 台普通 DP 屏 -> 智能 HDMI/DP 计数必须均为 0
        let noneSmart = DisplayTransportInspector.adjustedSmartTransportCounts(
            rawCounts: (hdmi: 0, dp: 1),
            smartDisplayTransports: [],
            nonSmartExternalTransports: [.dp]
        )
        try w1ExpectEqual(noneSmart.hdmi, 0)
        try w1ExpectEqual(noneSmart.dp, 0)

        // 1 台智能 HDMI 屏 + 1 台普通 DP 屏 (0x27B2)，IOKit 原始为 (1, 1) -> 精确校正为 (1, 0)
        let mixedKnown = DisplayTransportInspector.adjustedSmartTransportCounts(
            rawCounts: (hdmi: 1, dp: 1),
            smartDisplayTransports: [.hdmi],
            nonSmartExternalTransports: [.dp]
        )
        try w1ExpectEqual(mixedKnown.hdmi, 1)
        try w1ExpectEqual(mixedKnown.dp, 0)

        // 1 台智能屏链路族未知 + 1 台普通 DP 屏已知，IOKit 原始 (1, 1) -> 扣除普通 DP 后为 (1, 0)
        let mixedUnknownSmart = DisplayTransportInspector.adjustedSmartTransportCounts(
            rawCounts: (hdmi: 1, dp: 1),
            smartDisplayTransports: [nil],
            nonSmartExternalTransports: [.dp]
        )
        try w1ExpectEqual(mixedUnknownSmart.hdmi, 1)
        try w1ExpectEqual(mixedUnknownSmart.dp, 0)

        // captureSnapshot(from:) 纯函数：仅纳入在线且命中白名单的智能屏
        let builtin = SystemDisplayInfo(id: 1, name: "Built-in", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964)
        let ordinary27B2 = SystemDisplayInfo(id: 2, name: "Redmi 2K", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 2560, height: 1440, vendorId: 0x61A9, modelId: 0x27B2, transportFamily: .dp)
        let smartHdmi = SystemDisplayInfo(id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 3840, height: 2160, vendorId: 0x61A9, modelId: 0x27B3, transportFamily: .hdmi)
        let smartOffline = SystemDisplayInfo(id: 4, name: "Redmi G Pro 27U (2)", isBuiltin: false, isActive: false, isOnline: false, isMain: false, width: 0, height: 0, vendorId: 0x61A9, modelId: 0x27B3, transportFamily: .dp)

        let snap = DisplayTransportInspector.captureSnapshot(from: [builtin, ordinary27B2, smartHdmi, smartOffline])
        try w1ExpectEqual(snap.externalDisplayIds, [3])
        try w1ExpectEqual(snap.activeHdmiCount, 1)
        try w1ExpectEqual(snap.activeDpCount, 0)
        try w1Expect(!snap.hasDpExternal, "普通 0x27B2 DP 屏不可被计为 hasDpExternal")
    }

    // MARK: - #15-Core Config.brightnessKeyTarget 持久化

    check("#15-Core Config.brightnessKeyTarget 默认 .cursor，支持 .selected / .monitor(UUID) 读写往返") {
        try w1ExpectEqual(Config.brightnessKeyTargetKey, "MonitorSwitch.brightnessKeyTarget")
        let suite = "MiDisplay.test.brightnessTarget.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw Wave1AssertionFailure(description: "无法创建隔离 UserDefaults 套件")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        try w1ExpectEqual(Config.brightnessKeyTarget(in: defaults), .cursor)

        Config.setBrightnessKeyTarget(.selected, in: defaults)
        try w1ExpectEqual(Config.brightnessKeyTarget(in: defaults), .selected)

        let id = UUID()
        Config.setBrightnessKeyTarget(.monitor(id), in: defaults)
        try w1ExpectEqual(Config.brightnessKeyTarget(in: defaults), .monitor(id))
    }

    // MARK: - #20 LanScanner 虚拟网卡过滤 + ADB CNXN 24 字节握手校验

    check("#20 LanScanner.isVirtualOrTunnelInterfaceName 精准剔除虚拟/隧道/桥接网卡并保留物理 en*") {
        let blocked = [
            "utun0", "utun4", "awdl0", "llw0", "bridge0", "bridge100",
            "vmenet0", "vmnet1", "vmnet8", "vboxnet0", "docker0",
            "lo0", "gif0", "stf0", "anpi0", "anpi1", "feth0", "tun0", "tap0",
        ]
        for iface in blocked {
            try w1Expect(LanScanner.isVirtualOrTunnelInterfaceName(iface), "应过滤虚拟网卡 \(iface)")
        }
        for physical in ["en0", "en1", "en7", "en12"] {
            try w1Expect(!LanScanner.isVirtualOrTunnelInterfaceName(physical), "应保留物理网卡 \(physical)")
        }
    }

    check("#20 LanScanner ADB CNXN 帧构造、24 字节帧头校验与真实回环握手区分 ADB / 非 ADB 服务") {
        let cnxn = LanScanner.buildAdbCnxnPacket()
        try w1ExpectEqual(cnxn.count, 31)
        try w1Expect(LanScanner.isValidAdbPacketHeader(cnxn), "构造的 CNXN 包前 24 字节应满足合法帧头格式")

        let validAuth = w1MakeAdbHeader(cmd: LanScanner.adbCmdAuth)
        let validCnxn = w1MakeAdbHeader(cmd: LanScanner.adbCmdCnxn)
        let validStls = w1MakeAdbHeader(cmd: LanScanner.adbCmdStls)
        try w1Expect(LanScanner.isValidAdbPacketHeader(validAuth), "应接受 AUTH 帧头")
        try w1Expect(LanScanner.isValidAdbPacketHeader(validCnxn), "应接受 CNXN 帧头")
        try w1Expect(LanScanner.isValidAdbPacketHeader(validStls), "应接受 STLS 帧头")

        var badMagic = validAuth
        badMagic[20] ^= 0xFF
        try w1Expect(!LanScanner.isValidAdbPacketHeader(badMagic), "错误 magic 必须拒绝")
        try w1Expect(!LanScanner.isValidAdbPacketHeader(Data("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n".utf8)), "HTTP 响应必须拒绝")
        try w1Expect(!LanScanner.isValidAdbPacketHeader(Data([0x43, 0x4E, 0x58, 0x4E])), "不足 24 字节必须拒绝")

        // 1) 模拟真实 adbd：收到 CNXN 后回复合法 24 字节 AUTH 头 -> verifyAdbHandshake: true 命中
        let adbMock = try w1StartLoopbackServer(responseBytes: validAuth, readRequestFirst: true)
        defer { adbMock.close() }
        let adbHit = LanScanner.probeHosts(["127.0.0.1"], port: adbMock.port, maxConcurrency: 4, timeoutMs: 300, verifyAdbHandshake: true)
        try w1ExpectEqual(adbHit, ["127.0.0.1:\(adbMock.port)"])

        // 2) 模拟非 ADB HTTP 服务（端口开放但返回 HTTP 文本）-> verifyAdbHandshake: true 必须过滤掉
        let httpMock = try w1StartLoopbackServer(responseBytes: Data("HTTP/1.1 400 Bad Request\r\n\r\n".utf8), readRequestFirst: true)
        defer { httpMock.close() }
        let httpMiss = LanScanner.probeHosts(["127.0.0.1"], port: httpMock.port, maxConcurrency: 4, timeoutMs: 300, verifyAdbHandshake: true)
        try w1ExpectEqual(httpMiss, [])

        // 3) 模拟静默伪造连接（如代理 TUN 仅完成 TCP 握手但不回复任何 ADB 帧）-> 超时后剔除
        let silentMock = try w1StartLoopbackServer(responseBytes: nil, readRequestFirst: false)
        defer { silentMock.close() }
        let silentMiss = LanScanner.probeHosts(["127.0.0.1"], port: silentMock.port, maxConcurrency: 4, timeoutMs: 180, verifyAdbHandshake: true)
        try w1ExpectEqual(silentMiss, [])
    }

    // MARK: - Confirmed-DP Guard & Orientation Smart Matching / Self-Healing

    check("Confirmed-DP: DisplayTransportClassifier.isConfirmedDpDownstream 精准区分原生 DP 与 HDMI / 未知链路") {
        try w1Expect(DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: nil, downstream: "DP"), "downstream=DP, isHDMISink=nil 应返回 true")
        try w1Expect(DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: false, downstream: "DP"), "downstream=DP, isHDMISink=false 应返回 true")
        try w1Expect(DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: false, downstream: "DisplayPort"), "downstream=DisplayPort 应返回 true")
        try w1Expect(!DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: nil, downstream: "HDMI"), "downstream=HDMI 应返回 false")
        try w1Expect(!DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: false, downstream: nil), "downstream=nil 应返回 false")
        try w1Expect(!DisplayTransportClassifier.isConfirmedDpDownstream(isHDMISink: true, downstream: "DP"), "isHDMISink=true 即使 downstream=DP 也必须返回 false")
    }

    check("Confirmed-DP: allowDpToHdmiFallback=false 阻止原生 DP 误回退认领 HDMI 23，true 仍保持转接线回退") {
        let macId = "0DDC4E64"
        let winLeaseOnDp = PortHostLease(port: 29, os: .win, hostId: "WIN00001")

        let guarded = PortHostAttributionEngine.evaluate(.init(
            localHostId: macId,
            localOS: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: nil,
            rawLeases: [winLeaseOnDp],
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts,
            allowDpToHdmiFallback: false
        ))
        try w1ExpectEqual(guarded.lockedLocalPort, nil)
        try w1ExpectEqual(guarded.portHosts, [29: .win])

        let allowed = PortHostAttributionEngine.evaluate(.init(
            localHostId: macId,
            localOS: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: nil,
            rawLeases: [winLeaseOnDp],
            pluggedPorts: [23, 29],
            supportedPorts: PortHostSync.defaultSupportedPorts,
            allowDpToHdmiFallback: true
        ))
        try w1ExpectEqual(allowed.lockedLocalPort, 23)
        try w1ExpectEqual(allowed.action, .claim(source: 23))
    }

    check("Orientation: DisplayIdentityMapper 未绑定时按横/竖屏名称精准配对，忽略 isMain 顺序干扰") {
        let portraitMonitorId = UUID()
        let landscapeMonitorId = UUID()
        let monitors = [
            DisplayIdentityMapper.MonitorEntry(monitorId: portraitMonitorId, displayName: "竖屏"),
            DisplayIdentityMapper.MonitorEntry(monitorId: landscapeMonitorId, displayName: "横屏"),
        ]
        let displays = [
            SystemDisplayInfo(
                id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
                width: 2560, height: 1440, rotationDegrees: 0,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID-LANDSCAPE"
            ),
            SystemDisplayInfo(
                id: 2, name: "Redmi G Pro 27U (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1440, height: 2560, rotationDegrees: 90,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID-PORTRAIT"
            ),
        ]

        let mapping = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: monitors)
        try w1ExpectEqual(mapping.displayIdByMonitorId[portraitMonitorId], 2)
        try w1ExpectEqual(mapping.displayIdByMonitorId[landscapeMonitorId], 3)
        try w1ExpectEqual(mapping.monitorIdByDisplayId[2], portraitMonitorId)
        try w1ExpectEqual(mapping.monitorIdByDisplayId[3], landscapeMonitorId)
    }

    check("Orientation: DisplayIdentityMapper 交叉错绑 UUID（竖屏绑横屏 / 横屏绑竖屏）自动互换自愈") {
        let portraitMonitorId = UUID()
        let landscapeMonitorId = UUID()
        let monitors = [
            DisplayIdentityMapper.MonitorEntry(
                monitorId: portraitMonitorId,
                displayName: "竖屏",
                linkedDisplayUUID: "UUID_LANDSCAPE"
            ),
            DisplayIdentityMapper.MonitorEntry(
                monitorId: landscapeMonitorId,
                displayName: "横屏",
                linkedDisplayUUID: "UUID_PORTRAIT"
            ),
        ]
        let displays = [
            SystemDisplayInfo(
                id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
                width: 2560, height: 1440, rotationDegrees: 0,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID_LANDSCAPE"
            ),
            SystemDisplayInfo(
                id: 2, name: "Redmi G Pro 27U (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1440, height: 2560, rotationDegrees: 90,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID_PORTRAIT"
            ),
        ]

        let mapping = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: monitors)
        try w1ExpectEqual(mapping.displayIdByMonitorId[portraitMonitorId], 2)
        try w1ExpectEqual(mapping.displayIdByMonitorId[landscapeMonitorId], 3)
        try w1ExpectEqual(mapping.monitorIdByDisplayId[2], portraitMonitorId)
        try w1ExpectEqual(mapping.monitorIdByDisplayId[3], landscapeMonitorId)
    }

    check("Orientation: manualDisplayOverride=true 尊重用户手动互换，禁止交叉自愈撤销") {
        let portraitMonitorId = UUID()
        let landscapeMonitorId = UUID()
        let displays = [
            SystemDisplayInfo(
                id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
                width: 2560, height: 1440, rotationDegrees: 0,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID_LANDSCAPE"
            ),
            SystemDisplayInfo(
                id: 2, name: "Redmi G Pro 27U (2)", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1440, height: 2560, rotationDegrees: 90,
                vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "UUID_PORTRAIT"
            ),
        ]

        // manualDisplayOverride == true：保持用户手动互换后的映射，绝不自动回滚
        let manualMonitors = [
            DisplayIdentityMapper.MonitorEntry(
                monitorId: portraitMonitorId,
                displayName: "竖屏",
                linkedDisplayUUID: "UUID_LANDSCAPE",
                manualDisplayOverride: true
            ),
            DisplayIdentityMapper.MonitorEntry(
                monitorId: landscapeMonitorId,
                displayName: "横屏",
                linkedDisplayUUID: "UUID_PORTRAIT",
                manualDisplayOverride: true
            ),
        ]
        let manualMapping = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: manualMonitors)
        try w1ExpectEqual(manualMapping.displayIdByMonitorId[portraitMonitorId], 3)
        try w1ExpectEqual(manualMapping.displayIdByMonitorId[landscapeMonitorId], 2)
        try w1ExpectEqual(manualMapping.monitorIdByDisplayId[3], portraitMonitorId)
        try w1ExpectEqual(manualMapping.monitorIdByDisplayId[2], landscapeMonitorId)

        // manualDisplayOverride == false：仍自动自愈
        let autoMonitors = [
            DisplayIdentityMapper.MonitorEntry(
                monitorId: portraitMonitorId,
                displayName: "竖屏",
                linkedDisplayUUID: "UUID_LANDSCAPE",
                manualDisplayOverride: false
            ),
            DisplayIdentityMapper.MonitorEntry(
                monitorId: landscapeMonitorId,
                displayName: "横屏",
                linkedDisplayUUID: "UUID_PORTRAIT",
                manualDisplayOverride: false
            ),
        ]
        let autoMapping = DisplayIdentityMapper.resolvedMonitorMap(displays: displays, monitors: autoMonitors)
        try w1ExpectEqual(autoMapping.displayIdByMonitorId[portraitMonitorId], 2)
        try w1ExpectEqual(autoMapping.displayIdByMonitorId[landscapeMonitorId], 3)
    }

    check("Orientation: extractOrientationHint 精准匹配横/竖屏关键词，避免误伤普通汉字词组") {
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "横店影视"), nil)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "纵横四海"), nil)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "竖"), .portrait)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "竖屏"), .portrait)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "右竖放主屏"), .portrait)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "Portrait Display"), .portrait)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "横"), .landscape)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "横屏"), .landscape)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "Landscape 27U"), .landscape)
        try w1ExpectEqual(DisplayIdentityMapper.extractOrientationHint(from: "横屏竖屏"), nil)
    }

    check("MonitorProfile JSON 向后兼容：缺少 manualDisplayOverride 字段的旧版 JSON 无损解码") {
        let legacyId = UUID()
        let legacyJson = """
        {
            "id": "\(legacyId.uuidString)",
            "name": "主屏",
            "bluetooth": {
                "enabled": true,
                "token": "test-token"
            },
            "adb": {
                "enabled": true,
                "address": "192.168.1.50:5555"
            },
            "linkedDisplayId": 3,
            "linkedDisplayUUID": "UUID-MAIN"
        }
        """
        var decoded = try JSONDecoder().decode(MonitorProfile.self, from: Data(legacyJson.utf8))
        try w1ExpectEqual(decoded.id, legacyId)
        try w1ExpectEqual(decoded.name, "主屏")
        try w1ExpectEqual(decoded.linkedDisplayUUID, "UUID-MAIN")
        try w1ExpectEqual(decoded.manualDisplayOverride, nil)

        decoded.manualDisplayOverride = true
        decoded.clearDisplayIdentity()
        try w1ExpectEqual(decoded.manualDisplayOverride, nil)
        try w1ExpectEqual(decoded.linkedDisplayUUID, nil)
    }

    check("BleStatus.stopped 与 BleStatus.waiting 状态文案区分") {
        try w1Expect(BleStatus.stopped.label != BleStatus.waiting.label, "BleStatus.stopped and .waiting should have distinct labels")
        try w1ExpectEqual(BleStatus.stopped.label, "已停止")
        try w1ExpectEqual(BleStatus.waiting.label, "等待蓝牙")
    }

    if failed > 0 {
        fputs("❌ Wave1CoreProtocolTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    } else {
        print("✅ 全部 \(passed) 项 Wave1CoreProtocol 单元测试通过")
    }
}
