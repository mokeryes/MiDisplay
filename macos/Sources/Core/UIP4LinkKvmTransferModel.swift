import Foundation

// Pure-Foundation domain models and state machines for UI P4b:
// M3 Device Link & Shared Display (N01-N08, Peer-01..03, D14),
// M4 KVM Input Sharing & Emergency Reclaim (K01-K08, Peer-04..07),
// M5 Clipboard & File Transfer (C01-C04, F01-F08, File-01..07).
// Zero SwiftUI or AppKit imports so ./test.sh compiles cleanly.
enum UIP4LinkKvmTransfer {
    // MARK: - A. M3 多机连接与共享显示器 (N01-N08, Peer-01..03, D14)

    /// D14 AI 会话只读占位插槽；无活跃会话时 `PeerSummary.activeAgentSession` 为 `nil`。
    struct ActiveAgentSessionSlot: Equatable, Sendable {
        let sessionId: String
        let agentLabel: String
        let stateLabel: String

        var shouldRender: Bool {
            !sessionId.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                && !agentLabel.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
    }

    enum PeerNodeState: String, Equatable, Sendable {
        case connected
        case connecting
        case reconnecting
        case offline
        case discovered
        case trustedHistory
    }

    struct PeerSummary: Identifiable, Equatable, Sendable {
        static let highLatencyThresholdMs: Int = 80

        let id: String
        var hostId: String { id }
        let hostName: String
        let os: String
        let state: PeerNodeState
        let activeIp: String
        let localTransportLabel: String
        let remoteTransportLabel: String
        let rttMs: Int?
        let isWired: Bool
        let isLinkLocal: Bool
        let mousePollingRateHz: Int?
        let isHighLatencyWarning: Bool
        let activeAgentSession: ActiveAgentSessionSlot?

        init(
            hostId: String,
            hostName: String,
            os: String,
            state: PeerNodeState,
            activeIp: String = "",
            localTransportLabel: String = "",
            remoteTransportLabel: String = "",
            rttMs: Int? = nil,
            isWired: Bool = false,
            isLinkLocal: Bool = false,
            mousePollingRateHz: Int? = nil,
            isHighLatencyWarning: Bool = false,
            activeAgentSession: ActiveAgentSessionSlot? = nil
        ) {
            self.id = hostId
            self.hostName = hostName
            self.os = os
            self.state = state
            self.activeIp = activeIp
            self.localTransportLabel = localTransportLabel
            self.remoteTransportLabel = remoteTransportLabel
            self.rttMs = rttMs
            self.isWired = isWired
            self.isLinkLocal = isLinkLocal
            self.mousePollingRateHz = mousePollingRateHz
            self.isHighLatencyWarning = isHighLatencyWarning
            self.activeAgentSession = activeAgentSession
        }

        var mousePollingRateLabel: String? {
            guard let hz = mousePollingRateHz, hz > 0 else { return nil }
            return "\(hz) Hz"
        }

        var shouldRenderActiveAgentSession: Bool {
            activeAgentSession?.shouldRender == true
        }

        static func isHighLatency(rttMs: Int?) -> Bool {
            guard let rttMs else { return false }
            return rttMs >= highLatencyThresholdMs
        }
    }

    /// 支持 N >= 2 多节点扩展的节点目录模型。
    struct PeerDirectoryModel: Equatable, Sendable {
        let peers: [PeerSummary]
        let activeHostId: String?

        init(peers: [PeerSummary] = [], activeHostId: String? = nil) {
            self.peers = peers
            self.activeHostId = activeHostId
        }

        var activePeer: PeerSummary? {
            if let activeHostId, !activeHostId.isEmpty {
                return peers.first(where: { $0.id == activeHostId })
            }
            return peers.first(where: {
                $0.state == .connected || $0.state == .connecting || $0.state == .reconnecting
            })
        }

        private var excludedActiveHostId: String? {
            if let activeHostId, !activeHostId.isEmpty {
                return activeHostId
            }
            return activePeer?.id
        }

        /// 历史信任节点列表（严格过滤掉当前活动对端 `activeHostId`）。
        var trustedHistoryPeers: [PeerSummary] {
            let excluded = excludedActiveHostId
            return peers.filter { peer in
                peer.state == .trustedHistory && peer.id != excluded
            }
        }

        var discoveredPeers: [PeerSummary] {
            let excluded = excludedActiveHostId
            return peers.filter { peer in
                peer.state == .discovered && peer.id != excluded
            }
        }

        /// 单对端零侵入映射为 `peers` 数组模型。
        static func singleActive(
            _ peer: PeerSummary?,
            trustedHistory: [PeerSummary] = [],
            discovered: [PeerSummary] = []
        ) -> PeerDirectoryModel {
            var merged: [PeerSummary] = []
            var seenIds: Set<String> = []
            if let peer {
                merged.append(peer)
                seenIds.insert(peer.id)
            }
            for item in trustedHistory where !seenIds.contains(item.id) {
                merged.append(item)
                seenIds.insert(item.id)
            }
            for item in discovered where !seenIds.contains(item.id) {
                merged.append(item)
                seenIds.insert(item.id)
            }
            return PeerDirectoryModel(peers: merged, activeHostId: peer?.id)
        }
    }

    // MARK: - N01 发现与手动连接校验

    enum ManualConnectValidationResult: Equatable, Sendable {
        case valid(normalized: String)
        case empty
        case invalidFormat(reason: String)
    }

    enum DiscoveryStatus: Equatable, Sendable {
        case idle
        case scanning
        case emptyResult
        case found(count: Int)
        case connecting(target: String)
        case blocked(reason: String)
    }

    enum ManualConnectValidator {
        static func validate(_ raw: String) -> ManualConnectValidationResult {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else {
                return .empty
            }
            guard !containsDisallowedControlOrWhitespace(trimmed) else {
                return .invalidFormat(reason: "地址包含非法空白或控制字符")
            }

            if trimmed.hasPrefix("[") {
                return validateBracketedIPv6(trimmed)
            }

            let colonCount = trimmed.utf8.filter { $0 == 58 }.count
            if colonCount > 1 {
                return validateUnbracketedIPv6(trimmed)
            }
            return validateIPv4WithOptionalPort(trimmed, colonCount: colonCount)
        }

        /// 从已规范化的地址中剥离 IPv6 `[...]` 方括号并解析可选 `:port`，保留 `%scope`。
        static func extractHostAndPort(from normalized: String) -> (host: String, port: Int?) {
            let trimmed = normalized.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.hasPrefix("["), let closeIndex = trimmed.firstIndex(of: "]") {
                let insideStart = trimmed.index(after: trimmed.startIndex)
                let host = String(trimmed[insideStart..<closeIndex])
                let remainder = trimmed[trimmed.index(after: closeIndex)...]
                if remainder.hasPrefix(":"), let port = parseValidPort(String(remainder.dropFirst())) {
                    return (host: host, port: port)
                }
                return (host: host, port: nil)
            }

            let colonCount = trimmed.utf8.filter { $0 == 58 }.count
            if colonCount == 1, let colonIndex = trimmed.firstIndex(of: ":") {
                let host = String(trimmed[..<colonIndex])
                let portString = String(trimmed[trimmed.index(after: colonIndex)...])
                if let port = parseValidPort(portString) {
                    return (host: host, port: port)
                }
            }

            return (host: trimmed, port: nil)
        }

        private static func validateBracketedIPv6(_ value: String) -> ManualConnectValidationResult {
            guard let closeIndex = value.firstIndex(of: "]") else {
                return .invalidFormat(reason: "IPv6 地址缺少右方括号")
            }
            let insideStart = value.index(after: value.startIndex)
            let inside = String(value[insideStart..<closeIndex])
            let remainder = String(value[value.index(after: closeIndex)...])

            guard let (normalizedHost, scopeSuffix) = parseIPv6WithOptionalScope(inside) else {
                return .invalidFormat(reason: "IPv6 地址格式无效")
            }

            if remainder.isEmpty {
                return .valid(normalized: "[\(normalizedHost)\(scopeSuffix)]")
            }
            guard remainder.hasPrefix(":") else {
                return .invalidFormat(reason: "IPv6 方括号后仅允许跟 :端口")
            }
            let portString = String(remainder.dropFirst())
            guard let port = parseValidPort(portString) else {
                return .invalidFormat(reason: "端口需在 1 至 65535 之间")
            }
            return .valid(normalized: "[\(normalizedHost)\(scopeSuffix)]:\(port)")
        }

        private static func validateUnbracketedIPv6(_ value: String) -> ManualConnectValidationResult {
            guard !value.contains("["), !value.contains("]") else {
                return .invalidFormat(reason: "IPv6 方括号格式无效")
            }
            guard let (normalizedHost, scopeSuffix) = parseIPv6WithOptionalScope(value) else {
                return .invalidFormat(reason: "IPv6 地址格式无效")
            }
            return .valid(normalized: "\(normalizedHost)\(scopeSuffix)")
        }

        private static func validateIPv4WithOptionalPort(
            _ value: String,
            colonCount: Int
        ) -> ManualConnectValidationResult {
            guard !value.contains("["), !value.contains("]"), !value.contains("%") else {
                return .invalidFormat(reason: "IPv4 地址包含非法符号")
            }
            if colonCount == 0 {
                guard isValidIPv4(value) else {
                    return .invalidFormat(reason: "IPv4 地址格式无效")
                }
                return .valid(normalized: value)
            }

            let parts = value.split(separator: ":", omittingEmptySubsequences: false)
            guard parts.count == 2 else {
                return .invalidFormat(reason: "地址格式无效")
            }
            let host = String(parts[0])
            let portString = String(parts[1])
            guard isValidIPv4(host) else {
                return .invalidFormat(reason: "IPv4 地址格式无效")
            }
            guard let port = parseValidPort(portString) else {
                return .invalidFormat(reason: "端口需在 1 至 65535 之间")
            }
            return .valid(normalized: "\(host):\(port)")
        }

        private static func parseIPv6WithOptionalScope(_ value: String) -> (String, String)? {
            guard !value.isEmpty else { return nil }
            let scopeParts = value.split(separator: "%", omittingEmptySubsequences: false)
            guard scopeParts.count <= 2 else { return nil }
            let address = String(scopeParts[0])
            guard isValidIPv6(address) else { return nil }
            if scopeParts.count == 2 {
                let scope = String(scopeParts[1])
                guard !scope.isEmpty, isValidScopeId(scope) else { return nil }
                return (address.lowercased(), "%\(scope)")
            }
            return (address.lowercased(), "")
        }

        private static func isValidScopeId(_ scope: String) -> Bool {
            scope.utf8.allSatisfy { byte in
                (48...57).contains(byte)      // 0-9
                    || (65...90).contains(byte)  // A-Z
                    || (97...122).contains(byte) // a-z
                    || byte == 45                // -
                    || byte == 95                // _
                    || byte == 46                // .
            }
        }

        private static func isValidIPv6(_ address: String) -> Bool {
            guard !address.isEmpty, !address.contains(":::") else { return false }
            let halves = address.components(separatedBy: "::")
            guard halves.count <= 2 else { return false }

            if halves.count == 2 {
                let left = halves[0].isEmpty
                    ? []
                    : halves[0].split(separator: ":", omittingEmptySubsequences: false).map(String.init)
                let right = halves[1].isEmpty
                    ? []
                    : halves[1].split(separator: ":", omittingEmptySubsequences: false).map(String.init)
                guard !left.contains(where: { $0.contains(".") }) else { return false }
                guard let leftCount = countIPv6Groups(left, allowTrailingIPv4: false),
                      let rightCount = countIPv6Groups(right, allowTrailingIPv4: true) else {
                    return false
                }
                return leftCount + rightCount < 8
            }

            let groups = address.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
            guard let count = countIPv6Groups(groups, allowTrailingIPv4: true) else {
                return false
            }
            return count == 8
        }

        private static func countIPv6Groups(_ groups: [String], allowTrailingIPv4: Bool) -> Int? {
            var total = 0
            for (index, group) in groups.enumerated() {
                if allowTrailingIPv4 && index == groups.count - 1 && group.contains(".") {
                    guard isValidIPv4(group) else { return nil }
                    total += 2
                } else {
                    guard isValidHextet(group) else { return nil }
                    total += 1
                }
            }
            return total
        }

        private static func isValidHextet(_ group: String) -> Bool {
            guard (1...4).contains(group.count) else { return false }
            return group.utf8.allSatisfy { byte in
                (48...57).contains(byte)
                    || (65...70).contains(byte)
                    || (97...102).contains(byte)
            }
        }

        private static func isValidIPv4(_ address: String) -> Bool {
            let octets = address.split(separator: ".", omittingEmptySubsequences: false)
            guard octets.count == 4 else { return false }
            for octet in octets {
                guard !octet.isEmpty, octet.count <= 3 else { return false }
                guard octet.utf8.allSatisfy({ (48...57).contains($0) }) else { return false }
                if octet.count > 1 && octet.hasPrefix("0") { return false }
                guard let value = Int(octet), (0...255).contains(value) else { return false }
            }
            return true
        }

        private static func parseValidPort(_ portString: String) -> Int? {
            guard !portString.isEmpty,
                  portString.utf8.allSatisfy({ (48...57).contains($0) }),
                  let value = Int(portString),
                  (1...65535).contains(value) else {
                return nil
            }
            return value
        }

        private static func containsDisallowedControlOrWhitespace(_ text: String) -> Bool {
            text.unicodeScalars.contains { scalar in
                CharacterSet.whitespacesAndNewlines.contains(scalar)
                    || scalar.value < 0x20
                    || scalar.value == 0x7F
            }
        }
    }

    /// 手动连接草稿显式提交模型：编辑草稿不自动提交，仅调用 `submit()` 才校验并更新已提交目标。
    struct ManualConnectDraft: Equatable, Sendable {
        private(set) var text: String
        private(set) var submittedTarget: String?
        private(set) var lastValidation: ManualConnectValidationResult?

        init(text: String = "", submittedTarget: String? = nil) {
            self.text = text
            self.submittedTarget = submittedTarget
            self.lastValidation = nil
        }

        mutating func updateText(_ newText: String) {
            text = newText
            lastValidation = nil
        }

        mutating func reset() {
            text = submittedTarget ?? ""
            lastValidation = nil
        }

        @discardableResult
        mutating func submit() -> ManualConnectValidationResult {
            let result = ManualConnectValidator.validate(text)
            lastValidation = result
            if case .valid(let normalized) = result {
                submittedTarget = normalized
                text = normalized
            }
            return result
        }
    }

    // MARK: - N02 入站连接请求状态机

    enum TrustRequestStatus: Equatable, Sendable {
        case none
        case pending
        case expired
    }

    enum TrustDismissOutcome: Equatable, Sendable {
        case noAction
    }

    struct PendingTrustRequestModel: Equatable, Sendable {
        static let empty = PendingTrustRequestModel()

        let hostId: String
        let hostName: String
        let os: String
        let ip: String
        let receivedAtMs: Int64
        let expiresAtMs: Int64?

        init(
            hostId: String = "",
            hostName: String = "",
            os: String = "",
            ip: String = "",
            receivedAtMs: Int64 = 0,
            expiresAtMs: Int64? = nil
        ) {
            self.hostId = hostId
            self.hostName = hostName
            self.os = os
            self.ip = ip
            self.receivedAtMs = receivedAtMs
            self.expiresAtMs = expiresAtMs
        }

        func evaluate(nowMs: Int64) -> TrustRequestStatus {
            guard !hostId.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                return .none
            }
            if let expiresAtMs, nowMs >= expiresAtMs {
                return .expired
            }
            return .pending
        }

        func canApprove(nowMs: Int64) -> Bool {
            evaluate(nowMs: nowMs) == .pending
        }

        /// 不变式：关窗或切页绝不代用户同意入站信任请求。
        func handleWindowOrPageDismiss() -> TrustDismissOutcome {
            .noAction
        }
    }

    // MARK: - N03 / N04 断开与移除信任语义护栏

    enum PeerDisconnectKind: String, Equatable, Sendable {
        case softDisconnectKeepingTrustSlot
        case unpairClearingActiveTrust
        case removeTrustedSlot
    }

    struct PeerConfirmationPrompt: Equatable, Sendable {
        let kind: PeerDisconnectKind
        let targetHostId: String
        let targetHostName: String
        let title: String
        let message: String
        let confirmLabel: String
        let isDestructive: Bool
    }

    struct PeerSwitchConfirmationPrompt: Equatable, Sendable {
        let fromHostId: String
        let fromHostName: String
        let toHostId: String
        let toHostName: String
        let activeTransferCount: Int
        let title: String
        let message: String
        let confirmLabel: String
    }

    enum PeerDisconnectActionModel {
        static func confirmationPrompt(
            for kind: PeerDisconnectKind,
            targetHostId: String,
            targetHostName: String
        ) -> PeerConfirmationPrompt {
            let safeName = targetHostName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                ? targetHostId
                : targetHostName
            switch kind {
            case .softDisconnectKeepingTrustSlot:
                return PeerConfirmationPrompt(
                    kind: kind,
                    targetHostId: targetHostId,
                    targetHostName: safeName,
                    title: "断开与「\(safeName)」的连接？",
                    message: "断开当前连接并保留本地信任记录以便快速重连（重连仍需对端认可）。",
                    confirmLabel: "断开连接",
                    isDestructive: false
                )
            case .unpairClearingActiveTrust:
                return PeerConfirmationPrompt(
                    kind: kind,
                    targetHostId: targetHostId,
                    targetHostName: safeName,
                    title: "解除与「\(safeName)」的配对？",
                    message: "将向对端发送解除通知并清除当前活动信任，自动重连将停用；下次连接需重新配对。",
                    confirmLabel: "解除配对",
                    isDestructive: true
                )
            case .removeTrustedSlot:
                return PeerConfirmationPrompt(
                    kind: kind,
                    targetHostId: targetHostId,
                    targetHostName: safeName,
                    title: "移除历史信任主机「\(safeName)」？",
                    message: "移除后将删除「\(safeName)」的信任槽位，未来再次连接必须重新完成配对确认。",
                    confirmLabel: "移除「\(safeName)」",
                    isDestructive: true
                )
            }
        }

        static func switchPeerPrompt(
            fromHostId: String,
            fromHostName: String,
            toHostId: String,
            toHostName: String,
            activeTransferCount: Int
        ) -> PeerSwitchConfirmationPrompt {
            let safeFrom = fromHostName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                ? fromHostId
                : fromHostName
            let safeTo = toHostName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                ? toHostId
                : toHostName
            let safeCount = max(0, activeTransferCount)
            let transferClause = safeCount > 0
                ? "将暂停或终止「\(safeFrom)」上的 \(safeCount) 项在途文件传输，"
                : "将暂停或终止「\(safeFrom)」上的在途文件传输（若有），"
            return PeerSwitchConfirmationPrompt(
                fromHostId: fromHostId,
                fromHostName: safeFrom,
                toHostId: toHostId,
                toHostName: safeTo,
                activeTransferCount: safeCount,
                title: "切换至「\(safeTo)」？",
                message: "\(transferClause)并清理旧会话的键鼠跨屏状态，防止操作串台。",
                confirmLabel: "切换主机"
            )
        }
    }

    // MARK: - N06 / N07 共享显示器归属、接力与异机占用避让

    enum SharedDisplayOwnership: Equatable, Sendable {
        case local
        case peerOccupied(peerName: String)
        case pullingBack
        case relayUnavailable(reason: String)
        case failed(message: String)
    }

    enum DisplayYieldState: Equatable, Sendable {
        case activeLocal
        case peerOccupiedAutoYield
        case manualSoftDisconnect
        case brightnessZero

        var preservesLocalConfigOnReturn: Bool {
            self == .peerOccupiedAutoYield
        }

        var displayLabel: String {
            switch self {
            case .activeLocal:
                return "本机使用中"
            case .peerOccupiedAutoYield:
                return "异机占用自动避让（保留本机配置，切回即恢复）"
            case .manualSoftDisconnect:
                return "手动软断开"
            case .brightnessZero:
                return "亮度归零"
            }
        }
    }

    struct SharedDisplayRelayItem: Identifiable, Equatable, Sendable {
        let id: String
        let displayName: String
        let ownership: SharedDisplayOwnership
        let yieldState: DisplayYieldState
        let canPullBack: Bool
        let physicalSwitchHint: String?

        init(
            id: String,
            displayName: String,
            ownership: SharedDisplayOwnership,
            yieldState: DisplayYieldState,
            canPullBack: Bool,
            physicalSwitchHint: String? = nil
        ) {
            self.id = id
            self.displayName = displayName
            self.ownership = ownership
            self.yieldState = yieldState
            self.canPullBack = canPullBack
            self.physicalSwitchHint = physicalSwitchHint
        }
    }

    enum SharedDisplayOwnershipModel {
        static let defaultPhysicalSwitchHint = "当前无可用中继通道，请使用显示器物理按键或 OSD 手动切回本机输入源。"

        static func resolveYieldState(
            ownership: SharedDisplayOwnership,
            isManualSoftDisconnected: Bool,
            isBrightnessZero: Bool
        ) -> DisplayYieldState {
            if case .peerOccupied = ownership {
                return .peerOccupiedAutoYield
            }
            if isManualSoftDisconnected {
                return .manualSoftDisconnect
            }
            if isBrightnessZero {
                return .brightnessZero
            }
            return .activeLocal
        }

        static func canPullBack(ownership: SharedDisplayOwnership, relayAvailable: Bool) -> Bool {
            guard relayAvailable else { return false }
            if case .peerOccupied = ownership {
                return true
            }
            return false
        }

        static func makeRelayItem(
            id: String,
            displayName: String,
            ownership: SharedDisplayOwnership,
            relayAvailable: Bool,
            isManualSoftDisconnected: Bool = false,
            isBrightnessZero: Bool = false,
            physicalSwitchHint: String? = nil
        ) -> SharedDisplayRelayItem {
            let yieldState = resolveYieldState(
                ownership: ownership,
                isManualSoftDisconnected: isManualSoftDisconnected,
                isBrightnessZero: isBrightnessZero
            )
            let canPull = canPullBack(ownership: ownership, relayAvailable: relayAvailable)
            let hint: String?
            if case .relayUnavailable = ownership {
                hint = physicalSwitchHint ?? defaultPhysicalSwitchHint
            } else if !relayAvailable, case .peerOccupied = ownership {
                hint = physicalSwitchHint ?? defaultPhysicalSwitchHint
            } else {
                hint = physicalSwitchHint
            }
            return SharedDisplayRelayItem(
                id: id,
                displayName: displayName,
                ownership: ownership,
                yieldState: yieldState,
                canPullBack: canPull,
                physicalSwitchHint: hint
            )
        }
    }

    // MARK: - N08 网络访问权限（macOS 本地网络，严禁伪造 Windows 防火墙项）

    enum MacLocalNetworkAccessState: Equatable, Sendable {
        case granted
        case denied
        case unknown

        static let supportsWindowsFirewallConfig: Bool = false

        var guidanceText: String {
            switch self {
            case .granted:
                return "已允许访问本地网络。"
            case .denied:
                return "请在「系统设置 → 隐私与安全性 → 本地网络」中允许 MiDisplay 访问局域网。"
            case .unknown:
                return "尚未确认本地网络访问权限，如无法发现对端请前往系统设置检查。"
            }
        }
    }

    // MARK: - B. M4 跨屏键鼠共享与紧急收回 (K01-K08, Peer-04..07)

    // MARK: - K01 独立五态跨屏会话机

    enum KvmSessionMode: String, Equatable, Sendable {
        case noPeer
        case disabled
        case open
        case lockedCurrentScreen
        case reclaimed

        static func resolve(
            peerConnected: Bool,
            kvmEnabled: Bool,
            isCrossingActive: Bool,
            isCursorLocked: Bool,
            isEmergencyReclaimed: Bool
        ) -> KvmSessionMode {
            guard peerConnected else { return .noPeer }
            guard kvmEnabled else { return .disabled }
            if isEmergencyReclaimed { return .reclaimed }
            guard isCrossingActive else { return .disabled }
            return isCursorLocked ? .lockedCurrentScreen : .open
        }

        var canToggleLock: Bool {
            self == .open || self == .lockedCurrentScreen
        }

        var canResumeFromReclaim: Bool {
            self == .reclaimed
        }

        /// 断连或切换主机后返回 `.noPeer`（绝不自动开启跨屏）。
        static func onPeerDisconnectedOrSwitched(previous: KvmSessionMode) -> KvmSessionMode {
            _ = previous
            return .noPeer
        }
    }

    // MARK: - K02 快捷键录制与冲突校验

    struct KvmHotkeyDescriptor: Equatable, Sendable {
        // Matches NSEvent.ModifierFlags / CGEventFlags raw bit positions without importing AppKit.
        static let shiftMask: UInt = 1 << 17
        static let controlMask: UInt = 1 << 18
        static let optionMask: UInt = 1 << 19
        static let commandMask: UInt = 1 << 20
        static let allowedModifiersMask: UInt = shiftMask | controlMask | optionMask | commandMask

        static let escapeKeyCode: UInt16 = 53
        static let defaultToggle = KvmHotkeyDescriptor(
            keyCode: 40,
            modifiersRawValue: controlMask | commandMask,
            displayLabel: "Control+Command+K"
        )

        let keyCode: UInt16
        let modifiersRawValue: UInt
        let displayLabel: String

        var normalizedModifiers: UInt {
            modifiersRawValue & Self.allowedModifiersMask
        }
    }

    enum KvmHotkeyValidation: Equatable, Sendable {
        case valid
        case missingModifier
        case reservedSystemKey(reason: String)
        case conflictWithExisting(conflictName: String)
        case notRecording

        var errorMessage: String? {
            switch self {
            case .valid:
                return nil
            case .missingModifier:
                return "快捷键必须包含至少一个修饰键且不能仅使用修饰键"
            case .reservedSystemKey(let reason):
                return reason
            case .conflictWithExisting(let conflictName):
                return "与现有快捷键「\(conflictName)」冲突"
            case .notRecording:
                return "当前未处于快捷键录制状态"
            }
        }
    }

    enum KvmHotkeyValidator {
        private static let modifierOnlyKeyCodes: Set<UInt16> = [
            54, 55, 56, 57, 58, 59, 60, 61, 62, 63
        ]

        static func validate(
            _ candidate: KvmHotkeyDescriptor,
            existingBindings: [(name: String, keyCode: UInt16, modifiers: UInt)] = []
        ) -> KvmHotkeyValidation {
            let mods = candidate.normalizedModifiers
            if candidate.keyCode == KvmHotkeyDescriptor.escapeKeyCode && mods == 0 {
                return .reservedSystemKey(reason: "不能单独使用 Esc（保留用于取消操作与三次 Esc 紧急收回）")
            }
            if modifierOnlyKeyCodes.contains(candidate.keyCode) || mods == 0 {
                return .missingModifier
            }

            if let reservedReason = reservedReason(for: candidate.keyCode, modifiers: mods) {
                return .reservedSystemKey(reason: reservedReason)
            }

            for binding in existingBindings {
                let existingMods = binding.modifiers & KvmHotkeyDescriptor.allowedModifiersMask
                if binding.keyCode == candidate.keyCode && existingMods == mods {
                    return .conflictWithExisting(conflictName: binding.name)
                }
            }
            return .valid
        }

        private static func reservedReason(for keyCode: UInt16, modifiers: UInt) -> String? {
            let cmd = KvmHotkeyDescriptor.commandMask
            let ctrl = KvmHotkeyDescriptor.controlMask
            let opt = KvmHotkeyDescriptor.optionMask
            let shift = KvmHotkeyDescriptor.shiftMask

            switch (keyCode, modifiers) {
            case (12, cmd):
                return "Command+Q 为系统退出应用保留快捷键"
            case (13, cmd):
                return "Command+W 为关闭窗口保留快捷键"
            case (4, cmd):
                return "Command+H 为隐藏应用保留快捷键"
            case (46, cmd):
                return "Command+M 为最小化窗口保留快捷键"
            case (48, cmd), (48, cmd | shift):
                return "Command+Tab 为系统切换应用保留快捷键"
            case (49, cmd), (49, cmd | opt):
                return "Command+Space 为系统搜索保留快捷键"
            case (53, cmd | opt):
                return "Option+Command+Esc 为强制退出保留快捷键"
            case (12, ctrl | cmd):
                return "Control+Command+Q 为系统锁屏保留快捷键"
            default:
                return nil
            }
        }
    }

    struct KvmHotkeyRecorderMachine: Equatable, Sendable {
        enum State: Equatable, Sendable {
            case idle
            case recording(previous: KvmHotkeyDescriptor)
            case error(message: String, previous: KvmHotkeyDescriptor)
        }

        enum EscapeOutcome: Equatable, Sendable {
            case cancelledRecordingKeepPrevious
            case passthroughEmergencyReclaim
            case notRecording
        }

        private(set) var current: KvmHotkeyDescriptor
        private(set) var state: State

        init(current: KvmHotkeyDescriptor = .defaultToggle) {
            self.current = current
            self.state = .idle
        }

        mutating func beginRecording(current: KvmHotkeyDescriptor? = nil) {
            if let current {
                self.current = current
            }
            state = .recording(previous: self.current)
        }

        /// 单次 Esc 取消录制并恢复旧值；三次独立 Esc 绝不截断，原样穿透给紧急收回。
        mutating func handleEscape(isTripleEscReclaim: Bool) -> EscapeOutcome {
            if isTripleEscReclaim {
                switch state {
                case .recording(let previous), .error(_, let previous):
                    current = previous
                    state = .idle
                case .idle:
                    break
                }
                return .passthroughEmergencyReclaim
            }
            switch state {
            case .recording(let previous), .error(_, let previous):
                current = previous
                state = .idle
                return .cancelledRecordingKeepPrevious
            case .idle:
                return .notRecording
            }
        }

        mutating func cancelOnPageLeave() {
            switch state {
            case .recording(let previous), .error(_, let previous):
                current = previous
                state = .idle
            case .idle:
                break
            }
        }

        @discardableResult
        mutating func commit(
            candidate: KvmHotkeyDescriptor,
            existingBindings: [(name: String, keyCode: UInt16, modifiers: UInt)] = []
        ) -> KvmHotkeyValidation {
            let previous: KvmHotkeyDescriptor
            switch state {
            case .recording(let prev), .error(_, let prev):
                previous = prev
            case .idle:
                return .notRecording
            }
            let validation = KvmHotkeyValidator.validate(candidate, existingBindings: existingBindings)
            switch validation {
            case .valid:
                current = candidate
                state = .idle
            case .missingModifier, .reservedSystemKey, .conflictWithExisting, .notRecording:
                current = previous
                state = .error(message: validation.errorMessage ?? "快捷键无效", previous: previous)
            }
            return validation
        }

        mutating func restoreDefault() {
            current = .defaultToggle
            state = .idle
        }
    }

    // MARK: - K04 只读按键映射说明

    enum KvmPeerTopologyKind: Equatable, Sendable {
        case homogeneousMacToMac
        case crossOsMacToWindows
        case unknown
    }

    struct KvmKeyMappingRow: Identifiable, Equatable, Sendable {
        let id: String
        let localKey: String
        let remoteKey: String
        let note: String
        let isReadOnly: Bool = true
    }

    enum KvmKeyMappingSpec {
        static func rows(
            for topology: KvmPeerTopologyKind,
            swapCommandAndOption: Bool = false
        ) -> [KvmKeyMappingRow] {
            switch topology {
            case .homogeneousMacToMac:
                return [
                    KvmKeyMappingRow(id: "mac-cmd", localKey: "Command", remoteKey: "Command", note: "同构直通"),
                    KvmKeyMappingRow(id: "mac-opt", localKey: "Option", remoteKey: "Option", note: "同构直通"),
                    KvmKeyMappingRow(id: "mac-ctrl", localKey: "Control", remoteKey: "Control", note: "同构直通")
                ]
            case .crossOsMacToWindows:
                if swapCommandAndOption {
                    return [
                        KvmKeyMappingRow(id: "win-opt-swapped", localKey: "Option", remoteKey: "Alt", note: "已互换 Command/Option"),
                        KvmKeyMappingRow(id: "win-cmd-swapped", localKey: "Command", remoteKey: "Win", note: "已互换 Command/Option"),
                        KvmKeyMappingRow(id: "win-ctrl-swapped", localKey: "Control", remoteKey: "Ctrl", note: "标准控制键")
                    ]
                }
                return [
                    KvmKeyMappingRow(id: "win-opt", localKey: "Option", remoteKey: "Win", note: "跨系统默认映射"),
                    KvmKeyMappingRow(id: "win-cmd", localKey: "Command", remoteKey: "Alt", note: "跨系统默认映射"),
                    KvmKeyMappingRow(id: "win-ctrl", localKey: "Control", remoteKey: "Ctrl", note: "标准控制键")
                ]
            case .unknown:
                return [
                    KvmKeyMappingRow(id: "unknown-pending", localKey: "修饰键", remoteKey: "待识别", note: "连接对端后显示具体映射规则")
                ]
            }
        }
    }

    // MARK: - K06 macOS 输入权限诊断（与配对状态解耦）

    struct MacInputPermissionDiagnostic: Equatable, Sendable {
        enum State: Equatable, Sendable {
            case granted
            case standby
            case tapInactive
            case denied
        }

        let isAccessibilityTrusted: Bool
        let isEventTapActive: Bool
        let isTapExpected: Bool
        /// 重检时恒为 `false`，避免重复弹出系统授权对话框。
        let shouldPromptSystemDialogOnRecheck: Bool

        init(
            isAccessibilityTrusted: Bool,
            isEventTapActive: Bool,
            isTapExpected: Bool = true
        ) {
            self.isAccessibilityTrusted = isAccessibilityTrusted
            self.isEventTapActive = isEventTapActive
            self.isTapExpected = isTapExpected
            self.shouldPromptSystemDialogOnRecheck = false
        }

        var state: State {
            guard isAccessibilityTrusted else { return .denied }
            if isEventTapActive { return .granted }
            return isTapExpected ? .tapInactive : .standby
        }

        func recheck(
            isAccessibilityTrusted: Bool,
            isEventTapActive: Bool,
            isTapExpected: Bool? = nil
        ) -> MacInputPermissionDiagnostic {
            MacInputPermissionDiagnostic(
                isAccessibilityTrusted: isAccessibilityTrusted,
                isEventTapActive: isEventTapActive,
                isTapExpected: isTapExpected ?? self.isTapExpected
            )
        }
    }

    // MARK: - K07 紧急收回 800ms 三次独立 Esc 防误触校验器

    struct EmergencyReclaimGuard: Equatable, Sendable {
        static let windowMs: Int64 = 800
        static let requiredPresses: Int = 3

        private var pressTimestampsMs: [Int64] = []

        var bufferedPressCount: Int {
            pressTimestampsMs.count
        }

        init() {}

        mutating func reset() {
            pressTimestampsMs.removeAll()
        }

        /// 长按自动重复事件 (`isAutoRepeat == true`) 绝不计数，也不破坏已有计数窗口。
        mutating func recordEscapeKeyDown(timestampMs: Int64, isAutoRepeat: Bool) -> Bool {
            guard !isAutoRepeat else { return false }
            pressTimestampsMs.removeAll { prior in
                timestampMs < prior || (timestampMs - prior) > Self.windowMs
            }
            pressTimestampsMs.append(timestampMs)
            if pressTimestampsMs.count >= Self.requiredPresses {
                pressTimestampsMs.removeAll()
                return true
            }
            return false
        }
    }

    // MARK: - C. M5 剪贴板共享与文件传输 (C01-C04, F01-F08, File-01..07)

    // MARK: - C01 单一开关语义

    struct ClipboardSharePolicyState: Equatable, Sendable {
        let isEnabled: Bool
        let peerConnected: Bool
        let peerName: String?

        /// 明确单开关同时控制剪贴板与文件共享，不拆双开关。
        var controlsBothClipboardAndFiles: Bool { true }

        var effectiveStateLabel: String {
            guard isEnabled else {
                return "已关闭"
            }
            guard peerConnected else {
                return "已开启（对端离线）"
            }
            if let trimmed = peerName?.trimmingCharacters(in: .whitespacesAndNewlines), !trimmed.isEmpty {
                return "已开启（与 \(trimmed) 就绪）"
            }
            return "已开启（已就绪）"
        }
    }

    // MARK: - C03 / C04 待粘贴文件索引模型

    enum ClearIndexSideEffect: Equatable, Sendable {
        case indexOnlyNoTransferAffected
    }

    struct ArmedFileIndexModel: Equatable, Sendable {
        static let empty = ArmedFileIndexModel()

        let itemCount: Int
        let hasDirectories: Bool
        let knownBytes: UInt64
        let headlineName: String
        let peerHostId: String
        let peerName: String
        let isValid: Bool

        init(
            itemCount: Int = 0,
            hasDirectories: Bool = false,
            knownBytes: UInt64 = 0,
            headlineName: String = "",
            peerHostId: String = "",
            peerName: String = "",
            isValid: Bool = false
        ) {
            self.itemCount = max(0, itemCount)
            self.hasDirectories = hasDirectories
            self.knownBytes = knownBytes
            self.headlineName = headlineName
            self.peerHostId = peerHostId
            self.peerName = peerName
            self.isValid = isValid
        }

        var shouldShowBanner: Bool {
            isValid && itemCount > 0
        }

        /// 清除索引绝不触发收文件，也绝不取消在途任务。
        @discardableResult
        mutating func clearIndex() -> ClearIndexSideEffect {
            self = .empty
            return .indexOnlyNoTransferAffected
        }
    }

    // MARK: - F01 / F02 接收目录与回退落点

    struct PasteDirectoryModel: Equatable, Sendable {
        private(set) var fullPath: String
        private(set) var displayName: String
        let isWritable: Bool
        let fallbackReason: String?

        init(
            fullPath: String,
            displayName: String? = nil,
            isWritable: Bool = true,
            fallbackReason: String? = nil
        ) {
            let normalized = Self.normalizePath(fullPath)
            self.fullPath = normalized
            if let displayName, !displayName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                self.displayName = displayName
            } else {
                self.displayName = Self.deriveDisplayName(from: normalized)
            }
            self.isWritable = isWritable
            self.fallbackReason = fallbackReason
        }

        /// 传 `nil`（取消选择）或空串时保留原路径不变。
        mutating func applyPickedDirectory(_ newPath: String?) {
            guard let raw = newPath?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty else {
                return
            }
            let normalized = Self.normalizePath(raw)
            fullPath = normalized
            displayName = Self.deriveDisplayName(from: normalized)
        }

        private static func normalizePath(_ path: String) -> String {
            var trimmed = path.trimmingCharacters(in: .whitespacesAndNewlines)
            while trimmed.count > 1 && trimmed.hasSuffix("/") {
                trimmed.removeLast()
            }
            return trimmed
        }

        private static func deriveDisplayName(from path: String) -> String {
            let last = (path as NSString).lastPathComponent
            return last.isEmpty ? path : last
        }
    }

    // MARK: - F04-F08 并行任务队列、稳定身份绑定与跨主机防串台

    enum TransferDirection: String, Equatable, Sendable {
        case sending
        case receiving
    }

    enum TransferPhase: String, Equatable, Sendable {
        case preparing
        case running
        case paused
        case verifying
        case completed
        case failed
        case cancelled
    }

    enum TransferFailureKind: String, Equatable, Sendable {
        case insufficientSpace
        case disconnected
        case checksumMismatch
        case cancelled
        case collisionProtected
        case unknown
    }

    struct TransferTaskItem: Identifiable, Equatable, Sendable {
        let id: String
        var transferId: String { id }
        let peerHostId: String
        let hostGeneration: UInt64
        let direction: TransferDirection
        let phase: TransferPhase
        let percent: Int
        let bytesDone: UInt64
        let totalBytes: UInt64
        let filesDone: Int
        let totalFiles: Int
        let bytesPerSecond: Double
        let etaSeconds: Int?
        let headline: String
        let destinationPath: String
        let firstCompletedPath: String?
        let isDropFallbackToDefault: Bool
        let failureKind: TransferFailureKind?
        let errorMessage: String?

        init(
            transferId: String,
            peerHostId: String,
            hostGeneration: UInt64,
            direction: TransferDirection,
            phase: TransferPhase,
            percent: Int,
            bytesDone: UInt64,
            totalBytes: UInt64,
            filesDone: Int = 0,
            totalFiles: Int = 1,
            bytesPerSecond: Double = 0,
            etaSeconds: Int? = nil,
            headline: String,
            destinationPath: String = "",
            firstCompletedPath: String? = nil,
            isDropFallbackToDefault: Bool = false,
            failureKind: TransferFailureKind? = nil,
            errorMessage: String? = nil
        ) {
            self.id = transferId
            self.peerHostId = peerHostId
            self.hostGeneration = hostGeneration
            self.direction = direction
            self.phase = phase
            self.percent = min(max(percent, 0), 100)
            self.bytesDone = bytesDone
            self.totalBytes = totalBytes
            self.filesDone = max(0, filesDone)
            self.totalFiles = max(0, totalFiles)
            self.bytesPerSecond = bytesPerSecond.isFinite ? max(0, bytesPerSecond) : 0
            self.etaSeconds = etaSeconds
            self.headline = headline
            self.destinationPath = destinationPath
            self.firstCompletedPath = firstCompletedPath
            self.isDropFallbackToDefault = isDropFallbackToDefault
            self.failureKind = failureKind
            self.errorMessage = errorMessage
        }

        var canPause: Bool {
            phase == .running
        }

        var canResume: Bool {
            phase == .paused
        }

        var canCancel: Bool {
            phase == .preparing || phase == .running || phase == .paused || phase == .verifying
        }

        /// 100% 字节不等于校验通过，必须 `.completed` 且存在有效路径才开放定位。
        var canRevealResult: Bool {
            let hasCompletedPath = firstCompletedPath?.isEmpty == false
            return phase == .completed && (hasCompletedPath || !destinationPath.isEmpty)
        }

        var revealActionLabel: String {
            direction == .receiving ? "在访达中显示" : "查看源文件"
        }

        var canDismiss: Bool {
            phase == .completed || phase == .failed || phase == .cancelled
        }

        var phaseLabel: String {
            switch phase {
            case .preparing: return "计算中"
            case .running: return "传输中"
            case .paused: return "已暂停"
            case .verifying: return "校验落盘中"
            case .completed: return "已校验落盘"
            case .failed: return "传输失败"
            case .cancelled: return "已取消"
            }
        }
    }

    /// 核心主机切换防串台不变式：阻止旧主机任务控制指令发给新主机。
    struct TransferActionGuard: Equatable, Sendable {
        enum ActionKind: Equatable, Sendable {
            case pause
            case resume
            case cancel
            case dismiss
            case reveal
        }

        enum ValidationResult: Equatable, Sendable {
            case allowed(taskId: String)
            case rejectedHostChanged
            case rejectedTaskMissing
            case rejectedPhaseNotAllowed
        }

        private(set) var currentPeerHostId: String?
        private(set) var hostGeneration: UInt64

        init(currentPeerHostId: String? = nil, hostGeneration: UInt64 = 0) {
            self.currentPeerHostId = currentPeerHostId
            self.hostGeneration = hostGeneration
        }

        mutating func onActivePeerChanged(newHostId: String?) {
            guard newHostId != currentPeerHostId else { return }
            hostGeneration &+= 1
            currentPeerHostId = newHostId
        }

        func validate(
            action: ActionKind,
            taskId: String,
            expectedPeerHostId: String,
            expectedGeneration: UInt64,
            in tasks: [TransferTaskItem]
        ) -> ValidationResult {
            switch action {
            case .reveal, .dismiss:
                guard let task = tasks.first(where: { $0.id == taskId }) else {
                    return .rejectedTaskMissing
                }
                let allowed = (action == .reveal) ? task.canRevealResult : task.canDismiss
                return allowed ? .allowed(taskId: task.id) : .rejectedPhaseNotAllowed

            case .pause, .resume, .cancel:
                guard expectedGeneration == hostGeneration,
                      expectedPeerHostId == currentPeerHostId else {
                    return .rejectedHostChanged
                }
                guard let task = tasks.first(where: { $0.id == taskId }) else {
                    return .rejectedTaskMissing
                }
                guard task.peerHostId == currentPeerHostId,
                      task.hostGeneration == hostGeneration else {
                    return .rejectedHostChanged
                }
                let allowed: Bool
                switch action {
                case .pause: allowed = task.canPause
                case .resume: allowed = task.canResume
                case .cancel: allowed = task.canCancel
                case .reveal, .dismiss: allowed = false
                }
                return allowed ? .allowed(taskId: task.id) : .rejectedPhaseNotAllowed
            }
        }
    }

    struct TransferQueueSummary: Equatable, Sendable {
        enum OverallBannerState: Equatable, Sendable {
            case empty
            case active(running: Int, paused: Int)
            case pausedOnly(paused: Int)
            case finished(completed: Int, failed: Int)
        }

        let tasks: [TransferTaskItem]

        init(tasks: [TransferTaskItem]) {
            self.tasks = tasks
        }

        var preparingCount: Int {
            tasks.filter { $0.phase == .preparing }.count
        }

        var runningCount: Int {
            tasks.filter { $0.phase == .running }.count
        }

        var pausedCount: Int {
            tasks.filter { $0.phase == .paused }.count
        }

        var verifyingCount: Int {
            tasks.filter { $0.phase == .verifying }.count
        }

        var completedCount: Int {
            tasks.filter { $0.phase == .completed }.count
        }

        var failedCount: Int {
            tasks.filter { $0.phase == .failed }.count
        }

        var cancelledCount: Int {
            tasks.filter { $0.phase == .cancelled }.count
        }

        var overallBannerState: OverallBannerState {
            guard !tasks.isEmpty else { return .empty }
            let inFlight = preparingCount + runningCount + verifyingCount
            if inFlight > 0 {
                return .active(running: inFlight, paused: pausedCount)
            }
            if pausedCount > 0 {
                return .pausedOnly(paused: pausedCount)
            }
            return .finished(completed: completedCount, failed: failedCount)
        }

        func capsuleVisibleTasks(maxRows: Int = 3) -> [TransferTaskItem] {
            let safeMax = max(0, maxRows)
            return Array(tasks.prefix(safeMax))
        }

        func capsuleOverflowCount(maxRows: Int = 3) -> Int {
            let safeMax = max(0, maxRows)
            return max(0, tasks.count - safeMax)
        }

        /// 关闭浮窗绝不停止后台传输任务。
        static func onCapsuleClosed() -> Bool {
            false
        }
    }
}
