import Foundation

// MARK: - 端口 -> 主机 OS 租约同步（纯逻辑，可单元测试）
//
// 与 Android（MiDisplayBLE.apk）及 Windows 端线协议 1:1 对齐：
// - BLE：`PORT_HOST <source> <mac|win> <hostId>` / `PORT_HOST <source|0> clear <hostId>`，`STATE` 响应携带 `ports` / `plugged`；
// - ADB 回退：`Settings.Global` 键 `midisplay_port_hosts`，值 `<source>:<os>:<hostId>:<uptimeSec>,...`（或 `none`），
//   时间戳使用显示器端单调的 `/proc/uptime` 整数秒，租约 TTL 45 秒。

/// 单条端口租约
struct PortHostLease: Equatable, Sendable {
    let port: Int
    let os: ConnectedHostOS
    /// BLE `STATE.ports` 不携带 hostId（nil）；ADB 共享设置始终携带
    let hostId: String?
    /// 显示器 `/proc/uptime` 整数秒（BLE 路径为 nil，由显示器端自行维护 TTL）
    let uptimeSec: Int?

    init(port: Int, os: ConnectedHostOS, hostId: String?, uptimeSec: Int? = nil) {
        self.port = port
        self.os = os
        self.hostId = hostId
        self.uptimeSec = uptimeSec
    }
}

/// 一次 ADB 轮询得到的显示器端快照（`/proc/uptime` + 共享租约表 + `dumpsys tv_input` 插拔状态）
struct PortHostAdbSnapshot: Equatable, Sendable {
    /// 显示器端单调开机秒数；无法解析时为 nil
    let uptimeSec: Int?
    /// 未过滤的原始租约
    let rawLeases: [PortHostLease]
    /// 显示器上报仍插着视频线的端口集合（nil = 未能解析 `dumpsys`，视为未知）
    let pluggedPorts: Set<Int>?

    /// 剔除过期 / 时钟回拨 / 已拔线端口后的存活租约
    var activeLeases: [PortHostLease] {
        PortHostSync.activeLeases(rawLeases, nowUptimeSec: uptimeSec, pluggedPorts: pluggedPorts)
    }
}

enum PortHostSync {
    static let settingsKey = "midisplay_port_hosts"
    static let leaseTTLSeconds = 45
    static let allPorts: [Int] = [23, 24, 29, 30]
    /// 默认物理支持端口集合（剔除 Redmi G Pro 27U 不存在的幽灵 USB-C 30）
    static let defaultSupportedPorts: Set<Int> = Set(SourceItem.defaultPhysicalIds)
    /// `TvInputManager` 可探测物理插拔的端口（USB-C / DP2 口 30 无独立探测）
    static let detectablePorts: Set<Int> = [23, 24, 29]

    static let noneValue = "none"

    /// 单次 ADB 往返读取全部所需信息（uptime + 租约表 + 插拔状态）
    static let probeShellCommand =
        "cat /proc/uptime; settings get global \(settingsKey); "
        + "dumpsys tv_input | grep -E \"HDMIInputService/HW[56]|DpInputService/HW9\""

    /// `TvInputManager` 输入 ID 片段 -> 对外端口号
    static let tvInputPortMarkers: [(marker: String, port: Int)] = [
        ("HDMIInputService/HW5", 23),
        ("HDMIInputService/HW6", 24),
        ("DpInputService/HW9", 29),
    ]

    // MARK: 解析

    /// 解析租约表字符串；非法 token / 端口 / OS 的条目被丢弃。
    static func parseLeases(_ raw: String?) -> [PortHostLease] {
        guard let raw else { return [] }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed != noneValue, trimmed != "null" else { return [] }
        var result: [PortHostLease] = []
        for entry in trimmed.split(separator: ",") {
            let parts = entry.trimmingCharacters(in: .whitespaces).split(separator: ":", omittingEmptySubsequences: false)
            guard parts.count == 4,
                  let port = Int(parts[0]), BleProtocol.isValidPortHostSource(port),
                  let os = ConnectedHostOS(rawValue: String(parts[1])),
                  BleProtocol.isValidHostToken(String(parts[2])),
                  let ts = Int(parts[3]), ts >= 0 else { continue }
            result.append(PortHostLease(port: port, os: os, hostId: String(parts[2]), uptimeSec: ts))
        }
        return result
    }

    /// 序列化租约表（按端口升序、同端口仅保留最后一条；空表写 `none`）
    static func encodeLeases(_ leases: [PortHostLease]) -> String {
        var byPort: [Int: PortHostLease] = [:]
        for lease in leases {
            guard let hostId = lease.hostId, BleProtocol.isValidHostToken(hostId), lease.uptimeSec != nil else { continue }
            byPort[lease.port] = lease
        }
        let entries = byPort.keys.sorted().compactMap { port -> String? in
            guard let lease = byPort[port], let hostId = lease.hostId, let ts = lease.uptimeSec else { return nil }
            return "\(port):\(lease.os.rawValue):\(hostId):\(ts)"
        }
        return entries.isEmpty ? noneValue : entries.joined(separator: ",")
    }

    /// 解析 `/proc/uptime` 首个字段（如 `18425.37 66000.12` -> 18425）
    static func parseUptimeSeconds(_ line: String) -> Int? {
        let fields = line.split(whereSeparator: { $0 == " " || $0 == "\t" })
        guard fields.count >= 2, let first = fields.first,
              fields.allSatisfy({ Double($0) != nil }),
              let value = Double(first), value.isFinite, value >= 0 else { return nil }
        return Int(value)
    }

    /// 解析 `dumpsys tv_input` 过滤行：返回仍插着线的端口集合；无任何可解析行时返回 nil。
    /// 规则：`state: 0` 视为已连接，其他值（如 DP 的 `state: 2`）视为已断开；未出现的端口按"未知 = 仍视为插入"处理，端口 30 恒不探测。
    static func parsePluggedPorts(fromTvInputLines lines: [String]) -> Set<Int>? {
        var connectedByPort: [Int: Bool] = [:]
        for line in lines {
            guard let port = tvInputPortMarkers.first(where: { line.contains($0.marker) })?.port,
                  let state = parseState(in: line) else { continue }
            // 同一端口多行时，只要任一行 `state: 0` 即视为已连接
            connectedByPort[port] = (connectedByPort[port] ?? false) || state == 0
        }
        guard !connectedByPort.isEmpty else { return nil }
        var plugged = Set<Int>(allPorts)
        for (port, connected) in connectedByPort where !connected {
            plugged.remove(port)
        }
        return plugged
    }

    private static func parseState(in line: String) -> Int? {
        guard let range = line.range(of: "state:") else { return nil }
        let rest = line[range.upperBound...].drop(while: { $0 == " " || $0 == "\t" })
        var digits = ""
        for ch in rest {
            if ch.isNumber || (digits.isEmpty && ch == "-") {
                digits.append(ch)
            } else {
                break
            }
        }
        return Int(digits)
    }

    /// 解析 `probeShellCommand` 的完整输出
    static func parseProbeOutput(_ output: String) -> PortHostAdbSnapshot {
        let lines = output
            .replacingOccurrences(of: "\r", with: "")
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map { String($0).trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }

        var uptime: Int?
        var uptimeIndex: Int?
        for (idx, line) in lines.enumerated() {
            if let parsed = parseUptimeSeconds(line) {
                uptime = parsed
                uptimeIndex = idx
                break
            }
        }

        let tvLines = lines.filter { line in tvInputPortMarkers.contains(where: { line.contains($0.marker) }) }
        var leaseRaw: String?
        let start = (uptimeIndex ?? -1) + 1
        if start < lines.count {
            for line in lines[start...] where !tvLines.contains(line) {
                leaseRaw = line
                break
            }
        }

        return PortHostAdbSnapshot(
            uptimeSec: uptime,
            rawLeases: parseLeases(leaseRaw),
            pluggedPorts: parsePluggedPorts(fromTvInputLines: tvLines)
        )
    }

    // MARK: 过滤 / 合并

    /// 剔除已拔线（`23/24/29`）与过期（`nowUptime < ts || nowUptime - ts > 45`）的租约。
    /// `nowUptimeSec == nil`（无法读取 uptime）时无法判断时效，只做拔线过滤。
    static func activeLeases(
        _ leases: [PortHostLease],
        nowUptimeSec: Int?,
        pluggedPorts: Set<Int>?
    ) -> [PortHostLease] {
        leases.filter { lease in
            if detectablePorts.contains(lease.port), let plugged = pluggedPorts, !plugged.contains(lease.port) {
                return false
            }
            if let now = nowUptimeSec, let ts = lease.uptimeSec {
                if now < ts || (now - ts) > leaseTTLSeconds { return false }
            }
            return true
        }
    }

    /// 写入 / 续约本机租约：同端口旧条目与本机在其他端口的旧条目被替换。
    static func claiming(
        existing: [PortHostLease],
        source: Int,
        os: ConnectedHostOS,
        hostId: String,
        nowUptimeSec: Int,
        pluggedPorts: Set<Int>?
    ) -> [PortHostLease] {
        guard BleProtocol.isValidPortHostSource(source), BleProtocol.isValidHostToken(hostId) else {
            return activeLeases(existing, nowUptimeSec: nowUptimeSec, pluggedPorts: pluggedPorts)
        }
        var next = activeLeases(existing, nowUptimeSec: nowUptimeSec, pluggedPorts: pluggedPorts)
            .filter { $0.port != source && $0.hostId != hostId }
        next.append(PortHostLease(port: source, os: os, hostId: hostId, uptimeSec: nowUptimeSec))
        return next.sorted { $0.port < $1.port }
    }

    /// 清除本机租约：`source == 0` 清除本机全部；否则仅清除该端口上属于本机的条目。
    static func clearing(
        existing: [PortHostLease],
        source: Int,
        hostId: String,
        nowUptimeSec: Int?,
        pluggedPorts: Set<Int>?
    ) -> [PortHostLease] {
        activeLeases(existing, nowUptimeSec: nowUptimeSec, pluggedPorts: pluggedPorts).filter { lease in
            guard lease.hostId == hostId else { return true }
            return source != 0 && lease.port != source
        }
    }

    /// 从 BLE `STATE` / `PORT_HOST` 响应构建带 `hostId` 的端口租约列表：
    /// 优先使用 `response.portHostLeases`（含 `"portHosts"` 与 `"ports"` 中的 `os:hostId`），
    /// 若缺失则回退至 `response.ports`（`hostId == nil`）。
    static func leases(from response: BleProtocol.Response) -> [PortHostLease]? {
        if let leases = response.portHostLeases {
            return leases
        }
        if let ports = response.ports {
            return ports
                .map { PortHostLease(port: $0.key, os: $0.value, hostId: nil) }
                .sorted { $0.port < $1.port }
        }
        return nil
    }

    /// 租约 -> UI 用的 `[port: os]`
    static func hostMap(from leases: [PortHostLease]) -> [Int: ConnectedHostOS] {
        var map: [Int: ConnectedHostOS] = [:]
        for lease in leases { map[lease.port] = lease.os }
        return map
    }

    static func adbPutCommand(for leases: [PortHostLease]) -> String {
        "settings put global \(settingsKey) \(encodeLeases(leases))"
    }
}

// MARK: - 端口归属状态机（Choice B：插着期间粘滞、切源即时更新、拔线即时清除）

enum PortHostAttributionEngine {
    struct Input: Equatable {
        let localHostId: String
        let localOS: ConnectedHostOS
        /// 当前连续物理连接中的本机智能显示器；nil = 此显示器未通过视频线连到本机
        let linkedTransport: LinkedTransport
        let currentSource: Int?
        let lockedLocalPort: Int?
        let rawLeases: [PortHostLease]
        /// 显示器上报仍插线的端口（nil = 未知）
        let pluggedPorts: Set<Int>?
        /// 显示器支持的物理端口集合；传 `nil` 时兼容全协议集合 `[23, 24, 29, 30]`，
        /// 推荐生产路径传入 `response.supportedInputs.map(Set.init) ?? PortHostSync.defaultSupportedPorts`（默认 `[29, 23, 24]` 排除幽灵 `30`）。
        let supportedPorts: Set<Int>?
        /// 是否允许 `.dp` 链路在 DP 口不可用时回退至 HDMI 口（USB-C/DP 转 HDMI 转接线场景）。
        /// 当 macOS `IOMobileFramebuffer` `Transport.Downstream` 明确报告原生 `"DP"` 时应传 `false`，防止误认领 HDMI 口。
        let allowDpToHdmiFallback: Bool

        init(
            localHostId: String,
            localOS: ConnectedHostOS = .mac,
            linkedTransport: LinkedTransport,
            currentSource: Int?,
            lockedLocalPort: Int?,
            rawLeases: [PortHostLease],
            pluggedPorts: Set<Int>? = nil,
            supportedPorts: Set<Int>? = nil,
            allowDpToHdmiFallback: Bool = true
        ) {
            self.localHostId = localHostId
            self.localOS = localOS
            self.linkedTransport = linkedTransport
            self.currentSource = currentSource
            self.lockedLocalPort = lockedLocalPort
            self.rawLeases = rawLeases
            self.pluggedPorts = pluggedPorts
            self.supportedPorts = supportedPorts
            self.allowDpToHdmiFallback = allowDpToHdmiFallback
        }
    }

    /// 本机与该显示器的物理连接状态
    enum LinkedTransport: Equatable {
        /// 未通过视频线连接到本机
        case none
        /// 已连接，链路族已知
        case connected(DisplayTransportFamily?)
    }

    enum Action: Equatable {
        case none
        case claim(source: Int)
        case clear
    }

    struct Output: Equatable {
        let lockedLocalPort: Int?
        let action: Action
        /// 锁定端口是否在本次评估中发生变化（用于立即发送 claim，其余按心跳节流）
        let lockChanged: Bool
        /// 面向 UI 的端口 -> OS 映射
        let portHosts: [Int: ConnectedHostOS]
    }

    static func candidatePorts(for family: DisplayTransportFamily?) -> [Int] {
        switch family {
        case .hdmi: return [23, 24]
        case .dp: return [29, 30]
        case nil: return [23, 24, 29, 30]
        }
    }

    /// 已知断线端口（仅 23/24/29 可探测）
    static func unpluggedPorts(from plugged: Set<Int>?) -> Set<Int> {
        guard let plugged else { return [] }
        return PortHostSync.detectablePorts.subtracting(plugged)
    }

    static func evaluate(_ input: Input) -> Output {
        let effectiveSupported: Set<Int>
        if let explicit = input.supportedPorts {
            let valid = explicit.intersection(PortHostSync.allPorts)
            effectiveSupported = valid.isEmpty ? PortHostSync.defaultSupportedPorts : valid
        } else {
            effectiveSupported = Set(PortHostSync.allPorts)
        }

        let remoteLeases = input.rawLeases.filter { $0.hostId != input.localHostId }
        /// 明确属于“其他主机”的活跃租约：有 `hostId` 时严格比对 `hostId != localHostId`（绝不排除本机上一轮租约），
        /// 无 `hostId`（旧版 BLE APK）时按 `os != localOS` 区分对端，防止 45s TTL 内重启自锁。
        let otherHostLeases = input.rawLeases.filter { lease in
            if let hostId = lease.hostId {
                return hostId != input.localHostId
            }
            return lease.os != input.localOS
        }
        let ownRawLease = input.rawLeases.contains { $0.hostId == input.localHostId }

        // Rule 1：未物理连接本机
        guard case .connected(let family) = input.linkedTransport else {
            var hosts = PortHostSync.hostMap(from: remoteLeases)
            // BLE 路径无 hostId：剥离本机刚释放端口上的陈旧自有租约
            if let held = input.lockedLocalPort, remoteLeases.first(where: { $0.port == held })?.hostId == nil {
                hosts.removeValue(forKey: held)
            }
            let hadLease = input.lockedLocalPort != nil || ownRawLease
            return Output(
                lockedLocalPort: nil,
                action: hadLease ? .clear : .none,
                lockChanged: input.lockedLocalPort != nil,
                portHosts: hosts
            )
        }

        let unplugged = unpluggedPorts(from: input.pluggedPorts)
        let strictCandidates = candidatePorts(for: family).filter { effectiveSupported.contains($0) }
        let otherHostOccupied = Set(otherHostLeases.map(\.port))
        let strictRemaining = strictCandidates.filter { port in
            !unplugged.contains(port) && !otherHostOccupied.contains(port)
        }

        // #02 USB-C / DP 转 HDMI 转接线回退候选集：
        // 当显卡上报 `.dp` 且允许转接线回退时，若严格 DP 候选均未插线或被对端主机占用，回退至已插线且未被对端占用的 HDMI 口。
        let fallbackHdmiCandidates: [Int] = (family == .dp && input.allowDpToHdmiFallback)
            ? candidatePorts(for: .hdmi).filter { effectiveSupported.contains($0) }
            : []
        let fallbackHdmiRemaining: [Int] = fallbackHdmiCandidates.filter { port in
            !unplugged.contains(port) && !otherHostOccupied.contains(port)
        }

        // Rule 2：已锁定端口 P
        if let locked = input.lockedLocalPort {
            let validStrict = strictCandidates.contains(locked) && !unplugged.contains(locked)
            let validAdapterFallback = (family == .dp && input.allowDpToHdmiFallback)
                && fallbackHdmiCandidates.contains(locked)
                && !unplugged.contains(locked)
                && !otherHostOccupied.contains(locked)
            if validStrict || validAdapterFallback {
                var hosts = PortHostSync.hostMap(from: remoteLeases.filter { $0.port != locked })
                hosts[locked] = input.localOS
                return Output(
                    lockedLocalPort: locked,
                    action: .claim(source: locked),
                    lockChanged: false,
                    portHosts: hosts
                )
            }
            // 不再兼容或已被显示器上报拔线 -> 落入 Rule 3 重新判定（并先放弃旧租约）
        }

        // Rule 3：未锁定
        let remaining: [Int]
        if !strictRemaining.isEmpty {
            remaining = strictRemaining
        } else if family == .dp && input.allowDpToHdmiFallback {
            remaining = fallbackHdmiRemaining
        } else {
            remaining = []
        }

        var newLock: Int?
        if let current = input.currentSource, remaining.contains(current) {
            newLock = current                                   // 3a
        } else if remaining.count == 1 {
            newLock = remaining[0]                              // 3b
        }

        if let newLock {
            var hosts = PortHostSync.hostMap(from: remoteLeases.filter { $0.port != newLock })
            hosts[newLock] = input.localOS
            return Output(
                lockedLocalPort: newLock,
                action: .claim(source: newLock),
                lockChanged: newLock != input.lockedLocalPort,
                portHosts: hosts
            )
        }

        // 无法归属：若曾持有旧端口租约则清除，避免遗留错误标识
        let hadStaleLock = input.lockedLocalPort != nil
        return Output(
            lockedLocalPort: nil,
            action: (hadStaleLock || ownRawLease) ? .clear : .none,
            lockChanged: hadStaleLock,
            portHosts: PortHostSync.hostMap(from: remoteLeases)
        )
    }
}
