import CoreGraphics
import Foundation

// MARK: - 异机分屏自动软断开与重连纯决策状态机（零 AppKit/Timer 依赖，100% 可单元测试）

enum OffHostClassification: Equatable, Sendable {
    case onLocalHost(localPort: Int)
    case onOtherHost(localPort: Int, remoteSource: Int)
    case unknown
}

enum OffHostReconnectReason: Equatable, Sendable {
    case returnedToLocalHost
    case featureDisabled
    case offlineSafetyTimeout
    case monitorRemovedOrUnbound
    case lostLocalPortAttribution
    case topologyRebuildRequested
}

enum OffHostDisconnectAction: Equatable, Sendable {
    case reconnect(monitorId: UUID, displayId: CGDirectDisplayID, reason: OffHostReconnectReason)
    case disconnect(monitorId: UUID, displayId: CGDirectDisplayID, localPort: Int, remoteSource: Int)
}

struct OffHostMonitorSnapshot: Equatable, Sendable {
    let monitorId: UUID
    let linkedDisplayId: CGDirectDisplayID?
    let isOnline: Bool
    let currentSource: Int?
    let switchingTargetSource: Int?
    let lockedLocalPort: Int?
    let pinnedLocalPort: Int?
    let peerConfirmedActiveOnPeer: Bool
    let isPhysicalTopologyActiveOnLocal: Bool
    let isLinkedDisplayPhysicallyActive: Bool

    init(
        monitorId: UUID,
        linkedDisplayId: CGDirectDisplayID?,
        isOnline: Bool,
        currentSource: Int?,
        switchingTargetSource: Int? = nil,
        lockedLocalPort: Int?,
        pinnedLocalPort: Int? = nil,
        peerConfirmedActiveOnPeer: Bool = false,
        isPhysicalTopologyActiveOnLocal: Bool = false,
        isLinkedDisplayPhysicallyActive: Bool = false
    ) {
        self.monitorId = monitorId
        self.linkedDisplayId = linkedDisplayId
        self.isOnline = isOnline
        self.currentSource = currentSource
        self.switchingTargetSource = switchingTargetSource
        self.lockedLocalPort = lockedLocalPort
        self.pinnedLocalPort = pinnedLocalPort
        self.peerConfirmedActiveOnPeer = peerConfirmedActiveOnPeer
        self.isPhysicalTopologyActiveOnLocal = isPhysicalTopologyActiveOnLocal
        self.isLinkedDisplayPhysicallyActive = isLinkedDisplayPhysicallyActive
    }
}

struct OffHostDisconnectInput: Equatable {
    let featureEnabled: Bool
    let isTopologyRebuildBusy: Bool
    let currentDisplays: [SystemDisplayInfo]
    let monitors: [OffHostMonitorSnapshot]

    init(
        featureEnabled: Bool = true,
        isTopologyRebuildBusy: Bool = false,
        currentDisplays: [SystemDisplayInfo],
        monitors: [OffHostMonitorSnapshot]
    ) {
        self.featureEnabled = featureEnabled
        self.isTopologyRebuildBusy = isTopologyRebuildBusy
        self.currentDisplays = currentDisplays
        self.monitors = monitors
    }
}

struct OffHostDisconnectState: Equatable, Sendable {
    struct AutoDisconnectedRecord: Equatable, Sendable {
        let displayId: CGDirectDisplayID
        let localPort: Int
        let disconnectedAt: TimeInterval
    }

    struct PendingOffHostWindow: Equatable, Sendable {
        let source: Int
        let since: TimeInterval
    }

    struct PeerReturnToLocalGrace: Equatable, Sendable {
        let expectedLocalPort: Int?
        let staleSourceAtReturn: Int?
        let deadline: TimeInterval
    }

    private(set) var autoDisconnectedByMonitorId: [UUID: AutoDisconnectedRecord] = [:]
    private(set) var pendingOffHostByMonitorId: [UUID: PendingOffHostWindow] = [:]
    private(set) var offlineSinceByMonitorId: [UUID: TimeInterval] = [:]
    private(set) var manualStayOnSourceByMonitorId: [UUID: Int] = [:]
    private(set) var peerReturnToLocalByMonitorId: [UUID: PeerReturnToLocalGrace] = [:]

    init() {}

    var autoDisconnectedMonitorIds: Set<UUID> {
        Set(autoDisconnectedByMonitorId.keys)
    }

    func isAutoDisconnected(_ monitorId: UUID) -> Bool {
        autoDisconnectedByMonitorId[monitorId] != nil
    }

    func pinnedLocalPort(for monitorId: UUID) -> Int? {
        autoDisconnectedByMonitorId[monitorId]?.localPort
    }

    func autoDisconnectedRecord(for monitorId: UUID) -> AutoDisconnectedRecord? {
        autoDisconnectedByMonitorId[monitorId]
    }

    /// 用户在「屏幕开关」中手动开启某台显示器：
    /// - 若该屏此前由异机保护自动软断开，立即移出 `autoDisconnectedByMonitorId`；
    /// - 若当前信号源仍处于对端主机，记录 `manualStayOnSourceByMonitorId[monitorId] = effectiveSource`，
    ///   在信号源再次变化前尊重用户手动保持连接的选择。
    mutating func noteUserManualEnable(
        monitorId: UUID,
        effectiveSource: Int?,
        effectiveLocalPort: Int?
    ) {
        autoDisconnectedByMonitorId.removeValue(forKey: monitorId)
        pendingOffHostByMonitorId.removeValue(forKey: monitorId)
        offlineSinceByMonitorId.removeValue(forKey: monitorId)

        if let src = effectiveSource, OffHostDisconnectPolicy.validPhysicalSources.contains(src) {
            if let localPort = effectiveLocalPort,
               OffHostDisconnectPolicy.validPhysicalSources.contains(localPort),
               src == localPort {
                manualStayOnSourceByMonitorId.removeValue(forKey: monitorId)
            } else {
                manualStayOnSourceByMonitorId[monitorId] = src
            }
        }
    }

    /// 按物理屏幕 ID 处理手动开启（兜底未映射但存在历史自动断开记录的场景）
    mutating func noteUserManualEnableByDisplayId(_ displayId: CGDirectDisplayID) {
        let matchingIds = autoDisconnectedByMonitorId
            .filter { $0.value.displayId == displayId }
            .map(\.key)
        for monitorId in matchingIds {
            autoDisconnectedByMonitorId.removeValue(forKey: monitorId)
            pendingOffHostByMonitorId.removeValue(forKey: monitorId)
            offlineSinceByMonitorId.removeValue(forKey: monitorId)
        }
    }

    /// 用户在「屏幕开关」中手动关闭某台显示器：
    /// 取消待决防抖且不记入 `autoDisconnectedByMonitorId`，确保切源时绝不违背用户意愿自动打开。
    mutating func noteUserManualDisable(monitorId: UUID) {
        autoDisconnectedByMonitorId.removeValue(forKey: monitorId)
        pendingOffHostByMonitorId.removeValue(forKey: monitorId)
        offlineSinceByMonitorId.removeValue(forKey: monitorId)
        peerReturnToLocalByMonitorId.removeValue(forKey: monitorId)
    }

    /// 记录对端通过 `0x11` 发起将共享屏切回本机的短期宽限窗口，
    /// 用于消除本机 BLE/ADB 同步 `currentSource` 滞后期间的误判与误断开。
    mutating func notePeerInitiatedReturnToLocal(
        monitorId: UUID,
        expectedLocalPort: Int?,
        staleSourceAtReturn: Int?,
        now: TimeInterval,
        ttl: TimeInterval = OffHostDisconnectPolicy.peerReturnToLocalGraceSeconds
    ) {
        peerReturnToLocalByMonitorId[monitorId] = PeerReturnToLocalGrace(
            expectedLocalPort: expectedLocalPort,
            staleSourceAtReturn: staleSourceAtReturn,
            deadline: now + max(0.1, ttl)
        )
        pendingOffHostByMonitorId.removeValue(forKey: monitorId)
    }

    mutating func clearPeerInitiatedReturnToLocal(monitorId: UUID) {
        peerReturnToLocalByMonitorId.removeValue(forKey: monitorId)
    }

    func hasActivePeerReturnToLocalGrace(
        for monitor: OffHostMonitorSnapshot,
        effectiveLocalPort: Int?,
        now: TimeInterval
    ) -> Bool {
        guard let grace = peerReturnToLocalByMonitorId[monitor.monitorId],
              now < grace.deadline else {
            return false
        }
        let targetLocalPort: Int? = {
            if let effectiveLocalPort,
               OffHostDisconnectPolicy.validPhysicalSources.contains(effectiveLocalPort) {
                return effectiveLocalPort
            }
            if let expectedLocalPort = grace.expectedLocalPort,
               OffHostDisconnectPolicy.validPhysicalSources.contains(expectedLocalPort) {
                return expectedLocalPort
            }
            return nil
        }()
        if let target = monitor.switchingTargetSource,
           OffHostDisconnectPolicy.validPhysicalSources.contains(target),
           target != targetLocalPort {
            return false
        }
        if let current = monitor.currentSource,
           OffHostDisconnectPolicy.validPhysicalSources.contains(current) {
            if current == targetLocalPort {
                return false
            }
            if let staleSource = grace.staleSourceAtReturn {
                return current == staleSource
            }
            return true
        }
        return true
    }

    mutating func reconcilePeerReturnGrace(
        for monitor: OffHostMonitorSnapshot,
        effectiveLocalPort: Int?,
        now: TimeInterval
    ) {
        guard peerReturnToLocalByMonitorId[monitor.monitorId] != nil else { return }
        if !hasActivePeerReturnToLocalGrace(for: monitor, effectiveLocalPort: effectiveLocalPort, now: now) {
            peerReturnToLocalByMonitorId.removeValue(forKey: monitor.monitorId)
        }
    }

    fileprivate mutating func setAutoDisconnected(_ record: AutoDisconnectedRecord?, for monitorId: UUID) {
        if let record {
            autoDisconnectedByMonitorId[monitorId] = record
        } else {
            autoDisconnectedByMonitorId.removeValue(forKey: monitorId)
        }
    }

    fileprivate mutating func setPendingOffHost(_ window: PendingOffHostWindow?, for monitorId: UUID) {
        if let window {
            pendingOffHostByMonitorId[monitorId] = window
        } else {
            pendingOffHostByMonitorId.removeValue(forKey: monitorId)
        }
    }

    fileprivate mutating func setOfflineSince(_ timestamp: TimeInterval?, for monitorId: UUID) {
        if let timestamp {
            offlineSinceByMonitorId[monitorId] = timestamp
        } else {
            offlineSinceByMonitorId.removeValue(forKey: monitorId)
        }
    }

    fileprivate mutating func setManualStayOnSource(_ source: Int?, for monitorId: UUID) {
        if let source {
            manualStayOnSourceByMonitorId[monitorId] = source
        } else {
            manualStayOnSourceByMonitorId.removeValue(forKey: monitorId)
        }
    }

    fileprivate mutating func setPeerReturnToLocal(_ grace: PeerReturnToLocalGrace?, for monitorId: UUID) {
        if let grace {
            peerReturnToLocalByMonitorId[monitorId] = grace
        } else {
            peerReturnToLocalByMonitorId.removeValue(forKey: monitorId)
        }
    }

    fileprivate mutating func resetTransientTimers() {
        pendingOffHostByMonitorId.removeAll()
        offlineSinceByMonitorId.removeAll()
        manualStayOnSourceByMonitorId.removeAll()
        peerReturnToLocalByMonitorId.removeAll()
    }
}

struct OffHostDisconnectEvaluation: Equatable {
    let actions: [OffHostDisconnectAction]
    let nextWakeupDelay: TimeInterval?
}

enum OffHostDisconnectPolicy {
    static let validPhysicalSources: Set<Int> = [23, 24, 29, 30]
    static let disconnectDebounceSeconds: TimeInterval = 0.9
    static let offlineSafetyReconnectSeconds: TimeInterval = 15.0
    static let reconnectRetryIntervalSeconds: TimeInterval = 0.25
    static let externalActiveGraceSeconds: TimeInterval = 1.5
    static let peerReturnToLocalGraceSeconds: TimeInterval = 4.0

    static func effectiveLocalPort(
        for monitor: OffHostMonitorSnapshot,
        in state: OffHostDisconnectState
    ) -> Int? {
        if let locked = monitor.lockedLocalPort, validPhysicalSources.contains(locked) {
            return locked
        }
        if let pinned = monitor.pinnedLocalPort, validPhysicalSources.contains(pinned) {
            return pinned
        }
        if let statePinned = state.autoDisconnectedRecord(for: monitor.monitorId)?.localPort,
           validPhysicalSources.contains(statePinned) {
            return statePinned
        }
        return nil
    }

    static func effectiveSource(for monitor: OffHostMonitorSnapshot) -> Int? {
        monitor.switchingTargetSource ?? monitor.currentSource
    }

    /// 判断显示器当前是否真实显示在对端主机上（不可见于本机）：
    /// - 在线且有效信号源与本机端口不同；或
    /// - 控制通道暂离线但在线 PeerLink 明确确认对端正在活跃使用该智能屏（避免把离线保活屏误报为本机活跃屏）。
    static func isVisiblyOnOtherHost(
        for monitor: OffHostMonitorSnapshot,
        in state: OffHostDisconnectState,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> Bool {
        let localPort = effectiveLocalPort(for: monitor, in: state)
        if state.hasActivePeerReturnToLocalGrace(for: monitor, effectiveLocalPort: localPort, now: now) {
            return false
        }
        if !monitor.isOnline {
            return monitor.peerConfirmedActiveOnPeer
        }
        guard let localPort,
              validPhysicalSources.contains(localPort),
              let source = effectiveSource(for: monitor),
              validPhysicalSources.contains(source) else {
            return false
        }
        return source != localPort
    }

    /// 评估异机分屏自动软断开与立即重连策略：
    /// 1. 始终先规划并执行 Reconnect（0ms 零延迟），再规划 Disconnect（900ms 防抖）；
    /// 2. 严格要求已知 `effectiveLocalPort`（未知端口归属时绝不软断开）；
    /// 3. 双重防无头护栏：`DisplayPowerPolicy.canDisable` 为 `true` 且至少有 1 台其他活跃物理屏未处于 `onOtherHost`；
    /// 4. 控制通道连续离线满 15 秒时自动恢复已软断开屏幕，杜绝断连失联锁死。
    static func evaluate(
        _ input: OffHostDisconnectInput,
        state: inout OffHostDisconnectState,
        now: TimeInterval,
        performSetDisplayEnabled: (CGDirectDisplayID, Bool, [SystemDisplayInfo]) -> Bool = { _, _, _ in true }
    ) -> OffHostDisconnectEvaluation {
        // 手动拓扑重建期间静默冻结，待拓扑重建结束后立刻复评
        if input.isTopologyRebuildBusy {
            return OffHostDisconnectEvaluation(actions: [], nextWakeupDelay: nil)
        }

        var workingDisplays = input.currentDisplays
        var actions: [OffHostDisconnectAction] = []
        var nextDelay: TimeInterval?

        func scheduleMinDelay(_ candidate: TimeInterval) {
            let clamped = max(0.01, candidate)
            if let current = nextDelay {
                nextDelay = min(current, clamped)
            } else {
                nextDelay = clamped
            }
        }

        func executeReconnect(
            monitorId: UUID,
            record: OffHostDisconnectState.AutoDisconnectedRecord,
            reason: OffHostReconnectReason
        ) {
            let alreadyActive = workingDisplays.first(where: { $0.id == record.displayId })?.isActive == true
            if alreadyActive && (now - record.disconnectedAt) >= externalActiveGraceSeconds {
                state.setAutoDisconnected(nil, for: monitorId)
                state.setOfflineSince(nil, for: monitorId)
                return
            }
            if performSetDisplayEnabled(record.displayId, true, workingDisplays) {
                actions.append(.reconnect(monitorId: monitorId, displayId: record.displayId, reason: reason))
                state.setAutoDisconnected(nil, for: monitorId)
                state.setOfflineSince(nil, for: monitorId)
            } else {
                scheduleMinDelay(reconnectRetryIntervalSeconds)
            }
        }

        // 功能开关关闭：立即恢复所有由异机保护软断开的屏幕（绝不触碰用户手动关闭的屏幕）
        if !input.featureEnabled {
            state.resetTransientTimers()
            let orderedRecords = state.autoDisconnectedByMonitorId.sorted {
                if $0.value.displayId != $1.value.displayId {
                    return $0.value.displayId < $1.value.displayId
                }
                return $0.key.uuidString < $1.key.uuidString
            }
            for (monitorId, record) in orderedRecords {
                executeReconnect(monitorId: monitorId, record: record, reason: .featureDisabled)
            }
            return OffHostDisconnectEvaluation(actions: actions, nextWakeupDelay: nextDelay)
        }

        let monitorById = Dictionary(
            input.monitors.map { ($0.monitorId, $0) },
            uniquingKeysWith: { first, _ in first }
        )
        let activeMonitorIds = Set(monitorById.keys)

        // 清理已移除控制器的瞬态计时器
        for staleId in Set(state.pendingOffHostByMonitorId.keys).subtracting(activeMonitorIds) {
            state.setPendingOffHost(nil, for: staleId)
        }
        for staleId in Set(state.offlineSinceByMonitorId.keys).subtracting(activeMonitorIds) {
            state.setOfflineSince(nil, for: staleId)
        }
        for staleId in Set(state.manualStayOnSourceByMonitorId.keys).subtracting(activeMonitorIds) {
            state.setManualStayOnSource(nil, for: staleId)
        }
        for staleId in Set(state.peerReturnToLocalByMonitorId.keys).subtracting(activeMonitorIds) {
            state.setPeerReturnToLocal(nil, for: staleId)
        }

        // MARK: Phase 1 — Reconnect 优先（0ms 立即恢复）+ 归属分类

        // 1a. 已移除档案或物理屏幕绑定已变更的自动断开条目：立即恢复原 DisplayID
        let existingAutoRecords = state.autoDisconnectedByMonitorId.sorted {
            if $0.value.displayId != $1.value.displayId {
                return $0.value.displayId < $1.value.displayId
            }
            return $0.key.uuidString < $1.key.uuidString
        }
        for (monitorId, record) in existingAutoRecords {
            guard let monitor = monitorById[monitorId],
                  monitor.linkedDisplayId == record.displayId else {
                state.setPendingOffHost(nil, for: monitorId)
                state.setManualStayOnSource(nil, for: monitorId)
                executeReconnect(monitorId: monitorId, record: record, reason: .monitorRemovedOrUnbound)
                continue
            }

            // 若在保护宽限期之后外部已将该屏幕重新点亮，清理自动断开标记
            if workingDisplays.first(where: { $0.id == record.displayId })?.isActive == true,
               (now - record.disconnectedAt) >= externalActiveGraceSeconds {
                state.setAutoDisconnected(nil, for: monitorId)
                state.setOfflineSince(nil, for: monitorId)
            }
        }

        // 1b. 遍历当前所有显示器，优先处理切回本机与归属分类，并暂存离线已软断开条目待全量归属就绪后复核逃生舱
        var classificationByDisplayId: [CGDirectDisplayID: OffHostClassification] = [:]
        var onOtherHostDisplayIds: Set<CGDirectDisplayID> = []
        var offlineAutoDisconnectedMonitors: [(monitor: OffHostMonitorSnapshot, record: OffHostDisconnectState.AutoDisconnectedRecord)] = []

        for monitor in input.monitors {
            let monitorId = monitor.monitorId
            let localPort = effectiveLocalPort(for: monitor, in: state)
            let src = effectiveSource(for: monitor)
            state.reconcilePeerReturnGrace(for: monitor, effectiveLocalPort: localPort, now: now)
            let hasPeerReturnGrace = state.hasActivePeerReturnToLocalGrace(
                for: monitor,
                effectiveLocalPort: localPort,
                now: now
            )

            // 维护手动保持开启覆盖：当有效输入源离开覆盖时的信号源（或回到本机端口）时自动解除覆盖
            if let manualSource = state.manualStayOnSourceByMonitorId[monitorId] {
                if let src, validPhysicalSources.contains(src), src != manualSource {
                    state.setManualStayOnSource(nil, for: monitorId)
                } else if let localPort, let src, src == localPort {
                    state.setManualStayOnSource(nil, for: monitorId)
                }
            }

            guard monitor.isOnline else {
                // 离线态：绝不发起新的软断开；若已处于自动软断开，记录 offlineSince 并在归属统计完毕后评估 15s 离线逃生舱
                state.setPendingOffHost(nil, for: monitorId)
                if let record = state.autoDisconnectedRecord(for: monitorId) {
                    let offlineSince = state.offlineSinceByMonitorId[monitorId] ?? now
                    state.setOfflineSince(offlineSince, for: monitorId)
                    offlineAutoDisconnectedMonitors.append((monitor: monitor, record: record))
                } else {
                    state.setOfflineSince(nil, for: monitorId)
                }
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .unknown
                    if monitor.peerConfirmedActiveOnPeer && !hasPeerReturnGrace {
                        onOtherHostDisplayIds.insert(displayId)
                    }
                }
                if hasPeerReturnGrace, let grace = state.peerReturnToLocalByMonitorId[monitorId] {
                    scheduleMinDelay(grace.deadline - now)
                }
                continue
            }

            // 在线态：清除离线计时
            state.setOfflineSince(nil, for: monitorId)

            guard let localPort else {
                // 未锁定本机端口：严格 fail-open，绝不软断开；若曾处于自动断开则立即恢复
                state.setPendingOffHost(nil, for: monitorId)
                if let record = state.autoDisconnectedRecord(for: monitorId) {
                    executeReconnect(monitorId: monitorId, record: record, reason: .lostLocalPortAttribution)
                }
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .unknown
                }
                if hasPeerReturnGrace, let grace = state.peerReturnToLocalByMonitorId[monitorId] {
                    scheduleMinDelay(grace.deadline - now)
                }
                continue
            }

            if hasPeerReturnGrace {
                state.setPendingOffHost(nil, for: monitorId)
                state.setManualStayOnSource(nil, for: monitorId)
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .onLocalHost(localPort: localPort)
                }
                if let record = state.autoDisconnectedRecord(for: monitorId) {
                    executeReconnect(monitorId: monitorId, record: record, reason: .returnedToLocalHost)
                }
                if let grace = state.peerReturnToLocalByMonitorId[monitorId] {
                    scheduleMinDelay(grace.deadline - now)
                }
                continue
            }

            guard let src, validPhysicalSources.contains(src) else {
                state.setPendingOffHost(nil, for: monitorId)
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .unknown
                }
                continue
            }

            if src == localPort {
                state.setPendingOffHost(nil, for: monitorId)
                state.setManualStayOnSource(nil, for: monitorId)
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .onLocalHost(localPort: localPort)
                }
                if let record = state.autoDisconnectedRecord(for: monitorId) {
                    executeReconnect(monitorId: monitorId, record: record, reason: .returnedToLocalHost)
                }
            } else {
                if let displayId = monitor.linkedDisplayId {
                    classificationByDisplayId[displayId] = .onOtherHost(localPort: localPort, remoteSource: src)
                    onOtherHostDisplayIds.insert(displayId)
                }
            }
        }

        // 1c. 评估离线已自动软断开条目的 15s 离线逃生舱：
        // 若在线 PeerLink 明确佐证对端仍在使用该智能屏，且本机至少另有 1 块未处于 onOtherHost 的活跃物理屏，
        // 则暂缓 .offlineSafetyTimeout 且不调度空转唤醒定时器；一旦对端释放/断连或本机无其他活跃屏，立即按原策略恢复。
        for item in offlineAutoDisconnectedMonitors {
            let monitor = item.monitor
            let record = item.record
            let monitorId = monitor.monitorId
            let offlineSince = state.offlineSinceByMonitorId[monitorId] ?? now
            let hasOtherLocalVisiblePhysicalDisplay = workingDisplays.contains { other in
                other.id != record.displayId
                    && other.isActive
                    && other.isPhysical
                    && !onOtherHostDisplayIds.contains(other.id)
            }
            if monitor.peerConfirmedActiveOnPeer && hasOtherLocalVisiblePhysicalDisplay {
                continue
            }
            let offlineElapsed = max(0, now - offlineSince)
            if offlineElapsed + 1e-9 >= offlineSafetyReconnectSeconds {
                executeReconnect(monitorId: monitorId, record: record, reason: .offlineSafetyTimeout)
            } else {
                scheduleMinDelay(offlineSafetyReconnectSeconds - offlineElapsed)
            }
        }

        // MARK: Phase 2 — Disconnect 规划（900ms 防抖 + 双重防无头护栏）

        for monitor in input.monitors {
            let monitorId = monitor.monitorId
            guard state.autoDisconnectedRecord(for: monitorId) == nil else {
                state.setPendingOffHost(nil, for: monitorId)
                continue
            }
            guard let displayId = monitor.linkedDisplayId,
                  let display = workingDisplays.first(where: { $0.id == displayId }),
                  display.isActive else {
                state.setPendingOffHost(nil, for: monitorId)
                continue
            }
            guard case .onOtherHost(let localPort, let remoteSource) = classificationByDisplayId[displayId] else {
                state.setPendingOffHost(nil, for: monitorId)
                continue
            }

            // 尊重用户在异机状态下手动打开屏幕开关的覆盖选择（直到输入源再次变化）
            if state.manualStayOnSourceByMonitorId[monitorId] == remoteSource {
                state.setPendingOffHost(nil, for: monitorId)
                continue
            }

            let window: OffHostDisconnectState.PendingOffHostWindow
            if let existing = state.pendingOffHostByMonitorId[monitorId], existing.source == remoteSource {
                window = existing
            } else {
                window = .init(source: remoteSource, since: now)
                state.setPendingOffHost(window, for: monitorId)
            }

            let elapsed = max(0, now - window.since)
            if elapsed + 1e-9 < disconnectDebounceSeconds {
                scheduleMinDelay(disconnectDebounceSeconds - elapsed)
                continue
            }

            // 防无头护栏 1：系统内必须至少存在 1 台其他活跃物理屏
            guard DisplayPowerPolicy.canDisable(displayId: displayId, among: workingDisplays) else {
                continue
            }

            // 防无头护栏 2：至少存在 1 台其他活跃物理屏未切走至对端主机（例如内置屏、普通外接屏或仍在本机端口的另一台智能屏）
            let hasOtherLocalVisiblePhysicalDisplay = workingDisplays.contains { other in
                other.id != displayId
                    && other.isActive
                    && other.isPhysical
                    && !onOtherHostDisplayIds.contains(other.id)
            }
            guard hasOtherLocalVisiblePhysicalDisplay else {
                continue
            }

            if performSetDisplayEnabled(displayId, false, workingDisplays) {
                actions.append(.disconnect(
                    monitorId: monitorId,
                    displayId: displayId,
                    localPort: localPort,
                    remoteSource: remoteSource
                ))
                state.setPendingOffHost(nil, for: monitorId)
                state.setAutoDisconnected(
                    .init(displayId: displayId, localPort: localPort, disconnectedAt: now),
                    for: monitorId
                )
                workingDisplays = markingDisplayInactive(displayId, in: workingDisplays)
            }
        }

        return OffHostDisconnectEvaluation(actions: actions, nextWakeupDelay: nextDelay)
    }

    /// 手动拓扑重建前主动恢复全部由异机保护软断开的屏幕，避免会话级软禁用阻塞 WindowServer HPD 重握手
    static func reconnectAllForTopologyRebuild(
        currentDisplays: [SystemDisplayInfo],
        state: inout OffHostDisconnectState,
        performSetDisplayEnabled: (CGDirectDisplayID, Bool, [SystemDisplayInfo]) -> Bool = { _, _, _ in true }
    ) -> [OffHostDisconnectAction] {
        state.pendingOffHostByMonitorId.forEach { state.setPendingOffHost(nil, for: $0.key) }
        let orderedRecords = state.autoDisconnectedByMonitorId.sorted {
            if $0.value.displayId != $1.value.displayId {
                return $0.value.displayId < $1.value.displayId
            }
            return $0.key.uuidString < $1.key.uuidString
        }
        var actions: [OffHostDisconnectAction] = []
        for (monitorId, record) in orderedRecords {
            if performSetDisplayEnabled(record.displayId, true, currentDisplays) {
                actions.append(.reconnect(monitorId: monitorId, displayId: record.displayId, reason: .topologyRebuildRequested))
                state.setAutoDisconnected(nil, for: monitorId)
                state.setOfflineSince(nil, for: monitorId)
            }
        }
        return actions
    }

    private static func markingDisplayInactive(
        _ displayId: CGDirectDisplayID,
        in displays: [SystemDisplayInfo]
    ) -> [SystemDisplayInfo] {
        displays.map { d in
            guard d.id == displayId else { return d }
            return SystemDisplayInfo(
                id: d.id,
                name: d.name,
                isBuiltin: d.isBuiltin,
                isActive: false,
                isOnline: d.isOnline,
                isMain: false,
                width: 0,
                height: 0,
                rotationDegrees: d.rotationDegrees,
                refreshRateHz: d.refreshRateHz,
                bounds: d.bounds,
                isVirtual: d.isVirtual,
                isAirPlay: d.isAirPlay,
                vendorId: d.vendorId,
                modelId: d.modelId,
                displayUUID: d.displayUUID,
                transportFamily: d.transportFamily,
                isConfirmedDpDownstream: d.isConfirmedDpDownstream
            )
        }
    }
}
