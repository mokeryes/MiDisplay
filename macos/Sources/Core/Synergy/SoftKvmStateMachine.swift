import Carbon.HIToolbox
import CoreGraphics
import Darwin
import Foundation
import IOKit

// MARK: - Soft KVM Wire Contract v1 常量与消息载荷（0x30..0x34）

enum SoftKvmWireConstants {
    /// 自注入事件魔数（"MIDS"）：捕获钩子必须忽略带此标记的事件，防止自反馈死循环
    static let selfInjectedMagicTag: Int64 = 0x4D494453

    /// Crossed 态心跳保活间隔（ms）
    static let keepaliveIntervalMs: Int64 = 100
    /// 受控端防粘键看门狗超时（ms，15x 保活间隔以容忍 Wi-Fi 抖动与系统瞬时调度）
    static let watchdogTimeoutMs: Int64 = 1500
    /// 受控态正常退出后忽略在途旧 0x32 尾包的静默宽限窗口（ms）；超出后若仍收到孤儿 0x32 帧则回发 emergency_reclaim 自愈解锁对端
    static let orphanReclaimGraceMs: Int64 = 300
    /// 高回报率鼠标相对位移合并窗口（ms；4.0ms = 250Hz，完美覆盖 120/160Hz 显示器并降低并发滚轮时的 TCP 小包冲击）
    static let mouseCoalesceWindowMs: Double = 4.0
    /// 高频平滑滚轮/触控板滚动合并窗口（ms，约 60Hz 帧率，防止高频微包冲刷对端应用平滑滚动队列）
    static let wheelCoalesceWindowMs: Double = 16.0
    /// 离散物理滚轮单帧最大等效刻度上限（抑制 macOS IOHID 连续快速拨轮时的指数加速暴增导致对端积压慢滑）
    static let maxDiscreteWheelNotchesPerTick: Double = 3.0
    /// 滚轮线协议标准刻度（120 = 1 标准格；+120 向上，-120 向下）
    static let wheelUnitsPerNotch: Int32 = 120
    /// 连续像素滚轮转换比例（1 像素约合 4 线协议单位；120 / 4 = 30px/格）
    static let wheelWireUnitsPerPixel: Double = 4.0
    /// 紧急收回：800ms 内连按 3 次 Esc
    static let tripleEscapeWindowMs: Int64 = 800
    /// 单帧 `0x32` KvmInputBatch 最大事件记录条数
    static let maxBatchEvents: Int = 128
    /// 跨屏落点距对端进入边缘的内缩距离（pt/px），与 3.0pt 命中容差共同构建 3.0pt 几何死区防单帧反弹
    static let edgeEntryInsetPt: Double = 6.0
    /// 触发跨屏边缘判定的容差（pt）
    static let edgeHitTolerancePt: Double = 3.0
    /// 刚跨入同屏同边的硬驻留防反弹冷却窗（ms）
    static let reCrossMinDwellMs: Int64 = 28
    /// 跨入后向内脱离进入边达到该法向距离即视为完全进入，解除浅回退外推门槛（pt）
    static let rearmClearancePt: Double = 14.0
    /// 浅跨未满 14pt 时允许原路顺滑穿回所需的连续外推累积距离（pt）
    static let shallowPullbackPushPt: Double = 10.0
    /// 拖拽态外物理边缝紧贴容差（pt），关闭 3pt 轻触即跨防贴边拖窗误跨
    static let dragSeamEdgeTolerancePt: Double = 0.5
    /// 拖拽态外物理边缝外推阻尼滑动窗口（ms）
    static let dragSeamHysteresisWindowMs: Int64 = 150
    /// 拖拽态外物理边缝 150ms 窗口内触发跨屏所需的累积外推距离（pt）
    static let dragSeamOutwardThresholdPt: Double = 14.0
    /// 拖拽态夹心内接缝触发跨屏所需的越界深度阈值（pt）
    static let dragSeamInnerCrossThresholdPt: Double = 6.0
    /// 受控态下远端无实质输入（仅保活空包）超过此阈值后，本地物理键鼠操作可自动收回控制权（ms）
    static let controlledIdlePreemptThresholdMs: Int64 = 1200
    /// 启用两端边角防误触死区所需的最小重叠接缝长度（pt）
    static let cornerDeadzoneMinSeamLengthPt: Double = 60.0
    /// 重叠共享边两端防误触边角死区内缩（pt）
    static let cornerDeadzoneInsetPt: Double = 12.0
    /// 自动入池防抢占活跃本地焦点的保护窗时长（ms，与 Windows 端对称一致）
    static let autoPoolLocalFocusGuardMs: Int64 = 5_000
    /// 校准期外物理边缝紧贴容差（pt），严格取消 3.0pt 提前容差，杜绝蓝轨/滑块抓取误跨
    static let calibrationEdgeHitTolerancePt: Double = 0.5
    /// 校准期贴边外推阻尼滑动窗口（ms）
    static let calibrationPushWindowMs: Int64 = 250
    /// 校准期外物理边缝与夹心内接缝穿越所需推力/越界阈值（DIP）
    static let calibrationPushThresholdDip: Double = 36.0
    /// 校准期离开边界向屏内退回超过该距离立即清零推力累积（DIP）
    static let calibrationPushRetreatResetDip: Double = 4.0
    /// 校准期目标屏安全跨入内缩基础深度（DIP；实际按目标屏有效 DPI 缩放，上限对应轴跨度 25%）
    static let calibrationEntryInsetDip: Double = 40.0
    /// 校准期目标屏安全跨入内缩占对应轴跨度的最大比例
    static let calibrationEntryInsetMaxSpanRatio: Double = 0.25
    /// 校准期刚跨入同屏同边的防反弹硬驻留冷却窗（ms）
    static let calibrationReCrossMinDwellMs: Int64 = 180
    /// 校准期蓝缝拖拽松手时的安全内缩距离（pt），落于蓝带热区内便于微调且受阻尼墙保护不误跨
    static let calibrationSeamReleaseInsetPt: Double = 12.0
}

// MARK: - 0x30 KvmCrossEnter (Control JSON, v2 对称扩展可选字段)

struct KvmCrossEnterPayload: Codable, Equatable, Sendable {
    let sessionId: UInt32
    let fromHostId: String
    let targetDisplayKey: String
    let entryX: Double
    let entryY: Double
    let swapCmdCtrl: Bool
    let tsMs: Int64
    let unifiedTsUs: Int64?
    let leaseOwnerHostId: String?
    let heldButtonsMask: UInt8?
    var prevSessionId: UInt32?

    init(
        sessionId: UInt32,
        fromHostId: String,
        targetDisplayKey: String,
        entryX: Double,
        entryY: Double,
        swapCmdCtrl: Bool,
        tsMs: Int64,
        unifiedTsUs: Int64? = nil,
        leaseOwnerHostId: String? = nil,
        heldButtonsMask: UInt8? = nil,
        prevSessionId: UInt32? = nil
    ) {
        self.sessionId = sessionId
        self.fromHostId = fromHostId
        self.targetDisplayKey = targetDisplayKey
        self.entryX = entryX
        self.entryY = entryY
        self.swapCmdCtrl = swapCmdCtrl
        self.tsMs = tsMs
        self.unifiedTsUs = unifiedTsUs
        self.leaseOwnerHostId = leaseOwnerHostId
        self.heldButtonsMask = heldButtonsMask
        self.prevSessionId = (prevSessionId == 0) ? nil : prevSessionId
    }
}

// MARK: - 0x31 KvmCrossLeave (Control JSON, v2 兼容保留 + 可选字段)

struct KvmCrossLeavePayload: Codable, Equatable, Sendable {
    let sessionId: UInt32
    let returnDisplayKey: String
    let returnX: Double
    let returnY: Double
    let reason: String
    let unifiedTsUs: Int64?
    let leaseOwnerHostId: String?
    let heldButtonsMask: UInt8?

    init(
        sessionId: UInt32,
        returnDisplayKey: String,
        returnX: Double,
        returnY: Double,
        reason: String,
        unifiedTsUs: Int64? = nil,
        leaseOwnerHostId: String? = nil,
        heldButtonsMask: UInt8? = nil
    ) {
        self.sessionId = sessionId
        self.returnDisplayKey = returnDisplayKey
        self.returnX = returnX
        self.returnY = returnY
        self.reason = reason
        self.unifiedTsUs = unifiedTsUs
        self.leaseOwnerHostId = leaseOwnerHostId
        self.heldButtonsMask = heldButtonsMask
    }
}

// MARK: - 0x33 KvmKeyUpSweep (Control JSON)

struct KvmKeyUpSweepPayload: Codable, Equatable, Sendable {
    let sessionId: UInt32
    let reason: String
}

// MARK: - Soft KVM 严格主控/被控角色与确定性 LWW 对账

enum SoftKvmRole: String, Codable, Equatable, CaseIterable, Sendable {
    case controller = "controller"
    case controlled = "controlled"
}

struct SoftKvmRoleSyncResolution: Equatable, Sendable {
    let nextLocalRole: SoftKvmRole
    let nextControllerHostId: String
    let nextUpdatedAtMs: Int64
    let shouldEchoRoleSync: Bool
}

enum SoftKvmRoleSyncResolver {
    /// 跨端确定性 LWW 角色裁决纯函数（与 Windows 端 100% 对齐）：
    /// 1. `remoteUpdatedAtMs > localUpdatedAtMs`：采用远端；若 `remoteControllerHostId` 为空则 `winner = localHostId`；`shouldEchoRoleSync = false`。
    /// 2. `localUpdatedAtMs > remoteUpdatedAtMs`：维持本地有效 `winner`（若本地 `.controlled` 且 `localControllerHostId` 为空则补齐为 `peerHostId`；若 `.controller` 则为 `localHostId`）；`shouldEchoRoleSync = true`。
    /// 3. `remoteUpdatedAtMs == localUpdatedAtMs`：
    ///    - 均 `> 0` 且两方有效 `controllerHostId` 非空且不同：取字典序较小者 `min(...)`；
    ///    - 均 `== 0`（从未手动选过）：确定性默认 `"macos"` 为主控、`"windows"` 为被控；同 OS 取字典序较小 `hostId`，保持 `updatedAtMs = 0`。
    static func resolve(
        localHostId: String,
        localOs: String,
        localRole: SoftKvmRole,
        localControllerHostId: String,
        localUpdatedAtMs: Int64,
        peerHostId: String,
        peerOs: String,
        remoteControllerHostId: String,
        remoteUpdatedAtMs: Int64
    ) -> SoftKvmRoleSyncResolution {
        let localEffective: String = {
            switch localRole {
            case .controller:
                return localHostId
            case .controlled:
                if !localControllerHostId.isEmpty && localControllerHostId != localHostId {
                    return localControllerHostId
                }
                return peerHostId
            }
        }()

        if remoteUpdatedAtMs > localUpdatedAtMs {
            let winner = remoteControllerHostId.isEmpty ? localHostId : remoteControllerHostId
            let nextRole: SoftKvmRole = (winner == localHostId) ? .controller : .controlled
            return SoftKvmRoleSyncResolution(
                nextLocalRole: nextRole,
                nextControllerHostId: winner,
                nextUpdatedAtMs: remoteUpdatedAtMs,
                shouldEchoRoleSync: false
            )
        }

        if localUpdatedAtMs > remoteUpdatedAtMs {
            let nextRole: SoftKvmRole = (localRole == .controller) ? .controller : .controlled
            return SoftKvmRoleSyncResolution(
                nextLocalRole: nextRole,
                nextControllerHostId: localEffective,
                nextUpdatedAtMs: localUpdatedAtMs,
                shouldEchoRoleSync: true
            )
        }

        // remoteUpdatedAtMs == localUpdatedAtMs
        if localUpdatedAtMs > 0 {
            let remoteEffective = remoteControllerHostId.isEmpty ? localHostId : remoteControllerHostId
            let winner: String
            if !localEffective.isEmpty && !remoteEffective.isEmpty {
                winner = (localEffective == remoteEffective) ? localEffective : min(localEffective, remoteEffective)
            } else if !localEffective.isEmpty {
                winner = localEffective
            } else if !remoteEffective.isEmpty {
                winner = remoteEffective
            } else {
                winner = defaultControllerHostId(
                    localHostId: localHostId,
                    localOs: localOs,
                    peerHostId: peerHostId,
                    peerOs: peerOs
                )
            }
            let nextRole: SoftKvmRole = (winner == localHostId) ? .controller : .controlled
            return SoftKvmRoleSyncResolution(
                nextLocalRole: nextRole,
                nextControllerHostId: winner,
                nextUpdatedAtMs: localUpdatedAtMs,
                shouldEchoRoleSync: false
            )
        }

        // Both == 0（从未手动选择过）：确定性默认 macOS 为主控、Windows 为被控；同 OS 按字典序较小 hostId 为主控
        let winner = defaultControllerHostId(
            localHostId: localHostId,
            localOs: localOs,
            peerHostId: peerHostId,
            peerOs: peerOs
        )
        let nextRole: SoftKvmRole = (winner == localHostId) ? .controller : .controlled
        return SoftKvmRoleSyncResolution(
            nextLocalRole: nextRole,
            nextControllerHostId: winner,
            nextUpdatedAtMs: 0,
            shouldEchoRoleSync: false
        )
    }

    private static func defaultControllerHostId(
        localHostId: String,
        localOs: String,
        peerHostId: String,
        peerOs: String
    ) -> String {
        let lOs = localOs.lowercased()
        let pOs = peerOs.lowercased()
        if lOs == "macos" && pOs != "macos" {
            return localHostId
        }
        if pOs == "macos" && lOs != "macos" {
            return peerHostId
        }
        if !localHostId.isEmpty && !peerHostId.isEmpty {
            return min(localHostId, peerHostId)
        }
        return !localHostId.isEmpty ? localHostId : peerHostId
    }
}

// MARK: - 0x34 KvmControlSync (Control JSON, v2 对等无主从扩展)

struct KvmControlSyncPayload: Codable, Equatable, Sendable {
    let sessionId: UInt32
    let action: String // "emergency_reclaim" | "switch_focus_handoff" | "role_sync" | "crossing_mode_sync" | "crossing_mode_reject" | "polling_rate_sync" | "motion_lease_sync"
    let targetDisplayKey: String
    let controllerHostId: String?
    let roleUpdatedAtMs: Int64?
    let crossingActive: Bool?
    let cursorLockedOnPeer: Bool?
    let reason: String?
    let epochMs: Int64?
    let pollingHz: Int?
    let kvmSymVer: Int?
    let writerHostId: String?
    let initiatorHostId: String?
    let activeFocusHostId: String?
    let leaseOwnerHostId: String?
    let leaseStartUnifiedTsUs: Int64?
    let initiatorOs: String?
    let cancelledItems: [String]?
    let senderIdleMs: Int64?

    static let actionEmergencyReclaim = "emergency_reclaim"
    static let actionSwitchFocusHandoff = "switch_focus_handoff"
    static let actionRoleSync = "role_sync"
    static let actionCrossingModeSync = "crossing_mode_sync"
    static let actionCrossingModeReject = "crossing_mode_reject"
    static let actionPollingRateSync = "polling_rate_sync"
    static let actionMotionLeaseSync = "motion_lease_sync"

    static let cancelledCrossing = "crossing"
    static let cancelledCursorLock = "cursor_lock"
    static let cancelledHeldInputs = "held_inputs"
    static let cancelledDrag = "drag"

    init(
        sessionId: UInt32,
        action: String,
        targetDisplayKey: String,
        controllerHostId: String? = nil,
        roleUpdatedAtMs: Int64? = nil,
        crossingActive: Bool? = nil,
        cursorLockedOnPeer: Bool? = nil,
        reason: String? = nil,
        epochMs: Int64? = nil,
        pollingHz: Int? = nil,
        kvmSymVer: Int? = nil,
        writerHostId: String? = nil,
        initiatorHostId: String? = nil,
        activeFocusHostId: String? = nil,
        leaseOwnerHostId: String? = nil,
        leaseStartUnifiedTsUs: Int64? = nil,
        initiatorOs: String? = nil,
        cancelledItems: [String]? = nil,
        senderIdleMs: Int64? = nil
    ) {
        self.sessionId = sessionId
        self.action = action
        self.targetDisplayKey = targetDisplayKey
        self.controllerHostId = controllerHostId
        self.roleUpdatedAtMs = roleUpdatedAtMs
        self.crossingActive = crossingActive
        self.cursorLockedOnPeer = cursorLockedOnPeer
        self.reason = reason
        self.epochMs = epochMs
        self.pollingHz = pollingHz
        self.kvmSymVer = kvmSymVer
        self.writerHostId = writerHostId
        self.initiatorHostId = initiatorHostId
        self.activeFocusHostId = activeFocusHostId
        self.leaseOwnerHostId = leaseOwnerHostId
        self.leaseStartUnifiedTsUs = leaseStartUnifiedTsUs
        self.initiatorOs = initiatorOs
        self.cancelledItems = cancelledItems
        self.senderIdleMs = senderIdleMs
    }

    private enum CodingKeys: String, CodingKey {
        case sessionId
        case action
        case targetDisplayKey
        case controllerHostId
        case roleUpdatedAtMs
        case crossingActive
        case cursorLockedOnPeer
        case reason
        case epochMs
        case pollingHz
        case kvmSymVer
        case writerHostId
        case initiatorHostId
        case activeFocusHostId
        case leaseOwnerHostId
        case leaseStartUnifiedTsUs
        case initiatorOs
        case cancelledItems
        case senderIdleMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.sessionId = try c.decodeIfPresent(UInt32.self, forKey: .sessionId) ?? 0
        self.action = try c.decode(String.self, forKey: .action)
        self.targetDisplayKey = try c.decodeIfPresent(String.self, forKey: .targetDisplayKey) ?? ""
        self.controllerHostId = try c.decodeIfPresent(String.self, forKey: .controllerHostId)
        self.roleUpdatedAtMs = try c.decodeIfPresent(Int64.self, forKey: .roleUpdatedAtMs)
        self.crossingActive = try c.decodeIfPresent(Bool.self, forKey: .crossingActive)
        self.cursorLockedOnPeer = try c.decodeIfPresent(Bool.self, forKey: .cursorLockedOnPeer)
        self.reason = try c.decodeIfPresent(String.self, forKey: .reason)
        self.epochMs = try c.decodeIfPresent(Int64.self, forKey: .epochMs)
        self.pollingHz = try c.decodeIfPresent(Int.self, forKey: .pollingHz)
        self.kvmSymVer = try c.decodeIfPresent(Int.self, forKey: .kvmSymVer)
        self.writerHostId = try c.decodeIfPresent(String.self, forKey: .writerHostId)
        self.initiatorHostId = try c.decodeIfPresent(String.self, forKey: .initiatorHostId)
        self.activeFocusHostId = try c.decodeIfPresent(String.self, forKey: .activeFocusHostId)
        self.leaseOwnerHostId = try c.decodeIfPresent(String.self, forKey: .leaseOwnerHostId)
        self.leaseStartUnifiedTsUs = try c.decodeIfPresent(Int64.self, forKey: .leaseStartUnifiedTsUs)
        self.initiatorOs = try c.decodeIfPresent(String.self, forKey: .initiatorOs)
        self.cancelledItems = try c.decodeIfPresent([String].self, forKey: .cancelledItems)
        self.senderIdleMs = try c.decodeIfPresent(Int64.self, forKey: .senderIdleMs)
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(sessionId, forKey: .sessionId)
        try c.encode(action, forKey: .action)
        try c.encode(targetDisplayKey, forKey: .targetDisplayKey)
        try c.encodeIfPresent(controllerHostId, forKey: .controllerHostId)
        try c.encodeIfPresent(roleUpdatedAtMs, forKey: .roleUpdatedAtMs)
        try c.encodeIfPresent(crossingActive, forKey: .crossingActive)
        try c.encodeIfPresent(cursorLockedOnPeer, forKey: .cursorLockedOnPeer)
        try c.encodeIfPresent(reason, forKey: .reason)
        try c.encodeIfPresent(epochMs, forKey: .epochMs)
        try c.encodeIfPresent(pollingHz, forKey: .pollingHz)
        try c.encodeIfPresent(kvmSymVer, forKey: .kvmSymVer)
        try c.encodeIfPresent(writerHostId, forKey: .writerHostId)
        try c.encodeIfPresent(initiatorHostId, forKey: .initiatorHostId)
        try c.encodeIfPresent(activeFocusHostId, forKey: .activeFocusHostId)
        try c.encodeIfPresent(leaseOwnerHostId, forKey: .leaseOwnerHostId)
        try c.encodeIfPresent(leaseStartUnifiedTsUs, forKey: .leaseStartUnifiedTsUs)
        try c.encodeIfPresent(initiatorOs, forKey: .initiatorOs)
        try c.encodeIfPresent(cancelledItems, forKey: .cancelledItems)
        try c.encodeIfPresent(senderIdleMs, forKey: .senderIdleMs)
    }
}

enum KvmEmergencyReclaimFormatter {
    static let canonicalOrder: [String] = [
        KvmControlSyncPayload.cancelledCrossing,
        KvmControlSyncPayload.cancelledCursorLock,
        KvmControlSyncPayload.cancelledHeldInputs,
        KvmControlSyncPayload.cancelledDrag,
    ]

    static func buildCancelledItems(
        crossing: Bool,
        cursorLocked: Bool,
        heldInputs: Bool,
        drag: Bool
    ) -> [String] {
        var out: [String] = []
        if crossing { out.append(KvmControlSyncPayload.cancelledCrossing) }
        if cursorLocked { out.append(KvmControlSyncPayload.cancelledCursorLock) }
        if heldInputs { out.append(KvmControlSyncPayload.cancelledHeldInputs) }
        if drag { out.append(KvmControlSyncPayload.cancelledDrag) }
        return out
    }

    static func mergeCancelledItems(remote: [String]?, local: [String]) -> [String] {
        let union = Set(remote ?? []).union(local)
        return canonicalOrder.filter { union.contains($0) }
    }

    static func localizedItemLabel(_ item: String) -> String? {
        switch item {
        case KvmControlSyncPayload.cancelledCrossing: return "共享键鼠跨屏"
        case KvmControlSyncPayload.cancelledCursorLock: return "当前屏幕锁定"
        case KvmControlSyncPayload.cancelledHeldInputs: return "按住的键鼠按键"
        case KvmControlSyncPayload.cancelledDrag: return "跨设备拖拽"
        default: return nil
        }
    }

    static func initiatorLabel(
        initiatorHostId: String?,
        initiatorOs: String?,
        localHostId: String,
        localOs: String = "macos",
        peerOs: String?
    ) -> String {
        let trimmedHost = initiatorHostId?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let isLocalInitiator = !trimmedHost.isEmpty
            && !localHostId.isEmpty
            && trimmedHost.lowercased() == localHostId.lowercased()
        let normalizedOs = PeerWireConstants.normalizeOsTag(initiatorOs)
            ?? (isLocalInitiator ? PeerWireConstants.normalizeOsTag(localOs) : PeerWireConstants.normalizeOsTag(peerOs))
        if isLocalInitiator {
            if normalizedOs == "windows" { return "Windows（本机）" }
            if normalizedOs == "macos" { return "Mac（本机）" }
            return "本机"
        }
        if normalizedOs == "windows" { return "Windows" }
        if normalizedOs == "macos" { return "Mac" }
        return "对端设备"
    }

    static func notificationCopy(
        initiatorHostId: String?,
        initiatorOs: String?,
        cancelledItems: [String],
        localHostId: String,
        localOs: String = "macos",
        peerOs: String?
    ) -> (title: String, subtitle: String) {
        let label = initiatorLabel(
            initiatorHostId: initiatorHostId,
            initiatorOs: initiatorOs,
            localHostId: localHostId,
            localOs: localOs,
            peerOs: peerOs
        )
        let title = "\(label) 已触发 3×Esc 紧急收回"
        let itemSet = Set(cancelledItems)
        let labels = canonicalOrder
            .filter { itemSet.contains($0) }
            .compactMap { localizedItemLabel($0) }
        let subtitle = labels.isEmpty
            ? "无进行中的跨屏状态，已保持独立控制"
            : "已取消：\(labels.joined(separator: "、"))；按快捷键可恢复跨屏"
        return (title, subtitle)
    }
}

// MARK: - 0x32 KvmInputBatch (Big-Endian Binary: v1 8+12N / v2 28+16N 可选微秒时标与租约尾部)

struct KvmBatchFlags: OptionSet, Equatable, Hashable, Sendable {
    let rawValue: UInt16

    static let keepalive = KvmBatchFlags(rawValue: 0x0001)
    static let swapCmdCtrl = KvmBatchFlags(rawValue: 0x0002)
    static let crossingArmedOnRemote = KvmBatchFlags(rawValue: 0x0004)
    /// v2 新增：紧随 N 条 12B 记录之后存在 `20 + 4N` 字节微秒时标与租约尾部
    static let hasTimingTrailer = KvmBatchFlags(rawValue: 0x0008)
    /// v2 新增：声明或续期发送端 `MotionLease`，起动时间戳为 `leaseStartUnifiedTsUs`
    static let motionLeaseClaim = KvmBatchFlags(rawValue: 0x0010)
    /// v2 新增：发送端已完成 `0x35` 时钟校准，`baseUnifiedTsUs` / `leaseStartUnifiedTsUs` 已处于权威统一时间轴
    static let senderClockSynced = KvmBatchFlags(rawValue: 0x0020)
    /// 发送端原始未缩放鼠标相对位移；仅置位时接收端按 `KvmRelativeMouseScaler` 缩放，避免旧版二次缩放
    static let rawUnscaledMouseDelta = KvmBatchFlags(rawValue: 0x0040)
}

public struct KvmRelativeMouseScaler: Equatable, Sendable {
    public static let minScale: Double = 0.25
    public static let maxScale: Double = 2.00
    public static let idleResetUs: UInt64 = 250_000

    public private(set) var scale: Double
    public private(set) var sessionId: UInt32 = 0
    public private(set) var remX: Double = 0.0
    public private(set) var remY: Double = 0.0
    public private(set) var lastMoveUs: UInt64? = nil

    public init(scale: Double = 1.0) {
        self.scale = Self.clampScale(scale)
    }

    public static func clampScale(_ raw: Double) -> Double {
        guard raw.isFinite else { return 1.0 }
        return min(maxScale, max(minScale, raw))
    }

    public mutating func setScale(_ newScale: Double) {
        let clamped = Self.clampScale(newScale)
        if clamped != scale {
            scale = clamped
            reset()
        }
    }

    public mutating func reset() {
        sessionId = 0
        remX = 0.0
        remY = 0.0
        lastMoveUs = nil
    }

    /// 严格对齐 `windows/SoftKvmProtocol.h` `CrossMouseScaler`：
    /// - 未置 `0x0040` 的旧式增量直接重置余数池并原样返回；
    /// - `sessionId` 变更、时间回退或静止间隔 `>= 250_000 µs` 时清零余数；
    /// - 静止轴（`delta == 0`）直接返回 `0` 且不修改该轴余数；
    /// - 非零轴使用最近整数舍入（`.toNearestOrAwayFromZero`，等价 C++ `std::round`），将累计误差严格约束在 `<= 0.5`。
    public mutating func scaleDelta(
        sessionId: UInt32,
        dx: Int32,
        dy: Int32,
        isRawUnscaled: Bool,
        nowUs: UInt64
    ) -> (dx: Int32, dy: Int32) {
        guard isRawUnscaled else {
            reset()
            return (dx, dy)
        }
        let normalizedScale = Self.clampScale(scale)
        if normalizedScale != scale {
            scale = normalizedScale
            remX = 0.0
            remY = 0.0
        }
        if sessionId != self.sessionId {
            remX = 0.0
            remY = 0.0
        } else if let last = lastMoveUs, nowUs < last || (nowUs - last) >= Self.idleResetUs {
            remX = 0.0
            remY = 0.0
        }
        self.sessionId = sessionId
        self.lastMoveUs = nowUs
        let outX = Self.step(delta: dx, scale: normalizedScale, remainder: &remX)
        let outY = Self.step(delta: dy, scale: normalizedScale, remainder: &remY)
        return (outX, outY)
    }

    private static func step(delta: Int32, scale: Double, remainder: inout Double) -> Int32 {
        if delta == 0 {
            return 0
        }
        let value = Double(delta) * scale + remainder
        guard value.isFinite else {
            remainder = 0.0
            return delta
        }
        let rounded = value.rounded(.toNearestOrAwayFromZero)
        let clamped = min(Double(Int32.max), max(Double(Int32.min), rounded))
        remainder = (rounded == clamped) ? (value - rounded) : 0.0
        return Int32(clamped)
    }
}

public enum KvmSystemMouseSpeed {
    /// 线协议允许任意正有限浮点数，不在此处预钳制到 `0.25...2.00`；负值/零/非有限视为 `1.0`。
    public static func normalizeRawScale(_ raw: Double?) -> Double {
        guard let raw, raw.isFinite, raw > 0.0 else { return 1.0 }
        return raw
    }

    public static func readMacSystemMouseSpeedScale() -> Double {
        if let matching = IOServiceMatching("IOHIDSystem") {
            let service: io_service_t
            if #available(macOS 12.0, *) {
                service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
            } else {
                service = IOServiceGetMatchingService(0, matching)
            }
            if service != 0 {
                defer { IOObjectRelease(service) }
                if let cfProps = IORegistryEntryCreateCFProperty(
                    service,
                    "HIDParameters" as CFString,
                    kCFAllocatorDefault,
                    0
                )?.takeRetainedValue() as? NSDictionary {
                    let rawNumber = (cfProps["HIDMouseAcceleration"] as? NSNumber)
                        ?? (cfProps["HIDPointerAcceleration"] as? NSNumber)
                    if let rawNumber {
                        let speed = Double(rawNumber.int64Value) / 65536.0
                        return normalizeRawScale(speed)
                    }
                }
            }
        }
        if let pref = CFPreferencesCopyValue(
            "com.apple.mouse.scaling" as CFString,
            kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser,
            kCFPreferencesAnyHost
        ) as? NSNumber {
            return normalizeRawScale(pref.doubleValue)
        }
        return 1.0
    }
}

enum KvmInputEventKind: UInt8, Equatable, Hashable, Sendable {
    case mouseMoveRelative = 1
    case mouseButton = 2
    case mouseWheel = 3
    case keyEvent = 4
}

enum KvmMouseButton: UInt16, Equatable, Hashable, CaseIterable, Sendable {
    case left = 1
    case right = 2
    case middle = 3
    case back = 4
    case forward = 5

    /// macOS `CGEvent.getIntegerValueField(.mouseEventButtonNumber)` -> Wire button code
    static func fromCGButtonNumber(_ number: Int64) -> KvmMouseButton? {
        switch number {
        case 0: return .left
        case 1: return .right
        case 2: return .middle
        case 3: return .back
        case 4: return .forward
        default: return nil
        }
    }

    var cgButtonNumber: Int64 {
        switch self {
        case .left: return 0
        case .right: return 1
        case .middle: return 2
        case .back: return 3
        case .forward: return 4
        }
    }

    var cgMouseButton: CGMouseButton {
        switch self {
        case .left: return .left
        case .right: return .right
        case .middle: return .center
        case .back: return CGMouseButton(rawValue: 3) ?? .center
        case .forward: return CGMouseButton(rawValue: 4) ?? .center
        }
    }
}

struct KvmInputEvent: Equatable, Sendable {
    let kind: KvmInputEventKind
    let argU8: UInt8
    let code: UInt16
    let valX: Int32
    let valY: Int32

    static func mouseMove(dx: Int32, dy: Int32) -> KvmInputEvent {
        KvmInputEvent(kind: .mouseMoveRelative, argU8: 0, code: 0, valX: dx, valY: dy)
    }

    static func mouseButton(_ button: KvmMouseButton, isDown: Bool) -> KvmInputEvent {
        KvmInputEvent(kind: .mouseButton, argU8: isDown ? 1 : 0, code: button.rawValue, valX: 0, valY: 0)
    }

    static func mouseWheel(dx: Int32, dy: Int32, isContinuous: Bool) -> KvmInputEvent {
        KvmInputEvent(kind: .mouseWheel, argU8: isContinuous ? 1 : 0, code: 0, valX: dx, valY: dy)
    }

    static func key(hidUsage: UInt16, isDown: Bool, isRepeat: Bool = false) -> KvmInputEvent {
        let arg: UInt8 = (isDown ? 0x01 : 0x00) | (isRepeat ? 0x02 : 0x00)
        return KvmInputEvent(kind: .keyEvent, argU8: arg, code: hidUsage, valX: 0, valY: 0)
    }

    var isKeyDown: Bool { (argU8 & 0x01) != 0 }
    var isKeyRepeat: Bool { (argU8 & 0x02) != 0 }
    var isMouseButtonDown: Bool { argU8 != 0 }
    var isContinuousWheel: Bool { (argU8 & 0x01) != 0 }
}

struct KvmInputTimingTrailer: Equatable, Sendable {
    static let fixedHeaderSize = 20

    let baseUnifiedTsUs: Int64
    let leaseStartUnifiedTsUs: Int64
    let firstSourceSeq: UInt32
    let relOffsetUs: [UInt32]

    init(
        baseUnifiedTsUs: Int64,
        leaseStartUnifiedTsUs: Int64 = 0,
        firstSourceSeq: UInt32 = 0,
        relOffsetUs: [UInt32] = []
    ) {
        self.baseUnifiedTsUs = baseUnifiedTsUs
        self.leaseStartUnifiedTsUs = leaseStartUnifiedTsUs
        self.firstSourceSeq = firstSourceSeq
        self.relOffsetUs = relOffsetUs
    }

    func eventUnifiedTsUs(at index: Int) -> Int64 {
        guard index >= 0, index < relOffsetUs.count else { return baseUnifiedTsUs }
        return baseUnifiedTsUs &+ Int64(relOffsetUs[index])
    }

    func eventSourceSeq(at index: Int) -> UInt32 {
        firstSourceSeq &+ UInt32(max(0, index))
    }
}

struct KvmInputBatch: Equatable, Sendable {
    let sessionId: UInt32
    let flags: KvmBatchFlags
    let events: [KvmInputEvent]
    let timingTrailer: KvmInputTimingTrailer?

    init(
        sessionId: UInt32,
        flags: KvmBatchFlags = [],
        events: [KvmInputEvent] = [],
        timingTrailer: KvmInputTimingTrailer? = nil
    ) {
        self.sessionId = sessionId
        var effectiveFlags = flags
        if timingTrailer != nil {
            effectiveFlags.insert(.hasTimingTrailer)
        } else {
            effectiveFlags.remove(.hasTimingTrailer)
        }
        self.flags = effectiveFlags
        self.events = events
        self.timingTrailer = timingTrailer
    }
}

enum KvmCodecError: Error, Equatable, CustomStringConvertible {
    case truncatedHeader(Int)
    case tooManyEvents(Int)
    case lengthMismatch(expected: Int, actual: Int)
    case unknownEventKind(UInt8)

    var description: String {
        switch self {
        case .truncatedHeader(let n):
            return "KvmInputBatch header truncated (\(n) bytes)"
        case .tooManyEvents(let n):
            return "KvmInputBatch eventCount \(n) exceeds max \(SoftKvmWireConstants.maxBatchEvents)"
        case .lengthMismatch(let expected, let actual):
            return "KvmInputBatch byte length mismatch (expected \(expected), got \(actual))"
        case .unknownEventKind(let kind):
            return "KvmInputBatch unknown eventKind \(kind)"
        }
    }
}

enum KvmInputBatchCodec {
    static let headerSize = 8
    static let recordSize = 12
    static let trailerFixedSize = KvmInputTimingTrailer.fixedHeaderSize

    static func encode(_ batch: KvmInputBatch) throws -> Data {
        guard batch.events.count <= SoftKvmWireConstants.maxBatchEvents else {
            throw KvmCodecError.tooManyEvents(batch.events.count)
        }
        let trailer = batch.timingTrailer
        if let trailer, trailer.relOffsetUs.count != batch.events.count {
            throw KvmCodecError.lengthMismatch(expected: batch.events.count, actual: trailer.relOffsetUs.count)
        }
        var effectiveFlags = batch.flags
        if trailer != nil {
            effectiveFlags.insert(.hasTimingTrailer)
        } else {
            effectiveFlags.remove(.hasTimingTrailer)
        }

        let totalSize = headerSize + batch.events.count * recordSize
            + (trailer != nil ? (trailerFixedSize + batch.events.count * 4) : 0)
        var out = Data()
        out.reserveCapacity(totalSize)
        appendBE32(batch.sessionId, to: &out)
        appendBE16(UInt16(batch.events.count), to: &out)
        appendBE16(effectiveFlags.rawValue, to: &out)

        for ev in batch.events {
            out.append(ev.kind.rawValue)
            out.append(ev.argU8)
            appendBE16(ev.code, to: &out)
            appendBE32(UInt32(bitPattern: ev.valX), to: &out)
            appendBE32(UInt32(bitPattern: ev.valY), to: &out)
        }

        if let trailer {
            appendBE64(UInt64(bitPattern: trailer.baseUnifiedTsUs), to: &out)
            appendBE64(UInt64(bitPattern: trailer.leaseStartUnifiedTsUs), to: &out)
            appendBE32(trailer.firstSourceSeq, to: &out)
            for rel in trailer.relOffsetUs {
                appendBE32(rel, to: &out)
            }
        }
        return out
    }

    static func decode(_ data: Data) throws -> KvmInputBatch {
        guard data.count >= headerSize else {
            throw KvmCodecError.truncatedHeader(data.count)
        }
        let sessionId = readBE32(data, offset: 0)
        let eventCount = Int(readBE16(data, offset: 4))
        guard eventCount <= SoftKvmWireConstants.maxBatchEvents else {
            throw KvmCodecError.tooManyEvents(eventCount)
        }
        let flags = KvmBatchFlags(rawValue: readBE16(data, offset: 6))
        let hasTrailer = flags.contains(.hasTimingTrailer)
        let expectedLen = hasTrailer
            ? (headerSize + trailerFixedSize + eventCount * (recordSize + 4))
            : (headerSize + eventCount * recordSize)
        guard data.count == expectedLen else {
            throw KvmCodecError.lengthMismatch(expected: expectedLen, actual: data.count)
        }

        var events: [KvmInputEvent] = []
        events.reserveCapacity(eventCount)
        for i in 0..<eventCount {
            let base = headerSize + i * recordSize
            let rawKind = data[data.index(data.startIndex, offsetBy: base)]
            guard let kind = KvmInputEventKind(rawValue: rawKind) else {
                throw KvmCodecError.unknownEventKind(rawKind)
            }
            let argU8 = data[data.index(data.startIndex, offsetBy: base + 1)]
            let code = readBE16(data, offset: base + 2)
            let valX = Int32(bitPattern: readBE32(data, offset: base + 4))
            let valY = Int32(bitPattern: readBE32(data, offset: base + 8))
            events.append(KvmInputEvent(kind: kind, argU8: argU8, code: code, valX: valX, valY: valY))
        }

        let trailer: KvmInputTimingTrailer?
        if hasTrailer {
            let trailerBase = headerSize + eventCount * recordSize
            let baseUnifiedTsUs = Int64(bitPattern: readBE64(data, offset: trailerBase))
            let leaseStartUnifiedTsUs = Int64(bitPattern: readBE64(data, offset: trailerBase + 8))
            let firstSourceSeq = readBE32(data, offset: trailerBase + 16)
            var relOffsets: [UInt32] = []
            relOffsets.reserveCapacity(eventCount)
            for i in 0..<eventCount {
                relOffsets.append(readBE32(data, offset: trailerBase + trailerFixedSize + i * 4))
            }
            trailer = KvmInputTimingTrailer(
                baseUnifiedTsUs: baseUnifiedTsUs,
                leaseStartUnifiedTsUs: leaseStartUnifiedTsUs,
                firstSourceSeq: firstSourceSeq,
                relOffsetUs: relOffsets
            )
        } else {
            trailer = nil
        }

        return KvmInputBatch(sessionId: sessionId, flags: flags, events: events, timingTrailer: trailer)
    }

    private static func appendBE16(_ value: UInt16, to data: inout Data) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    private static func appendBE32(_ value: UInt32, to data: inout Data) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    private static func appendBE64(_ value: UInt64, to data: inout Data) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }

    private static func readBE16(_ data: Data, offset: Int) -> UInt16 {
        let i0 = data.index(data.startIndex, offsetBy: offset)
        let i1 = data.index(after: i0)
        return (UInt16(data[i0]) << 8) | UInt16(data[i1])
    }

    private static func readBE32(_ data: Data, offset: Int) -> UInt32 {
        let i0 = data.index(data.startIndex, offsetBy: offset)
        let i1 = data.index(after: i0)
        let i2 = data.index(after: i1)
        let i3 = data.index(after: i2)
        return (UInt32(data[i0]) << 24)
            | (UInt32(data[i1]) << 16)
            | (UInt32(data[i2]) << 8)
            | UInt32(data[i3])
    }

    private static func readBE64(_ data: Data, offset: Int) -> UInt64 {
        let hi = UInt64(readBE32(data, offset: offset))
        let lo = UInt64(readBE32(data, offset: offset + 4))
        return (hi << 32) | lo
    }
}

// MARK: - Toggle 跨屏模式快捷键配置（纯开关模式，默认 ⌃ + ⌘ + K）

enum SoftKvmHotkeyValidationResult: Equatable, Sendable {
    case valid
    case modifierOnlyKey
    case bareEscapeForbidden
    case missingModifier

    var isValid: Bool {
        self == .valid
    }

    var errorMessage: String? {
        switch self {
        case .valid:
            return nil
        case .modifierOnlyKey:
            return "不能仅使用修饰键，请配合主键或使用 F1–F12"
        case .bareEscapeForbidden:
            return "不能单独使用 Esc 键（保留用于 3×Esc 紧急收回）"
        case .missingModifier:
            return "非功能键必须至少包含 Control / Option / Shift / Command 中的一个修饰键"
        }
    }
}

struct SoftKvmToggleHotkeyConfig: Codable, Equatable, Hashable, Sendable {
    var keyCode: UInt16
    /// 仅保留有效修饰键位（Control / Option / Shift / Command）
    var modifierFlagsRaw: UInt64

    static let standardModifierMask: UInt64 =
        CGEventFlags.maskControl.rawValue
        | CGEventFlags.maskAlternate.rawValue
        | CGEventFlags.maskShift.rawValue
        | CGEventFlags.maskCommand.rawValue

    /// F1–F12 功能键（允许单独无修饰键使用或搭配修饰键使用）
    static let functionKeyCodes: Set<UInt16> = [
        122, // F1 (kVK_F1)
        120, // F2 (kVK_F2)
        99,  // F3 (kVK_F3)
        118, // F4 (kVK_F4)
        96,  // F5 (kVK_F5)
        97,  // F6 (kVK_F6)
        98,  // F7 (kVK_F7)
        100, // F8 (kVK_F8)
        101, // F9 (kVK_F9)
        109, // F10 (kVK_F10)
        103, // F11 (kVK_F11)
        111, // F12 (kVK_F12)
    ]

    /// 纯修饰键 / CapsLock / Fn 键码（严禁作为 Toggle 主键）
    static let modifierOnlyKeyCodes: Set<UInt16> = [
        UInt16(kVK_Command),
        UInt16(kVK_RightCommand),
        UInt16(kVK_Shift),
        UInt16(kVK_RightShift),
        UInt16(kVK_CapsLock),
        UInt16(kVK_Option),
        UInt16(kVK_RightOption),
        UInt16(kVK_Control),
        UInt16(kVK_RightControl),
        UInt16(kVK_Function),
    ]

    /// 默认 Toggle 快捷键：⌃ + ⌘ + K (`kVK_ANSI_K = 40`)
    static let defaultToggle = SoftKvmToggleHotkeyConfig(
        keyCode: UInt16(kVK_ANSI_K),
        modifierFlagsRaw: CGEventFlags.maskControl.rawValue | CGEventFlags.maskCommand.rawValue
    )

    init(keyCode: UInt16, modifierFlagsRaw: UInt64) {
        self.keyCode = keyCode
        self.modifierFlagsRaw = modifierFlagsRaw & Self.standardModifierMask
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let decodedKeyCode = try c.decode(UInt16.self, forKey: .keyCode)
        let decodedMods = try c.decode(UInt64.self, forKey: .modifierFlagsRaw)
        self.keyCode = decodedKeyCode
        self.modifierFlagsRaw = decodedMods & Self.standardModifierMask
    }

    /// 校验快捷键组合是否合法：
    /// - 禁止纯修饰键（Control/Option/Shift/Command/CapsLock/Fn）；
    /// - 禁止单按 Esc（`keyCode == 53` 且无修饰键，保护 `3×Esc` 紧急收回）；
    /// - F1–F12 可无修饰键或带修饰键；
    /// - 其他非修饰主键必须至少包含 1 个有效修饰键（Control/Option/Shift/Command）。
    static func validate(keyCode: UInt16, modifierFlagsRaw: UInt64) -> SoftKvmHotkeyValidationResult {
        if modifierOnlyKeyCodes.contains(keyCode) {
            return .modifierOnlyKey
        }
        let cleanMods = modifierFlagsRaw & standardModifierMask
        if keyCode == UInt16(kVK_Escape) && cleanMods == 0 {
            return .bareEscapeForbidden
        }
        if functionKeyCodes.contains(keyCode) {
            return .valid
        }
        if cleanMods == 0 {
            return .missingModifier
        }
        return .valid
    }

    var validationResult: SoftKvmHotkeyValidationResult {
        Self.validate(keyCode: keyCode, modifierFlagsRaw: modifierFlagsRaw)
    }

    var isValid: Bool {
        validationResult.isValid
    }

    /// 匹配按键事件（忽略 CapsLock/NumLock/Fn/NonCoalesced 等无关标志，仅比对 4 个标准修饰键）
    func matches(keyCode: UInt16, modifierFlags: CGEventFlags) -> Bool {
        matches(keyCode: keyCode, modifierFlagsRaw: modifierFlags.rawValue)
    }

    func matches(keyCode: UInt16, modifierFlagsRaw: UInt64) -> Bool {
        guard isValid else { return false }
        let cleanEventMods = modifierFlagsRaw & Self.standardModifierMask
        let cleanTargetMods = self.modifierFlagsRaw & Self.standardModifierMask
        return self.keyCode == keyCode && cleanEventMods == cleanTargetMods
    }

    var displayString: String {
        var parts: [String] = []
        let flags = CGEventFlags(rawValue: modifierFlagsRaw & Self.standardModifierMask)
        if flags.contains(.maskControl) { parts.append("⌃") }
        if flags.contains(.maskAlternate) { parts.append("⌥") }
        if flags.contains(.maskShift) { parts.append("⇧") }
        if flags.contains(.maskCommand) { parts.append("⌘") }
        parts.append(HotkeyBinding.keyName(for: UInt32(keyCode)))
        return parts.joined(separator: " + ")
    }

    var displayLabel: String {
        displayString
    }

    /// 解码新配置或自动将旧版 `HoldToCrossTriggerConfig` JSON / 损坏数据平滑迁移为 `.defaultToggle`（`⌃ + ⌘ + K`）。
    static func decodeOrMigrate(from data: Data) -> SoftKvmToggleHotkeyConfig {
        if let decoded = try? JSONDecoder().decode(SoftKvmToggleHotkeyConfig.self, from: data),
           decoded.isValid {
            return decoded
        }
        return .defaultToggle
    }
}

// MARK: - 高回报率鼠标相对位移前沿节流合并器（首包 0ms 即发，连续高回报率锁定 4ms/250Hz 稳态节拍，抗相位锁相拍频）

struct KvmMouseDeltaCoalescer: Equatable, Sendable {
    private(set) var windowMs: Double
    /// 前沿容差（ms）：吸收 250Hz/500Hz/1000Hz USB 鼠标 ±0.1~0.25ms 硬件抖动（如 3.88ms < 4.0ms），
    /// 避免因差 0.1ms 落入尾包定时器进而与固定周期定时器锁相产生 4ms/6ms 交替拍频。
    /// 仅当 `windowMs >= 1.0` 时生效；`windowMs == 0` 仍 0ms 立即吐出。
    private(set) var earlyEmitToleranceMs: Double
    private let configuredEarlyEmitToleranceMs: Double
    private(set) var pendingDx: Int32 = 0
    private(set) var pendingDy: Int32 = 0
    private(set) var lastEmitMs: Double?

    init(
        windowMs: Double = SoftKvmWireConstants.mouseCoalesceWindowMs,
        earlyEmitToleranceMs: Double = 0.25
    ) {
        let safeWindow = max(0.0, windowMs.isFinite ? windowMs : 0.0)
        let safeTol = max(0.0, earlyEmitToleranceMs.isFinite ? earlyEmitToleranceMs : 0.0)
        self.configuredEarlyEmitToleranceMs = safeTol
        self.windowMs = safeWindow
        if safeWindow >= 1.0 {
            self.earlyEmitToleranceMs = min(safeTol, safeWindow * 0.25)
        } else {
            self.earlyEmitToleranceMs = 0.0
        }
    }

    /// 无感热更新合并窗口（ms）：
    /// - `0.0` 表示 1000Hz 原生直通（`push` 立即发射且无待发时 `remainingDelayMs` 返回 `nil`）；
    /// - 严禁清空 `pendingDx`/`pendingDy` 或丢弃 `lastEmitMs` 锚点，确保切档前后累计位移 100% 守恒。
    mutating func setWindowMs(_ newWindowMs: Double) {
        let safeWindow = max(0.0, newWindowMs.isFinite ? newWindowMs : 0.0)
        windowMs = safeWindow
        if safeWindow >= 1.0 {
            earlyEmitToleranceMs = min(configuredEarlyEmitToleranceMs, safeWindow * 0.25)
        } else {
            earlyEmitToleranceMs = 0.0
        }
    }

    var hasPending: Bool {
        pendingDx != 0 || pendingDy != 0
    }

    /// 累加一次相对鼠标位移：
    /// - 空闲首帧或距上次发出已满 `windowMs - earlyEmitToleranceMs` 时 **前沿即时发出**；
    /// - 连续移动期内（`elapsed <= windowMs * 1.5`）将节拍锚点按 `min(nowMs, last + windowMs)` 固定步进，
    ///   防止单次 OS 调度晚发导致后续正常回报永久偏相掉入 4ms/6ms 交替拍频；
    /// - 窗口内高频事件自动累加，满窗后一次性吐出，位移总和零丢失。
    mutating func push(dx: Int32, dy: Int32, atMs nowMs: Double) -> (dx: Int32, dy: Int32)? {
        guard dx != 0 || dy != 0 else { return nil }
        pendingDx = saturatingAdd(pendingDx, dx)
        pendingDy = saturatingAdd(pendingDy, dy)

        if let last = lastEmitMs {
            if nowMs < last {
                return flush(atMs: nowMs)
            }
            let elapsed = nowMs - last
            let threshold = max(0.0, windowMs - earlyEmitToleranceMs)
            if elapsed >= threshold {
                let nextAnchor: Double
                if windowMs > 0.0 && elapsed <= windowMs * 1.5 {
                    nextAnchor = min(nowMs, last + windowMs)
                } else {
                    nextAnchor = nowMs
                }
                return flush(atMs: nextAnchor)
            }
            return nil
        }
        return flush(atMs: nowMs)
    }

    /// 若距上次发出已满 `windowMs` 且缓冲区仍有尾包位移，则立即吐出；否则返回 nil。
    mutating func flushIfDue(atMs nowMs: Double) -> (dx: Int32, dy: Int32)? {
        guard hasPending else { return nil }
        if let last = lastEmitMs {
            if nowMs < last {
                return flush(atMs: nowMs)
            }
            let elapsed = nowMs - last
            if elapsed < windowMs {
                return nil
            }
            let nextAnchor: Double
            if windowMs > 0.0 && elapsed <= windowMs * 1.5 {
                nextAnchor = min(nowMs, last + windowMs)
            } else {
                nextAnchor = nowMs
            }
            return flush(atMs: nextAnchor)
        }
        return flush(atMs: nowMs)
    }

    /// 距离当前缓冲尾包到期的剩余等待时间（ms）：无 pending 返回 `nil`；已到期返回 `0.0`；否则返回 `max(0.0, (lastEmitMs + windowMs) - nowMs)`。
    func remainingDelayMs(atMs nowMs: Double) -> Double? {
        guard hasPending else { return nil }
        guard let last = lastEmitMs else { return 0.0 }
        if nowMs < last { return 0.0 }
        return max(0.0, (last + windowMs) - nowMs)
    }

    /// 无条件清空并吐出当前待发位移（如按键/鼠标点击前先冲刷位移以保序）。
    mutating func flush(atMs nowMs: Double? = nil) -> (dx: Int32, dy: Int32)? {
        guard hasPending else {
            return nil
        }
        let out = (dx: pendingDx, dy: pendingDy)
        pendingDx = 0
        pendingDy = 0
        if let nowMs {
            lastEmitMs = nowMs
        }
        return out
    }

    mutating func reset() {
        pendingDx = 0
        pendingDy = 0
        lastEmitMs = nil
    }

    private func saturatingAdd(_ a: Int32, _ b: Int32) -> Int32 {
        let sum = Int64(a) + Int64(b)
        if sum > Int64(Int32.max) { return Int32.max }
        if sum < Int64(Int32.min) { return Int32.min }
        return Int32(sum)
    }
}

// MARK: - 全自动零配置三档链路自适应鼠标回报率决策器

enum KvmPollingRateTier: String, Equatable, CaseIterable, Sendable {
    case direct1000Hz = "1000Hz-direct"
    case wifi500Hz = "500Hz"
    case wifi250Hz = "250Hz"

    var windowMs: Double {
        switch self {
        case .direct1000Hz: return 0.0
        case .wifi500Hz: return 2.0
        case .wifi250Hz: return 4.0
        }
    }

    var nominalHz: Int {
        switch self {
        case .direct1000Hz: return 1000
        case .wifi500Hz: return 500
        case .wifi250Hz: return 250
        }
    }
}

struct KvmLinkPollingInput: Equatable, Sendable {
    let localTransport: PeerTransportType
    let peerTransport: PeerTransportType
    let isLinkLocal: Bool
    let isWifi24GHz: Bool
    let hasAwdlConflict: Bool
    let wifiRssiDbm: Int?
    let rttStats: PeerRttStats
    let nowMs: Int64

    init(
        localTransport: PeerTransportType,
        peerTransport: PeerTransportType,
        isLinkLocal: Bool = false,
        isWifi24GHz: Bool = false,
        hasAwdlConflict: Bool = false,
        wifiRssiDbm: Int? = nil,
        rttStats: PeerRttStats = .empty,
        nowMs: Int64 = 0
    ) {
        self.localTransport = localTransport
        self.peerTransport = peerTransport
        self.isLinkLocal = isLinkLocal
        self.isWifi24GHz = isWifi24GHz
        self.hasAwdlConflict = hasAwdlConflict
        self.wifiRssiDbm = wifiRssiDbm
        self.rttStats = rttStats
        self.nowMs = nowMs
    }

    init(report: PeerLinkDiagnosticReport, nowMs: Int64) {
        let awdlConflict: Bool
        if case .wifiAwdlChannelConflict = report.advisory.kind {
            awdlConflict = true
        } else {
            awdlConflict = false
        }
        self.init(
            localTransport: report.transport,
            peerTransport: report.peerTransport,
            isLinkLocal: report.isLinkLocal || report.peerLinkLocal,
            isWifi24GHz: report.wifi?.channelBand == .band2GHz,
            hasAwdlConflict: awdlConflict,
            wifiRssiDbm: report.wifi?.rssiDbm,
            rttStats: report.rttStats,
            nowMs: nowMs
        )
    }
}

struct KvmAdaptivePollingRateController: Equatable, Sendable {
    static let slowSendThresholdMs: Double = 8.0
    static let slowSendWindowMs: Int64 = 1_000
    static let slowSendTriggerCount: Int = 3
    static let upgradeMinSamples: Int = 6
    static let upgradeMaxMedianMs: Int = 6
    static let upgradeMaxPeakMs: Int = 15
    static let downgradeMedianThresholdMs: Int = 10
    static let downgradeSpikeThreshold: Int = 2
    static let extremeRttThresholdMs: Int = 40
    static let weakWifiRssiThresholdDbm: Int = -72
    static let upgradeCooldownMs: Int64 = 30_000
    static let mouseIdleSwitchGapMs: Int64 = 150

    private(set) var activeTier: KvmPollingRateTier = .wifi250Hz
    private(set) var pendingTier: KvmPollingRateTier? = nil
    private(set) var pendingTransitionReason: String? = nil
    private(set) var lastTransitionReason: String = "init"
    private(set) var lastDowngradeMs: Int64 = 0
    private(set) var lastMouseActivityMs: Int64? = nil

    private var consecutiveSlowSendTimestampsMs: [Int64] = []
    private var lastSendBlockTriggeredMs: Int64? = nil
    private var lastKnownBothWired: Bool = false

    init(initialTier: KvmPollingRateTier = .wifi250Hz) {
        self.activeTier = initialTier
    }

    var activeWindowMs: Double {
        activeTier.windowMs
    }

    /// 记录一次 `send()` 发送耗时（ms）：统计 1000ms 窗口内连续 `>= 8.0ms` 次数，
    /// 达到 `>= 3` 次时触发极端阻塞快降信号；无线档位下立即生效切回 `.wifi250Hz` 不等停顿。
    @discardableResult
    mutating func recordSendDuration(ms: Double, nowMs: Int64) -> Bool {
        guard ms.isFinite else { return false }
        let cutoff = nowMs - Self.slowSendWindowMs
        consecutiveSlowSendTimestampsMs.removeAll { $0 < cutoff }
        if ms >= Self.slowSendThresholdMs {
            consecutiveSlowSendTimestampsMs.append(nowMs)
            if consecutiveSlowSendTimestampsMs.count >= Self.slowSendTriggerCount {
                lastSendBlockTriggeredMs = nowMs
                if !lastKnownBothWired {
                    lastDowngradeMs = nowMs
                    if activeTier != .wifi250Hz {
                        activeTier = .wifi250Hz
                        pendingTier = nil
                        pendingTransitionReason = nil
                        lastTransitionReason = "extreme_send_blocking"
                    } else if pendingTier != nil {
                        pendingTier = nil
                        pendingTransitionReason = nil
                    }
                }
                return true
            }
            return false
        } else {
            consecutiveSlowSendTimestampsMs.removeAll()
            return false
        }
    }

    func hasActiveSendBlocking(atMs nowMs: Int64) -> Bool {
        if let triggeredMs = lastSendBlockTriggeredMs,
           nowMs >= triggeredMs,
           (nowMs - triggeredMs) <= Self.slowSendWindowMs {
            return true
        }
        let cutoff = nowMs - Self.slowSendWindowMs
        return consecutiveSlowSendTimestampsMs.filter { $0 >= cutoff }.count >= Self.slowSendTriggerCount
    }

    /// 记录一次鼠标活跃事件：若距上次活动已连续停顿 `>= 150ms` 且存在挂起档位，则在本次新移动前无感切档。
    @discardableResult
    mutating func recordMouseActivity(atMs nowMs: Int64) -> KvmPollingRateTier? {
        var applied: KvmPollingRateTier? = nil
        if pendingTier != nil && isMousePaused(atMs: nowMs) {
            applied = commitPendingTier()
        }
        lastMouseActivityMs = nowMs
        return applied
    }

    /// 定时轮询或空闲检查：若鼠标已连续停顿 `>= 150ms` 且存在挂起档位，无感生效并更新 `activeTier`。
    @discardableResult
    mutating func applyPendingIfIdle(nowMs: Int64) -> KvmPollingRateTier? {
        guard pendingTier != nil, isMousePaused(atMs: nowMs) else {
            return nil
        }
        return commitPendingTier()
    }

    /// 跨屏会话切换 / 新进入边界：立即无感生效挂起档位（不等 150ms 停顿）。
    @discardableResult
    mutating func applyPendingOnSessionBoundary() -> KvmPollingRateTier? {
        guard pendingTier != nil else {
            return nil
        }
        return commitPendingTier()
    }

    /// 评估当前链路快照并决策目标档位；返回本次是否立即变更了 `activeTier`。
    @discardableResult
    mutating func evaluate(input: KvmLinkPollingInput) -> Bool {
        let isBothWired = input.localTransport == .wired
            && (input.peerTransport == .wired || (input.peerTransport == .unknown && input.isLinkLocal))
        lastKnownBothWired = isBothWired

        if isBothWired {
            return scheduleTransition(
                to: .direct1000Hz,
                reason: "wired_direct",
                immediate: false,
                nowMs: input.nowMs
            )
        }

        // 任一端无线：优先检查极端止损与快降条件
        let sendBlocking = hasActiveSendBlocking(atMs: input.nowMs)
        let extremeRtt = input.rttStats.latestMs >= Self.extremeRttThresholdMs
        let rttSpikes = input.rttStats.spikeCount >= Self.downgradeSpikeThreshold
        let rttMedianHigh = input.rttStats.sampleCount > 0 && input.rttStats.medianMs > Self.downgradeMedianThresholdMs
        let rssiWeak = (input.wifiRssiDbm != nil && input.wifiRssiDbm! < Self.weakWifiRssiThresholdDbm)
        let physicalDegraded = input.isWifi24GHz || input.hasAwdlConflict || rssiWeak

        if sendBlocking || extremeRtt || rttSpikes || rttMedianHigh || physicalDegraded {
            lastDowngradeMs = input.nowMs
            let reason: String
            if sendBlocking {
                reason = "extreme_send_blocking"
            } else if extremeRtt {
                reason = "extreme_rtt_spike(\(input.rttStats.latestMs)ms)"
            } else if input.isWifi24GHz {
                reason = "wifi_24ghz"
            } else if input.hasAwdlConflict {
                reason = "awdl_conflict"
            } else if rssiWeak {
                reason = "wifi_rssi_weak(\(input.wifiRssiDbm ?? 0)dBm)"
            } else if rttSpikes {
                reason = "rtt_spikes(\(input.rttStats.spikeCount))"
            } else {
                reason = "rtt_median_high(\(input.rttStats.medianMs)ms)"
            }
            let isImmediate = sendBlocking || extremeRtt
            return scheduleTransition(
                to: .wifi250Hz,
                reason: reason,
                immediate: isImmediate,
                nowMs: input.nowMs
            )
        }

        // 无线起步采样不足 6 个：保持保守 `.wifi250Hz`
        if input.rttStats.sampleCount < Self.upgradeMinSamples {
            if activeTier == .direct1000Hz {
                return scheduleTransition(
                    to: .wifi250Hz,
                    reason: "wifi_warmup",
                    immediate: false,
                    nowMs: input.nowMs
                )
            }
            if pendingTier != nil && pendingTier != activeTier {
                pendingTier = nil
                pendingTransitionReason = nil
            }
            return false
        }

        // 无线慢升 `.wifi500Hz`：全部指标达标且冷却期已满
        let cooldownCleared = (lastDowngradeMs == 0) || ((input.nowMs - lastDowngradeMs) >= Self.upgradeCooldownMs)
        let metricsClean = input.rttStats.sampleCount >= Self.upgradeMinSamples
            && input.rttStats.medianMs <= Self.upgradeMaxMedianMs
            && input.rttStats.maxMs <= Self.upgradeMaxPeakMs
            && input.rttStats.spikeCount == 0

        if cooldownCleared && metricsClean {
            return scheduleTransition(
                to: .wifi500Hz,
                reason: "wifi_clean_upgrade",
                immediate: false,
                nowMs: input.nowMs
            )
        }

        // 若此前是有线 1000Hz 切回无线但尚未达标 500Hz，先回到保守 250Hz
        if activeTier == .direct1000Hz {
            return scheduleTransition(
                to: .wifi250Hz,
                reason: "switched_to_wifi",
                immediate: false,
                nowMs: input.nowMs
            )
        }

        // 若处于中间迟滞带（如已 500Hz 且 median 在 7..10ms），维持当前档位不抖动
        if pendingTier != nil && pendingTier != activeTier {
            pendingTier = nil
            pendingTransitionReason = nil
        }
        return false
    }

    mutating func reset(initialTier: KvmPollingRateTier = .wifi250Hz) {
        activeTier = initialTier
        pendingTier = nil
        pendingTransitionReason = nil
        lastTransitionReason = "reset"
        lastDowngradeMs = 0
        lastMouseActivityMs = nil
        consecutiveSlowSendTimestampsMs.removeAll()
        lastSendBlockTriggeredMs = nil
        lastKnownBothWired = false
    }

    private func isMousePaused(atMs nowMs: Int64) -> Bool {
        guard let lastMouse = lastMouseActivityMs else { return true }
        return (nowMs - lastMouse) >= Self.mouseIdleSwitchGapMs
    }

    private mutating func scheduleTransition(
        to target: KvmPollingRateTier,
        reason: String,
        immediate: Bool,
        nowMs: Int64
    ) -> Bool {
        if target == activeTier {
            pendingTier = nil
            pendingTransitionReason = nil
            return false
        }
        if immediate || isMousePaused(atMs: nowMs) {
            activeTier = target
            pendingTier = nil
            pendingTransitionReason = nil
            lastTransitionReason = reason
            return true
        }
        pendingTier = target
        pendingTransitionReason = reason
        return false
    }

    private mutating func commitPendingTier() -> KvmPollingRateTier? {
        guard let target = pendingTier else { return nil }
        let reason = pendingTransitionReason ?? "pending_applied"
        pendingTier = nil
        pendingTransitionReason = nil
        if target != activeTier {
            activeTier = target
            lastTransitionReason = reason
            return target
        }
        return nil
    }
}

// MARK: - 高频滚轮增量合并器（~60Hz 16ms 窗口合并，消除单次拨轮数百包冲击对端平滑滚动动画）

struct KvmWheelDeltaCoalescer: Equatable, Sendable {
    let windowMs: Double
    private(set) var pendingWireX: Int32 = 0
    private(set) var pendingWireY: Int32 = 0
    private(set) var pendingIsContinuous: Bool = false
    private(set) var windowStartMs: Double?

    init(windowMs: Double = SoftKvmWireConstants.wheelCoalesceWindowMs) {
        self.windowMs = max(0.0, windowMs)
    }

    var hasPending: Bool {
        pendingWireX != 0 || pendingWireY != 0
    }

    mutating func push(wireX: Int32, wireY: Int32, isContinuous: Bool, atMs nowMs: Double) -> (wireX: Int32, wireY: Int32, isContinuous: Bool)? {
        guard wireX != 0 || wireY != 0 else { return nil }
        if hasPending && pendingIsContinuous != isContinuous {
            let prev = flush()
            windowStartMs = nowMs
            pendingWireX = wireX
            pendingWireY = wireY
            pendingIsContinuous = isContinuous
            return prev
        }
        if windowStartMs == nil {
            windowStartMs = nowMs
            pendingIsContinuous = isContinuous
        }
        pendingWireX = saturatingAdd(pendingWireX, wireX)
        pendingWireY = saturatingAdd(pendingWireY, wireY)
        if let start = windowStartMs, nowMs - start >= windowMs {
            return flush()
        }
        return nil
    }

    mutating func flushIfDue(atMs nowMs: Double) -> (wireX: Int32, wireY: Int32, isContinuous: Bool)? {
        guard hasPending, let start = windowStartMs, nowMs - start >= windowMs else {
            return nil
        }
        return flush()
    }

    /// 距离当前滚轮缓冲尾包到期的剩余等待时间（ms）：无 pending 返回 `nil`；已到期返回 `0.0`。
    func remainingDelayMs(atMs nowMs: Double) -> Double? {
        guard hasPending else { return nil }
        guard let start = windowStartMs else { return 0.0 }
        if nowMs < start { return 0.0 }
        return max(0.0, (start + windowMs) - nowMs)
    }

    mutating func flush() -> (wireX: Int32, wireY: Int32, isContinuous: Bool)? {
        guard hasPending else {
            windowStartMs = nil
            return nil
        }
        let out = (wireX: pendingWireX, wireY: pendingWireY, isContinuous: pendingIsContinuous)
        pendingWireX = 0
        pendingWireY = 0
        windowStartMs = nil
        return out
    }

    mutating func reset() {
        pendingWireX = 0
        pendingWireY = 0
        pendingIsContinuous = false
        windowStartMs = nil
    }

    private func saturatingAdd(_ a: Int32, _ b: Int32) -> Int32 {
        let sum = Int64(a) + Int64(b)
        if sum > Int64(Int32.max) { return Int32.max }
        if sum < Int64(Int32.min) { return Int32.min }
        return Int32(sum)
    }
}

// MARK: - Mach Timebase 溢出安全换算（修复 Apple Silicon CGEvent.timestamp 24MHz ticks 单位）

public enum KvmMachTimebase {
    private static let cachedInfo: (numer: UInt32, denom: UInt32) = {
        var info = mach_timebase_info_data_t()
        if mach_timebase_info(&info) == KERN_SUCCESS, info.numer > 0, info.denom > 0 {
            return (info.numer, info.denom)
        }
        return (1, 1)
    }()

    /// 将 Mach 原始 ticks 溢出安全地换算为纳秒（`ticks * numer / denom`）。
    public static func ticksToNanoseconds(_ ticks: UInt64, numer: UInt32, denom: UInt32) -> UInt64 {
        guard ticks > 0, numer > 0, denom > 0 else { return 0 }
        if numer == denom { return ticks }
        let denom64 = UInt64(denom)
        let product = ticks.multipliedFullWidth(by: UInt64(numer))
        if product.high >= denom64 {
            return UInt64.max
        }
        let (quotient, _) = denom64.dividingFullWidth(product)
        return quotient
    }

    /// 将 `CGEvent.timestamp` 归一化为单调纳秒时间戳：
    /// - Apple Silicon (`numer=125, denom=3`) 下原始值为 24MHz Mach ticks，换算后与 `nowNs` 仅差 ~1ms；
    /// - 若未来系统或合成事件直接提供纳秒，则 `rawTimestamp` 更接近 `nowNs`，自动保留原值。
    public static func normalizeCGEventTimestampToNanoseconds(
        rawTimestamp: UInt64,
        nowNs: UInt64,
        numer: UInt32,
        denom: UInt32
    ) -> UInt64 {
        guard rawTimestamp > 0 else { return 0 }
        guard numer > 0, denom > 0, numer != denom else { return rawTimestamp }
        let converted = ticksToNanoseconds(rawTimestamp, numer: numer, denom: denom)
        let diffConverted = converted >= nowNs ? (converted - nowNs) : (nowNs - converted)
        let diffRaw = rawTimestamp >= nowNs ? (rawTimestamp - nowNs) : (nowNs - rawTimestamp)
        return diffConverted <= diffRaw ? converted : rawTimestamp
    }

    public static func normalizeCGEventTimestampToNanoseconds(
        rawTimestamp: UInt64,
        nowNs: UInt64
    ) -> UInt64 {
        let info = cachedInfo
        return normalizeCGEventTimestampToNanoseconds(
            rawTimestamp: rawTimestamp,
            nowNs: nowNs,
            numer: info.numer,
            denom: info.denom
        )
    }
}

// MARK: - 轻量跨屏键鼠分段遥测统计（有界环形采样，无隐私泄露，纯值类型可单测）

struct KvmLatencyStats: Equatable, Sendable {
    let capacity: Int
    private var samples: [Double] = []
    private var writeIndex: Int = 0
    private(set) var count: Int = 0
    private(set) var max: Double = 0.0
    private(set) var sum: Double = 0.0

    init(capacity: Int = 512) {
        self.capacity = Swift.max(1, capacity)
    }

    /// 当前有界窗口内实际保留的样本数（`<= capacity`）
    var sampleCount: Int { samples.count }

    mutating func record(_ ms: Double) {
        guard ms.isFinite else { return }
        let value = Swift.max(0.0, ms)
        count += 1
        sum += value
        if count == 1 || value > max {
            max = value
        }
        if samples.count < capacity {
            if samples.isEmpty {
                samples.reserveCapacity(Swift.min(capacity, 64))
            }
            samples.append(value)
        } else {
            samples[writeIndex] = value
            writeIndex = (writeIndex + 1) % capacity
        }
    }

    /// 合并来自后台发送队列的批次统计（保留总计数/真实最大值并合入有界样本分布）
    mutating func merge(_ other: KvmLatencyStats) {
        guard other.count > 0 else { return }
        if count == 0 || other.max > max {
            max = other.max
        }
        count += other.count
        sum += other.sum
        for sample in other.samples {
            if samples.count < capacity {
                if samples.isEmpty {
                    samples.reserveCapacity(Swift.min(capacity, 64))
                }
                samples.append(sample)
            } else {
                samples[writeIndex] = sample
                writeIndex = (writeIndex + 1) % capacity
            }
        }
    }

    var mean: Double {
        count > 0 ? (sum / Double(count)) : 0.0
    }

    var p50: Double {
        percentile(0.50)
    }

    var p95: Double {
        percentile(0.95)
    }

    public var p99: Double {
        percentile(0.99)
    }

    func percentile(_ p: Double) -> Double {
        guard !samples.isEmpty else { return 0.0 }
        let sorted = samples.sorted()
        let clampedP = Swift.min(Swift.max(p, 0.0), 1.0)
        let rank = Int(ceil(clampedP * Double(sorted.count))) - 1
        let idx = Swift.min(Swift.max(rank, 0), sorted.count - 1)
        return sorted[idx]
    }

    func countOver(_ threshold: Double) -> Int {
        var hits = 0
        for value in samples where value > threshold {
            hits += 1
        }
        return hits
    }

    mutating func reset() {
        samples.removeAll(keepingCapacity: true)
        writeIndex = 0
        count = 0
        max = 0.0
        sum = 0.0
    }
}

enum KvmMouseFlushSource: String, Equatable, Sendable {
    case push
    case timer
    case immediate
}

struct KvmTelemetryBucket: Equatable, Sendable {
    var hidGapMs: KvmLatencyStats
    var tapQueueDelayMs: KvmLatencyStats
    var emitGapMs: KvmLatencyStats
    var sendQueueWaitMs: KvmLatencyStats
    var sendCallMs: KvmLatencyStats

    var mouseMoveEvents: Int = 0
    var hidGapOver8Count: Int = 0
    var hidGapOver16Count: Int = 0
    var hidMaxActiveGapMs: Double = 0
    var hidStallOver40Count: Int = 0
    var hidStallOver80Count: Int = 0
    var hidStallOver150Count: Int = 0
    var emitMaxActiveGapMs: Double = 0
    var emitStallOver40Count: Int = 0
    var emitStallOver80Count: Int = 0
    var emitStallOver150Count: Int = 0
    public var mainStallOver16Count: Int = 0
    public var mainStallOver40Count: Int = 0
    public var mainStallOver80Count: Int = 0
    public var mainStallMaxMs: Double = 0
    var pushFlushCount: Int = 0
    var timerFlushCount: Int = 0
    var immediateFlushCount: Int = 0
    var beat5to7Count: Int = 0
    var armedFrames: Int = 0
    var modReconcileFixes: Int = 0
    var keyEvents: Int = 0
    var buttonEvents: Int = 0
    var wheelEvents: Int = 0

    init(sampleCapacity: Int = 512) {
        self.hidGapMs = KvmLatencyStats(capacity: sampleCapacity)
        self.tapQueueDelayMs = KvmLatencyStats(capacity: sampleCapacity)
        self.emitGapMs = KvmLatencyStats(capacity: sampleCapacity)
        self.sendQueueWaitMs = KvmLatencyStats(capacity: sampleCapacity)
        self.sendCallMs = KvmLatencyStats(capacity: sampleCapacity)
    }

    /// 连续活跃移动期的有效输入回报率（Hz）；无连续间隔采样时返回 0。
    var effectiveInputHz: Double {
        guard hidGapMs.count > 0, hidGapMs.mean > 0.0 else { return 0.0 }
        return 1000.0 / hidGapMs.mean
    }

    var hasActivityOrAnomaly: Bool {
        mouseMoveEvents > 0
            || hidMaxActiveGapMs > 0
            || hidStallOver40Count > 0
            || hidStallOver80Count > 0
            || hidStallOver150Count > 0
            || emitMaxActiveGapMs > 0
            || emitStallOver40Count > 0
            || emitStallOver80Count > 0
            || emitStallOver150Count > 0
            || mainStallOver16Count > 0
            || mainStallOver40Count > 0
            || mainStallOver80Count > 0
            || pushFlushCount > 0
            || timerFlushCount > 0
            || immediateFlushCount > 0
            || keyEvents > 0
            || buttonEvents > 0
            || wheelEvents > 0
            || sendQueueWaitMs.count > 0
            || armedFrames > 0
            || modReconcileFixes > 0
    }

    mutating func reset() {
        hidGapMs.reset()
        tapQueueDelayMs.reset()
        emitGapMs.reset()
        sendQueueWaitMs.reset()
        sendCallMs.reset()
        mouseMoveEvents = 0
        hidGapOver8Count = 0
        hidGapOver16Count = 0
        hidMaxActiveGapMs = 0
        hidStallOver40Count = 0
        hidStallOver80Count = 0
        hidStallOver150Count = 0
        emitMaxActiveGapMs = 0
        emitStallOver40Count = 0
        emitStallOver80Count = 0
        emitStallOver150Count = 0
        mainStallOver16Count = 0
        mainStallOver40Count = 0
        mainStallOver80Count = 0
        mainStallMaxMs = 0
        pushFlushCount = 0
        timerFlushCount = 0
        immediateFlushCount = 0
        beat5to7Count = 0
        armedFrames = 0
        modReconcileFixes = 0
        keyEvents = 0
        buttonEvents = 0
        wheelEvents = 0
    }
}

struct KvmSessionTelemetryTracker: Equatable, Sendable {
    /// 超过该毫秒数的相邻鼠标移动间隔不计入连续移动 `hidGapMs` / `emitGapMs` 常规直方图（避免污染回报率均值）。
    static let maxContinuousGapMs: Double = 250.0
    /// 活跃长停顿统计上限（ms）：250ms–1500ms 之间的真实 AirDrop/无线跳频停顿单独纳入停顿统计，>1500ms 视为停手空闲。
    public static let maxActiveStallGapMs: Double = 1_500.0
    /// 忽略明显异常的排队延迟（例如合成事件 timestamp=0 或时钟跳变）。
    static let maxPlausibleTapQueueDelayMs: Double = 10_000.0

    private(set) var window: KvmTelemetryBucket
    private(set) var sessionTotal: KvmTelemetryBucket
    private var lastMouseEventNs: UInt64?
    private var lastMouseEmitMs: Double?

    init(sampleCapacity: Int = 512) {
        self.window = KvmTelemetryBucket(sampleCapacity: sampleCapacity)
        self.sessionTotal = KvmTelemetryBucket(sampleCapacity: sampleCapacity)
    }

    /// 记录一次跨屏态鼠标移动事件（由归一化后的纳秒时间戳与当前单调纳秒时钟计算 HID 间隔、长停顿与 Tap 排队延迟）。
    /// 返回本次有效样本的 `queueDelayMs`（若样本无效返回 `nil`）。
    @discardableResult
    mutating func recordMouseMoveEvent(eventTimestampNs: UInt64, nowNs: UInt64) -> Double? {
        window.mouseMoveEvents += 1
        sessionTotal.mouseMoveEvents += 1

        guard eventTimestampNs > 0 else {
            return nil
        }
        if let prevNs = lastMouseEventNs, eventTimestampNs >= prevNs {
            let gapMs = Double(eventTimestampNs - prevNs) / 1_000_000.0
            if gapMs > 0.0 && gapMs <= Self.maxContinuousGapMs {
                window.hidGapMs.record(gapMs)
                sessionTotal.hidGapMs.record(gapMs)
                if gapMs > 8.0 {
                    window.hidGapOver8Count += 1
                    sessionTotal.hidGapOver8Count += 1
                }
                if gapMs > 16.0 {
                    window.hidGapOver16Count += 1
                    sessionTotal.hidGapOver16Count += 1
                }
            }
            if gapMs > 0.0 && gapMs <= Self.maxActiveStallGapMs {
                if gapMs > window.hidMaxActiveGapMs {
                    window.hidMaxActiveGapMs = gapMs
                }
                if gapMs > sessionTotal.hidMaxActiveGapMs {
                    sessionTotal.hidMaxActiveGapMs = gapMs
                }
                if gapMs > 40.0 {
                    window.hidStallOver40Count += 1
                    sessionTotal.hidStallOver40Count += 1
                }
                if gapMs > 80.0 {
                    window.hidStallOver80Count += 1
                    sessionTotal.hidStallOver80Count += 1
                }
                if gapMs > 150.0 {
                    window.hidStallOver150Count += 1
                    sessionTotal.hidStallOver150Count += 1
                }
            }
        }
        lastMouseEventNs = eventTimestampNs

        let queueDelayMs: Double?
        if nowNs >= eventTimestampNs {
            queueDelayMs = Double(nowNs - eventTimestampNs) / 1_000_000.0
        } else if (eventTimestampNs - nowNs) <= 1_000_000 {
            // 允许 <= 1ms 的转换/舍入微偏，钳位为 0.0ms 而非丢弃
            queueDelayMs = 0.0
        } else {
            queueDelayMs = nil
        }
        if let queueDelayMs, queueDelayMs <= Self.maxPlausibleTapQueueDelayMs {
            window.tapQueueDelayMs.record(queueDelayMs)
            sessionTotal.tapQueueDelayMs.record(queueDelayMs)
            return queueDelayMs
        }
        return nil
    }

    /// 记录一次包含鼠标相对位移的 `0x32` 批次发出时刻与触发来源（前沿 push / 对齐定时器 timer / 按键前 immediate）。
    mutating func recordMouseBatchEmit(atMs nowMs: Double, source: KvmMouseFlushSource) {
        if let prevEmit = lastMouseEmitMs, nowMs >= prevEmit {
            let gapMs = nowMs - prevEmit
            if gapMs <= Self.maxContinuousGapMs {
                window.emitGapMs.record(gapMs)
                sessionTotal.emitGapMs.record(gapMs)
                if gapMs >= 5.0 && gapMs <= 7.5 {
                    window.beat5to7Count += 1
                    sessionTotal.beat5to7Count += 1
                }
            }
            if gapMs > 0.0 && gapMs <= Self.maxActiveStallGapMs {
                if gapMs > window.emitMaxActiveGapMs {
                    window.emitMaxActiveGapMs = gapMs
                }
                if gapMs > sessionTotal.emitMaxActiveGapMs {
                    sessionTotal.emitMaxActiveGapMs = gapMs
                }
                if gapMs > 40.0 {
                    window.emitStallOver40Count += 1
                    sessionTotal.emitStallOver40Count += 1
                }
                if gapMs > 80.0 {
                    window.emitStallOver80Count += 1
                    sessionTotal.emitStallOver80Count += 1
                }
                if gapMs > 150.0 {
                    window.emitStallOver150Count += 1
                    sessionTotal.emitStallOver150Count += 1
                }
            }
        }
        lastMouseEmitMs = nowMs

        switch source {
        case .push:
            window.pushFlushCount += 1
            sessionTotal.pushFlushCount += 1
        case .timer:
            window.timerFlushCount += 1
            sessionTotal.timerFlushCount += 1
        case .immediate:
            window.immediateFlushCount += 1
            sessionTotal.immediateFlushCount += 1
        }
    }

    /// 记录单次 `keepalivePumpQueue` 排队等待与 `Darwin.send` 耗时（ms）。
    mutating func recordSendSample(queueWaitMs: Double, sendCallMs: Double) {
        window.sendQueueWaitMs.record(queueWaitMs)
        sessionTotal.sendQueueWaitMs.record(queueWaitMs)
        window.sendCallMs.record(sendCallMs)
        sessionTotal.sendCallMs.record(sendCallMs)
    }

    /// 合并从后台发送队列批量排空的发送耗时统计（免每帧跨线程锁争用）。
    mutating func mergeSendTelemetry(queueWait: KvmLatencyStats, sendCall: KvmLatencyStats) {
        window.sendQueueWaitMs.merge(queueWait)
        sessionTotal.sendQueueWaitMs.merge(queueWait)
        window.sendCallMs.merge(sendCall)
        sessionTotal.sendCallMs.merge(sendCall)
    }

    mutating func recordArmedFrame() {
        window.armedFrames += 1
        sessionTotal.armedFrames += 1
    }

    mutating func recordModReconcileFix() {
        window.modReconcileFixes += 1
        sessionTotal.modReconcileFixes += 1
    }

    mutating func recordKeyEvent() {
        window.keyEvents += 1
        sessionTotal.keyEvents += 1
    }

    mutating func recordButtonEvent() {
        window.buttonEvents += 1
        sessionTotal.buttonEvents += 1
    }

    mutating func recordWheelEvent() {
        window.wheelEvents += 1
        sessionTotal.wheelEvents += 1
    }

    /// 记录主线程 50ms 快心跳定时器相邻回调实际间隔，量化主线程卡顿（丢弃 >10s 的休眠/唤醒跳变）。
    public mutating func recordMainThreadHeartbeatInterval(actualDtMs: Double, expectedDtMs: Double) {
        guard actualDtMs.isFinite, expectedDtMs.isFinite, actualDtMs >= 0.0, expectedDtMs > 0.0 else {
            return
        }
        let stallMs = max(0.0, actualDtMs - expectedDtMs)
        guard stallMs <= Self.maxPlausibleTapQueueDelayMs else {
            return
        }
        if stallMs > window.mainStallMaxMs {
            window.mainStallMaxMs = stallMs
        }
        if stallMs > sessionTotal.mainStallMaxMs {
            sessionTotal.mainStallMaxMs = stallMs
        }
        if stallMs > 16.0 {
            window.mainStallOver16Count += 1
            sessionTotal.mainStallOver16Count += 1
        }
        if stallMs > 40.0 {
            window.mainStallOver40Count += 1
            sessionTotal.mainStallOver40Count += 1
        }
        if stallMs > 80.0 {
            window.mainStallOver80Count += 1
            sessionTotal.mainStallOver80Count += 1
        }
    }

    /// 滚动重置 2 秒窗口（保留会话累计统计与跨窗口相邻事件时间戳，消除窗口边界伪毛刺）。
    mutating func rotateWindow() {
        window.reset()
    }

    mutating func reset() {
        window.reset()
        sessionTotal.reset()
        lastMouseEventNs = nil
        lastMouseEmitMs = nil
    }

    /// 格式化当前 2 秒窗口紧凑单行遥测日志（严禁输出任何按键字符或键码）。
    func formatWindowSummary(sessionId: UInt32, windowSec: Double) -> String {
        Self.formatBucket(
            prefix: String(format: "Soft KVM 遥测[#%u %.1fs]", sessionId, max(0.0, windowSec)),
            bucket: window
        )
    }

    /// 格式化整段跨屏会话退出时的紧凑单行汇总遥测日志。
    func formatSessionSummary(sessionId: UInt32, totalSec: Double) -> String {
        Self.formatBucket(
            prefix: String(format: "Soft KVM 遥测汇总[#%u %.1fs]", sessionId, max(0.0, totalSec)),
            bucket: sessionTotal
        )
    }

    private static func formatBucket(prefix: String, bucket: KvmTelemetryBucket) -> String {
        guard bucket.hasActivityOrAnomaly else {
            return "\(prefix) idle"
        }
        let hidPart: String
        if bucket.hidGapMs.count > 0 {
            hidPart = String(
                format: "hid=%.0fHz(n=%d p50=%.1f p95=%.1f max=%.1f >8=%d >16=%d)",
                bucket.effectiveInputHz,
                bucket.mouseMoveEvents,
                bucket.hidGapMs.p50,
                bucket.hidGapMs.p95,
                bucket.hidGapMs.max,
                bucket.hidGapOver8Count,
                bucket.hidGapOver16Count
            )
        } else {
            hidPart = "hid=0Hz(n=\(bucket.mouseMoveEvents))"
        }

        let tapPart: String
        if bucket.tapQueueDelayMs.count > 0 {
            tapPart = String(
                format: "tapQ=%.1f/%.1f/%.1f/%.1fms",
                bucket.tapQueueDelayMs.p50,
                bucket.tapQueueDelayMs.p95,
                bucket.tapQueueDelayMs.p99,
                bucket.tapQueueDelayMs.max
            )
        } else {
            tapPart = "tapQ=n/a"
        }

        let emitPart: String
        if bucket.emitGapMs.count > 0 {
            emitPart = String(
                format: "emit=%.1f/%.1f/%.1fms(push=%d,tmr=%d,imm=%d,beat5-7=%d)",
                bucket.emitGapMs.p50,
                bucket.emitGapMs.p95,
                bucket.emitGapMs.max,
                bucket.pushFlushCount,
                bucket.timerFlushCount,
                bucket.immediateFlushCount,
                bucket.beat5to7Count
            )
        } else {
            emitPart = "emit=n/a(push=\(bucket.pushFlushCount),tmr=\(bucket.timerFlushCount),imm=\(bucket.immediateFlushCount),beat5-7=\(bucket.beat5to7Count))"
        }

        let sendQPart: String
        if bucket.sendQueueWaitMs.count > 0 {
            sendQPart = String(
                format: "sendQ=%.1f/%.1f/%.1fms",
                bucket.sendQueueWaitMs.p50,
                bucket.sendQueueWaitMs.p95,
                bucket.sendQueueWaitMs.max
            )
        } else {
            sendQPart = "sendQ=n/a"
        }

        let sendPart: String
        if bucket.sendCallMs.count > 0 {
            sendPart = String(
                format: "send=%.1f/%.1f/%.1fms",
                bucket.sendCallMs.p50,
                bucket.sendCallMs.p95,
                bucket.sendCallMs.max
            )
        } else {
            sendPart = "send=n/a"
        }

        let hidStallPart = String(
            format: "hidStall(>40/80/150/max)=%d/%d/%d/%.1fms",
            bucket.hidStallOver40Count,
            bucket.hidStallOver80Count,
            bucket.hidStallOver150Count,
            bucket.hidMaxActiveGapMs
        )
        let emitStallPart = String(
            format: "emitStall(>40/80/150/max)=%d/%d/%d/%.1fms",
            bucket.emitStallOver40Count,
            bucket.emitStallOver80Count,
            bucket.emitStallOver150Count,
            bucket.emitMaxActiveGapMs
        )
        let mainStallPart = String(
            format: "mainStall(>16/40/80/max)=%d/%d/%d/%.1fms",
            bucket.mainStallOver16Count,
            bucket.mainStallOver40Count,
            bucket.mainStallOver80Count,
            bucket.mainStallMaxMs
        )

        return "\(prefix) \(hidPart) \(tapPart) \(emitPart) \(sendQPart) \(sendPart) armed=\(bucket.armedFrames) modFix=\(bucket.modReconcileFixes) ev=k:\(bucket.keyEvents),b:\(bucket.buttonEvents),w:\(bucket.wheelEvents) \(hidStallPart) \(emitStallPart) \(mainStallPart)"
    }
}

// MARK: - 跨屏态光标漂移检测护栏（防 AirDrop/前台应用激活导致 WindowServer 偷偷重关联硬件光标）

public struct KvmCursorDriftGuard: Equatable, Sendable {
    public let driftThresholdPoints: Double
    public let reassertCooldownSeconds: Double
    public let enterGraceSeconds: Double
    /// 原地停泊（非拖拽）跨入后的初始短惯性宽限窗（150ms），吸收 WindowServer 残余惯性帧贴边位移
    public let inPlaceInertiaGraceSeconds: Double
    /// 原地停泊（非拖拽）初始短惯性宽限窗内允许平滑刷新基准的最大位移（16pt）
    public let inPlaceInertiaTolerancePoints: Double
    /// 原地停泊（非拖拽）超过宽限窗后触发单次 `mode=onceOnly` 重申的真实漂移阈值（24pt）
    public let inPlaceDriftThresholdPoints: Double

    private(set) var capturedAtUptime: Double?
    private(set) var graceUntilUptime: Double?
    private(set) var anchorEventLocation: CGPoint?
    private(set) var inPlaceBaselineLocation: CGPoint?
    private(set) var lastReassertUptime: Double?

    public init(
        driftThresholdPoints: Double = 2.0,
        reassertCooldownSeconds: Double = 0.20,
        enterGraceSeconds: Double = 0.08,
        inPlaceInertiaGraceSeconds: Double = 0.15,
        inPlaceInertiaTolerancePoints: Double = 16.0,
        inPlaceDriftThresholdPoints: Double = 24.0
    ) {
        self.driftThresholdPoints = max(0.0, driftThresholdPoints)
        self.reassertCooldownSeconds = max(0.0, reassertCooldownSeconds)
        self.enterGraceSeconds = max(0.0, enterGraceSeconds)
        self.inPlaceInertiaGraceSeconds = max(0.0, inPlaceInertiaGraceSeconds)
        self.inPlaceInertiaTolerancePoints = max(0.0, inPlaceInertiaTolerancePoints)
        self.inPlaceDriftThresholdPoints = max(0.0, inPlaceDriftThresholdPoints)
    }

    public mutating func markCaptured(atUptime nowUptime: Double) {
        capturedAtUptime = nowUptime
        graceUntilUptime = nowUptime + enterGraceSeconds
        anchorEventLocation = nil
        inPlaceBaselineLocation = nil
        lastReassertUptime = nil
    }

    public mutating func markReasserted(atUptime nowUptime: Double) {
        graceUntilUptime = nowUptime + enterGraceSeconds
        anchorEventLocation = nil
        inPlaceBaselineLocation = nil
    }

    public mutating func reset() {
        capturedAtUptime = nil
        graceUntilUptime = nil
        anchorEventLocation = nil
        inPlaceBaselineLocation = nil
        lastReassertUptime = nil
    }

    /// 跨屏态光标漂移判定：
    /// - `hasActiveDeferredDrag == true`（默认，兼容既有拖拽/安全停泊语义）：保留严格的 `enterGraceSeconds (80ms)` 与 `driftThresholdPoints (2.0pt)` 保护；
    /// - `hasActiveDeferredDrag == false`（原地停泊非拖拽）：
    ///   1) 跨入后 `<= 150ms` 短惯性宽限窗内，若距停泊基准位移 `<= 16pt`，绝不触发重申并平滑刷新锚点基准；
    ///   2) 超过宽限窗后，仅当位移真正持续大幅离开停泊区（`> 24pt`）时才触发一次 `mode=onceOnly` 重申。
    public mutating func shouldReassert(
        eventLocation: CGPoint,
        nowUptime: Double,
        hasActiveDeferredDrag: Bool = true
    ) -> Bool {
        guard eventLocation.x.isFinite, eventLocation.y.isFinite else {
            return false
        }

        if !hasActiveDeferredDrag {
            if let capturedAt = capturedAtUptime,
               (nowUptime - capturedAt) <= inPlaceInertiaGraceSeconds {
                if inPlaceBaselineLocation == nil {
                    inPlaceBaselineLocation = eventLocation
                    anchorEventLocation = eventLocation
                    return false
                }
                if let baseline = inPlaceBaselineLocation {
                    let inertiaDrift = hypot(
                        Double(eventLocation.x - baseline.x),
                        Double(eventLocation.y - baseline.y)
                    )
                    if inertiaDrift.isFinite && inertiaDrift <= inPlaceInertiaTolerancePoints {
                        anchorEventLocation = eventLocation
                    }
                }
                return false
            }

            if let graceUntil = graceUntilUptime, nowUptime < graceUntil {
                return false
            }
            guard let anchor = anchorEventLocation else {
                anchorEventLocation = eventLocation
                if inPlaceBaselineLocation == nil {
                    inPlaceBaselineLocation = eventLocation
                }
                return false
            }
            let drift = hypot(Double(eventLocation.x - anchor.x), Double(eventLocation.y - anchor.y))
            guard drift.isFinite, drift > inPlaceDriftThresholdPoints else {
                return false
            }
            if let lastReassert = lastReassertUptime, (nowUptime - lastReassert) < reassertCooldownSeconds {
                return false
            }
            lastReassertUptime = nowUptime
            anchorEventLocation = nil
            inPlaceBaselineLocation = nil
            graceUntilUptime = nowUptime + enterGraceSeconds
            return true
        }

        if let graceUntil = graceUntilUptime, nowUptime < graceUntil {
            return false
        }
        guard let anchor = anchorEventLocation else {
            anchorEventLocation = eventLocation
            return false
        }
        let drift = hypot(Double(eventLocation.x - anchor.x), Double(eventLocation.y - anchor.y))
        guard drift.isFinite, drift > driftThresholdPoints else {
            return false
        }
        if let lastReassert = lastReassertUptime, (nowUptime - lastReassert) < reassertCooldownSeconds {
            return false
        }
        lastReassertUptime = nowUptime
        anchorEventLocation = nil
        graceUntilUptime = nowUptime + enterGraceSeconds
        return true
    }

    /// 跨屏态漂移重申时的停泊点策略：
    /// - 常规跨屏态（`hasActiveDeferredDrag == false`）：严禁传入 `warpTo` 调用 `CGWarpMouseCursorPosition`（返回 `nil`），
    ///   仅维持隐藏平衡计数，彻底根除后台态每秒 WindowServer 150~230ms 全局输入抑制（`hidStall`）；
    /// - 延迟文件拖拽跨屏挂起态（`hasActiveDeferredDrag == true`）：按需停泊至安全停泊点防误投。
    public static func reassertWarpTarget(
        lastParkingPoint: CGPoint?,
        hasActiveDeferredDrag: Bool
    ) -> CGPoint? {
        hasActiveDeferredDrag ? lastParkingPoint : nil
    }

    /// 后台态常规跨屏漂移重申预算：
    /// - 延迟文件拖拽挂起态（`hasActiveDeferredDrag == true`）：允许持续按需停泊，防止本地拖拽触发弹簧文件夹；
    /// - 常规跨屏态（`hasActiveDeferredDrag == false`）：单次会话最多重申 1 次（应对前台临时弹窗打断）；
    ///   若 WindowServer 在后台持续忽略 `CGAssociateMouseAndMouseCursorPosition(0)`，禁止 5Hz 反复调用触发 150~700ms `hidStall`。
    public static func shouldExecuteDriftReassert(
        hasActiveDeferredDrag: Bool,
        nonDragReassertCount: Int
    ) -> Bool {
        hasActiveDeferredDrag || nonDragReassertCount < 1
    }
}

/// 跨屏返回或零跳变交接执行 `CGWarpMouseCursorPosition` 后的有界空间收敛围栏：
/// - 不仅丢弃 `eventTimestampNs < warpTimestampNs` 的旧硬件帧，
/// - 在有界 `45ms` 窗口内，若 `preWarpOrigin` 与 `targetPoint` 相距 `>= 24pt`（例如夹心跨屏从右屏锚点返回左屏落点），
///   当 WindowServer 异步 Warp 尚未落位、上报 `event.location` 仍贴近 `preWarpOrigin` 时，将其判定为陈旧未收敛帧，
///   严防 `1000Hz` 高速横扫返回瞬间旧屏幕坐标误触发对侧共线接缝反弹（#564 -> #565）。
public struct KvmReturnWarpSpatialFence: Equatable, Sendable {
    public static let defaultWindowNs: UInt64 = 45_000_000
    public static let minOriginTargetSeparationPt: Double = 24.0
    public static let convergenceRadiusPt: Double = 32.0

    public private(set) var warpTimestampNs: UInt64 = 0
    public private(set) var preWarpOrigin: CGPoint?
    public private(set) var targetPoint: CGPoint = .zero
    public private(set) var windowNs: UInt64 = Self.defaultWindowNs
    public private(set) var isArmed: Bool = false

    public init() {}

    public mutating func reset() {
        isArmed = false
        warpTimestampNs = 0
        preWarpOrigin = nil
        targetPoint = .zero
    }

    public mutating func arm(
        from preOrigin: CGPoint?,
        to target: CGPoint,
        warpTimestampNs: UInt64,
        windowNs: UInt64 = Self.defaultWindowNs
    ) {
        self.warpTimestampNs = warpTimestampNs
        self.preWarpOrigin = preOrigin
        self.targetPoint = target
        self.windowNs = windowNs
        self.isArmed = warpTimestampNs > 0
    }

    public mutating func shouldIgnoreStaleFrame(
        location: CGPoint,
        eventTimestampNs: UInt64,
        nowNs: UInt64
    ) -> Bool {
        guard isArmed else { return false }
        if eventTimestampNs > 0 && eventTimestampNs < warpTimestampNs {
            return true
        }
        let refNs = max(eventTimestampNs, nowNs)
        if refNs > warpTimestampNs && (refNs - warpTimestampNs) > windowNs {
            reset()
            return false
        }
        if let origin = preWarpOrigin {
            let sep = hypot(Double(targetPoint.x - origin.x), Double(targetPoint.y - origin.y))
            if sep >= Self.minOriginTargetSeparationPt {
                let distToTarget = hypot(Double(location.x - targetPoint.x), Double(location.y - targetPoint.y))
                let distToOrigin = hypot(Double(location.x - origin.x), Double(location.y - origin.y))
                if distToTarget <= Self.convergenceRadiusPt {
                    reset()
                    return false
                }
                if distToOrigin < distToTarget && distToOrigin <= Self.convergenceRadiusPt {
                    return true
                }
            }
        }
        reset()
        return false
    }
}

/// 吸收 macOS `CGWarpMouseCursorPosition` 注入到紧随其后的首帧硬件 `CGEvent` 的虚假位移跳变 `(warpTarget - preWarpPos)`，
/// 以及跨入远端焦点态（含非安全停泊原地隐藏）后首帧非零 HID 到达前的 OS 合成/解绑巨幅伪跳变（如 `d=(-282, -13)`、`(-921, +1051)`）：
/// - 实测 macOS 26/27 WindowServer 在后台未真正解耦时调用 `CGWarpMouseCursorPosition(park)`，
///   紧接着的首帧硬件鼠标事件（`dt = +0.1..+2.4ms`）会携带 `delta ≈ (park - preWarp) + realDelta`；
/// - 跨入远端焦点态后，`PendingPostEnterSpikeGuard` 在首次观测到非零物理 HID 帧前不因 600ms 墙钟超时提前撤防，
///   超过 600ms 后的延迟首帧尖峰会被吞掉并保留 80ms 尾窗（最多连续吞 2 帧），遇正常帧则立即撤防；
/// - 正常高速物理手扫（单轴 `<= 250`，如 `(-15, 2)`、`(-60, 10)`）100% 零延迟放行。
public struct KvmPostWarpDeltaFilter: Equatable, Sendable {
    public struct PendingWarp: Equatable, Sendable {
        public let expectedDeltaX: Double
        public let expectedDeltaY: Double
        public let warpTimestampNs: UInt64
        public var observedNonZeroPostFrames: Int
    }

    public struct PendingPostEnterSpikeGuard: Equatable, Sendable {
        public let enterTimestampNs: UInt64
        public let maxWindowNs: UInt64
        public let postSpikeTailWindowNs: UInt64
        public let spikeAxisThreshold: Int32
        public let maxObservedFrames: Int
        public let maxConsecutivePostWindowSpikes: Int
        public var observedNonZeroFrames: Int
        public var lastSpikeTimestampNs: UInt64
        public var consecutiveSpikes: Int
    }

    public static let defaultMaxWindowNs: UInt64 = 120_000_000
    public static let defaultMaxObservedFrames: Int = 4
    public static let defaultPostEnterSpikeWindowNs: UInt64 = 600_000_000
    public static let defaultPostEnterSpikeTailWindowNs: UInt64 = 80_000_000
    public static let defaultPostEnterSpikeThreshold: Int32 = 250
    public static let defaultPostEnterMaxObservedFrames: Int = 6
    public static let defaultMaxConsecutivePostWindowSpikes: Int = 2

    public private(set) var pendingWarp: PendingWarp?
    public private(set) var pendingPostEnterSpike: PendingPostEnterSpikeGuard?

    public init() {}

    public var isArmed: Bool { pendingWarp != nil }
    public var isPostEnterSpikeGuardArmed: Bool { pendingPostEnterSpike != nil }

    public mutating func reset() {
        pendingWarp = nil
        pendingPostEnterSpike = nil
    }

    public mutating func disarmPostEnterSpikeGuard() {
        pendingPostEnterSpike = nil
    }

    public mutating func arm(from preWarpPoint: CGPoint, to targetPoint: CGPoint, warpTimestampNs: UInt64) {
        let wx = Double(targetPoint.x - preWarpPoint.x)
        let wy = Double(targetPoint.y - preWarpPoint.y)
        guard wx.isFinite, wy.isFinite else {
            pendingWarp = nil
            return
        }
        guard hypot(wx, wy) >= 4.0 else {
            pendingWarp = nil
            return
        }
        pendingWarp = PendingWarp(
            expectedDeltaX: wx,
            expectedDeltaY: wy,
            warpTimestampNs: warpTimestampNs,
            observedNonZeroPostFrames: 0
        )
    }

    /// 武装跨入后通用首帧巨幅伪跳变熔断护栏（无论是否菜单栏安全停泊，每次 `captureLocalCursor` 均须武装）。
    public mutating func armPostEnterSpikeGuard(
        enterTimestampNs: UInt64,
        maxWindowNs: UInt64 = defaultPostEnterSpikeWindowNs,
        postSpikeTailWindowNs: UInt64 = defaultPostEnterSpikeTailWindowNs,
        spikeAxisThreshold: Int32 = defaultPostEnterSpikeThreshold,
        maxObservedFrames: Int = defaultPostEnterMaxObservedFrames,
        maxConsecutivePostWindowSpikes: Int = defaultMaxConsecutivePostWindowSpikes
    ) {
        pendingPostEnterSpike = PendingPostEnterSpikeGuard(
            enterTimestampNs: enterTimestampNs,
            maxWindowNs: maxWindowNs,
            postSpikeTailWindowNs: postSpikeTailWindowNs,
            spikeAxisThreshold: max(1, spikeAxisThreshold),
            maxObservedFrames: max(1, maxObservedFrames),
            maxConsecutivePostWindowSpikes: max(1, maxConsecutivePostWindowSpikes),
            observedNonZeroFrames: 0,
            lastSpikeTimestampNs: 0,
            consecutiveSpikes: 0
        )
    }

    /// 过滤一帧硬件鼠标位移：返回 `true` 表示该帧为 Warp 前残帧、Warp 污染跳变帧或跨入首帧 OS 巨幅伪跳变，应静默丢弃不向对端转发。
    public mutating func shouldDrop(dx: Int32, dy: Int32, eventTimestampNs: UInt64) -> Bool {
        if var pending = pendingWarp {
            if eventTimestampNs > 0 && pending.warpTimestampNs > 0 && eventTimestampNs < pending.warpTimestampNs {
                return true
            }
            if eventTimestampNs > 0 && pending.warpTimestampNs > 0,
               (eventTimestampNs - pending.warpTimestampNs) > Self.defaultMaxWindowNs {
                pendingWarp = nil
            } else if dx != 0 || dy != 0 {
                let fx = Double(dx)
                let fy = Double(dy)
                let warpMag = hypot(pending.expectedDeltaX, pending.expectedDeltaY)
                let rawMag = hypot(fx, fy)
                let resMag = hypot(fx - pending.expectedDeltaX, fy - pending.expectedDeltaY)
                let tol = (warpMag < 20.0) ? min(4.0, warpMag * 0.4) : max(64.0, warpMag * 0.25)

                if rawMag >= max(3.0, warpMag * 0.5) && resMag <= tol && resMag < rawMag * 0.5 {
                    pendingWarp = nil
                    return true
                }

                pending.observedNonZeroPostFrames += 1
                if pending.observedNonZeroPostFrames >= Self.defaultMaxObservedFrames {
                    pendingWarp = nil
                } else {
                    pendingWarp = pending
                }
            }
        }

        if var spike = pendingPostEnterSpike {
            let pastInitialWindow = eventTimestampNs > 0
                && spike.enterTimestampNs > 0
                && eventTimestampNs >= spike.enterTimestampNs
                && (eventTimestampNs - spike.enterTimestampNs) > spike.maxWindowNs
            let withinSpikeTailWindow = spike.lastSpikeTimestampNs > 0
                && eventTimestampNs >= spike.lastSpikeTimestampNs
                && (eventTimestampNs - spike.lastSpikeTimestampNs) <= spike.postSpikeTailWindowNs
                && spike.consecutiveSpikes < spike.maxConsecutivePostWindowSpikes

            if spike.observedNonZeroFrames > 0 && pastInitialWindow && !withinSpikeTailWindow {
                pendingPostEnterSpike = nil
                return false
            }

            if dx == 0 && dy == 0 {
                return false
            }

            let threshold = Int64(spike.spikeAxisThreshold)
            let isSpike = abs(Int64(dx)) > threshold || abs(Int64(dy)) > threshold
            spike.observedNonZeroFrames += 1

            if isSpike {
                spike.consecutiveSpikes += 1
                if eventTimestampNs > 0 {
                    spike.lastSpikeTimestampNs = eventTimestampNs
                }
                if pastInitialWindow {
                    if spike.consecutiveSpikes >= spike.maxConsecutivePostWindowSpikes
                        || spike.observedNonZeroFrames >= spike.maxObservedFrames {
                        pendingPostEnterSpike = nil
                    } else {
                        pendingPostEnterSpike = spike
                    }
                } else if spike.observedNonZeroFrames >= spike.maxObservedFrames {
                    pendingPostEnterSpike = nil
                } else {
                    pendingPostEnterSpike = spike
                }
                return true
            }

            spike.consecutiveSpikes = 0
            spike.lastSpikeTimestampNs = 0
            if pastInitialWindow || spike.observedNonZeroFrames >= spike.maxObservedFrames {
                pendingPostEnterSpike = nil
            } else {
                pendingPostEnterSpike = spike
            }
            return false
        }

        return false
    }
}

/// Fix 1：macOS 辅助功能权限与 CGEventTap 光标捕获铁闸（纯逻辑策略，供 `SoftKvmController` 与单元测试共享）
public enum SoftKvmCursorCaptureGate {
    public enum IncomingCrossingSyncDecision: Equatable, Sendable {
        case accept
        /// `wireReason` 务必保持协议兼容（Windows 端仅识别 `"peer_disabled"` 抑制重试风暴），`diagnosticReason` 供本地日志区分具体原因。
        case reject(wireReason: String, diagnosticReason: String)
    }

    public static let systemSettingsBundleId = "com.apple.systempreferences"

    /// 绝对安全铁闸：仅当已授予辅助功能权限且存在活跃 `CGEventTap` 时，才允许解耦/隐藏本地系统光标。
    public static func canCaptureCursor(axTrusted: Bool, hasActiveEventTap: Bool) -> Bool {
        axTrusted && hasActiveEventTap
    }

    /// 入站 `crossing_mode_sync` 权限与开关门控：
    /// - 关闭同步（`crossingActive == false`）始终放行以允许安全收敛回 `.locked`；
    /// - 开启同步（`crossingActive == true`）要求 `effectiveEnabled && axTrusted`，否则一律回发 `peer_disabled` 阻止对端重试风暴。
    public static func evaluateIncomingCrossingModeSync(
        crossingActive: Bool,
        effectiveEnabled: Bool,
        axTrusted: Bool
    ) -> IncomingCrossingSyncDecision {
        guard crossingActive else {
            return .accept
        }
        if !effectiveEnabled {
            return .reject(
                wireReason: SoftKvmToggleRejectReason.peerDisabled.rawValue,
                diagnosticReason: SoftKvmToggleRejectReason.peerDisabled.rawValue
            )
        }
        if !axTrusted {
            return .reject(
                wireReason: SoftKvmToggleRejectReason.peerDisabled.rawValue,
                diagnosticReason: "ax_untrusted"
            )
        }
        return .accept
    }

    /// 系统上下文切换（前台应用激活 / 空间切换）重申捕获门控：
    /// 严禁在权限/事件钩子失效或用户切至系统设置补授权时重申光标捕获。
    public static func canReassertOnWorkspaceContextChange(
        axTrusted: Bool,
        hasActiveEventTap: Bool,
        activatedBundleId: String?
    ) -> Bool {
        if !axTrusted && activatedBundleId == systemSettingsBundleId {
            return false
        }
        return canCaptureCursor(axTrusted: axTrusted, hasActiveEventTap: hasActiveEventTap)
    }
}

/// 实屏校准会话的驱动端仲裁与退出会话保持纯逻辑策略（v2 去角色化，保留默认参数向后兼容）
enum SoftKvmCalibrationPolicy {
    /// 启动本地实屏校准时确定驱动端 `activeDriverHostId`（SYMMETRIC_KVM_SPEC §6.2.4）：
    /// - 断连 -> 固定本机 `localHostId`；
    /// - `Locked` 独立态 -> 直接取用户点击发起校准的本机 `localHostId`（彻底无视旧 `persistentRole`）；
    /// - 合体态 -> 优先取当前活跃 `MotionLease` 持有端，其次取当前 `activeFocusHostId`，无显式传入时按状态回退。
    static func resolveActiveDriverHostId(
        localHostId: String,
        peerHostId: String?,
        peerConnected: Bool,
        currentState: SoftKvmState,
        isKvmEnabled: Bool,
        persistentRole: SoftKvmRole = .controller,
        activeLeaseOwnerHostId: String? = nil,
        activeFocusHostId: String? = nil
    ) -> String {
        _ = persistentRole
        guard peerConnected, let peerId = peerHostId, !peerId.isEmpty else {
            return localHostId
        }
        guard isKvmEnabled else {
            return localHostId
        }
        switch currentState {
        case .locked, .blockedNoPeerDisplay:
            return localHostId
        case .controlledByPeer:
            if let leaseOwner = activeLeaseOwnerHostId, !leaseOwner.isEmpty {
                return leaseOwner
            }
            if let focusHost = activeFocusHostId, !focusHost.isEmpty {
                return focusHost
            }
            return peerId
        case .crossedToPeer, .armedLocal:
            if let leaseOwner = activeLeaseOwnerHostId, !leaseOwner.isEmpty {
                return leaseOwner
            }
            if let focusHost = activeFocusHostId, !focusHost.isEmpty {
                return focusHost
            }
            return localHostId
        }
    }

    /// 退出校准会话时是否平滑保留当前在途 Soft KVM 会话（v2 去角色化版本）
    static func shouldPreserveSessionOnCalibrationExit(
        preserveRequested: Bool,
        isKvmEnabled: Bool
    ) -> Bool {
        preserveRequested && isKvmEnabled
    }

    /// 退出校准会话时是否平滑保留当前在途 Soft KVM 会话（向后兼容旧四参签名）
    static func shouldPreserveSessionOnCalibrationExit(
        preserveRequested: Bool,
        isKvmEnabled: Bool,
        persistentRole: SoftKvmRole,
        calibrationRoleOverride: SoftKvmRole?
    ) -> Bool {
        _ = persistentRole
        _ = calibrationRoleOverride
        return preserveRequested && isKvmEnabled
    }

    /// Fix 3：退出实屏校准后的自动入池与冷却退避策略（防 `abort_safety` / `preserveKvm=false` 退出 3ms 瞬时重入与冷却后静默劫持）
    struct CalibrationExitPoolPlan: Equatable, Sendable {
        let shouldPreserveSession: Bool
        let shouldEvaluateAutoPoolImmediately: Bool
        let autoPoolBackoffMs: Int64
        let suppressIncomingPoolSyncMs: Int64
        let shouldAutoReevaluateAfterBackoff: Bool
    }

    /// 异常退出实屏校准（`preserveRequested == false` / `abort_safety`）后的冷却退避窗口（2.0s）
    static let abortExitAutoPoolBackoffMs: Int64 = 2_000

    static func resolveCalibrationExitPoolPlan(
        preserveRequested: Bool,
        isKvmEnabled: Bool
    ) -> CalibrationExitPoolPlan {
        let shouldPreserve = shouldPreserveSessionOnCalibrationExit(
            preserveRequested: preserveRequested,
            isKvmEnabled: isKvmEnabled
        )
        if shouldPreserve {
            return CalibrationExitPoolPlan(
                shouldPreserveSession: true,
                shouldEvaluateAutoPoolImmediately: true,
                autoPoolBackoffMs: 0,
                suppressIncomingPoolSyncMs: 0,
                shouldAutoReevaluateAfterBackoff: false
            )
        }
        let cooldownMs = isKvmEnabled ? abortExitAutoPoolBackoffMs : 0
        return CalibrationExitPoolPlan(
            shouldPreserveSession: false,
            shouldEvaluateAutoPoolImmediately: false,
            autoPoolBackoffMs: cooldownMs,
            suppressIncomingPoolSyncMs: cooldownMs,
            shouldAutoReevaluateAfterBackoff: false
        )
    }

    /// 异常退出校准冷却窗口内，判定是否应抑制并发滞后的对端入池包（`crossing_mode_sync(active=true)` / 滞后 `0x30`）
    static func shouldSuppressIncomingPoolSyncDuringAbortCooldown(
        crossingActive: Bool,
        nowMs: Int64,
        cooldownUntilMs: Int64
    ) -> Bool {
        guard crossingActive, cooldownUntilMs > 0 else { return false }
        return nowMs < cooldownUntilMs
    }

    /// 免按键 `.locked` 态收到 `emergency_reclaim` 后的退避冷却窗口（毫秒）
    static let emergencyReclaimBackoffMs: Int64 = 600

    /// 实屏校准蓝边复合抓取热区：全边紧贴核心轨 `[0..32.0 pt]` ∪ 蓝段中点双向手柄胶囊热区 `[0..64.0 pt] × [mid - 52.0, mid + 52.0]`
    /// （短蓝缝 `< 96pt` 按胶囊缩放比例收窄手柄高度与深度，`< 36pt` 不绘胶囊仅保留核心轨）
    static let blueSeamCoreHotzonePt: Double = 32.0
    static let blueSeamHandleDepthPt: Double = 64.0
    static let blueSeamHandleHalfLengthPt: Double = 52.0
    static let blueSeamHandleFullSegmentMinPt: Double = 96.0
    static let blueSeamHandleMinSegmentPt: Double = 36.0

    static func isPointInBlueSeamHotzone(
        inwardDistPt: Double,
        tangentPt: Double,
        segmentStartPt: Double,
        segmentEndPt: Double
    ) -> Bool {
        let segLen = segmentEndPt - segmentStartPt
        guard segLen > 0.5 else { return false }
        // 1. 全边紧贴核心轨 [0..32.0 pt]（保留 2pt 贴边防抖容差）
        if inwardDistPt >= -2.0 && inwardDistPt <= blueSeamCoreHotzonePt
            && tangentPt >= segmentStartPt - 2.0 && tangentPt <= segmentEndPt + 2.0 {
            return true
        }
        // 2. 蓝段中点双向手柄胶囊热区 [0..64.0 pt] × [mid - 52.0, mid + 52.0]
        guard segLen >= blueSeamHandleMinSegmentPt else { return false }
        let scale = segLen >= blueSeamHandleFullSegmentMinPt ? 1.0 : (segLen / blueSeamHandleFullSegmentMinPt)
        let handleDepth = max(blueSeamCoreHotzonePt, 8.0 + (blueSeamHandleDepthPt - 8.0) * scale)
        let halfSpan = blueSeamHandleHalfLengthPt * scale
        let mid = (segmentStartPt + segmentEndPt) * 0.5
        return inwardDistPt >= -2.0 && inwardDistPt <= handleDepth
            && tangentPt >= mid - halfSpan && tangentPt <= mid + halfSpan
    }

    /// 蓝缝拖拽无截断切向累加器（纯函数）：
    /// - 竖缝仅累加 `deltaY`，横缝仅累加 `deltaX`；切向增量为 `0` 时保持原位绝不回跳；
    /// - `accumulatedTangentPt` 无上限截断（窄屏如 iPad Sidecar 也能单次拖完整条宽屏区间）；
    /// - `visualRailPoint` 仅用于读数胶囊/轨道指示，钳位在所拖屏幕边内 `2.0pt` 轨道上。
    static func accumulateSeamDrag(
        axis: WorkspaceSeamAxis,
        edge: PeerScreenEdge,
        displayBounds: CGRect,
        startCursorCGPoint: CGPoint,
        currentAccumulatedTangentPt: Double,
        currentVisualPoint: CGPoint,
        deltaX: Double,
        deltaY: Double
    ) -> (accumulatedTangentPt: Double, visualPoint: CGPoint, moved: Bool) {
        let tangentDelta: Double = (axis == .vertical) ? deltaY : deltaX
        guard abs(tangentDelta) > 1e-9 else {
            return (currentAccumulatedTangentPt, currentVisualPoint, false)
        }
        let nextAccum = currentAccumulatedTangentPt + tangentDelta
        var nextVisual = currentVisualPoint
        let minX = Double(displayBounds.minX) + 1.0
        let maxX = Double(displayBounds.minX) + max(Double(displayBounds.width) - 1.0, 1.0)
        let minY = Double(displayBounds.minY) + 1.0
        let maxY = Double(displayBounds.minY) + max(Double(displayBounds.height) - 1.0, 1.0)
        switch axis {
        case .vertical:
            let rawY = Double(startCursorCGPoint.y) + nextAccum
            nextVisual.y = CGFloat(PeerLayoutEngine.clamp(rawY, min: minY, max: maxY))
            nextVisual.x = CGFloat(
                edge == .left
                    ? (Double(displayBounds.minX) + 2.0)
                    : (Double(displayBounds.minX) + max(Double(displayBounds.width) - 2.0, 0.0))
            )
        case .horizontal:
            let rawX = Double(startCursorCGPoint.x) + nextAccum
            nextVisual.x = CGFloat(PeerLayoutEngine.clamp(rawX, min: minX, max: maxX))
            nextVisual.y = CGFloat(
                edge == .top
                    ? (Double(displayBounds.minY) + 2.0)
                    : (Double(displayBounds.minY) + max(Double(displayBounds.height) - 2.0, 0.0))
            )
        }
        return (nextAccum, nextVisual, true)
    }

    /// 根据无截断切向累加位移换算物理毫米偏移（mm）
    static func pointerDeltaMm(
        accumulatedTangentPt: Double,
        axis: WorkspaceSeamAxis,
        display: PeerDisplayDescriptor,
        placement: UnifiedDisplayPlacement
    ) -> Double {
        switch axis {
        case .vertical:
            let mmPerPt = placement.heightMm / max(display.boundsH, 1.0)
            return accumulatedTangentPt * mmPerPt
        case .horizontal:
            let mmPerPt = placement.widthMm / max(display.boundsW, 1.0)
            return accumulatedTangentPt * mmPerPt
        }
    }

    /// 蓝缝拖拽松手时的安全落点：默认距物理屏边内缩 `12.0pt`（落于蓝带热区内便于二次微调，且受校准阻尼墙保护绝不误跨屏）
    static func safeReleasePoint(
        dragCursorCGPoint: CGPoint,
        display: PeerDisplayDescriptor,
        edge: PeerScreenEdge,
        insetPt: Double = SoftKvmWireConstants.calibrationSeamReleaseInsetPt
    ) -> CGPoint {
        let minX = display.boundsX + 1.0
        let maxX = display.boundsX + max(display.boundsW - 1.0, 1.0)
        let minY = display.boundsY + 1.0
        let maxY = display.boundsY + max(display.boundsH - 1.0, 1.0)
        let clampedX = PeerLayoutEngine.clamp(Double(dragCursorCGPoint.x), min: minX, max: maxX)
        let clampedY = PeerLayoutEngine.clamp(Double(dragCursorCGPoint.y), min: minY, max: maxY)
        switch edge {
        case .left:
            return CGPoint(x: PeerLayoutEngine.clamp(display.boundsX + insetPt, min: minX, max: maxX), y: clampedY)
        case .right:
            return CGPoint(x: PeerLayoutEngine.clamp(display.boundsX + display.boundsW - insetPt, min: minX, max: maxX), y: clampedY)
        case .top:
            return CGPoint(x: clampedX, y: PeerLayoutEngine.clamp(display.boundsY + insetPt, min: minY, max: maxY))
        case .bottom:
            return CGPoint(x: clampedX, y: PeerLayoutEngine.clamp(display.boundsY + display.boundsH - insetPt, min: minY, max: maxY))
        }
    }

    /// 屏幕命中解析：优先严格无外扩矩形匹配（杜绝上下/左右紧邻同机屏前 1.5pt 被邻屏误抢），仅无精确命中时退回 `-1.5pt` 容差。
    static func matchDisplay(
        at cgPoint: CGPoint,
        in displays: [PeerDisplayDescriptor],
        tolerancePt: Double = 1.5
    ) -> PeerDisplayDescriptor? {
        if let exact = displays.first(where: { d in
            CGRect(x: d.boundsX, y: d.boundsY, width: d.boundsW, height: d.boundsH).contains(cgPoint)
        }) {
            return exact
        }
        return displays.first(where: { d in
            CGRect(x: d.boundsX, y: d.boundsY, width: d.boundsW, height: d.boundsH)
                .insetBy(dx: -tolerancePt, dy: -tolerancePt)
                .contains(cgPoint)
        })
    }
}

// MARK: - 校准模式单按 ESC 截停状态机（100% 吞掉 keyDown + autorepeat + 退出后配对 keyUp，2s 超时自清兜底）

enum KvmCalibrationEscDecision: Equatable, Sendable {
    case passThrough
    case swallowOnly
    case swallowAndExitCalibration
    case swallowAndRefreshTap
}

struct KvmCalibrationEscInterceptor: Equatable, Sendable {
    static let pendingUpTimeoutMs: Int64 = 2000

    private(set) var isPendingUp: Bool = false
    private(set) var armedAtMs: Int64 = 0

    mutating func handleKeyEvent(
        keyCode: UInt16,
        isKeyDown: Bool,
        isAutorepeat: Bool,
        isCalibrationActive: Bool,
        nowMs: Int64
    ) -> KvmCalibrationEscDecision {
        guard keyCode == UInt16(kVK_Escape) else {
            return .passThrough
        }

        if isCalibrationActive {
            if isKeyDown {
                if !isAutorepeat && !isPendingUp {
                    isPendingUp = true
                    armedAtMs = nowMs
                    return .swallowAndExitCalibration
                }
                return .swallowOnly
            } else {
                isPendingUp = false
                armedAtMs = 0
                return .swallowAndRefreshTap
            }
        }

        if isPendingUp {
            if nowMs - armedAtMs > Self.pendingUpTimeoutMs {
                isPendingUp = false
                armedAtMs = 0
                return .passThrough
            }
            if isKeyDown {
                return .swallowOnly
            } else {
                isPendingUp = false
                armedAtMs = 0
                return .swallowAndRefreshTap
            }
        }

        return .passThrough
    }

    @discardableResult
    mutating func expireIfNeeded(nowMs: Int64) -> Bool {
        guard isPendingUp, nowMs - armedAtMs > Self.pendingUpTimeoutMs else {
            return false
        }
        isPendingUp = false
        armedAtMs = 0
        return true
    }

    mutating func reset() {
        isPendingUp = false
        armedAtMs = 0
    }
}

// MARK: - 滚轮归一化与亚格小数累加器（120 单位 = 1 标准格，防高精度触控板吞零）

struct KvmScrollWheelAccumulator: Equatable, Sendable {
    private(set) var outRemX: Double = 0
    private(set) var outRemY: Double = 0
    private(set) var inRemX: Double = 0
    private(set) var inRemY: Double = 0

    mutating func reset() {
        outRemX = 0
        outRemY = 0
        inRemX = 0
        inRemY = 0
    }

    /// 发送端（macOS -> Wire）：将 macOS 滚轮/触控板增量归一化到传统非反转极性（`+120` = 向上，`-120` = 向下）。
    /// - Parameters:
    ///   - deltaX: 水平增量（连续模式下为点/像素，离散模式下为行数/格数）
    ///   - deltaY: 垂直增量（macOS 滚动事件方向；若 `isNaturalScrolling == true` 则取反还原为传统方向）
    ///   - isContinuous: `true` 表示触控板/高精度平滑滚动，`false` 表示机械滚轮刻度
    ///   - isNaturalScrolling: 发送端事件是否已由 macOS 施加“自然滚动”方向反转
    mutating func encodeOutgoing(
        deltaX: Double,
        deltaY: Double,
        isContinuous: Bool,
        isNaturalScrolling: Bool
    ) -> (wireX: Int32, wireY: Int32)? {
        let sign: Double = isNaturalScrolling ? -1.0 : 1.0
        let effX: Double
        let effY: Double
        if isContinuous {
            effX = deltaX
            effY = deltaY
        } else {
            // macOS IOHID 对连续拨动物理滚轮会施加激进的指数加速（单格跳至 ±15..30），
            // 发往 Windows 会排入数十格平滑滚动导致 1~2s 慢滑滞后；此处对 >1 格突增做对数阻尼限幅。
            effX = Self.dampenDiscreteNotches(deltaX)
            effY = Self.dampenDiscreteNotches(deltaY)
        }
        let scale: Double = isContinuous
            ? SoftKvmWireConstants.wheelWireUnitsPerPixel
            : Double(SoftKvmWireConstants.wheelUnitsPerNotch)
        let (intX, remX) = Self.extractIntAndRemainder(effX * sign * scale + outRemX)
        let (intY, remY) = Self.extractIntAndRemainder(effY * sign * scale + outRemY)
        outRemX = remX
        outRemY = remY
        guard intX != 0 || intY != 0 else { return nil }
        return (wireX: intX, wireY: intY)
    }

    /// 接收端（Wire -> macOS）：统一转换为 `.pixel`（`isContinuous = 1`）像素级平滑注入（120 线单位 = 30px）：
    /// 1. 小幅度增量（如 `±4..±30`）通过小数余数累加永不吞零；
    /// 2. 注入事件自带 `scrollWheelEventIsContinuous = 1`，使本机安装 `Mos`（开启「反转滚轮方向」）与未安装 `Mos` 的 Mac 方向 100% 一致，杜绝被 `Mos` 二次反转。
    mutating func decodeIncoming(
        wireX: Int32,
        wireY: Int32,
        isContinuous: Bool
    ) -> (deltaX: Int32, deltaY: Int32, usePixelUnits: Bool)? {
        _ = isContinuous
        let (intX, remX) = Self.extractIntAndRemainder(Double(wireX) / SoftKvmWireConstants.wheelWireUnitsPerPixel + inRemX)
        let (intY, remY) = Self.extractIntAndRemainder(Double(wireY) / SoftKvmWireConstants.wheelWireUnitsPerPixel + inRemY)
        inRemX = remX
        inRemY = remY
        guard intX != 0 || intY != 0 else { return nil }
        return (deltaX: intX, deltaY: intY, usePixelUnits: true)
    }

    private static func dampenDiscreteNotches(_ rawNotches: Double) -> Double {
        let mag = abs(rawNotches)
        guard mag > 1.0 else { return rawNotches }
        let damped = min(SoftKvmWireConstants.maxDiscreteWheelNotchesPerTick, 1.0 + log2(mag))
        return rawNotches >= 0 ? damped : -damped
    }

    private static func extractIntAndRemainder(_ value: Double) -> (Int32, Double) {
        let nearest = value.rounded()
        if abs(value - nearest) < 1e-9 {
            return (Int32(nearest), 0.0)
        }
        let whole = value.rounded(.towardZero)
        return (Int32(whole), value - whole)
    }
}

// MARK: - 3× Esc 紧急收回检测器（800ms 内连按 3 次）

struct TripleEscapeDetector: Equatable, Sendable {
    let windowMs: Int64
    private(set) var pressTimestampsMs: [Int64] = []

    init(windowMs: Int64 = SoftKvmWireConstants.tripleEscapeWindowMs) {
        self.windowMs = windowMs
    }

    mutating func recordEscapeDown(atMs nowMs: Int64, isRepeat: Bool = false) -> Bool {
        guard !isRepeat else { return false }
        let cutoff = nowMs - windowMs
        pressTimestampsMs.removeAll { $0 < cutoff }
        pressTimestampsMs.append(nowMs)
        if pressTimestampsMs.count >= 3 {
            pressTimestampsMs.removeAll()
            return true
        }
        return false
    }

    mutating func reset() {
        pressTimestampsMs.removeAll()
    }
}

// MARK: - 防粘键追踪器与 450ms 看门狗（Key-Up Sweep）

struct KeyUpSweepTracker: Equatable, Sendable {
    private(set) var pressedHidKeys: Set<UInt16> = []
    private(set) var pressedMouseButtons: Set<UInt16> = []
    private(set) var lastActivityMs: Int64?

    var hasPressedInputs: Bool {
        !pressedHidKeys.isEmpty || !pressedMouseButtons.isEmpty
    }

    mutating func touch(atMs nowMs: Int64) {
        lastActivityMs = nowMs
    }

    mutating func recordKey(hidUsage: UInt16, isDown: Bool, atMs nowMs: Int64) {
        lastActivityMs = nowMs
        if isDown {
            pressedHidKeys.insert(hidUsage)
        } else {
            pressedHidKeys.remove(hidUsage)
        }
    }

    mutating func recordMouseButton(_ buttonCode: UInt16, isDown: Bool, atMs nowMs: Int64) {
        lastActivityMs = nowMs
        if isDown {
            pressedMouseButtons.insert(buttonCode)
        } else {
            pressedMouseButtons.remove(buttonCode)
        }
    }

    func isWatchdogExpired(nowMs: Int64, timeoutMs: Int64 = SoftKvmWireConstants.watchdogTimeoutMs) -> Bool {
        guard let last = lastActivityMs else { return false }
        return (nowMs - last) > timeoutMs
    }

    /// 无条件排空所有按住的按键与鼠标键，返回确定性有序释放清单（非修饰键先释放，修饰键随后释放）。
    mutating func drainSweep() -> (keys: [UInt16], buttons: [UInt16]) {
        let nonModifiers = pressedHidKeys.filter { !HidKeyMap.isModifier($0) }.sorted()
        let modifiers = pressedHidKeys.filter { HidKeyMap.isModifier($0) }.sorted()
        let buttons = pressedMouseButtons.sorted()
        pressedHidKeys.removeAll()
        pressedMouseButtons.removeAll()
        lastActivityMs = nil
        return (keys: nonModifiers + modifiers, buttons: buttons)
    }
}

// MARK: - 传输层 0x32 保活追踪器与主线程卡顿恢复守卫（免疫主队列短阻塞与排队乱序）

/// 供 PeerLink Control 读线程零阻塞写入、MainActor 定时器读取的传输层 `0x32` 保活追踪器。
public final class SoftKvmTransportKeepaliveTracker: @unchecked Sendable {
    public static let defaultTimeoutMs: Int64 = SoftKvmWireConstants.watchdogTimeoutMs

    private let lock = NSLock()
    private var lastSessionId: UInt32 = 0
    private var lastRecvMonoMs: Int64 = 0

    public init() {}

    /// 校验原始 `0x32 KvmInputBatch` 帧头与长度合法性，通过后以单调时间记录最新活跃会话并返回 `sessionId`。
    @discardableResult
    public func recordValidRawBatchPayload(_ payload: Data, monoMs: Int64) -> UInt32? {
        let maxPayloadSize = 28 + 16 * SoftKvmWireConstants.maxBatchEvents
        guard payload.count >= KvmInputBatchCodec.headerSize,
              payload.count <= maxPayloadSize else {
            return nil
        }
        let base = payload.startIndex
        let sessionId = (UInt32(payload[base]) << 24)
            | (UInt32(payload[base + 1]) << 16)
            | (UInt32(payload[base + 2]) << 8)
            | UInt32(payload[base + 3])
        let eventCount = (UInt16(payload[base + 4]) << 8)
            | UInt16(payload[base + 5])
        guard sessionId != 0,
              Int(eventCount) <= SoftKvmWireConstants.maxBatchEvents,
              payload.count >= KvmInputBatchCodec.headerSize + Int(eventCount) * KvmInputBatchCodec.recordSize else {
            return nil
        }
        record(sessionId: sessionId, monoMs: monoMs)
        return sessionId
    }

    public func record(sessionId: UInt32, monoMs: Int64) {
        guard sessionId != 0 else { return }
        lock.lock()
        lastSessionId = sessionId
        lastRecvMonoMs = monoMs
        lock.unlock()
    }

    public func hasFreshActivity(
        forSessionId sessionId: UInt32,
        nowMonoMs: Int64,
        timeoutMs: Int64 = SoftKvmTransportKeepaliveTracker.defaultTimeoutMs
    ) -> Bool {
        guard sessionId != 0 else { return false }
        lock.lock()
        let sid = lastSessionId
        let recvMs = lastRecvMonoMs
        lock.unlock()
        return sid == sessionId
            && recvMs > 0
            && nowMonoMs >= recvMs
            && (nowMonoMs - recvMs) <= timeoutMs
    }

    public func reset() {
        lock.lock()
        lastSessionId = 0
        lastRecvMonoMs = 0
        lock.unlock()
    }
}

/// 监测 50ms 快速看门狗心跳是否刚从 `> 500ms` 的主线程阻塞中恢复，避免已排队 `0x32` 尚未处理就被误杀。
public struct SoftKvmHeartbeatStallGuard: Sendable {
    public static let stallThresholdMs: Int64 = 500
    private var lastFastTickMonoMs: Int64 = 0

    public init() {}

    /// 切换心跳定时器周期或退出快速看门狗态时重置，避免将空闲 2000ms 心跳周期或首帧误判为卡顿。
    public mutating func reset(nowMonoMs: Int64 = 0) {
        lastFastTickMonoMs = nowMonoMs
    }

    public mutating func observeFastWatchdogTick(nowMonoMs: Int64) -> Bool {
        let stalled = lastFastTickMonoMs > 0
            && nowMonoMs > lastFastTickMonoMs
            && (nowMonoMs - lastFastTickMonoMs) > Self.stallThresholdMs
        lastFastTickMonoMs = nowMonoMs
        return stalled
    }
}

// MARK: - 对端活跃屏幕与 PortHostSync 拓扑门禁（防止光标穿越到无活跃屏幕的“黑洞”）

enum SoftKvmTopologyBlockReason: Equatable, Sendable {
    case peerDisconnected
    case noPeerActiveDisplay
    case noSharedLayoutOrSeam
}

enum SoftKvmTopologyGate {
    /// 评估当前是否允许穿越至对端：
    /// 1. 链路必须在线；
    /// 2. 对端拓扑必须上报 `activeDisplayCount > 0` 且存在 `isActive == true` 的显示面；
    /// 3. 结合 `PortHostSync` 智能屏租约快照：若所有智能/共享屏幕当前都归本机占有且对端无任何其它独立活跃屏，
    ///    则拦截跨屏避免光标掉入对端黑屏。
    static func evaluate(
        isPeerConnected: Bool,
        peerTopology: PeerHostTopology?,
        portHostAllSharedDisplaysOnLocal: Bool = false,
        peerIndependentActiveDisplayCount: Int? = nil
    ) -> SoftKvmTopologyBlockReason? {
        guard isPeerConnected else {
            return .peerDisconnected
        }
        guard let peerTopology,
              peerTopology.activeDisplayCount > 0,
              peerTopology.displays.contains(where: \.isActive) else {
            return .noPeerActiveDisplay
        }
        if portHostAllSharedDisplaysOnLocal {
            if let independentCount = peerIndependentActiveDisplayCount, independentCount <= 0 {
                return .noPeerActiveDisplay
            }
        }
        return nil
    }

    /// 从本机与对端拓扑判断“对端是否确无任何独立活跃可见画面”。
    /// 信任 `peerTopology.activeDisplayCount > 0` 与 `displays.contains(where: \.isActive)`，
    /// 严禁因为 `peerDisp.isSmartMonitor == true` 而误过滤双独立智能显示器（如两台 `XMI27B3`）。
    static func allSharedScreensOwnedByLocal(
        localHostId: String,
        smartMonitorPortLeases: [[PortHostLease]],
        localActiveDisplayKeys: Set<String>,
        peerTopology: PeerHostTopology?,
        localTopology: PeerHostTopology? = nil
    ) -> (allSharedOnLocal: Bool, peerIndependentActiveCount: Int) {
        _ = localHostId
        _ = smartMonitorPortLeases
        _ = localActiveDisplayKeys
        guard let peerTopology else {
            return (false, 0)
        }
        guard peerTopology.activeDisplayCount > 0 else {
            return (true, 0)
        }

        let activeLocalDisplays = (localTopology?.displays ?? []).filter(\.isActive)
        let activePeerDisplays = peerTopology.displays.filter { peerDisp in
            guard peerDisp.isActive else { return false }
            let ownedByLocal = activeLocalDisplays.contains { localDisp in
                PeerLayoutEngine.isSamePhysicalDisplay(localDisp, peerDisp)
            }
            return !ownedByLocal
        }
        if activePeerDisplays.isEmpty {
            return (true, 0)
        }
        return (false, activePeerDisplays.count)
    }
}

// MARK: - 双向布局几何解析与 Option 1 门户接缝描述

struct SoftKvmResolvedSeam: Equatable, Sendable {
    let localDisplay: PeerDisplayDescriptor
    let peerDisplay: PeerDisplayDescriptor
    /// 本机屏幕面向对端的穿越边界（`.left` / `.right` / `.top` / `.bottom`）
    let localEdge: PeerScreenEdge
    /// 本机屏幕该边界上的有效物理重叠段起止（逻辑点；左右边为 Y 轴，上下边为 X 轴）
    let localSeamStartPt: Double
    let localSeamEndPt: Double
    /// 原始 `SharedPeerLayout` 中的锚点信息（供精确正逆向映射）
    let localIsAnchor: Bool
    let edgeOnAnchor: PeerScreenEdge
    let offsetMm: Double
    let overlapLengthMm: Double
    /// 该边界在系统底层坐标中是否紧贴另一块本机活跃屏（夹心内接缝）
    let isInternalLocalSeam: Bool
    /// 重叠段起点侧（`min(localSeamStartPt, localSeamEndPt)`）边角在系统底层是否紧贴另一块本机屏（无系统屏幕墙阻挡）
    let startBackedByLocalDisplay: Bool
    /// 重叠段终点侧（`max(localSeamStartPt, localSeamEndPt)`）边角在系统底层是否紧贴另一块本机屏（无系统屏幕墙阻挡）
    let endBackedByLocalDisplay: Bool

    init(
        localDisplay: PeerDisplayDescriptor,
        peerDisplay: PeerDisplayDescriptor,
        localEdge: PeerScreenEdge,
        localSeamStartPt: Double,
        localSeamEndPt: Double,
        localIsAnchor: Bool,
        edgeOnAnchor: PeerScreenEdge,
        offsetMm: Double,
        overlapLengthMm: Double,
        isInternalLocalSeam: Bool = false,
        startBackedByLocalDisplay: Bool = false,
        endBackedByLocalDisplay: Bool = false
    ) {
        self.localDisplay = localDisplay
        self.peerDisplay = peerDisplay
        self.localEdge = localEdge
        self.localSeamStartPt = localSeamStartPt
        self.localSeamEndPt = localSeamEndPt
        self.localIsAnchor = localIsAnchor
        self.edgeOnAnchor = edgeOnAnchor
        self.offsetMm = offsetMm
        self.overlapLengthMm = overlapLengthMm
        self.isInternalLocalSeam = isInternalLocalSeam
        self.startBackedByLocalDisplay = startBackedByLocalDisplay
        self.endBackedByLocalDisplay = endBackedByLocalDisplay
    }

    static func inspectAdjacentLocalDisplayBacking(
        localDisplay: PeerDisplayDescriptor,
        localEdge: PeerScreenEdge,
        seamStartPt: Double,
        seamEndPt: Double,
        activeLocalDisplays: [PeerDisplayDescriptor]
    ) -> (isInternal: Bool, startBacked: Bool, endBacked: Bool) {
        let edgeGapTol = 4.0
        let minX = localDisplay.boundsX
        let maxX = minX + max(1.0, localDisplay.boundsW)
        let minY = localDisplay.boundsY
        let maxY = minY + max(1.0, localDisplay.boundsH)
        let rawMin = min(seamStartPt, seamEndPt)
        let rawMax = max(seamStartPt, seamEndPt)
        let deadzone = SoftKvmWireConstants.cornerDeadzoneInsetPt
        let startCornerEnd = min(rawMax, rawMin + deadzone)
        let endCornerStart = max(rawMin, rawMax - deadzone)

        var isInternal = false
        var startBacked = false
        var endBacked = false

        for other in activeLocalDisplays where other.isActive && other.displayKey != localDisplay.displayKey {
            let oMinX = other.boundsX
            let oMaxX = oMinX + max(1.0, other.boundsW)
            let oMinY = other.boundsY
            let oMaxY = oMinY + max(1.0, other.boundsH)

            let touchesEdge: Bool
            let otherStart: Double
            let otherEnd: Double
            let selfStart: Double
            let selfEnd: Double

            switch localEdge {
            case .right:
                touchesEdge = abs(oMinX - maxX) <= edgeGapTol
                otherStart = oMinY
                otherEnd = oMaxY
                selfStart = minY
                selfEnd = maxY
            case .left:
                touchesEdge = abs(oMaxX - minX) <= edgeGapTol
                otherStart = oMinY
                otherEnd = oMaxY
                selfStart = minY
                selfEnd = maxY
            case .bottom:
                touchesEdge = abs(oMinY - maxY) <= edgeGapTol
                otherStart = oMinX
                otherEnd = oMaxX
                selfStart = minX
                selfEnd = maxX
            case .top:
                touchesEdge = abs(oMaxY - minY) <= edgeGapTol
                otherStart = oMinX
                otherEnd = oMaxX
                selfStart = minX
                selfEnd = maxX
            }

            guard touchesEdge, (min(otherEnd, selfEnd) - max(otherStart, selfStart)) > 0.5 else {
                continue
            }
            isInternal = true
            if otherEnd > rawMin + 0.5 && otherStart < startCornerEnd - 0.5 {
                startBacked = true
            }
            if otherEnd > endCornerStart + 0.5 && otherStart < rawMax - 0.5 {
                endBacked = true
            }
        }
        return (isInternal, startBacked, endBacked)
    }

    func withLocalDisplayBacking(activeLocalDisplays: [PeerDisplayDescriptor]) -> SoftKvmResolvedSeam {
        let backing = Self.inspectAdjacentLocalDisplayBacking(
            localDisplay: localDisplay,
            localEdge: localEdge,
            seamStartPt: localSeamStartPt,
            seamEndPt: localSeamEndPt,
            activeLocalDisplays: activeLocalDisplays
        )
        return SoftKvmResolvedSeam(
            localDisplay: localDisplay,
            peerDisplay: peerDisplay,
            localEdge: localEdge,
            localSeamStartPt: localSeamStartPt,
            localSeamEndPt: localSeamEndPt,
            localIsAnchor: localIsAnchor,
            edgeOnAnchor: edgeOnAnchor,
            offsetMm: offsetMm,
            overlapLengthMm: overlapLengthMm,
            isInternalLocalSeam: backing.isInternal,
            startBackedByLocalDisplay: backing.startBacked,
            endBackedByLocalDisplay: backing.endBacked
        )
    }

    /// 计算 `boundsW/boundsH` 坐标系下的有效 DPI 缩放因子（钳位至 [1.0, 4.0]）：
    /// - macOS Retina 屏：`boundsW` 为逻辑 pt，`pixelWidth / boundsW ≈ 2.0 > 1.1`，不重复放大，返回 `1.0`；
    /// - Windows 4K 150%/200% 屏：`boundsW == pixelWidth`，返回 `1.5` / `2.0`。
    static func effectiveBoundsDpiScale(_ display: PeerDisplayDescriptor) -> Double {
        guard display.scaleFactor.isFinite && display.scaleFactor > 1.0 else { return 1.0 }
        var effective = display.scaleFactor
        if display.boundsW > 0.0 && display.pixelWidth > 0 {
            let ratio = Double(display.pixelWidth) / display.boundsW
            if ratio > 1.1 {
                effective = max(1.0, display.scaleFactor / ratio)
            }
        }
        return min(max(effective, 1.0), 4.0)
    }

    /// 校准期目标屏安全跨入内缩深度（DIP * effectiveScale，上限目标屏对应轴跨度的 25%）。
    static func calibrationEntryInset(
        for targetDisplay: PeerDisplayDescriptor,
        enteringEdge: PeerScreenEdge
    ) -> Double {
        let span: Double
        switch enteringEdge {
        case .left, .right:
            span = max(targetDisplay.boundsW, 1.0)
        case .top, .bottom:
            span = max(targetDisplay.boundsH, 1.0)
        }
        let scale = effectiveBoundsDpiScale(targetDisplay)
        let rawInset = SoftKvmWireConstants.calibrationEntryInsetDip * scale
        let maxByRatio = span * SoftKvmWireConstants.calibrationEntryInsetMaxSpanRatio
        let maxByHalf = max((span - 1.0) * 0.5, 0.0)
        return min(rawInset, min(maxByRatio, maxByHalf))
    }

    /// 将本机边界点映射为对端屏幕入口坐标：
    /// - 非校准常态：向对端内侧缩进 `edgeEntryInsetPt = 6.0` 逻辑单位；
    /// - 校准模式：按目标屏有效 DPI 缩进 `40 DIP * effectiveScale`（上限对应轴跨度 `25%`）防反弹乒乓。
    func mapLocalToPeerEntry(cursorPoint: CGPoint, isCalibrationMode: Bool = false) -> CGPoint {
        let mapped: CGPoint
        if localIsAnchor {
            mapped = PeerLayoutEngine.mapAnchorToPeer(
                cursorPoint: cursorPoint,
                anchor: localDisplay,
                peer: peerDisplay,
                edgeOnAnchor: edgeOnAnchor,
                offsetMm: offsetMm
            )
        } else {
            mapped = PeerLayoutEngine.mapPeerToAnchor(
                cursorPoint: cursorPoint,
                anchor: peerDisplay,
                peer: localDisplay,
                edgeOnAnchor: edgeOnAnchor,
                offsetMm: offsetMm
            )
        }
        let inset = isCalibrationMode
            ? Self.calibrationEntryInset(for: peerDisplay, enteringEdge: localEdge.opposite)
            : SoftKvmWireConstants.edgeEntryInsetPt
        return Self.clampEntryPointInside(
            mapped,
            target: peerDisplay,
            enteringFromSourceEdge: localEdge,
            inset: inset
        )
    }

    /// 当本机处于受控态（Controlled）并向 `localEdge` 边缘滑回主控端时，
    /// 计算返回主控端屏幕的精确物理毫米落点（非校准常态内缩 `6.0`，校准期按 DPI 感知深落点内缩）。
    func mapControlledLocalToMasterReturn(cursorPoint: CGPoint, isCalibrationMode: Bool = false) -> CGPoint {
        mapLocalToPeerEntry(cursorPoint: cursorPoint, isCalibrationMode: isCalibrationMode)
    }

    /// 计算本机重叠共享边的有效穿越平行范围：
    /// 当 `applyCornerDeadzone == true` 且重叠段长度 `>= 60.0 pt` 时，仅在**真正存在系统外屏墙**的一端留 `12.0 pt` 边角防误触死区；
    /// 若某端在系统底层紧贴另一块本机屏幕（`startBackedByLocalDisplay` / `endBackedByLocalDisplay`），绝不开 `12.0 pt` 漏缝豁口；
    /// 短缝 `< 60.0 pt` 或校准模式保留 `±2.0 pt` 端点容差。
    func effectiveCrossingRangePt(applyCornerDeadzone: Bool = true) -> (min: Double, max: Double) {
        let rawMin = min(localSeamStartPt, localSeamEndPt)
        let rawMax = max(localSeamStartPt, localSeamEndPt)
        let length = rawMax - rawMin
        if applyCornerDeadzone && length >= SoftKvmWireConstants.cornerDeadzoneMinSeamLengthPt {
            let startMin = startBackedByLocalDisplay
                ? (rawMin - 0.5)
                : (rawMin + SoftKvmWireConstants.cornerDeadzoneInsetPt)
            let endMax = endBackedByLocalDisplay
                ? (rawMax + 0.5)
                : (rawMax - SoftKvmWireConstants.cornerDeadzoneInsetPt)
            return (min: startMin, max: endMax)
        }
        return (min: rawMin - 2.0, max: rawMax + 2.0)
    }

    /// 检测移动 `(prev -> cur, delta)` 是否命中本机穿越边界的重叠接缝段，返回边界上的精确交点 `crossPt`：
    /// 1. **跨内接缝线段穿越**：支持夹心布局单帧越过公共边；
    /// 2. **边缘推挤命中**：外边缘支持 `edge ± 3.0pt`；夹心共线内接缝严格约束光标与 `prev` 归属本屏半开区间 `[min, max)`，彻底消除 `x = 1440 ± 3pt` 共线双缝串扰。
    func crossingHitPoint(
        from prev: CGPoint?,
        to cur: CGPoint,
        delta: CGVector,
        applyCornerDeadzone: Bool = true
    ) -> CGPoint? {
        let tol = SoftKvmWireConstants.edgeHitTolerancePt
        let range = effectiveCrossingRangePt(applyCornerDeadzone: applyCornerDeadzone)
        let seamMin = range.min
        let seamMax = range.max
        let minX = localDisplay.boundsX
        let maxX = localDisplay.boundsX + localDisplay.boundsW
        let minY = localDisplay.boundsY
        let maxY = localDisplay.boundsY + localDisplay.boundsH

        switch localEdge {
        case .right:
            let edgeX = maxX
            if let prev {
                let dxSeg = Double(cur.x - prev.x)
                let prevMaxX = isInternalLocalSeam ? edgeX : (edgeX + 1.5)
                let prevInHalfPlane = isInternalLocalSeam ? (Double(prev.x) < prevMaxX) : (Double(prev.x) <= prevMaxX)
                let curPastEdge = isInternalLocalSeam ? (Double(cur.x) >= edgeX) : (Double(cur.x) > edgeX)
                if Double(prev.x) >= minX - 2.0 && prevInHalfPlane
                    && Double(prev.y) >= minY - 2.0 && Double(prev.y) <= maxY + 2.0
                    && curPastEdge && dxSeg > 0 && delta.dx >= 0 {
                    let t = PeerLayoutEngine.clamp((edgeX - Double(prev.x)) / dxSeg, min: 0.0, max: 1.0)
                    let crossY = Double(prev.y) + t * Double(cur.y - prev.y)
                    if crossY >= seamMin && crossY <= seamMax {
                        return CGPoint(x: edgeX, y: crossY)
                    }
                }
            }
            let atEdge: Bool
            let prevOk: Bool
            if isInternalLocalSeam {
                atEdge = Double(cur.x) >= edgeX - tol && Double(cur.x) < edgeX
                    && Double(cur.y) >= minY && Double(cur.y) < maxY
                prevOk = prev.map { Double($0.x) < edgeX } ?? true
            } else {
                atEdge = Double(cur.x) >= edgeX - tol && Double(cur.x) <= edgeX + tol
                prevOk = prev.map { Double($0.x) <= edgeX + 1.5 } ?? true
            }
            let inSeam = Double(cur.y) >= seamMin && Double(cur.y) <= seamMax
            if atEdge && prevOk && inSeam && delta.dx > 0 {
                return CGPoint(x: edgeX, y: Double(cur.y))
            }
            return nil

        case .left:
            let edgeX = minX
            if let prev {
                let dxSeg = Double(cur.x - prev.x)
                let prevMinX = isInternalLocalSeam ? edgeX : (edgeX - 1.5)
                if Double(prev.x) <= maxX + 2.0 && Double(prev.x) >= prevMinX
                    && Double(prev.y) >= minY - 2.0 && Double(prev.y) <= maxY + 2.0
                    && Double(cur.x) < edgeX && dxSeg < 0 && delta.dx <= 0 {
                    let t = PeerLayoutEngine.clamp((edgeX - Double(prev.x)) / dxSeg, min: 0.0, max: 1.0)
                    let crossY = Double(prev.y) + t * Double(cur.y - prev.y)
                    if crossY >= seamMin && crossY <= seamMax {
                        return CGPoint(x: edgeX, y: crossY)
                    }
                }
            }
            let atEdge: Bool
            let prevOk: Bool
            if isInternalLocalSeam {
                atEdge = Double(cur.x) >= edgeX && Double(cur.x) <= edgeX + tol
                    && Double(cur.y) >= minY && Double(cur.y) < maxY
                prevOk = prev.map { Double($0.x) >= edgeX } ?? true
            } else {
                atEdge = Double(cur.x) <= edgeX + tol && Double(cur.x) >= edgeX - tol
                prevOk = prev.map { Double($0.x) >= edgeX - 1.5 } ?? true
            }
            let inSeam = Double(cur.y) >= seamMin && Double(cur.y) <= seamMax
            if atEdge && prevOk && inSeam && delta.dx < 0 {
                return CGPoint(x: edgeX, y: Double(cur.y))
            }
            return nil

        case .bottom:
            let edgeY = maxY
            if let prev {
                let dySeg = Double(cur.y - prev.y)
                let prevMaxY = isInternalLocalSeam ? edgeY : (edgeY + 1.5)
                let prevInHalfPlane = isInternalLocalSeam ? (Double(prev.y) < prevMaxY) : (Double(prev.y) <= prevMaxY)
                let curPastEdge = isInternalLocalSeam ? (Double(cur.y) >= edgeY) : (Double(cur.y) > edgeY)
                if Double(prev.y) >= minY - 2.0 && prevInHalfPlane
                    && Double(prev.x) >= minX - 2.0 && Double(prev.x) <= maxX + 2.0
                    && curPastEdge && dySeg > 0 && delta.dy >= 0 {
                    let t = PeerLayoutEngine.clamp((edgeY - Double(prev.y)) / dySeg, min: 0.0, max: 1.0)
                    let crossX = Double(prev.x) + t * Double(cur.x - prev.x)
                    if crossX >= seamMin && crossX <= seamMax {
                        return CGPoint(x: crossX, y: edgeY)
                    }
                }
            }
            let atEdge: Bool
            let prevOk: Bool
            if isInternalLocalSeam {
                atEdge = Double(cur.y) >= edgeY - tol && Double(cur.y) < edgeY
                    && Double(cur.x) >= minX && Double(cur.x) < maxX
                prevOk = prev.map { Double($0.y) < edgeY } ?? true
            } else {
                atEdge = Double(cur.y) >= edgeY - tol && Double(cur.y) <= edgeY + tol
                prevOk = prev.map { Double($0.y) <= edgeY + 1.5 } ?? true
            }
            let inSeam = Double(cur.x) >= seamMin && Double(cur.x) <= seamMax
            if atEdge && prevOk && inSeam && delta.dy > 0 {
                return CGPoint(x: Double(cur.x), y: edgeY)
            }
            return nil

        case .top:
            let edgeY = minY
            if let prev {
                let dySeg = Double(cur.y - prev.y)
                let prevMinY = isInternalLocalSeam ? edgeY : (edgeY - 1.5)
                if Double(prev.y) <= maxY + 2.0 && Double(prev.y) >= prevMinY
                    && Double(prev.x) >= minX - 2.0 && Double(prev.x) <= maxX + 2.0
                    && Double(cur.y) < edgeY && dySeg < 0 && delta.dy <= 0 {
                    let t = PeerLayoutEngine.clamp((edgeY - Double(prev.y)) / dySeg, min: 0.0, max: 1.0)
                    let crossX = Double(prev.x) + t * Double(cur.x - prev.x)
                    if crossX >= seamMin && crossX <= seamMax {
                        return CGPoint(x: crossX, y: edgeY)
                    }
                }
            }
            let atEdge: Bool
            let prevOk: Bool
            if isInternalLocalSeam {
                atEdge = Double(cur.y) >= edgeY && Double(cur.y) <= edgeY + tol
                    && Double(cur.x) >= minX && Double(cur.x) < maxX
                prevOk = prev.map { Double($0.y) >= edgeY } ?? true
            } else {
                atEdge = Double(cur.y) <= edgeY + tol && Double(cur.y) >= edgeY - tol
                prevOk = prev.map { Double($0.y) >= edgeY - 1.5 } ?? true
            }
            let inSeam = Double(cur.x) >= seamMin && Double(cur.x) <= seamMax
            if atEdge && prevOk && inSeam && delta.dy < 0 {
                return CGPoint(x: Double(cur.x), y: edgeY)
            }
            return nil
        }
    }

    /// 检测单点光标是否命中本机穿越边界的重叠接缝段（向后兼容便捷方法）
    func isPointAtCrossingEdge(_ point: CGPoint, delta: CGVector, applyCornerDeadzone: Bool = true) -> Bool {
        crossingHitPoint(from: nil, to: point, delta: delta, applyCornerDeadzone: applyCornerDeadzone) != nil
    }

    /// 计算穿越瞬间本机光标应锚定停放的精确退出点（紧贴 `crossPt` 并向 `localDisplay` 内侧缩进 `1.0 pt`），
    /// 绝不把本机光标跳回屏幕中心，也避免夹心布局下越界落到相邻同系统屏幕上。
    func localExitAnchorPoint(from crossPt: CGPoint, inset: Double = 1.0) -> CGPoint {
        let minX = localDisplay.boundsX
        let maxX = localDisplay.boundsX + max(localDisplay.boundsW - 1.0, 0.0)
        let minY = localDisplay.boundsY
        let maxY = localDisplay.boundsY + max(localDisplay.boundsH - 1.0, 0.0)
        let clampedX = PeerLayoutEngine.clamp(Double(crossPt.x), min: minX, max: maxX)
        let clampedY = PeerLayoutEngine.clamp(Double(crossPt.y), min: minY, max: maxY)

        switch localEdge {
        case .right:
            return CGPoint(
                x: PeerLayoutEngine.clamp(localDisplay.boundsX + localDisplay.boundsW - inset, min: minX, max: maxX),
                y: clampedY
            )
        case .left:
            return CGPoint(
                x: PeerLayoutEngine.clamp(minX + inset, min: minX, max: maxX),
                y: clampedY
            )
        case .bottom:
            return CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(localDisplay.boundsY + localDisplay.boundsH - inset, min: minY, max: maxY)
            )
        case .top:
            return CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(minY + inset, min: minY, max: maxY)
            )
        }
    }

    var localDisplayCenter: CGPoint {
        CGPoint(
            x: localDisplay.boundsX + localDisplay.boundsW / 2.0,
            y: localDisplay.boundsY + localDisplay.boundsH / 2.0
        )
    }

    var peerDisplayCenter: CGPoint {
        CGPoint(
            x: peerDisplay.boundsX + peerDisplay.boundsW / 2.0,
            y: peerDisplay.boundsY + peerDisplay.boundsH / 2.0
        )
    }

    static func clampEntryPointInside(
        _ point: CGPoint,
        target: PeerDisplayDescriptor,
        enteringFromSourceEdge sourceEdge: PeerScreenEdge,
        inset: Double
    ) -> CGPoint {
        let minX = target.boundsX
        let maxX = target.boundsX + max(target.boundsW - 1.0, 0.0)
        let minY = target.boundsY
        let maxY = target.boundsY + max(target.boundsH - 1.0, 0.0)
        let clampedX = PeerLayoutEngine.clamp(Double(point.x), min: minX, max: maxX)
        let clampedY = PeerLayoutEngine.clamp(Double(point.y), min: minY, max: maxY)

        switch sourceEdge {
        case .right:
            // 从本机右边穿出 -> 进入目标左边缘内侧 +inset
            return CGPoint(
                x: PeerLayoutEngine.clamp(minX + inset, min: minX, max: maxX),
                y: clampedY
            )
        case .left:
            // 从本机左边穿出 -> 进入目标右边缘内侧 -inset
            return CGPoint(
                x: PeerLayoutEngine.clamp(target.boundsX + target.boundsW - inset, min: minX, max: maxX),
                y: clampedY
            )
        case .bottom:
            // 从本机下边穿出 -> 进入目标上边缘内侧 +inset
            return CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(minY + inset, min: minY, max: maxY)
            )
        case .top:
            // 从本机上边穿出 -> 进入目标下边缘内侧 -inset
            return CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(target.boundsY + target.boundsH - inset, min: minY, max: maxY)
            )
        }
    }
}

// MARK: - 跨入防反弹门控与拖拽贴边阻尼（纯值类型，0 线协议改动，100% 滚动兼容旧版）

/// 同屏同边四层防反弹门控：
/// 仅保护刚跨入的 `(displayKey, enteredEdge)`，跨向其它边缝零限制；
/// 1. 28ms 硬驻留冷却窗；
/// 2. 14pt 向内法向脱离清零（路径 A：正常进入屏幕后随时丝滑返回）；
/// 3. 未满 14pt 浅跨时要求连续朝进入边外推 >= 10pt（路径 B：任何回退立即清零累积，0 边缘抖动误跨）。
struct SoftKvmEntryBounceGuard: Equatable, Sendable {
    let displayKey: String
    let enteredEdge: PeerScreenEdge
    let landedAtMs: Int64
    let enteredEdgeCoord: Double?
    private(set) var spatialCleared: Bool = false
    private(set) var outwardAccumPt: Double = 0.0

    init(
        displayKey: String,
        enteredEdge: PeerScreenEdge,
        landedAtMs: Int64,
        spatialCleared: Bool = false,
        outwardAccumPt: Double = 0.0,
        enteredEdgeCoord: Double? = nil
    ) {
        self.displayKey = displayKey
        self.enteredEdge = enteredEdge
        self.landedAtMs = landedAtMs
        self.enteredEdgeCoord = enteredEdgeCoord
        self.spatialCleared = spatialCleared
        self.outwardAccumPt = outwardAccumPt
    }

    static func edgeCoordinate(display: PeerDisplayDescriptor, edge: PeerScreenEdge) -> Double {
        switch edge {
        case .left:
            return display.boundsX
        case .right:
            return display.boundsX + display.boundsW
        case .top:
            return display.boundsY
        case .bottom:
            return display.boundsY + display.boundsH
        }
    }

    /// 夹心共线对侧接缝 28ms 驻留期保护：
    /// 刚跨回本机一侧屏幕后的 `minDwellMs` 窗口内，同轴共线的另一块本机屏反向接缝（如 `x = 1440` 两侧的 `.right` 与 `.left`）一并处于冷却保护，
    /// 防止未收敛旧管道帧在数毫秒内误触发对侧接缝反弹。
    func blocksColinearOppositeSeam(
        _ seam: SoftKvmResolvedSeam,
        nowMs: Int64,
        minDwellMs: Int64 = SoftKvmWireConstants.reCrossMinDwellMs
    ) -> Bool {
        guard nowMs - landedAtMs < minDwellMs,
              let enteredCoord = enteredEdgeCoord,
              seam.localDisplay.displayKey != displayKey,
              seam.localEdge == enteredEdge.opposite else {
            return false
        }
        let otherCoord = Self.edgeCoordinate(display: seam.localDisplay, edge: seam.localEdge)
        return abs(otherCoord - enteredCoord) <= 4.0
    }

    /// 计算光标相对目标屏幕指定边缘的向内法向距离（pt；越往屏幕内部越大，越界到外侧为负）。
    static func inwardNormalDistance(
        cursor: CGPoint,
        display: PeerDisplayDescriptor,
        edge: PeerScreenEdge
    ) -> Double {
        switch edge {
        case .left:
            return Double(cursor.x) - display.boundsX
        case .right:
            return (display.boundsX + display.boundsW) - Double(cursor.x)
        case .top:
            return Double(cursor.y) - display.boundsY
        case .bottom:
            return (display.boundsY + display.boundsH) - Double(cursor.y)
        }
    }

    /// 计算单帧位移朝指定边缘外推的分量（外推为正，向内为负）。
    static func outwardDeltaComponent(delta: CGVector, edge: PeerScreenEdge) -> Double {
        switch edge {
        case .left:
            return -Double(delta.dx)
        case .right:
            return Double(delta.dx)
        case .top:
            return -Double(delta.dy)
        case .bottom:
            return Double(delta.dy)
        }
    }

    /// 每次光标移动更新状态并返回是否应拦截该接缝穿越：
    /// - 若 `seam` 不是同一 `(displayKey, enteredEdge)`，直接返回 `false`；
    /// - 计算向内法向距离 `dPerp`，若 `>= rearmClearancePt (14.0)` 置 `spatialCleared = true`；
    /// - 若 `nowMs - landedAtMs < minDwellMs`（常态 `28ms`，校准期 `180ms`）返回 `true`（即便已 `spatialCleared` 也严格防回弹）；
    /// - 若 `!spatialCleared`：累积外推步长 `dStep`（向内立即清零），`< shallowPullbackPushPt (10.0)` 返回 `true`，否则放行。
    mutating func updateAndShouldBlock(
        seam: SoftKvmResolvedSeam,
        cursor: CGPoint,
        delta: CGVector,
        nowMs: Int64,
        minDwellMs: Int64 = SoftKvmWireConstants.reCrossMinDwellMs
    ) -> Bool {
        guard seam.localDisplay.displayKey == displayKey && seam.localEdge == enteredEdge else {
            return false
        }
        let dPerp = Self.inwardNormalDistance(cursor: cursor, display: seam.localDisplay, edge: enteredEdge)
        if dPerp >= SoftKvmWireConstants.rearmClearancePt {
            spatialCleared = true
        }
        if nowMs - landedAtMs < minDwellMs {
            return true
        }
        if !spatialCleared {
            let dStep = Self.outwardDeltaComponent(delta: delta, edge: enteredEdge)
            if dStep > 0.0 {
                outwardAccumPt += dStep
            } else if dStep < 0.0 {
                outwardAccumPt = 0.0
            }
            if outwardAccumPt < SoftKvmWireConstants.shallowPullbackPushPt {
                return true
            }
        }
        return false
    }
}

/// 拖拽态贴边防误跨阻尼跟踪器（服务方案 #4/#2）：
/// - 外物理边缝关闭 `±3pt` 轻触即跨，要求紧贴 `<= 0.5pt` 且 `150ms` 滑动窗口内累积外推 `>= 14.0pt`；
/// - 夹心内接缝要求越界深度 `>= 6.0pt`。
struct SoftKvmDragSeamHysteresis: Equatable, Sendable {
    struct PushSample: Equatable, Sendable {
        let timestampMs: Int64
        let outwardDeltaPt: Double
    }

    private(set) var activeOuterSeamKey: String?
    private(set) var pushSamples: [PushSample] = []
    private(set) var pendingInnerSeamKey: String?
    private(set) var pendingInnerCrossPoint: CGPoint?

    mutating func reset() {
        activeOuterSeamKey = nil
        pushSamples.removeAll()
        pendingInnerSeamKey = nil
        pendingInnerCrossPoint = nil
    }

    static func seamIdentifier(_ seam: SoftKvmResolvedSeam) -> String {
        "\(seam.localDisplay.displayKey)|\(seam.localEdge.rawValue)|\(seam.peerDisplay.displayKey)"
    }

    /// 拖拽态评估单帧移动是否满足阻尼跨屏条件，命中则返回交点，否则返回 `nil`。
    mutating func evaluate(
        seams: [SoftKvmResolvedSeam],
        blockedSeamFilter: (SoftKvmResolvedSeam) -> Bool,
        from prev: CGPoint?,
        to cur: CGPoint,
        delta: CGVector,
        nowMs: Int64,
        applyCornerDeadzone: Bool = true
    ) -> (seam: SoftKvmResolvedSeam, crossPt: CGPoint)? {
        let outerTol = SoftKvmWireConstants.dragSeamEdgeTolerancePt
        let innerThreshold = SoftKvmWireConstants.dragSeamInnerCrossThresholdPt
        let windowMs = SoftKvmWireConstants.dragSeamHysteresisWindowMs
        let outwardThreshold = SoftKvmWireConstants.dragSeamOutwardThresholdPt

        var matchedOuterSeamKeyThisFrame: String?
        var keptPendingInnerThisFrame = false

        for seam in seams {
            if blockedSeamFilter(seam) {
                continue
            }
            let key = Self.seamIdentifier(seam)
            let range = seam.effectiveCrossingRangePt(applyCornerDeadzone: applyCornerDeadzone)
            let seamMin = range.min
            let seamMax = range.max
            let dPerp = SoftKvmEntryBounceGuard.inwardNormalDistance(cursor: cur, display: seam.localDisplay, edge: seam.localEdge)
            let overshoot = -dPerp
            let outwardDelta = SoftKvmEntryBounceGuard.outwardDeltaComponent(delta: delta, edge: seam.localEdge)

            // 1. 夹心内接缝：光标实际越过边界（overshoot > 0），要求单帧越界 >= 6.0pt 或 150ms 窗口累计外推 >= 14.0pt
            if overshoot > 0.0 {
                if let segHit = Self.segmentCrossingPoint(seam: seam, from: prev, to: cur, seamMin: seamMin, seamMax: seamMax) {
                    matchedOuterSeamKeyThisFrame = key
                    if activeOuterSeamKey != key {
                        activeOuterSeamKey = key
                        pushSamples.removeAll()
                    }
                    let cutoff = nowMs - windowMs
                    pushSamples.removeAll { $0.timestampMs < cutoff }
                    if outwardDelta > 0.0 {
                        pushSamples.append(PushSample(timestampMs: nowMs, outwardDeltaPt: outwardDelta))
                    }
                    let accum = pushSamples.reduce(0.0) { $0 + $1.outwardDeltaPt }
                    if overshoot >= innerThreshold || accum >= outwardThreshold {
                        reset()
                        return (seam, segHit)
                    }
                    pendingInnerSeamKey = key
                    pendingInnerCrossPoint = segHit
                    keptPendingInnerThisFrame = true
                    continue
                }
                if pendingInnerSeamKey == key, let savedCross = pendingInnerCrossPoint {
                    matchedOuterSeamKeyThisFrame = key
                    let cutoff = nowMs - windowMs
                    pushSamples.removeAll { $0.timestampMs < cutoff }
                    if outwardDelta > 0.0 {
                        pushSamples.append(PushSample(timestampMs: nowMs, outwardDeltaPt: outwardDelta))
                    }
                    let accum = pushSamples.reduce(0.0) { $0 + $1.outwardDeltaPt }
                    if overshoot >= innerThreshold || accum >= outwardThreshold {
                        reset()
                        return (seam, savedCross)
                    }
                    keptPendingInnerThisFrame = true
                    continue
                }
            }

            // 2. 外物理边缝：必须紧贴边界（|dPerp| <= 0.5pt）且在 150ms 滑动窗口内累积外推 >= 14.0pt
            let parallelCoord: Double
            let prevOk: Bool
            let edgeHitPoint: CGPoint
            switch seam.localEdge {
            case .right:
                let edgeX = seam.localDisplay.boundsX + seam.localDisplay.boundsW
                parallelCoord = Double(cur.y)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.x) < edgeX) : (Double($0.x) <= edgeX + 1.5) } ?? true
                edgeHitPoint = CGPoint(x: edgeX, y: Double(cur.y))
            case .left:
                let edgeX = seam.localDisplay.boundsX
                parallelCoord = Double(cur.y)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.x) >= edgeX) : (Double($0.x) >= edgeX - 1.5) } ?? true
                edgeHitPoint = CGPoint(x: edgeX, y: Double(cur.y))
            case .bottom:
                let edgeY = seam.localDisplay.boundsY + seam.localDisplay.boundsH
                parallelCoord = Double(cur.x)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.y) < edgeY) : (Double($0.y) <= edgeY + 1.5) } ?? true
                edgeHitPoint = CGPoint(x: Double(cur.x), y: edgeY)
            case .top:
                let edgeY = seam.localDisplay.boundsY
                parallelCoord = Double(cur.x)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.y) >= edgeY) : (Double($0.y) >= edgeY - 1.5) } ?? true
                edgeHitPoint = CGPoint(x: Double(cur.x), y: edgeY)
            }

            let inSeam = parallelCoord >= seamMin && parallelCoord <= seamMax
            let tightlyAtEdge = seam.isInternalLocalSeam ? (dPerp >= 0.0 && dPerp <= outerTol) : (abs(dPerp) <= outerTol)
            if tightlyAtEdge && prevOk && inSeam {
                matchedOuterSeamKeyThisFrame = key
                if activeOuterSeamKey != key {
                    activeOuterSeamKey = key
                    pushSamples.removeAll()
                }
                let cutoff = nowMs - windowMs
                pushSamples.removeAll { $0.timestampMs < cutoff }
                if outwardDelta > 0.0 {
                    pushSamples.append(PushSample(timestampMs: nowMs, outwardDeltaPt: outwardDelta))
                    let accum = pushSamples.reduce(0.0) { $0 + $1.outwardDeltaPt }
                    if accum >= outwardThreshold {
                        reset()
                        return (seam, edgeHitPoint)
                    }
                } else if outwardDelta < 0.0 {
                    pushSamples.removeAll()
                }
            }
        }

        if matchedOuterSeamKeyThisFrame == nil {
            activeOuterSeamKey = nil
            pushSamples.removeAll()
        }
        if !keptPendingInnerThisFrame {
            pendingInnerSeamKey = nil
            pendingInnerCrossPoint = nil
        }
        return nil
    }

    static func segmentCrossingPoint(
        seam: SoftKvmResolvedSeam,
        from prev: CGPoint?,
        to cur: CGPoint,
        seamMin: Double,
        seamMax: Double
    ) -> CGPoint? {
        guard let prev else { return nil }
        let minX = seam.localDisplay.boundsX
        let maxX = seam.localDisplay.boundsX + seam.localDisplay.boundsW
        let minY = seam.localDisplay.boundsY
        let maxY = seam.localDisplay.boundsY + seam.localDisplay.boundsH

        switch seam.localEdge {
        case .right:
            let edgeX = maxX
            let dxSeg = Double(cur.x - prev.x)
            let prevInPlane = seam.isInternalLocalSeam ? (Double(prev.x) < edgeX) : (Double(prev.x) <= edgeX + 1.5)
            let curPast = seam.isInternalLocalSeam ? (Double(cur.x) >= edgeX) : (Double(cur.x) > edgeX)
            guard Double(prev.x) >= minX - 2.0 && prevInPlane,
                  Double(prev.y) >= minY - 2.0 && Double(prev.y) <= maxY + 2.0,
                  curPast && dxSeg > 0 else { return nil }
            let t = PeerLayoutEngine.clamp((edgeX - Double(prev.x)) / dxSeg, min: 0.0, max: 1.0)
            let crossY = Double(prev.y) + t * Double(cur.y - prev.y)
            return (crossY >= seamMin && crossY <= seamMax) ? CGPoint(x: edgeX, y: crossY) : nil

        case .left:
            let edgeX = minX
            let dxSeg = Double(cur.x - prev.x)
            let prevMin = seam.isInternalLocalSeam ? edgeX : (edgeX - 1.5)
            guard Double(prev.x) <= maxX + 2.0 && Double(prev.x) >= prevMin,
                  Double(prev.y) >= minY - 2.0 && Double(prev.y) <= maxY + 2.0,
                  Double(cur.x) < edgeX && dxSeg < 0 else { return nil }
            let t = PeerLayoutEngine.clamp((edgeX - Double(prev.x)) / dxSeg, min: 0.0, max: 1.0)
            let crossY = Double(prev.y) + t * Double(cur.y - prev.y)
            return (crossY >= seamMin && crossY <= seamMax) ? CGPoint(x: edgeX, y: crossY) : nil

        case .bottom:
            let edgeY = maxY
            let dySeg = Double(cur.y - prev.y)
            let prevInPlane = seam.isInternalLocalSeam ? (Double(prev.y) < edgeY) : (Double(prev.y) <= edgeY + 1.5)
            let curPast = seam.isInternalLocalSeam ? (Double(cur.y) >= edgeY) : (Double(cur.y) > edgeY)
            guard Double(prev.y) >= minY - 2.0 && prevInPlane,
                  Double(prev.x) >= minX - 2.0 && Double(prev.x) <= maxX + 2.0,
                  curPast && dySeg > 0 else { return nil }
            let t = PeerLayoutEngine.clamp((edgeY - Double(prev.y)) / dySeg, min: 0.0, max: 1.0)
            let crossX = Double(prev.x) + t * Double(cur.x - prev.x)
            return (crossX >= seamMin && crossX <= seamMax) ? CGPoint(x: crossX, y: edgeY) : nil

        case .top:
            let edgeY = minY
            let dySeg = Double(cur.y - prev.y)
            let prevMin = seam.isInternalLocalSeam ? edgeY : (edgeY - 1.5)
            guard Double(prev.y) <= maxY + 2.0 && Double(prev.y) >= prevMin,
                  Double(prev.x) >= minX - 2.0 && Double(prev.x) <= maxX + 2.0,
                  Double(cur.y) < edgeY && dySeg < 0 else { return nil }
            let t = PeerLayoutEngine.clamp((edgeY - Double(prev.y)) / dySeg, min: 0.0, max: 1.0)
            let crossX = Double(prev.x) + t * Double(cur.x - prev.x)
            return (crossX >= seamMin && crossX <= seamMax) ? CGPoint(x: crossX, y: edgeY) : nil
        }
    }
}

/// 校准期贴边防误跨阻尼墙（Calibration Edge Push-Through Hysteresis）：
/// - 仅在校准期（`isCalibrationDampingActive == true`）生效，非校准态 100% 零阻力；
/// - 取消 `±3.0pt` 提前容差，仅紧贴物理边 `|dPerp| <= 0.5pt` 才开始累积推力，彻底消除 `[1..32pt]` 蓝轨与 `[0..64pt]` 中点滑块抓取误跨；
/// - `250ms` 滑动窗口内连续外推 `>= 36.0 * effectiveScale` 才放行跨屏；向内退回 `> 4.0 * effectiveScale` 或超窗自动清零；
/// - 夹心内接缝越界 `overshoot > 0` 时，在 `250ms` 窗口内要求 `overshoot >= 36.0 * effectiveScale || accum >= 36.0 * effectiveScale` 才跨屏，轻微越界吸收挂起绝不误跨。
struct SoftKvmCalibrationEdgeDamping: Equatable, Sendable {
    struct PushSample: Equatable, Sendable {
        let timestampMs: Int64
        let outwardDelta: Double
    }

    private(set) var activeSeamKey: String?
    private(set) var pushSamples: [PushSample] = []
    private(set) var pendingInnerSeamKey: String?
    private(set) var pendingInnerCrossPoint: CGPoint?
    private(set) var pendingInnerStartedAtMs: Int64 = 0

    mutating func reset() {
        activeSeamKey = nil
        pushSamples.removeAll()
        pendingInnerSeamKey = nil
        pendingInnerCrossPoint = nil
        pendingInnerStartedAtMs = 0
    }

    mutating func evaluate(
        seams: [SoftKvmResolvedSeam],
        blockedSeamFilter: (SoftKvmResolvedSeam) -> Bool,
        from prev: CGPoint?,
        to cur: CGPoint,
        delta: CGVector,
        nowMs: Int64
    ) -> (seam: SoftKvmResolvedSeam, crossPt: CGPoint)? {
        let edgeTol = SoftKvmWireConstants.calibrationEdgeHitTolerancePt
        let windowMs = SoftKvmWireConstants.calibrationPushWindowMs
        let cutoff = nowMs - windowMs

        // 1. 退回清零与窗口过期清理：检查当前追踪缝是否向内退回 > 4.0 * scale 或已被防反弹门控拦截
        if let trackedKey = pendingInnerSeamKey ?? activeSeamKey {
            if let trackedSeam = seams.first(where: { SoftKvmDragSeamHysteresis.seamIdentifier($0) == trackedKey }),
               !blockedSeamFilter(trackedSeam) {
                let trackedScale = SoftKvmResolvedSeam.effectiveBoundsDpiScale(trackedSeam.localDisplay)
                let trackedRetreatReset = SoftKvmWireConstants.calibrationPushRetreatResetDip * trackedScale
                let trackedDPerp = SoftKvmEntryBounceGuard.inwardNormalDistance(
                    cursor: cur,
                    display: trackedSeam.localDisplay,
                    edge: trackedSeam.localEdge
                )
                if trackedDPerp > trackedRetreatReset {
                    reset()
                } else if pendingInnerSeamKey == trackedKey {
                    if nowMs - pendingInnerStartedAtMs > windowMs || trackedDPerp >= 0.0 {
                        pendingInnerSeamKey = nil
                        pendingInnerCrossPoint = nil
                        pendingInnerStartedAtMs = 0
                    }
                }
            } else {
                reset()
            }
        }

        pushSamples.removeAll { $0.timestampMs < cutoff }
        if pushSamples.isEmpty && pendingInnerSeamKey == nil {
            activeSeamKey = nil
        }

        // 2. 逐缝评估（校准期关闭边角死区 applyCornerDeadzone: false）
        for seam in seams {
            if blockedSeamFilter(seam) {
                continue
            }
            let key = SoftKvmDragSeamHysteresis.seamIdentifier(seam)
            let scale = SoftKvmResolvedSeam.effectiveBoundsDpiScale(seam.localDisplay)
            let threshold = SoftKvmWireConstants.calibrationPushThresholdDip * scale
            let range = seam.effectiveCrossingRangePt(applyCornerDeadzone: false)
            let seamMin = range.min
            let seamMax = range.max
            let dPerp = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: cur,
                display: seam.localDisplay,
                edge: seam.localEdge
            )
            let overshoot = -dPerp
            let outwardDelta = SoftKvmEntryBounceGuard.outwardDeltaComponent(delta: delta, edge: seam.localEdge)

            // A. 夹心内接缝（overshoot = -dPerp > 0.0）
            if overshoot > 0.0 {
                let segHit = SoftKvmDragSeamHysteresis.segmentCrossingPoint(
                    seam: seam,
                    from: prev,
                    to: cur,
                    seamMin: seamMin,
                    seamMax: seamMax
                )
                let isExistingPending = (
                    pendingInnerSeamKey == key
                        && pendingInnerCrossPoint != nil
                        && (nowMs - pendingInnerStartedAtMs) <= windowMs
                )

                if let crossPt = segHit ?? (isExistingPending ? pendingInnerCrossPoint : nil) {
                    if activeSeamKey != key {
                        activeSeamKey = key
                        pushSamples.removeAll()
                    }
                    if segHit != nil {
                        pendingInnerSeamKey = key
                        pendingInnerCrossPoint = crossPt
                        pendingInnerStartedAtMs = nowMs
                    }
                    pushSamples.removeAll { $0.timestampMs < cutoff }
                    if outwardDelta > 0.0 {
                        pushSamples.append(PushSample(timestampMs: nowMs, outwardDelta: outwardDelta))
                    }
                    let accum = pushSamples.reduce(0.0) { $0 + $1.outwardDelta }
                    if overshoot >= threshold || accum >= threshold {
                        reset()
                        return (seam, crossPt)
                    }
                    continue
                }
            }

            // B. 外物理边缝（dPerp <= edgeTol && dPerp >= -edgeTol，严格取消 3.0pt 提前容差）
            let withinWallTol = seam.isInternalLocalSeam
                ? (dPerp >= 0.0 && dPerp <= edgeTol)
                : (dPerp <= edgeTol && dPerp >= -edgeTol)
            guard withinWallTol else {
                continue
            }

            let parallelCoord: Double
            let prevOk: Bool
            let edgeHitPoint: CGPoint
            switch seam.localEdge {
            case .right:
                let edgeX = seam.localDisplay.boundsX + seam.localDisplay.boundsW
                parallelCoord = Double(cur.y)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.x) < edgeX) : (Double($0.x) <= edgeX + 1.5) } ?? true
                edgeHitPoint = CGPoint(x: edgeX, y: Double(cur.y))
            case .left:
                let edgeX = seam.localDisplay.boundsX
                parallelCoord = Double(cur.y)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.x) >= edgeX) : (Double($0.x) >= edgeX - 1.5) } ?? true
                edgeHitPoint = CGPoint(x: edgeX, y: Double(cur.y))
            case .bottom:
                let edgeY = seam.localDisplay.boundsY + seam.localDisplay.boundsH
                parallelCoord = Double(cur.x)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.y) < edgeY) : (Double($0.y) <= edgeY + 1.5) } ?? true
                edgeHitPoint = CGPoint(x: Double(cur.x), y: edgeY)
            case .top:
                let edgeY = seam.localDisplay.boundsY
                parallelCoord = Double(cur.x)
                prevOk = prev.map { seam.isInternalLocalSeam ? (Double($0.y) >= edgeY) : (Double($0.y) >= edgeY - 1.5) } ?? true
                edgeHitPoint = CGPoint(x: Double(cur.x), y: edgeY)
            }

            let inSeam = parallelCoord >= seamMin && parallelCoord <= seamMax
            if prevOk && inSeam {
                if outwardDelta > 0.0 {
                    if activeSeamKey != key {
                        activeSeamKey = key
                        pushSamples.removeAll()
                        pendingInnerSeamKey = nil
                        pendingInnerCrossPoint = nil
                        pendingInnerStartedAtMs = 0
                    }
                    pushSamples.removeAll { $0.timestampMs < cutoff }
                    pushSamples.append(PushSample(timestampMs: nowMs, outwardDelta: outwardDelta))
                    let accum = pushSamples.reduce(0.0) { $0 + $1.outwardDelta }
                    if accum >= threshold {
                        reset()
                        return (seam, edgeHitPoint)
                    }
                }
            }
        }

        if pushSamples.isEmpty && pendingInnerSeamKey == nil {
            activeSeamKey = nil
        }
        return nil
    }
}

// MARK: - 窄带近边辉光判定器（纯函数，28→4pt smoothstep + 4pt 滞回 + ±8pt 平行段 + 多接缝最近优先）

struct SoftKvmEdgeGlowState: Equatable, Sendable {
    let isVisible: Bool
    let seam: SoftKvmResolvedSeam?
    let seamId: String?
    let alpha: Double
    let perpendicularDistancePt: Double
    var progress: Double = 0.0

    var previewPacket: KvmEdgeGlowPacket {
        guard isVisible, let seam, alpha.isFinite, alpha > 0, progress.isFinite else { return .hidden }
        return KvmEdgeGlowPacket(
            source: seam.localDisplay.displayKey, target: seam.peerDisplay.displayKey,
            edge: seam.localEdge, alpha: UInt8(max(1, (min(1, alpha) * 255).rounded())),
            progress: UInt16((max(0, min(1, progress)) * 65535).rounded())
        )
    }

    static func mirrored(_ packet: KvmEdgeGlowPacket, on seams: [SoftKvmResolvedSeam]) -> Self {
        guard packet.alpha > 0, let seam = seams.first(where: {
            $0.localEdge == packet.edge.opposite && $0.localDisplay.displayKey == packet.target
            && $0.peerDisplay.displayKey == packet.source
        }) else { return .hidden }
        return Self(
            isVisible: true, seam: seam, seamId: SoftKvmEdgeGlowEvaluator.seamId(for: seam),
            alpha: Double(packet.alpha) * 0.57 / 255, perpendicularDistancePt: 0,
            progress: Double(packet.progress) / 65535
        )
    }

    static let hidden = SoftKvmEdgeGlowState(
        isVisible: false,
        seam: nil,
        seamId: nil,
        alpha: 0.0,
        perpendicularDistancePt: .infinity
    )
}

enum SoftKvmEdgeGlowEvaluator {
    static let enterDistancePt: Double = 28.0
    static let exitDistancePt: Double = 32.0
    static let fullAlphaDistancePt: Double = 4.0
    static let parallelPaddingPt: Double = 8.0

    static func seamId(for seam: SoftKvmResolvedSeam) -> String {
        SoftKvmDragSeamHysteresis.seamIdentifier(seam)
    }

    static func smoothstepAlpha(forDistancePt dist: Double) -> Double {
        guard dist.isFinite else { return 0.0 }
        let span = enterDistancePt - fullAlphaDistancePt
        guard span > 0.0 else { return dist <= fullAlphaDistancePt ? 1.0 : 0.0 }
        let t = PeerLayoutEngine.clamp((enterDistancePt - dist) / span, min: 0.0, max: 1.0)
        return t * t * (3.0 - 2.0 * t)
    }

    /// 纯函数窄带近边辉光判定：
    /// - 仅当 `isGlowAllowed == true`（即 `isCrossingToggleActive || isRemoteCrossingActive`）时允许发光；关闭态或锁定在被控端时恒返回 `.hidden`（`alpha = 0`）；
    /// - 平行重叠段限制：光标沿接缝方向坐标必须落在 `[min(start, end) - 8.0, max(start, end) + 8.0]` 内；
    /// - 垂直距离感应带：未激活时 `<= 28.0 pt` 进入，已激活同一接缝时 `<= 32.0 pt`（`4pt` 滞回）保持，超出 `32.0 pt` 离区返回 `.hidden`；
    /// - 多条接缝时仅返回当前垂直距离最近的那一条接缝及其 `alpha`。
    static func evaluate(
        cursor: CGPoint,
        seams: [SoftKvmResolvedSeam],
        isGlowAllowed: Bool,
        activeSeamId: String? = nil
    ) -> SoftKvmEdgeGlowState {
        guard isGlowAllowed,
              !seams.isEmpty,
              cursor.x.isFinite,
              cursor.y.isFinite else {
            return .hidden
        }

        var best: (seam: SoftKvmResolvedSeam, id: String, dist: Double)?

        for seam in seams {
            let inwardDist = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: cursor,
                display: seam.localDisplay,
                edge: seam.localEdge
            )
            // 仅响应位于当前屏幕一侧（含 2pt 贴边容差）的光标，避免相邻屏对侧误亮
            guard inwardDist >= -2.0, inwardDist <= exitDistancePt else { continue }
            let perpDist = max(0.0, inwardDist)

            let parallelCoord: Double
            switch seam.localEdge {
            case .left, .right:
                parallelCoord = Double(cursor.y)
            case .top, .bottom:
                parallelCoord = Double(cursor.x)
            }
            let pMin = min(seam.localSeamStartPt, seam.localSeamEndPt) - parallelPaddingPt
            let pMax = max(seam.localSeamStartPt, seam.localSeamEndPt) + parallelPaddingPt
            guard parallelCoord >= pMin && parallelCoord <= pMax else { continue }

            let id = seamId(for: seam)
            let maxAllowedDist = (activeSeamId == id) ? exitDistancePt : enterDistancePt
            guard perpDist <= maxAllowedDist else { continue }

            if let existing = best {
                if perpDist < existing.dist - 1e-9 || (abs(perpDist - existing.dist) <= 1e-9 && id < existing.id) {
                    best = (seam, id, perpDist)
                }
            } else {
                best = (seam, id, perpDist)
            }
        }

        guard let winner = best else {
            return .hidden
        }
        let alpha = smoothstepAlpha(forDistancePt: winner.dist)
        let seam = winner.seam
        let position = Double(seam.localEdge.isVerticalBoundary ? cursor.y : cursor.x)
        let start = min(seam.localSeamStartPt, seam.localSeamEndPt)
        let span = abs(seam.localSeamEndPt - seam.localSeamStartPt)
        return SoftKvmEdgeGlowState(
            isVisible: true,
            seam: winner.seam,
            seamId: winner.id,
            alpha: alpha,
            perpendicularDistancePt: winner.dist,
            progress: span > 0 ? min(1, max(0, (position - start) / span)) : 0
        )
    }
}

// MARK: - 对等无主从双向共享键鼠状态机（SYMMETRIC_KVM_SPEC §1.3–§1.4，纯 Swift，时钟注入，100% 可单测）

public enum SoftKvmPoolMode: UInt8, Codable, Equatable, Sendable {
    case locked = 0
    case pooledOpen = 1
    case pooledCursorLocked = 2

    public var logLabel: String {
        switch self {
        case .locked: return "locked"
        case .pooledOpen: return "pooledOpen"
        case .pooledCursorLocked: return "pooledCursorLocked"
        }
    }
}

/// 分布式共享合体账本（SYMMETRIC_KVM_SPEC §1.3.1）。
public struct PooledLedger: Equatable, Sendable {
    public var poolEpochMs: Int64 = 0
    public var poolWriterHostId: String = ""
    public var poolWriterOs: String = ""
    public var poolMode: SoftKvmPoolMode = .locked
    public var initiatorHostId: String = ""
    public var activeFocusHostId: String = ""
    public var sessionId: UInt32 = 0
    /// 本机最近一次发出 `0x30 KvmCrossEnter` 时的统一微秒时间戳（用于双端同跨 Glare 碰撞裁决）
    public var lastOutboundCrossUnifiedTsUs: Int64 = 0
    /// 进入 `PooledRemoteFocus` 隐藏停泊前记录的本机光标安全恢复坐标
    public var preParkCursorPoint: CGPoint? = nil

    public init() {}

    public mutating func reset() {
        poolEpochMs = 0
        poolWriterHostId = ""
        poolWriterOs = ""
        poolMode = .locked
        initiatorHostId = ""
        activeFocusHostId = ""
        sessionId = 0
        lastOutboundCrossUnifiedTsUs = 0
        preParkCursorPoint = nil
    }
}

enum SoftKvmState: Equatable, Sendable {
    case locked
    case armedLocal
    case blockedNoPeerDisplay
    case crossedToPeer(sessionId: UInt32)
    case controlledByPeer(sessionId: UInt32)

    /// v2 对等无主从合体态：唯一可见共享光标位于本机屏幕（与 `.armedLocal` 同槽，保证 `LocalSeamWarpEngine` 穷尽 switch 零改动兼容）
    static var pooledLocalFocus: SoftKvmState { .armedLocal }

    /// v2 对等无主从合体态：唯一可见共享光标位于对端屏幕、本机光标隐藏停泊（与 `.crossedToPeer` 同槽）
    static func pooledRemoteFocus(sessionId: UInt32) -> SoftKvmState { .crossedToPeer(sessionId: sessionId) }

    var isPooledLocalFocus: Bool {
        switch self {
        case .armedLocal, .controlledByPeer:
            return true
        case .locked, .blockedNoPeerDisplay, .crossedToPeer:
            return false
        }
    }

    var isPooledRemoteFocus: Bool {
        if case .crossedToPeer = self { return true }
        return false
    }

    var isPooled: Bool {
        isPooledLocalFocus || isPooledRemoteFocus
    }

    var isCrossedToPeer: Bool {
        if case .crossedToPeer = self { return true }
        return false
    }

    var isControlledByPeer: Bool {
        if case .controlledByPeer = self { return true }
        return false
    }

    var activeSessionId: UInt32? {
        switch self {
        case .crossedToPeer(let id), .controlledByPeer(let id):
            return id
        default:
            return nil
        }
    }

    var logLabel: String {
        switch self {
        case .locked: return "locked"
        case .armedLocal: return "pooledLocalFocus"
        case .blockedNoPeerDisplay: return "blockedNoPeerDisplay"
        case .crossedToPeer(let id): return "pooledRemoteFocus(#\(id))"
        case .controlledByPeer(let id): return "controlledByPeer(#\(id))"
        }
    }
}

enum SoftKvmOverlayMode: Equatable, Sendable {
    case hidden
    case armedLocal(seams: [SoftKvmResolvedSeam], peerHostName: String)
    case blockedNoPeerDisplay(reasonText: String)
    case armedRemoteReturn(seams: [SoftKvmResolvedSeam], peerHostName: String)
}

struct SoftKvmContext: Equatable, Sendable {
    let isEnabled: Bool
    let isPeerConnected: Bool
    let isPeerSoftKvmEnabled: Bool
    let role: SoftKvmRole
    let localHostId: String
    let peerHostName: String
    let localTopology: PeerHostTopology?
    let peerTopology: PeerHostTopology?
    let sharedLayout: SharedPeerLayout?
    let unifiedLayout: UnifiedWorkspaceLayout?
    let swapCmdCtrl: Bool
    /// `PortHostSync` 判定全部共享屏幕归本机所有（对端无独立活跃屏）
    let portHostAllSharedDisplaysOnLocal: Bool
    let peerIndependentActiveDisplayCount: Int?
    /// 校准/免快捷键自由跨屏模式是否激活（默认 false 确保向后兼容）
    var isCalibrationFreeCrossActive: Bool = false
    /// 实屏标尺校准会话是否处于激活态（含 PooledOpen 非发起端/受控端；默认 false 确保向后兼容）
    var isCalibrationSessionActive: Bool = false
    /// 本机是否处于锁屏/休眠/会话非活跃态（默认 false 确保向后兼容）
    var isScreenLockedOrSessionInactive: Bool = false
    /// 本机是否处于 macOS `IsSecureEventInputEnabled()` 安全输入态（默认 false 确保向后兼容）
    var isSecureEventInputEnabled: Bool = false
    let localOs: String
    let peerOs: String?

    var effectivePeerOs: String? {
        PeerWireConstants.normalizeOsTag(peerOs ?? peerTopology?.os)
    }

    var isHomogeneousOsPeer: Bool {
        guard let normalizedLocal = PeerWireConstants.normalizeOsTag(localOs),
              let normalizedPeer = effectivePeerOs else {
            return false
        }
        return normalizedLocal == normalizedPeer
    }

    /// 实际外发修饰键互换意图：同构 OS 配对（如 `Mac ↔ Mac`）强制关闭 `.swapCmdCtrl`。
    var effectiveSwapCmdCtrl: Bool {
        swapCmdCtrl && !isHomogeneousOsPeer
    }

    init(
        isEnabled: Bool,
        isPeerConnected: Bool,
        isPeerSoftKvmEnabled: Bool = true,
        role: SoftKvmRole = .controller,
        localHostId: String,
        peerHostName: String = "对端设备",
        localTopology: PeerHostTopology?,
        peerTopology: PeerHostTopology?,
        sharedLayout: SharedPeerLayout? = nil,
        unifiedLayout: UnifiedWorkspaceLayout? = nil,
        swapCmdCtrl: Bool = true,
        portHostAllSharedDisplaysOnLocal: Bool = false,
        peerIndependentActiveDisplayCount: Int? = nil,
        isCalibrationFreeCrossActive: Bool = false,
        isCalibrationSessionActive: Bool = false,
        isScreenLockedOrSessionInactive: Bool = false,
        isSecureEventInputEnabled: Bool = false,
        localOs: String? = nil,
        peerOs: String? = nil
    ) {
        self.isEnabled = isEnabled
        self.isPeerConnected = isPeerConnected
        self.isPeerSoftKvmEnabled = isPeerSoftKvmEnabled
        self.role = role
        self.localHostId = localHostId
        self.peerHostName = peerHostName
        self.localTopology = localTopology
        self.peerTopology = peerTopology
        self.sharedLayout = sharedLayout
        self.unifiedLayout = unifiedLayout
        self.swapCmdCtrl = swapCmdCtrl
        self.portHostAllSharedDisplaysOnLocal = portHostAllSharedDisplaysOnLocal
        self.peerIndependentActiveDisplayCount = peerIndependentActiveDisplayCount
        self.isCalibrationFreeCrossActive = isCalibrationFreeCrossActive
        self.isCalibrationSessionActive = isCalibrationSessionActive
        self.isScreenLockedOrSessionInactive = isScreenLockedOrSessionInactive
        self.isSecureEventInputEnabled = isSecureEventInputEnabled
        self.localOs = PeerWireConstants.normalizeOsTag(localOs ?? localTopology?.os) ?? "macos"
        self.peerOs = PeerWireConstants.normalizeOsTag(peerOs)
    }
}

enum SoftKvmToggleRejectReason: String, Equatable, Sendable {
    case peerDisconnected = "peer_disconnected"
    case peerDisabled = "peer_disabled"
    case noActivePeerDisplay = "no_active_peer_display"
    case noOverlappingSeam = "no_overlapping_seam"
    case localDisabled = "local_disabled"
    case notController = "not_controller"

    var displayMessage: String {
        switch self {
        case .peerDisconnected: return "对端未连接，无法开启跨屏"
        case .peerDisabled: return "对端未开启键鼠跨屏"
        case .noActivePeerDisplay: return "对端当前无活跃屏幕"
        case .noOverlappingSeam: return "未检测到有效跨屏共享边"
        case .localDisabled: return "本机未开启键鼠跨屏"
        case .notController: return "仅主控端可切换跨屏开关"
        }
    }
}

enum SoftKvmEffect: Equatable, Sendable {
    case updateOverlay(SoftKvmOverlayMode)
    case captureLocalInput(anchorCenter: CGPoint)
    case releaseLocalInput(warpTo: CGPoint?)
    case warpLocalCursor(to: CGPoint)
    case clampLocalCursorToBezel(to: CGPoint)
    case sendCrossEnter(KvmCrossEnterPayload)
    case sendCrossLeave(KvmCrossLeavePayload)
    case sendInputBatch(KvmInputBatch)
    case sendKeyUpSweep(KvmKeyUpSweepPayload)
    case sendControlSync(KvmControlSyncPayload)
    case executeLocalKeyUpSweep(keys: [UInt16], buttons: [UInt16])
    case notifyCrossingModeChanged(active: Bool, cursorLockedOnPeer: Bool, reason: String?)
    case notifyToggleRejected(SoftKvmToggleRejectReason)
    case notifyEmergencyReclaim(
        reason: String,
        initiatorHostId: String? = nil,
        initiatorOs: String? = nil,
        cancelledItems: [String]? = nil
    )
}

struct PendingSwitchFocusHandoff: Equatable, Sendable {
    static let defaultWindowMs: Int64 = 3_000

    let targetDisplayKey: String
    let forceIfLocalZeroDisplay: Bool
    let expiresAtMs: Int64

    enum Resolution: Equatable, Sendable {
        case keepWaiting
        case clear
        case execute
    }

    func isExpired(atMs nowMs: Int64) -> Bool {
        nowMs > expiresAtMs
    }

    /// 评估短时待决切源移交在当前拓扑与状态下的动作（v2 对等无主从，双端均可触发）：
    /// - 超时、禁用、断连或状态机不在 `.locked` -> `.clear`；
    /// - 对端尚未上报有效活跃屏（或仍与本机物理同屏冲突）-> `.keepWaiting`；
    /// - 对端已具备活跃屏时：若开启 `switchFocusFollow` 直接 `.execute`；
    ///   若仅由 `forceIfLocalZeroDisplay` 触发，则需本机 `localTopology` 已归零活跃屏才 `.execute`，否则继续 `.keepWaiting` 直至归零或 3s 超时清空。
    func evaluate(
        state: SoftKvmState,
        context: SoftKvmContext,
        switchFocusFollow: Bool,
        nowMs: Int64
    ) -> Resolution {
        guard !isExpired(atMs: nowMs),
              context.isEnabled,
              context.isPeerConnected,
              state == .locked else {
            return .clear
        }
        guard SoftKvmTopologyGate.evaluate(
            isPeerConnected: context.isPeerConnected,
            peerTopology: context.peerTopology,
            portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
            peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
        ) == nil else {
            return .keepWaiting
        }
        if switchFocusFollow {
            return .execute
        }
        if forceIfLocalZeroDisplay {
            let localHasZeroActiveDisplays: Bool = {
                guard let localTopo = context.localTopology else { return false }
                return localTopo.activeDisplayCount <= 0 || !localTopo.displays.contains(where: \.isActive)
            }()
            return localHasZeroActiveDisplays ? .execute : .keepWaiting
        }
        return .clear
    }
}

struct SoftKvmHudDecision: Equatable, Sendable {
    let title: String
    let subtitle: String
    let active: Bool
    let isWarning: Bool
}

enum SoftKvmHudPolicy {
    static func resolveCrossingModeHud(
        active: Bool,
        cursorLockedOnPeer: Bool,
        reason: String?,
        isLocalInRemoteFocus: Bool,
        peerDisplayName: String,
        activeFocusHostDisplayName: String
    ) -> SoftKvmHudDecision? {
        let normalizedReason = (reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if active && cursorLockedOnPeer {
            if isLocalInRemoteFocus {
                return SoftKvmHudDecision(
                    title: "光标已锁定在 \(peerDisplayName)",
                    subtitle: "再按快捷键解锁 / 连按 3 次 Esc 收回本机",
                    active: true,
                    isWarning: true
                )
            }
            return SoftKvmHudDecision(
                title: "共享光标已锁定",
                subtitle: "已固定在 \(activeFocusHostDisplayName) · 再按快捷键解锁",
                active: true,
                isWarning: false
            )
        }
        if active && isLocalInRemoteFocus {
            return SoftKvmHudDecision(
                title: "键鼠焦点已切至 \(peerDisplayName)",
                subtitle: "移回屏幕边缘或连按 3 次 Esc 立即收回本机",
                active: true,
                isWarning: true
            )
        }
        if active {
            if normalizedReason == "cursor_unlock" {
                return SoftKvmHudDecision(
                    title: "跨屏接缝已解锁",
                    subtitle: "可自由推过屏幕边缘",
                    active: true,
                    isWarning: false
                )
            }
            if normalizedReason == "auto_pool" || normalizedReason == "auto_pool_keep_focus" {
                return nil
            }
            return SoftKvmHudDecision(
                title: "MiDisplay 跨屏已激活",
                subtitle: "双端键鼠已汇入共享光标",
                active: true,
                isWarning: false
            )
        }
        let subtitle: String
        switch normalizedReason {
        case "peer_disconnected":
            subtitle = "对端已断开连接"
        case "no_active_peer_display":
            subtitle = "对端无活跃屏幕"
        case "no_overlapping_seam":
            subtitle = "未配置相邻重叠边"
        default:
            subtitle = "双端已恢复独立光标控制"
        }
        return SoftKvmHudDecision(
            title: "MiDisplay 跨屏已关闭",
            subtitle: subtitle,
            active: false,
            isWarning: false
        )
    }
}

struct SoftKvmStateMachine: Sendable {
    private(set) var state: SoftKvmState = .locked
    /// v2 分布式共享合体账本（SYMMETRIC_KVM_SPEC §1.3.1）
    private(set) var ledger = PooledLedger()
    /// 跨屏通道开关（Toggle 模式，默认 `false`）
    private(set) var isCrossingToggleActive: Bool = false
    /// 对端同步过来的跨屏通道开启态（经 `0x34 crossing_mode_sync` 同步，默认 `false`）
    private(set) var isRemoteCrossingActive: Bool = false
    /// 实屏标尺校准期间的临时免按键自由跨屏开关
    private(set) var isCalibrationFreeCrossActive: Bool = false
    /// 当前是否允许通过共享边穿越/返回
    private(set) var isCrossingArmedOnRemote: Bool = false
    /// 是否因用户触发 `3×Esc` 紧急收回而暂停自动入池（仅 `reason == "emergency_reclaim"` 时置 true）
    private(set) var emergencyReclaimPausedAutoPool: Bool = false
    /// 最近一次 `0x34 crossing_mode_sync` 的单调时间戳，防乱序旧包覆盖
    private(set) var lastCrossingSyncEpochMs: Int64 = 0
    /// 当前跨入落点防反弹门控（仅保护刚跨入的同屏同边）
    private(set) var entryBounceGuard: SoftKvmEntryBounceGuard?
    /// 拖拽态贴边防误跨阻尼状态
    private(set) var dragSeamHysteresis = SoftKvmDragSeamHysteresis()
    /// 校准期贴边防误跨阻尼墙状态
    private(set) var calibrationEdgeDamping = SoftKvmCalibrationEdgeDamping()
    private var wasLocalDragging: Bool = false
    /// 上一帧光标坐标（进入 `.pooledLocalFocus` 时重置，用于单帧跨内接缝线段穿越检测）
    private(set) var prevCursorPoint: CGPoint?
    private(set) var remoteSwapCmdCtrl: Bool = false
    /// 记录最近已知对端是否与本机 OS 同构，确保外发批次在未显式传入 context 时也能自动抑制 `.swapCmdCtrl`。
    private(set) var lastKnownPeerIsHomogeneousOs: Bool = false
    private(set) var nextSessionId: UInt32 = 1
    private(set) var lastKeepaliveSentMs: Int64 = 0
    private(set) var lastControlledReturnReadyAtMs: Int64 = 0
    /// 远端会话下最近一次收到远端实质输入事件（非空 keepalive）的时间戳
    private(set) var lastControlledRealInputMs: Int64 = 0
    /// 本机最近一次主动跨出发出 `0x30 KvmCrossEnter` 的单调毫秒时间戳（用于对称有界 Glare 窗）
    private(set) var lastOutboundCrossLocalMs: Int64 = 0
    /// 最近一次主动结束会话或发送孤儿自愈帧的时间戳（防在途尾包抖动）
    private(set) var lastOutboundSessionEndMs: Int64?
    /// 最近一次收到对端 `0x34 emergency_reclaim` 的时间戳，用于 `.locked` 免按键校准模式 600ms 拒收退避防风暴
    private(set) var lastEmergencyReclaimAtMs: Int64?
    /// 是否已武装远端输入看门狗（由入站 `0x30` 或远端按下键触发，防止断网粘键）
    private(set) var remoteSessionWatchdogArmed: Bool = false
    /// 主线程从长阻塞中恢复时给予的看门狗宽限截止时间（ms），避免已排队 `0x32` 尚未处理即误杀
    private var watchdogGraceUntilMs: Int64 = 0
    /// 最近一次观测到本机真实物理键鼠输入的时间戳（ms）
    private(set) var lastLocalPhysicalInputMs: Int64 = 0
    /// 从 `.pooledLocalFocus` 因内部自愈原因退回 `.locked` 后的本地焦点保护截止时间（ms）
    private(set) var recentLocalFocusGuardUntilMs: Int64 = 0
    /// 当前 `.locked` 周期内是否已消费过单次 `auto_pool_keep_focus` 反推，确保数学 0 乒乓
    private var autoPoolKeepFocusUsedInCurrentLockedEpoch: Bool = false
    private(set) var tripleEscape = TripleEscapeDetector()
    private(set) var controlledSweepTracker = KeyUpSweepTracker()

    /// 记录本机真实物理输入时间，供 `.locked` / `.pooledLocalFocus` 态下活跃度裁决与防抢焦点使用。
    mutating func recordLocalPhysicalInput(nowMs: Int64) {
        if nowMs > lastLocalPhysicalInputMs {
            lastLocalPhysicalInputMs = nowMs
        }
    }

    /// 武装本地焦点保护截止时间（如 `abort_safety` 校准异常退出后防冷却期满瞬间被对端 `auto_pool` 劫持）。
    mutating func armRecentLocalFocusGuard(untilMs: Int64) {
        if untilMs > recentLocalFocusGuardUntilMs {
            recentLocalFocusGuardUntilMs = untilMs
        }
    }

    /// 计算当前本机真实物理输入空闲时长（ms）：
    /// - 本地焦点保护窗内返回 `0`（最高活跃优先级）；
    /// - 有物理输入记录且单调递增返回 `nowMs - lastLocalPhysicalInputMs`；
    /// - 否则返回 `nil`。
    func currentLocalInputIdleMs(nowMs: Int64) -> Int64? {
        if recentLocalFocusGuardUntilMs > 0 && nowMs < recentLocalFocusGuardUntilMs {
            return 0
        }
        if lastLocalPhysicalInputMs > 0 && nowMs >= lastLocalPhysicalInputMs {
            return nowMs - lastLocalPhysicalInputMs
        }
        return nil
    }

    /// 当前活跃会话围栏 ID（优先取账本 `ledger.sessionId`，回退 `state.activeSessionId`）
    var activeSessionId: UInt32? {
        if ledger.sessionId != 0 {
            return ledger.sessionId
        }
        return state.activeSessionId
    }

    /// 共享光标是否锁定在当前焦点屏幕（`poolMode == .pooledCursorLocked` 或旧版锁定态）
    var isCursorLockedOnPeer: Bool {
        ledger.poolMode == .pooledCursorLocked || (state.isCrossedToPeer && !isCrossingToggleActive && ledger.poolMode == .locked)
    }

    /// 当前跨屏通道是否开启（合体自由穿越态、Toggle 开或校准模式开）
    var isLocalCrossingChannelOpen: Bool {
        if ledger.poolMode == .pooledCursorLocked && !isCalibrationFreeCrossActive {
            return false
        }
        return ledger.poolMode == .pooledOpen || isCrossingToggleActive || isCalibrationFreeCrossActive
    }

    /// 是否允许窄带近边辉光显示（锁定当前屏或关闭态恒为 false；自由合体态或远端开启同步时为 true）
    var isEdgeGlowAllowed: Bool {
        if ledger.poolMode == .pooledCursorLocked {
            return false
        }
        return ledger.poolMode == .pooledOpen || isCrossingToggleActive || isRemoteCrossingActive
    }

    /// 本机处于远端焦点态时，是否向对端上报 `crossingArmedOnRemote == true`。
    var isEffectiveCrossingArmedOnRemote: Bool {
        state.isPooledRemoteFocus && isLocalCrossingChannelOpen
    }

    /// 是否允许将光标推过共享边穿越/返回。
    var canControlledReturn: Bool {
        if ledger.poolMode == .pooledCursorLocked && !isCalibrationFreeCrossActive {
            return false
        }
        if ledger.poolMode == .pooledOpen {
            return true
        }
        if lastCrossingSyncEpochMs > 0 {
            return isRemoteCrossingActive || isCalibrationFreeCrossActive
        }
        return isRemoteCrossingActive || isCrossingArmedOnRemote || isCalibrationFreeCrossActive
    }

    /// 解析当前本机与对端所有活跃屏幕之间的跨机接触接缝（Contract Section 3.5：`gap <= 15mm`, `overlap >= 20mm`）。
    static func resolveActiveSeams(context: SoftKvmContext) -> [SoftKvmResolvedSeam] {
        guard let localTopo = context.localTopology,
              let peerTopo = context.peerTopology else {
            return []
        }
        let activeLocals = localTopo.displays.filter(\.isActive)
        let activePeers = peerTopo.displays.filter(\.isActive)
        guard !activeLocals.isEmpty, !activePeers.isEmpty else {
            return []
        }

        if let unified = context.unifiedLayout {
            let localEntries = unified.displays.filter { $0.hostId == context.localHostId }
            let peerEntries = unified.displays.filter { $0.hostId == peerTopo.hostId }
            if !localEntries.isEmpty && !peerEntries.isEmpty {
                let activeLocalsByKey = Dictionary(
                    activeLocals.map { ($0.displayKey, $0) },
                    uniquingKeysWith: { first, _ in first }
                )
                let activePeersByKey = Dictionary(
                    activePeers.map { ($0.displayKey, $0) },
                    uniquingKeysWith: { first, _ in first }
                )
                var rawSeams: [SoftKvmResolvedSeam] = []
                let maxGapMm = 15.0
                let minOverlapMm = 20.0

                for lEntry in localEntries {
                    guard let localDesc = activeLocalsByKey[lEntry.displayKey] else { continue }
                    for rEntry in peerEntries {
                        guard let peerDesc = activePeersByKey[rEntry.displayKey] else { continue }

                        let vOverlap = min(lEntry.maxYMm, rEntry.maxYMm) - max(lEntry.yMm, rEntry.yMm)
                        let hOverlap = min(lEntry.maxXMm, rEntry.maxXMm) - max(lEntry.xMm, rEntry.xMm)

                        // Right edge of L touching Left edge of R
                        if abs(rEntry.xMm - lEntry.maxXMm) <= maxGapMm && vOverlap >= minOverlapMm {
                            let offsetMm = rEntry.yMm - lEntry.yMm
                            if let seam = PeerLayoutEngine.computeOverlapSeam(
                                anchor: localDesc, peer: peerDesc, edgeOnAnchor: .right, offsetMm: offsetMm
                            ) {
                                rawSeams.append(SoftKvmResolvedSeam(
                                    localDisplay: localDesc, peerDisplay: peerDesc,
                                    localEdge: .right, localSeamStartPt: seam.anchorStartPt, localSeamEndPt: seam.anchorEndPt,
                                    localIsAnchor: true, edgeOnAnchor: .right, offsetMm: offsetMm, overlapLengthMm: seam.overlapLengthMm
                                ))
                            }
                        }

                        // Left edge of L touching Right edge of R
                        if abs(rEntry.maxXMm - lEntry.xMm) <= maxGapMm && vOverlap >= minOverlapMm {
                            let offsetMm = rEntry.yMm - lEntry.yMm
                            if let seam = PeerLayoutEngine.computeOverlapSeam(
                                anchor: localDesc, peer: peerDesc, edgeOnAnchor: .left, offsetMm: offsetMm
                            ) {
                                rawSeams.append(SoftKvmResolvedSeam(
                                    localDisplay: localDesc, peerDisplay: peerDesc,
                                    localEdge: .left, localSeamStartPt: seam.anchorStartPt, localSeamEndPt: seam.anchorEndPt,
                                    localIsAnchor: true, edgeOnAnchor: .left, offsetMm: offsetMm, overlapLengthMm: seam.overlapLengthMm
                                ))
                            }
                        }

                        // Bottom edge of L touching Top edge of R
                        if abs(rEntry.yMm - lEntry.maxYMm) <= maxGapMm && hOverlap >= minOverlapMm {
                            let offsetMm = rEntry.xMm - lEntry.xMm
                            if let seam = PeerLayoutEngine.computeOverlapSeam(
                                anchor: localDesc, peer: peerDesc, edgeOnAnchor: .bottom, offsetMm: offsetMm
                            ) {
                                rawSeams.append(SoftKvmResolvedSeam(
                                    localDisplay: localDesc, peerDisplay: peerDesc,
                                    localEdge: .bottom, localSeamStartPt: seam.anchorStartPt, localSeamEndPt: seam.anchorEndPt,
                                    localIsAnchor: true, edgeOnAnchor: .bottom, offsetMm: offsetMm, overlapLengthMm: seam.overlapLengthMm
                                ))
                            }
                        }

                        // Top edge of L touching Bottom edge of R
                        if abs(rEntry.maxYMm - lEntry.yMm) <= maxGapMm && hOverlap >= minOverlapMm {
                            let offsetMm = rEntry.xMm - lEntry.xMm
                            if let seam = PeerLayoutEngine.computeOverlapSeam(
                                anchor: localDesc, peer: peerDesc, edgeOnAnchor: .top, offsetMm: offsetMm
                            ) {
                                rawSeams.append(SoftKvmResolvedSeam(
                                    localDisplay: localDesc, peerDisplay: peerDesc,
                                    localEdge: .top, localSeamStartPt: seam.anchorStartPt, localSeamEndPt: seam.anchorEndPt,
                                    localIsAnchor: true, edgeOnAnchor: .top, offsetMm: offsetMm, overlapLengthMm: seam.overlapLengthMm
                                ))
                            }
                        }
                    }
                }

                // 严格保留 `PeerLayoutEngine.computeOverlapSeam` 算出的真实物理重叠区间（端点按底层相邻关系精确启用/豁免边角死区），
                // 使常规跨屏边界与翡翠绿门户条 100% 忠于真实物理重叠区，彻底消灭高矮屏非重叠死区 `clamp(0, 1)` 垂直猛跳。
                return rawSeams.map { $0.withLocalDisplayBacking(activeLocalDisplays: activeLocals) }
            }
        }

        if let layout = context.sharedLayout {
            let adj = layout.adjacency
            if adj.anchorHostId == context.localHostId {
                let localDisp = activeLocals.first(where: { $0.displayKey == adj.anchorDisplayKey }) ?? activeLocals[0]
                let peerDisp = activePeers.first(where: { $0.displayKey == adj.peerDisplayKey }) ?? activePeers[0]
                if let seam = PeerLayoutEngine.computeOverlapSeam(
                    anchor: localDisp,
                    peer: peerDisp,
                    edgeOnAnchor: adj.edgeOnAnchor,
                    offsetMm: adj.offsetMm
                ) {
                    return [SoftKvmResolvedSeam(
                        localDisplay: localDisp,
                        peerDisplay: peerDisp,
                        localEdge: adj.edgeOnAnchor,
                        localSeamStartPt: seam.anchorStartPt,
                        localSeamEndPt: seam.anchorEndPt,
                        localIsAnchor: true,
                        edgeOnAnchor: adj.edgeOnAnchor,
                        offsetMm: adj.offsetMm,
                        overlapLengthMm: seam.overlapLengthMm
                    ).withLocalDisplayBacking(activeLocalDisplays: activeLocals)]
                }
            } else if adj.peerHostId == context.localHostId || adj.anchorHostId == peerTopo.hostId {
                let localDisp = activeLocals.first(where: { $0.displayKey == adj.peerDisplayKey }) ?? activeLocals[0]
                let peerDisp = activePeers.first(where: { $0.displayKey == adj.anchorDisplayKey }) ?? activePeers[0]
                if let seam = PeerLayoutEngine.computeOverlapSeam(
                    anchor: peerDisp,
                    peer: localDisp,
                    edgeOnAnchor: adj.edgeOnAnchor,
                    offsetMm: adj.offsetMm
                ) {
                    return [SoftKvmResolvedSeam(
                        localDisplay: localDisp,
                        peerDisplay: peerDisp,
                        localEdge: adj.edgeOnAnchor.opposite,
                        localSeamStartPt: seam.peerStartPt,
                        localSeamEndPt: seam.peerEndPt,
                        localIsAnchor: false,
                        edgeOnAnchor: adj.edgeOnAnchor,
                        offsetMm: adj.offsetMm,
                        overlapLengthMm: seam.overlapLengthMm
                    ).withLocalDisplayBacking(activeLocalDisplays: activeLocals)]
                }
            }
        }

        // 回退默认布局（本机主屏右侧居中对齐对端主屏）
        let localDisp = activeLocals.first(where: { $0.boundsX == 0 && $0.boundsY == 0 }) ?? activeLocals[0]
        let peerDisp = activePeers.first(where: { $0.boundsX == 0 && $0.boundsY == 0 }) ?? activePeers[0]
        let defAdj = PeerLayoutEngine.defaultAdjacency(
            anchorHostId: context.localHostId,
            anchorDisplay: localDisp,
            peerHostId: peerTopo.hostId,
            peerDisplay: peerDisp
        )
        guard let seam = PeerLayoutEngine.computeOverlapSeam(
            anchor: localDisp,
            peer: peerDisp,
            edgeOnAnchor: defAdj.edgeOnAnchor,
            offsetMm: defAdj.offsetMm
        ) else {
            return []
        }
        return [SoftKvmResolvedSeam(
            localDisplay: localDisp,
            peerDisplay: peerDisp,
            localEdge: defAdj.edgeOnAnchor,
            localSeamStartPt: seam.anchorStartPt,
            localSeamEndPt: seam.anchorEndPt,
            localIsAnchor: true,
            edgeOnAnchor: defAdj.edgeOnAnchor,
            offsetMm: defAdj.offsetMm,
            overlapLengthMm: seam.overlapLengthMm
        ).withLocalDisplayBacking(activeLocalDisplays: activeLocals)]
    }

    static func resolveActiveSeam(context: SoftKvmContext) -> SoftKvmResolvedSeam? {
        resolveActiveSeams(context: context).first
    }

    /// 系统底层被 WindowServer 无缝贴合、但物理桌面上并不相邻的同机屏幕边界（例如被中间 Windows 屏隔开的两块 Mac 屏）：
    /// 键鼠共享开启且对端在线时，超出跨机接缝的异构 PPI 溢出段或防反弹冷却期一律按真实物理边框挡住，禁止飞跃对端直穿另一块本机屏；
    /// 键鼠共享关闭或对端离线时自动失效，恢复本机屏幕原生直通。
    struct SoftKvmBlockedLocalBoundary: Equatable, Sendable {
        let sourceDisplay: PeerDisplayDescriptor
        let neighborDisplay: PeerDisplayDescriptor
        let sourceEdge: PeerScreenEdge
        let osOverlapStartPt: Double
        let osOverlapEndPt: Double
    }

    static func resolveBlockedLocalBoundaries(
        context: SoftKvmContext,
        activeSeams: [SoftKvmResolvedSeam]
    ) -> [SoftKvmBlockedLocalBoundary] {
        guard !activeSeams.isEmpty,
              let localTopo = context.localTopology else {
            return []
        }
        let activeLocals = localTopo.displays.filter(\.isActive)
        guard activeLocals.count >= 2 else {
            return []
        }

        var physicalIntraHostPairs = Set<String>()
        var hasAuthoritativePhysicalPositions = false
        if let unified = context.unifiedLayout {
            let localSeamDisplays = LocalSeamDisplay.buildLocalDisplays(
                layout: unified,
                localTopology: localTopo
            )
            if localSeamDisplays.count >= 2 {
                hasAuthoritativePhysicalPositions = true
                let intraSeams = LocalSeamWarpEngine.resolveIntraHostSeams(displays: localSeamDisplays)
                for seam in intraSeams {
                    physicalIntraHostPairs.insert("\(seam.displayAKey)|\(seam.edgeOnA.rawValue)|\(seam.displayBKey)")
                    physicalIntraHostPairs.insert("\(seam.displayBKey)|\(seam.edgeOnB.rawValue)|\(seam.displayAKey)")
                }
            }
        }

        let edgeGapTol = 4.0
        var blocked: [SoftKvmBlockedLocalBoundary] = []
        for src in activeLocals {
            let minX = src.boundsX
            let maxX = minX + max(1.0, src.boundsW)
            let minY = src.boundsY
            let maxY = minY + max(1.0, src.boundsH)

            for dst in activeLocals where dst.displayKey != src.displayKey {
                let dMinX = dst.boundsX
                let dMaxX = dMinX + max(1.0, dst.boundsW)
                let dMinY = dst.boundsY
                let dMaxY = dMinY + max(1.0, dst.boundsH)

                let candidates: [(PeerScreenEdge, Bool, Double, Double)] = [
                    (.right, abs(dMinX - maxX) <= edgeGapTol, max(minY, dMinY), min(maxY, dMaxY)),
                    (.left, abs(dMaxX - minX) <= edgeGapTol, max(minY, dMinY), min(maxY, dMaxY)),
                    (.bottom, abs(dMinY - maxY) <= edgeGapTol, max(minX, dMinX), min(maxX, dMaxX)),
                    (.top, abs(dMaxY - minY) <= edgeGapTol, max(minX, dMinX), min(maxX, dMaxX)),
                ]

                for (edge, touches, ovStart, ovEnd) in candidates {
                    guard touches, (ovEnd - ovStart) > 0.5 else { continue }
                    let pairKey = "\(src.displayKey)|\(edge.rawValue)|\(dst.displayKey)"
                    if hasAuthoritativePhysicalPositions {
                        if physicalIntraHostPairs.contains(pairKey) {
                            continue
                        }
                    } else {
                        let edgeOccupiedByPeer = activeSeams.contains {
                            ($0.localDisplay.displayKey == src.displayKey && $0.localEdge == edge)
                                || ($0.localDisplay.displayKey == dst.displayKey && $0.localEdge == edge.opposite)
                        }
                        if !edgeOccupiedByPeer {
                            continue
                        }
                    }
                    blocked.append(SoftKvmBlockedLocalBoundary(
                        sourceDisplay: src,
                        neighborDisplay: dst,
                        sourceEdge: edge,
                        osOverlapStartPt: ovStart,
                        osOverlapEndPt: ovEnd
                    ))
                }
            }
        }
        return blocked
    }

    static func evaluateBlockedBoundaryClamp(
        boundaries: [SoftKvmBlockedLocalBoundary],
        from prev: CGPoint?,
        to cur: CGPoint
    ) -> CGPoint? {
        guard let prev, !boundaries.isEmpty else {
            return nil
        }
        let px = Double(prev.x)
        let py = Double(prev.y)
        let cx = Double(cur.x)
        let cy = Double(cur.y)

        for b in boundaries {
            let minX = b.sourceDisplay.boundsX
            let maxX = minX + max(1.0, b.sourceDisplay.boundsW)
            let minY = b.sourceDisplay.boundsY
            let maxY = minY + max(1.0, b.sourceDisplay.boundsH)
            guard px >= minX && px < maxX && py >= minY && py < maxY else {
                continue
            }
            let safeMaxX = max(minX, maxX - 1.0)
            let safeMinX = min(safeMaxX, minX + 1.0)
            let safeMaxY = max(minY, maxY - 1.0)
            let safeMinY = min(safeMaxY, minY + 1.0)

            switch b.sourceEdge {
            case .right:
                if cx >= maxX && cy >= b.osOverlapStartPt - 2.0 && cy <= b.osOverlapEndPt + 2.0 {
                    return CGPoint(
                        x: safeMaxX,
                        y: PeerLayoutEngine.clamp(cy, min: minY, max: safeMaxY)
                    )
                }
            case .left:
                if cx < minX && cy >= b.osOverlapStartPt - 2.0 && cy <= b.osOverlapEndPt + 2.0 {
                    return CGPoint(
                        x: safeMinX,
                        y: PeerLayoutEngine.clamp(cy, min: minY, max: safeMaxY)
                    )
                }
            case .bottom:
                if cy >= maxY && cx >= b.osOverlapStartPt - 2.0 && cx <= b.osOverlapEndPt + 2.0 {
                    return CGPoint(
                        x: PeerLayoutEngine.clamp(cx, min: minX, max: safeMaxX),
                        y: safeMaxY
                    )
                }
            case .top:
                if cy < minY && cx >= b.osOverlapStartPt - 2.0 && cx <= b.osOverlapEndPt + 2.0 {
                    return CGPoint(
                        x: PeerLayoutEngine.clamp(cx, min: minX, max: safeMaxX),
                        y: safeMinY
                    )
                }
            }
        }
        return nil
    }

    // MARK: - 1. 对等无主从 Toggle 跨屏开关、对称 Cursor Lock 与免快捷键校准自由跨屏模式

    /// 对等无主从 Toggle 跨屏开关（SYMMETRIC_KVM_SPEC §1.4，彻底移除主从角色门控）：
    /// - `.locked` / `.blockedNoPeerDisplay`：任意一端校验前置条件通过即进入 `.pooledLocalFocus`（`poolMode = .pooledOpen`，`activeFocusHostId = localHostId`），广播 v2 LWW `0x34 crossing_mode_sync`；
    /// - 任意合体态（`.pooledLocalFocus` 或 `.pooledRemoteFocus`，含 `.pooledCursorLocked`）：任意一端按 Toggle OFF 无条件同步退回 `.locked`，释放停泊光标并执行全量 KeyUpSweep。
    mutating func toggleCrossingMode(
        context: SoftKvmContext,
        cursor: CGPoint,
        nowMs: Int64,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        switch state {
        case .locked, .blockedNoPeerDisplay:
            let wasNotLocked = (state != .locked)
            func reject(_ reason: SoftKvmToggleRejectReason) -> [SoftKvmEffect] {
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                ledger.initiatorHostId = ""
                ledger.sessionId = 0
                clearOutboundCrossGlareToken()
                ledger.preParkCursorPoint = nil
                isCrossingToggleActive = false
                isRemoteCrossingActive = false
                isCrossingArmedOnRemote = false
                remoteSessionWatchdogArmed = false
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                var fx: [SoftKvmEffect] = []
                if wasNotLocked {
                    fx.append(.updateOverlay(.hidden))
                }
                fx.append(.notifyToggleRejected(reason))
                return fx
            }

            guard context.isPeerConnected else {
                return reject(.peerDisconnected)
            }
            guard context.isEnabled else {
                return reject(.localDisabled)
            }
            guard context.isPeerSoftKvmEnabled else {
                return reject(.peerDisabled)
            }
            if SoftKvmTopologyGate.evaluate(
                isPeerConnected: context.isPeerConnected,
                peerTopology: context.peerTopology,
                portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
            ) != nil {
                return reject(.noActivePeerDisplay)
            }
            let seams = Self.resolveActiveSeams(context: context)
            guard !seams.isEmpty else {
                return reject(.noOverlappingSeam)
            }

            let sid = allocateSessionId()
            let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
            ledger.poolEpochMs = epochMs
            ledger.poolWriterHostId = context.localHostId
            ledger.poolWriterOs = context.localOs
            ledger.poolMode = .pooledOpen
            ledger.initiatorHostId = context.localHostId
            ledger.activeFocusHostId = context.localHostId
            ledger.sessionId = sid
            clearOutboundCrossGlareToken()
            ledger.preParkCursorPoint = nil

            isCrossingToggleActive = true
            isRemoteCrossingActive = true
            isCrossingArmedOnRemote = false
            emergencyReclaimPausedAutoPool = false
            lastCrossingSyncEpochMs = epochMs
            lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            recentLocalFocusGuardUntilMs = 0
            state = .pooledLocalFocus
            prevCursorPoint = cursor
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()

            return [
                .updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)),
                .sendControlSync(KvmControlSyncPayload(
                    sessionId: sid,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: true,
                    cursorLockedOnPeer: false,
                    reason: "toggle_on",
                    epochMs: epochMs,
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: context.localHostId,
                    activeFocusHostId: context.localHostId
                )),
                .notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on"),
            ]

        case .armedLocal, .crossedToPeer, .controlledByPeer:
            let prevSession = activeSessionId ?? 0
            let wasRemoteFocus = state.isPooledRemoteFocus
            let prePark = ledger.preParkCursorPoint
            let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
            let swept = controlledSweepTracker.drainSweep()

            ledger.poolEpochMs = epochMs
            ledger.poolWriterHostId = context.localHostId
            ledger.poolWriterOs = context.localOs
            ledger.poolMode = .locked
            ledger.initiatorHostId = ""
            ledger.activeFocusHostId = ""
            ledger.sessionId = 0
            clearOutboundCrossGlareToken()
            ledger.preParkCursorPoint = nil

            state = .locked
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            lastCrossingSyncEpochMs = epochMs
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            recentLocalFocusGuardUntilMs = 0
            prevCursorPoint = nil
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            lastOutboundSessionEndMs = nowMs
            tripleEscape.reset()

            var fx: [SoftKvmEffect] = [.updateOverlay(.hidden)]
            if wasRemoteFocus {
                fx.append(.releaseLocalInput(warpTo: prePark))
            }
            if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                fx.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
            }
            if prevSession != 0 {
                fx.append(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: prevSession, reason: "toggle_off")))
            }
            fx.append(.sendControlSync(KvmControlSyncPayload(
                sessionId: prevSession,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: false,
                cursorLockedOnPeer: false,
                reason: "toggle_off",
                epochMs: epochMs,
                kvmSymVer: 2,
                writerHostId: context.localHostId,
                initiatorHostId: "",
                activeFocusHostId: ""
            )))
            fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "toggle_off"))
            return fx
        }
    }

    mutating func clearEmergencyReclaimPause() {
        emergencyReclaimPausedAutoPool = false
    }

    /// 默认常驻共享池自动入池对账：仅在 `.locked`、未因 `3×Esc` 暂停、非校准、已获 AX 权限且拓扑/重叠边就绪时进入 `PooledOpen`。
    mutating func reconcileAutoPool(
        context: SoftKvmContext,
        cursor: CGPoint = .zero,
        nowMs: Int64,
        isCalibrating: Bool = false,
        axTrusted: Bool = true,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        guard state == .locked,
              !emergencyReclaimPausedAutoPool,
              !isCalibrating,
              axTrusted,
              context.isEnabled,
              context.isPeerConnected,
              context.isPeerSoftKvmEnabled else {
            return []
        }
        if SoftKvmTopologyGate.evaluate(
            isPeerConnected: context.isPeerConnected,
            peerTopology: context.peerTopology,
            portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
            peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
        ) != nil {
            return []
        }
        let seams = Self.resolveActiveSeams(context: context)
        guard !seams.isEmpty else {
            return []
        }

        let localIdleMs = currentLocalInputIdleMs(nowMs: nowMs)
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        let sid = allocateSessionId()
        let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
        ledger.poolEpochMs = epochMs
        ledger.poolWriterHostId = context.localHostId
        ledger.poolWriterOs = context.localOs
        ledger.poolMode = .pooledOpen
        ledger.initiatorHostId = context.localHostId
        ledger.activeFocusHostId = context.localHostId
        ledger.sessionId = sid
        clearOutboundCrossGlareToken()
        ledger.preParkCursorPoint = nil

        isCrossingToggleActive = true
        isRemoteCrossingActive = true
        isCrossingArmedOnRemote = false
        lastCrossingSyncEpochMs = epochMs
        lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        recentLocalFocusGuardUntilMs = 0
        state = .pooledLocalFocus
        prevCursorPoint = cursor
        entryBounceGuard = nil
        resetLocalDragSeamHysteresis()

        return [
            .updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)),
            .sendControlSync(KvmControlSyncPayload(
                sessionId: sid,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: false,
                reason: "auto_pool",
                epochMs: epochMs,
                kvmSymVer: 2,
                writerHostId: context.localHostId,
                initiatorHostId: context.localHostId,
                activeFocusHostId: context.localHostId,
                senderIdleMs: localIdleMs
            )),
            .notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "auto_pool"),
        ]
    }

    /// 对称光标锁定切换（`PooledOpen ↔ PooledCursorLocked`，SYMMETRIC_KVM_SPEC §1.4 & §6.2.1）：
    /// 保持唯一共享光标停留在当前 `activeFocusHostId` 屏幕内，冻结/恢复共享接缝穿越与边缘辉光，双端键鼠持续池化操控该屏。
    mutating func toggleCursorLock(
        context: SoftKvmContext,
        nowMs: Int64,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        guard state.isPooled else { return [] }
        let nextLocked = (ledger.poolMode != .pooledCursorLocked)
        return setCursorLocked(nextLocked, context: context, nowMs: nowMs, epochNowMs: epochNowMs)
    }

    mutating func setCursorLocked(
        _ locked: Bool,
        context: SoftKvmContext,
        nowMs: Int64,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        guard state.isPooled else { return [] }
        let targetMode: SoftKvmPoolMode = locked ? .pooledCursorLocked : .pooledOpen
        if ledger.poolMode == targetMode {
            return []
        }

        let effectiveEpochNowMs = epochNowMs ?? nowMs
        let sid = activeSessionId ?? 0
        let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
        ledger.poolEpochMs = epochMs
        ledger.poolWriterHostId = context.localHostId
        ledger.poolWriterOs = context.localOs
        ledger.poolMode = targetMode
        lastCrossingSyncEpochMs = epochMs
        lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer

        isCrossingToggleActive = !locked
        isRemoteCrossingActive = !locked
        isCrossingArmedOnRemote = !locked

        let reason = locked ? "cursor_lock" : "cursor_unlock"
        var fx: [SoftKvmEffect] = []

        if state.isPooledLocalFocus {
            let seams = Self.resolveActiveSeams(context: context)
            if !locked, !seams.isEmpty {
                fx.append(.updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)))
            } else {
                fx.append(.updateOverlay(.hidden))
            }
        } else {
            fx.append(.updateOverlay(.hidden))
        }

        fx.append(.sendControlSync(KvmControlSyncPayload(
            sessionId: sid,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: locked,
            reason: reason,
            epochMs: epochMs,
            kvmSymVer: 2,
            writerHostId: context.localHostId,
            initiatorHostId: ledger.initiatorHostId,
            activeFocusHostId: ledger.activeFocusHostId
        )))

        if state.isPooledRemoteFocus {
            lastKeepaliveSentMs = nowMs
            let batch = makeBatch(
                sessionId: sid,
                events: [],
                keepalive: true,
                swapCmdCtrl: context.effectiveSwapCmdCtrl,
                extraArmed: context.isCalibrationFreeCrossActive
            )
            fx.append(.sendInputBatch(batch))
        }

        fx.append(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: locked, reason: reason))
        return fx
    }

    /// 统一判定当前是否处于校准期阻尼/深落点/180ms防反弹保护上下文（含 PooledOpen 非发起端）。
    func isCalibrationDampingActive(context: SoftKvmContext) -> Bool {
        isCalibrationFreeCrossActive || context.isCalibrationFreeCrossActive || context.isCalibrationSessionActive
    }

    /// 开启或关闭实屏标尺校准期间的临时免快捷键自由跨屏模式（v2 对等无主从，退出校准后恢复安全状态）。
    mutating func setCalibrationFreeCrossActive(
        _ active: Bool,
        context: SoftKvmContext,
        cursor: CGPoint?,
        nowMs: Int64
    ) -> [SoftKvmEffect] {
        let prevOpen = isLocalCrossingChannelOpen
        isCalibrationFreeCrossActive = active
        calibrationEdgeDamping.reset()
        let nowOpen = isLocalCrossingChannelOpen
        let openChanged = (prevOpen != nowOpen)

        switch state {
        case .locked, .armedLocal, .blockedNoPeerDisplay:
            guard context.isEnabled, nowOpen else {
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                if state != .locked && ledger.poolMode == .locked {
                    state = .locked
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = 0
                    clearOutboundCrossGlareToken()
                    return [.updateOverlay(.hidden)]
                }
                return []
            }

            if SoftKvmTopologyGate.evaluate(
                isPeerConnected: context.isPeerConnected,
                peerTopology: context.peerTopology,
                portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
            ) != nil {
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                if state != .locked {
                    state = .locked
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = 0
                    clearOutboundCrossGlareToken()
                    return [.updateOverlay(.hidden)]
                }
                return []
            }

            let seams = Self.resolveActiveSeams(context: context)
            guard !seams.isEmpty else {
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                if state != .locked {
                    state = .locked
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = 0
                    clearOutboundCrossGlareToken()
                    return [.updateOverlay(.hidden)]
                }
                return []
            }

            let wasArmed = (state == .armedLocal)
            let shouldEmit = !wasArmed || openChanged
            state = .armedLocal
            if !wasArmed || prevCursorPoint == nil {
                prevCursorPoint = cursor
            }
            return shouldEmit ? [.updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName))] : []

        case .crossedToPeer(let sessionId):
            lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
            isCrossingArmedOnRemote = nowOpen || context.isCalibrationFreeCrossActive
            guard openChanged else { return [] }
            lastKeepaliveSentMs = nowMs
            let batch = makeBatch(
                sessionId: sessionId,
                events: [],
                keepalive: true,
                swapCmdCtrl: context.effectiveSwapCmdCtrl
            )
            return [.sendInputBatch(batch)]

        case .controlledByPeer:
            return []
        }
    }

    /// 本地 `leftMouseUp` 或离开拖拽态时立即清空拖拽贴边推挤阻尼窗口。
    mutating func resetLocalDragSeamHysteresis() {
        dragSeamHysteresis.reset()
        wasLocalDragging = false
    }

    /// 兼容保留的旧版闲置接管入口（v2 已由 150ms `MotionLeaseArbiter` 取代，保留供旧调用点编译无错）。
    mutating func handleLocalPhysicalActivityWhileControlled(
        isSignificant: Bool,
        nowMs: Int64
    ) -> [SoftKvmEffect] {
        if isSignificant {
            recordLocalPhysicalInput(nowMs: nowMs)
        }
        guard isSignificant,
              case .controlledByPeer = state,
              !controlledSweepTracker.hasPressedInputs,
              nowMs - lastControlledRealInputMs >= SoftKvmWireConstants.controlledIdlePreemptThresholdMs else {
            return []
        }
        return performEmergencyReclaim(nowMs: nowMs, reason: "controlled_idle_preempt")
    }

    // MARK: - 2. 共享光标接缝穿越（焦点机 `.pooledLocalFocus` 在 `PooledOpen` 或校准模式命中重叠边界时穿越；`Locked` / `PooledCursorLocked` 100% 零穿越）

    mutating func handleLocalCursorMove(
        to cursor: CGPoint,
        from explicitPrev: CGPoint? = nil,
        delta: CGVector,
        context: SoftKvmContext,
        nowMs: Int64,
        isLocalDragging: Bool = false,
        unifiedTsUs: Int64? = nil,
        leaseOwnerHostId: String? = nil,
        heldButtonsMask: UInt8? = nil,
        preserveLeftButtonInSweep: Bool = false,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        recordLocalPhysicalInput(nowMs: nowMs)
        if !isLocalDragging && wasLocalDragging {
            dragSeamHysteresis.reset()
        }
        wasLocalDragging = isLocalDragging

        guard context.isEnabled else { return [] }

        let channelOpen = isLocalCrossingChannelOpen || context.isCalibrationFreeCrossActive

        switch state {
        case .armedLocal, .controlledByPeer:
            // Cursor Lock 态严格冻结接缝穿越，但保持在 `.pooledLocalFocus`
            if ledger.poolMode == .pooledCursorLocked && !context.isCalibrationFreeCrossActive && !isCalibrationFreeCrossActive {
                dragSeamHysteresis.reset()
                calibrationEdgeDamping.reset()
                prevCursorPoint = cursor
                return []
            }
            guard channelOpen else {
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                clearOutboundCrossGlareToken()
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                calibrationEdgeDamping.reset()
                return [.updateOverlay(.hidden)]
            }
            return evaluateLocalCrossingMove(
                to: cursor,
                from: explicitPrev,
                delta: delta,
                context: context,
                nowMs: nowMs,
                isLocalDragging: isLocalDragging,
                unifiedTsUs: unifiedTsUs,
                leaseOwnerHostId: leaseOwnerHostId,
                heldButtonsMask: heldButtonsMask,
                preserveLeftButtonInSweep: preserveLeftButtonInSweep,
                epochNowMs: epochNowMs
            )

        case .locked:
            let freeCrossEnabled = context.isCalibrationFreeCrossActive || isCalibrationFreeCrossActive
            guard freeCrossEnabled else {
                return []
            }
            if let lastReclaimMs = lastEmergencyReclaimAtMs,
               (nowMs - lastReclaimMs) < SoftKvmCalibrationPolicy.emergencyReclaimBackoffMs {
                return []
            }
            return evaluateLocalCrossingMove(
                to: cursor,
                from: explicitPrev,
                delta: delta,
                context: context,
                nowMs: nowMs,
                isLocalDragging: isLocalDragging,
                unifiedTsUs: unifiedTsUs,
                leaseOwnerHostId: leaseOwnerHostId,
                heldButtonsMask: heldButtonsMask,
                preserveLeftButtonInSweep: preserveLeftButtonInSweep,
                epochNowMs: epochNowMs
            )

        case .blockedNoPeerDisplay, .crossedToPeer:
            return []
        }
    }

    private mutating func evaluateLocalCrossingMove(
        to cursor: CGPoint,
        from explicitPrev: CGPoint?,
        delta: CGVector,
        context: SoftKvmContext,
        nowMs: Int64,
        isLocalDragging: Bool,
        unifiedTsUs: Int64?,
        leaseOwnerHostId: String?,
        heldButtonsMask: UInt8?,
        preserveLeftButtonInSweep: Bool,
        epochNowMs: Int64?
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        if let blockReason = SoftKvmTopologyGate.evaluate(
            isPeerConnected: context.isPeerConnected,
            peerTopology: context.peerTopology,
            portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
            peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
        ) {
            let wasToggleActive = isCrossingToggleActive || ledger.poolMode != .locked
            let wasNotLocked = (state != .locked)
            state = .locked
            ledger.poolMode = .locked
            ledger.activeFocusHostId = ""
            ledger.sessionId = 0
            clearOutboundCrossGlareToken()
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            recentLocalFocusGuardUntilMs = 0
            prevCursorPoint = nil
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            calibrationEdgeDamping.reset()
            var fx: [SoftKvmEffect] = []
            if wasNotLocked {
                fx.append(.updateOverlay(.hidden))
            }
            if wasToggleActive {
                let reason = (blockReason == .peerDisconnected) ? "peer_disconnected" : "no_active_peer_display"
                fx.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: 0,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: reason,
                    epochMs: nextMonotonicEpochMs(effectiveEpochNowMs),
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: "",
                    activeFocusHostId: ""
                )))
                fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: reason))
            }
            return fx
        }
        let seams = Self.resolveActiveSeams(context: context)
        guard !seams.isEmpty else {
            let wasToggleActive = isCrossingToggleActive || ledger.poolMode != .locked
            let wasNotLocked = (state != .locked)
            state = .locked
            ledger.poolMode = .locked
            ledger.activeFocusHostId = ""
            ledger.sessionId = 0
            clearOutboundCrossGlareToken()
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            recentLocalFocusGuardUntilMs = 0
            prevCursorPoint = nil
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            calibrationEdgeDamping.reset()
            var fx: [SoftKvmEffect] = []
            if wasNotLocked {
                fx.append(.updateOverlay(.hidden))
            }
            if wasToggleActive {
                fx.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: 0,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: "no_overlapping_seam",
                    epochMs: nextMonotonicEpochMs(effectiveEpochNowMs),
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: "",
                    activeFocusHostId: ""
                )))
                fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "no_overlapping_seam"))
            }
            return fx
        }

        let calibrationMode = isCalibrationDampingActive(context: context)
        let minDwellMs = calibrationMode
            ? SoftKvmWireConstants.calibrationReCrossMinDwellMs
            : SoftKvmWireConstants.reCrossMinDwellMs

        // 每次光标移动更新一次同屏同边防反弹门控（避免多缝或未撞缝时漏掉 spatialCleared / outwardAccumPt 更新）
        var blockGuardedSeam = false
        if let guardState = entryBounceGuard,
           let guardSeam = seams.first(where: {
               $0.localDisplay.displayKey == guardState.displayKey && $0.localEdge == guardState.enteredEdge
           }) {
            blockGuardedSeam = entryBounceGuard?.updateAndShouldBlock(
                seam: guardSeam,
                cursor: cursor,
                delta: delta,
                nowMs: nowMs,
                minDwellMs: minDwellMs
            ) ?? false
        }

        let activeGuardSnapshot = entryBounceGuard
        let isBlockedByBounceGuard: (SoftKvmResolvedSeam) -> Bool = { seam in
            guard let guardState = activeGuardSnapshot else {
                return false
            }
            if blockGuardedSeam
                && seam.localDisplay.displayKey == guardState.displayKey
                && seam.localEdge == guardState.enteredEdge {
                return true
            }
            return guardState.blocksColinearOppositeSeam(seam, nowMs: nowMs, minDwellMs: minDwellMs)
        }

        let applyCornerDeadzone = !calibrationMode
        let prev = explicitPrev ?? prevCursorPoint
        let matched: (seam: SoftKvmResolvedSeam, crossPt: CGPoint)?
        if calibrationMode {
            dragSeamHysteresis.reset()
            matched = calibrationEdgeDamping.evaluate(
                seams: seams,
                blockedSeamFilter: isBlockedByBounceGuard,
                from: prev,
                to: cursor,
                delta: delta,
                nowMs: nowMs
            )
        } else {
            calibrationEdgeDamping.reset()
            if isLocalDragging {
                matched = dragSeamHysteresis.evaluate(
                    seams: seams,
                    blockedSeamFilter: isBlockedByBounceGuard,
                    from: prev,
                    to: cursor,
                    delta: delta,
                    nowMs: nowMs,
                    applyCornerDeadzone: applyCornerDeadzone
                )
            } else {
                var hitPair: (seam: SoftKvmResolvedSeam, crossPt: CGPoint)?
                for seam in seams {
                    if isBlockedByBounceGuard(seam) {
                        continue
                    }
                    if let hit = seam.crossingHitPoint(
                        from: prev,
                        to: cursor,
                        delta: delta,
                        applyCornerDeadzone: applyCornerDeadzone
                    ) {
                        hitPair = (seam, hit)
                        break
                    }
                }
                matched = hitPair
            }
        }

        guard let (seam, crossPt) = matched else {
            if !calibrationMode && dragSeamHysteresis.pendingInnerSeamKey == nil {
                let blockedBoundaries = Self.resolveBlockedLocalBoundaries(
                    context: context,
                    activeSeams: seams
                )
                if let clamped = Self.evaluateBlockedBoundaryClamp(
                    boundaries: blockedBoundaries,
                    from: prev,
                    to: cursor
                ) {
                    prevCursorPoint = clamped
                    return [.clampLocalCursorToBezel(to: clamped)]
                }
            }
            prevCursorPoint = cursor
            return []
        }

        let entryPoint = seam.mapLocalToPeerEntry(cursorPoint: crossPt, isCalibrationMode: calibrationMode)
        let exitAnchor = seam.localExitAnchorPoint(from: crossPt, inset: 1.0)
        return enterCrossedToPeer(
            targetDisplayKey: seam.peerDisplay.displayKey,
            entryPoint: entryPoint,
            localAnchorCenter: exitAnchor,
            context: context,
            nowMs: nowMs,
            unifiedTsUs: unifiedTsUs,
            leaseOwnerHostId: leaseOwnerHostId,
            heldButtonsMask: heldButtonsMask,
            preserveLeftButtonInSweep: preserveLeftButtonInSweep
        )
    }

    // MARK: - 3. 紧急收回（800ms 内连按 3 次 Esc）与外部光标位置同步

    mutating func syncLocalCursorPosition(_ point: CGPoint) {
        prevCursorPoint = point
        calibrationEdgeDamping.reset()
    }

    mutating func handleLocalEscapePress(
        isRepeat: Bool,
        nowMs: Int64,
        initiatorHostId: String? = nil,
        initiatorOs: String = "macos",
        hasActiveDrag: Bool = false,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        recordLocalPhysicalInput(nowMs: nowMs)
        guard tripleEscape.recordEscapeDown(atMs: nowMs, isRepeat: isRepeat) else {
            return []
        }
        return performEmergencyReclaim(
            nowMs: nowMs,
            reason: "emergency_reclaim",
            initiatorHostId: initiatorHostId,
            initiatorOs: initiatorOs,
            hasActiveDrag: hasActiveDrag,
            epochNowMs: epochNowMs
        )
    }

    mutating func performEmergencyReclaim(
        nowMs: Int64? = nil,
        reason: String = "emergency_reclaim",
        initiatorHostId: String? = nil,
        initiatorOs: String = "macos",
        hasActiveDrag: Bool = false,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let previousSession = activeSessionId ?? 0
        let wasRemoteFocus = state.isPooledRemoteFocus
        let wasLocalFocus = state.isPooledLocalFocus
        let wasPooled = state.isPooled || isCrossingToggleActive || isRemoteCrossingActive || ledger.poolMode != .locked
        let wasCursorLocked = isCursorLockedOnPeer
        let effectiveEpochBase = epochNowMs ?? nowMs
        let epochMs = effectiveEpochBase.map { nextMonotonicEpochMs($0) }

        let swept = controlledSweepTracker.drainSweep()
        let hadHeldInputs = !swept.keys.isEmpty || !swept.buttons.isEmpty
        let isUserTripleEsc = (reason == KvmControlSyncPayload.actionEmergencyReclaim)
        let effectiveInitiatorHostId = initiatorHostId ?? ""
        let effectiveInitiatorOs = PeerWireConstants.normalizeOsTag(initiatorOs) ?? "macos"
        let cancelledItems = KvmEmergencyReclaimFormatter.buildCancelledItems(
            crossing: wasPooled,
            cursorLocked: wasCursorLocked,
            heldInputs: hadHeldInputs,
            drag: hasActiveDrag
        )

        state = .locked
        ledger.poolMode = .locked
        ledger.activeFocusHostId = ""
        ledger.initiatorHostId = ""
        ledger.sessionId = 0
        clearOutboundCrossGlareToken()
        ledger.preParkCursorPoint = nil
        if let epochMs {
            ledger.poolEpochMs = epochMs
            lastCrossingSyncEpochMs = epochMs
        }

        isCrossingToggleActive = false
        isRemoteCrossingActive = false
        isCrossingArmedOnRemote = false
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        autoPoolKeepFocusUsedInCurrentLockedEpoch = false
        if isUserTripleEsc {
            emergencyReclaimPausedAutoPool = true
            recentLocalFocusGuardUntilMs = 0
        } else if wasLocalFocus, let nowMs {
            recentLocalFocusGuardUntilMs = max(
                recentLocalFocusGuardUntilMs,
                nowMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs
            )
        } else {
            recentLocalFocusGuardUntilMs = 0
        }
        entryBounceGuard = nil
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        prevCursorPoint = nil
        if let nowMs {
            lastOutboundSessionEndMs = nowMs
        }
        tripleEscape.reset()

        var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
        if hadHeldInputs {
            effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
        }
        effects.append(.releaseLocalInput(warpTo: nil))
        if (wasRemoteFocus || wasLocalFocus), previousSession != 0 {
            effects.append(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: previousSession, reason: reason)))
        }
        if wasRemoteFocus || wasLocalFocus || isUserTripleEsc {
            effects.append(.sendControlSync(KvmControlSyncPayload(
                sessionId: previousSession,
                action: KvmControlSyncPayload.actionEmergencyReclaim,
                targetDisplayKey: "",
                reason: reason,
                epochMs: epochMs ?? effectiveEpochBase,
                kvmSymVer: 2,
                writerHostId: effectiveInitiatorHostId.isEmpty ? nil : effectiveInitiatorHostId,
                initiatorHostId: effectiveInitiatorHostId.isEmpty ? nil : effectiveInitiatorHostId,
                initiatorOs: isUserTripleEsc ? effectiveInitiatorOs : nil,
                cancelledItems: isUserTripleEsc ? cancelledItems : nil
            )))
        }
        effects.append(.sendControlSync(KvmControlSyncPayload(
            sessionId: (wasRemoteFocus || wasLocalFocus) ? previousSession : 0,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: false,
            cursorLockedOnPeer: false,
            reason: reason,
            epochMs: epochMs ?? effectiveEpochBase,
            kvmSymVer: 2,
            writerHostId: effectiveInitiatorHostId.isEmpty ? nil : effectiveInitiatorHostId,
            initiatorHostId: "",
            activeFocusHostId: ""
        )))
        if isUserTripleEsc {
            effects.append(.notifyEmergencyReclaim(
                reason: reason,
                initiatorHostId: effectiveInitiatorHostId.isEmpty ? nil : effectiveInitiatorHostId,
                initiatorOs: effectiveInitiatorOs,
                cancelledItems: cancelledItems
            ))
        } else {
            effects.append(.notifyEmergencyReclaim(reason: reason))
        }
        return effects
    }

    // MARK: - 4. 远端入站消息处理（0x30 / 0x31 / 0x32 / 0x33 / 0x34，彻底去角色化 + Glare 碰撞裁决）

    mutating func handleIncomingCrossEnter(
        _ payload: KvmCrossEnterPayload,
        context: SoftKvmContext,
        nowMs: Int64,
        epsilonUs: Int64 = PeerClockSync.bootstrapEpsilonUs,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        advanceSessionWatermark(payload.sessionId)
        guard context.isEnabled else {
            lastOutboundSessionEndMs = nowMs
            return [
                .sendControlSync(KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: ""
                )),
            ]
        }

        // 双端极端延迟下同时发出 0x30 KvmCrossEnter（Glare 碰撞）对称有界裁决（SYMMETRIC_KVM_SPEC §1.4）：
        // 1) 本机单调时间差超过 25ms（严格小于 28ms 防反弹硬驻留）时先过期清零 Glare 令牌；
        // 2) 若对端携带 prevSessionId 命中本机当前 activeSessionId（因果快返），清零令牌并直接放行；
        // 3) 仅在有界单调窗（<=25ms）且统一微秒时间差 <=25_000us 内执行 UnifiedEventPrecedence 裁决；
        // 4) 本机优先胜出时立即单次配对消费 Glare 令牌，绝不误杀后续合法返程包。
        let glareWindowUs: Int64 = 25_000
        let glareLocalMaxWindowMs: Int64 = 25
        if lastOutboundCrossLocalMs > 0,
           nowMs >= lastOutboundCrossLocalMs,
           (nowMs - lastOutboundCrossLocalMs) > glareLocalMaxWindowMs {
            clearOutboundCrossGlareToken()
        }

        let isCausalReturn = (payload.prevSessionId ?? 0) != 0 && payload.prevSessionId == activeSessionId
        if isCausalReturn {
            clearOutboundCrossGlareToken()
        }

        let withinLocalGlareWindow = lastOutboundCrossLocalMs > 0
            && nowMs >= lastOutboundCrossLocalMs
            && (nowMs - lastOutboundCrossLocalMs) <= glareLocalMaxWindowMs

        if state.isPooledRemoteFocus,
           !isCausalReturn,
           withinLocalGlareWindow,
           let peerUnifiedTs = payload.unifiedTsUs,
           ledger.lastOutboundCrossUnifiedTsUs > 0 {
            let diffUs = (peerUnifiedTs >= ledger.lastOutboundCrossUnifiedTsUs)
                ? UInt64(bitPattern: peerUnifiedTs &- ledger.lastOutboundCrossUnifiedTsUs)
                : UInt64(bitPattern: ledger.lastOutboundCrossUnifiedTsUs &- peerUnifiedTs)
            if diffUs <= UInt64(glareWindowUs) {
                let peerOs = context.effectivePeerOs ?? "windows"
                let peerHostId = !payload.fromHostId.isEmpty ? payload.fromHostId : (context.peerTopology?.hostId ?? "")
                let order = UnifiedEventPrecedence.compare(
                    tsA: peerUnifiedTs, osA: peerOs, hostIdA: peerHostId, seqA: 0,
                    tsB: ledger.lastOutboundCrossUnifiedTsUs, osB: context.localOs, hostIdB: context.localHostId, seqB: 0,
                    epsilonUs: epsilonUs
                )
                if order == .orderedDescending {
                    // 本机发出的 0x30 严格优先：单次配对消费 Glare 令牌，本机维持 PooledRemoteFocus，忽略对端败选 0x30
                    clearOutboundCrossGlareToken()
                    return []
                }
            }
        }

        // 入站 0x30 拓扑门禁（Bug B 根治）：
        // 1) 本机 0 活跃屏时不得进入 .pooledLocalFocus 或升格 poolMode，收敛至 .locked 并回发 emergency_reclaim。
        if let localTopo = context.localTopology,
           localTopo.activeDisplayCount <= 0 || !localTopo.displays.contains(where: \.isActive) {
            var blockEffects: [SoftKvmEffect] = []
            let wasRemoteFocus = state.isPooledRemoteFocus
            let wasPooled = state.isPooled
            let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
            let stale = controlledSweepTracker.drainSweep()
            if wasRemoteFocus {
                blockEffects.append(.releaseLocalInput(warpTo: nil))
            }
            if !stale.keys.isEmpty || !stale.buttons.isEmpty {
                blockEffects.append(.executeLocalKeyUpSweep(keys: stale.keys, buttons: stale.buttons))
            }
            state = .locked
            ledger.poolMode = .locked
            ledger.activeFocusHostId = ""
            ledger.initiatorHostId = ""
            ledger.sessionId = 0
            ledger.poolEpochMs = epochMs
            ledger.preParkCursorPoint = nil
            clearOutboundCrossGlareToken()
            lastCrossingSyncEpochMs = epochMs
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            recentLocalFocusGuardUntilMs = 0
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            calibrationEdgeDamping.reset()
            prevCursorPoint = nil
            lastControlledRealInputMs = 0
            lastOutboundSessionEndMs = nowMs
            tripleEscape.reset()
            if wasPooled {
                blockEffects.append(.updateOverlay(.hidden))
            }
            blockEffects.append(.sendControlSync(KvmControlSyncPayload(
                sessionId: payload.sessionId,
                action: KvmControlSyncPayload.actionEmergencyReclaim,
                targetDisplayKey: "",
                reason: "local_no_active_display",
                epochMs: epochMs,
                kvmSymVer: 2
            )))
            return blockEffects
        }

        // 2) 对端无活跃屏 / 断连门禁（保留 peerTopology == nil 兼容场景与免按键校准模式）：
        //    避免 .locked 下收到滞后/无效 0x30 后瞬时升格 .pooledOpen 再被 reconcileTopology 砸回 .locked（2ms 抖动）。
        if !context.isCalibrationFreeCrossActive && !isCalibrationFreeCrossActive,
           context.peerTopology != nil,
           let blockReason = SoftKvmTopologyGate.evaluate(
               isPeerConnected: context.isPeerConnected,
               peerTopology: context.peerTopology,
               portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
               peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
           ) {
            let reason = (blockReason == .peerDisconnected) ? "peer_disconnected" : "no_active_peer_display"
            if state == .locked || state == .blockedNoPeerDisplay {
                var blockEffects: [SoftKvmEffect] = []
                state = .locked
                ledger.poolMode = .locked
                let stale = controlledSweepTracker.drainSweep()
                if !stale.keys.isEmpty || !stale.buttons.isEmpty {
                    blockEffects.append(.executeLocalKeyUpSweep(keys: stale.keys, buttons: stale.buttons))
                }
                lastOutboundSessionEndMs = nowMs
                blockEffects.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: "",
                    reason: reason,
                    epochMs: nextMonotonicEpochMs(effectiveEpochNowMs),
                    kvmSymVer: 2
                )))
                return blockEffects
            } else if state.isPooledRemoteFocus {
                let rawEntryPoint = CGPoint(x: payload.entryX, y: payload.entryY)
                let (clampedEntryPoint, _) = Self.clampInboundPointAndMatchSeam(
                    rawEntryPoint,
                    targetDisplayKey: payload.targetDisplayKey,
                    context: context,
                    isCalibrationMode: isCalibrationDampingActive(context: context)
                )
                var blockEffects: [SoftKvmEffect] = [.releaseLocalInput(warpTo: clampedEntryPoint)]
                let stale = controlledSweepTracker.drainSweep()
                if !stale.keys.isEmpty || !stale.buttons.isEmpty {
                    blockEffects.append(.executeLocalKeyUpSweep(keys: stale.keys, buttons: stale.buttons))
                }
                let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                ledger.initiatorHostId = ""
                ledger.sessionId = 0
                ledger.poolEpochMs = epochMs
                ledger.preParkCursorPoint = nil
                clearOutboundCrossGlareToken()
                lastCrossingSyncEpochMs = epochMs
                isCrossingToggleActive = false
                isRemoteCrossingActive = false
                isCrossingArmedOnRemote = false
                remoteSessionWatchdogArmed = false
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                calibrationEdgeDamping.reset()
                prevCursorPoint = nil
                lastControlledRealInputMs = 0
                lastOutboundSessionEndMs = nowMs
                tripleEscape.reset()
                blockEffects.append(.updateOverlay(.hidden))
                blockEffects.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: reason,
                    epochMs: epochMs,
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: "",
                    activeFocusHostId: ""
                )))
                return blockEffects
            }
        }

        var effects: [SoftKvmEffect] = []

        let rawEntryPoint = CGPoint(x: payload.entryX, y: payload.entryY)
        let (clampedEntryPoint, matchedSeam) = Self.clampInboundPointAndMatchSeam(
            rawEntryPoint,
            targetDisplayKey: payload.targetDisplayKey,
            context: context,
            isCalibrationMode: isCalibrationDampingActive(context: context)
        )

        // 若此前本机处于 PooledRemoteFocus（光标隐藏停泊），先释放本地捕获并显形至落点
        let didReleaseLocalInputWithWarp = state.isPooledRemoteFocus
        if didReleaseLocalInputWithWarp {
            effects.append(.releaseLocalInput(warpTo: clampedEntryPoint))
        }
        // 清理任何旧会话遗留按键
        let stale = controlledSweepTracker.drainSweep()
        if !stale.keys.isEmpty || !stale.buttons.isEmpty {
            effects.append(.executeLocalKeyUpSweep(keys: stale.keys, buttons: stale.buttons))
        }

        let isV2Cross = (payload.unifiedTsUs != nil || payload.leaseOwnerHostId != nil || ledger.poolMode != .locked)
        if isV2Cross {
            if ledger.poolMode == .locked {
                ledger.poolMode = .pooledOpen
            }
        }
        ledger.sessionId = payload.sessionId
        ledger.activeFocusHostId = context.localHostId
        clearOutboundCrossGlareToken()
        ledger.preParkCursorPoint = nil

        state = .pooledLocalFocus
        remoteSwapCmdCtrl = payload.swapCmdCtrl
        lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer

        if ledger.poolMode == .pooledOpen {
            isCrossingToggleActive = true
            isRemoteCrossingActive = true
            isCrossingArmedOnRemote = true
        } else if ledger.poolMode == .pooledCursorLocked {
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
        } else {
            // 兼容旧版 v1 对端在无 0x34 同步时直接发 0x30
            isCrossingArmedOnRemote = (lastCrossingSyncEpochMs > 0) ? isRemoteCrossingActive : false
        }

        remoteSessionWatchdogArmed = true
        watchdogGraceUntilMs = 0
        recentLocalFocusGuardUntilMs = 0
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        prevCursorPoint = clampedEntryPoint
        controlledSweepTracker.touch(atMs: nowMs)
        lastControlledReturnReadyAtMs = nowMs
        lastControlledRealInputMs = nowMs

        if let matchedSeam {
            let dPerp = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: clampedEntryPoint,
                display: matchedSeam.localDisplay,
                edge: matchedSeam.localEdge
            )
            entryBounceGuard = SoftKvmEntryBounceGuard(
                displayKey: matchedSeam.localDisplay.displayKey,
                enteredEdge: matchedSeam.localEdge,
                landedAtMs: nowMs,
                spatialCleared: dPerp >= SoftKvmWireConstants.rearmClearancePt,
                enteredEdgeCoord: SoftKvmEntryBounceGuard.edgeCoordinate(
                    display: matchedSeam.localDisplay,
                    edge: matchedSeam.localEdge
                )
            )
        } else {
            entryBounceGuard = nil
        }

        let seams = Self.resolveActiveSeams(context: context)
        if isCrossingArmedOnRemote && !seams.isEmpty {
            if ledger.poolMode == .pooledOpen {
                effects.append(.updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)))
            } else {
                effects.append(.updateOverlay(.armedRemoteReturn(seams: seams, peerHostName: context.peerHostName)))
            }
        } else {
            effects.append(.updateOverlay(.hidden))
        }
        // 仅当未通过 .releaseLocalInput(warpTo:) 执行过恢复落点 Warp 时，才单独发出 .warpLocalCursor
        if !didReleaseLocalInputWithWarp {
            effects.append(.warpLocalCursor(to: clampedEntryPoint))
        }
        return effects
    }

    mutating func handleIncomingCrossLeave(
        _ payload: KvmCrossLeavePayload,
        context: SoftKvmContext,
        nowMs: Int64
    ) -> [SoftKvmEffect] {
        advanceSessionWatermark(payload.sessionId)
        guard case .crossedToPeer(let currentSession) = state,
              payload.sessionId == currentSession || payload.sessionId == 0 else {
            return []
        }

        let rawReturnPoint = CGPoint(x: payload.returnX, y: payload.returnY)
        let (clampedReturnPoint, matchedSeam) = Self.clampInboundPointAndMatchSeam(
            rawReturnPoint,
            targetDisplayKey: payload.returnDisplayKey,
            context: context,
            isCalibrationMode: isCalibrationDampingActive(context: context)
        )

        isCrossingArmedOnRemote = false
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        tripleEscape.reset()

        let channelOpen = isLocalCrossingChannelOpen || context.isCalibrationFreeCrossActive
        let canAutoArm: Bool
        let seams: [SoftKvmResolvedSeam]
        if channelOpen,
           context.isEnabled,
           SoftKvmTopologyGate.evaluate(
               isPeerConnected: context.isPeerConnected,
               peerTopology: context.peerTopology,
               portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
               peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
           ) == nil {
            seams = Self.resolveActiveSeams(context: context)
            canAutoArm = !seams.isEmpty
        } else {
            seams = []
            canAutoArm = false
        }

        if canAutoArm {
            state = .pooledLocalFocus
            ledger.activeFocusHostId = context.localHostId
            clearOutboundCrossGlareToken()
            ledger.preParkCursorPoint = nil
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            prevCursorPoint = clampedReturnPoint
            if let matchedSeam {
                let dPerp = SoftKvmEntryBounceGuard.inwardNormalDistance(
                    cursor: clampedReturnPoint,
                    display: matchedSeam.localDisplay,
                    edge: matchedSeam.localEdge
                )
                entryBounceGuard = SoftKvmEntryBounceGuard(
                    displayKey: matchedSeam.localDisplay.displayKey,
                    enteredEdge: matchedSeam.localEdge,
                    landedAtMs: nowMs,
                    spatialCleared: dPerp >= SoftKvmWireConstants.rearmClearancePt
                )
            } else {
                entryBounceGuard = nil
            }
            return [
                .releaseLocalInput(warpTo: clampedReturnPoint),
                .updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)),
            ]
        }

        state = .locked
        ledger.poolMode = .locked
        ledger.activeFocusHostId = ""
        ledger.sessionId = 0
        clearOutboundCrossGlareToken()
        ledger.preParkCursorPoint = nil
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        autoPoolKeepFocusUsedInCurrentLockedEpoch = false
        recentLocalFocusGuardUntilMs = 0
        prevCursorPoint = nil
        entryBounceGuard = nil
        return [
            .releaseLocalInput(warpTo: clampedReturnPoint),
            .updateOverlay(.hidden),
        ]
    }

    mutating func handleIncomingInputBatch(
        _ batch: KvmInputBatch,
        context: SoftKvmContext,
        nowMs: Int64
    ) -> (eventsToInject: [KvmInputEvent], effects: [SoftKvmEffect]) {
        advanceSessionWatermark(batch.sessionId)
        guard context.isEnabled else {
            return ([], [])
        }
        guard state.isPooledLocalFocus, let currentSession = activeSessionId else {
            // 双端状态失步自愈：处于 Locked 且超过宽限期仍收到孤儿 0x32 帧，回发 emergency_reclaim 解锁对端隐藏光标
            if !state.isPooledRemoteFocus && canEmitOrphanReclaim(nowMs: nowMs) {
                lastOutboundSessionEndMs = nowMs
                return ([], [
                    .sendControlSync(KvmControlSyncPayload(
                        sessionId: batch.sessionId,
                        action: KvmControlSyncPayload.actionEmergencyReclaim,
                        targetDisplayKey: ""
                    )),
                ])
            }
            return ([], [])
        }
        guard batch.sessionId == currentSession else {
            return ([], [])
        }

        controlledSweepTracker.touch(atMs: nowMs)
        watchdogGraceUntilMs = 0
        if !batch.events.isEmpty {
            lastControlledRealInputMs = nowMs
        }
        remoteSwapCmdCtrl = batch.flags.contains(.swapCmdCtrl)
        var effects: [SoftKvmEffect] = []

        // 兼容旧版 v1 对端在无 0x34 crossing_mode_sync 时通过 0x32 批次位控制返程武装
        if lastCrossingSyncEpochMs == 0 && ledger.poolMode == .locked {
            let newArmed = batch.flags.contains(.crossingArmedOnRemote)
            if newArmed != isCrossingArmedOnRemote {
                isCrossingArmedOnRemote = newArmed
                let seams = Self.resolveActiveSeams(context: context)
                if newArmed, !seams.isEmpty {
                    effects.append(.updateOverlay(.armedRemoteReturn(seams: seams, peerHostName: context.peerHostName)))
                } else {
                    effects.append(.updateOverlay(.hidden))
                }
            }
        }

        // 记录远端按住的按键与鼠标键（按 applyPeerModifierMap 映射后的本机 HID Usage 记账，确保 Sweep 准确释放）
        var transformedEvents: [KvmInputEvent] = []
        transformedEvents.reserveCapacity(batch.events.count)
        for ev in batch.events {
            switch ev.kind {
            case .keyEvent:
                let mappedHid = HidKeyMap.applyPeerModifierMap(
                    ev.code,
                    localOs: context.localOs,
                    peerOs: context.effectivePeerOs
                )
                controlledSweepTracker.recordKey(hidUsage: mappedHid, isDown: ev.isKeyDown, atMs: nowMs)
                if ev.isKeyDown {
                    remoteSessionWatchdogArmed = true
                }
                transformedEvents.append(KvmInputEvent(
                    kind: .keyEvent,
                    argU8: ev.argU8,
                    code: mappedHid,
                    valX: 0,
                    valY: 0
                ))
            case .mouseButton:
                controlledSweepTracker.recordMouseButton(ev.code, isDown: ev.isMouseButtonDown, atMs: nowMs)
                if ev.isMouseButtonDown {
                    remoteSessionWatchdogArmed = true
                }
                transformedEvents.append(ev)
            case .mouseMoveRelative, .mouseWheel:
                transformedEvents.append(ev)
            }
        }

        return (transformedEvents, effects)
    }

    /// 恢复挂起的反向拖拽时重新记账 `.left` 鼠标按下态，确保后续看门狗/断连 Sweep 准确释放。
    mutating func restoreHeldControlledMouseButton(_ buttonCode: UInt16, atMs nowMs: Int64) {
        guard state.isPooledLocalFocus else { return }
        controlledSweepTracker.recordMouseButton(buttonCode, isDown: true, atMs: nowMs)
    }

    /// 跨设备入站文件拖拽以 0x2C / 0x2B(cancel) 终结时，清除受控鼠标按键记账，避免后续 Sweep 误发幽灵抬起事件。
    mutating func clearHeldControlledMouseButton(_ buttonCode: UInt16, atMs nowMs: Int64) {
        guard state.isPooledLocalFocus else { return }
        controlledSweepTracker.recordMouseButton(buttonCode, isDown: false, atMs: nowMs)
    }

    /// 兼容 v1 返回及反向挂起拖拽（`0x31 KvmCrossLeave`）的受控光标越界处理。
    mutating func handleControlledCursorAt(
        _ cursor: CGPoint,
        from explicitPrev: CGPoint? = nil,
        delta: CGVector,
        context: SoftKvmContext,
        nowMs: Int64,
        isLocalDragging: Bool = false,
        preserveLeftButtonInSweep: Bool = false,
        unifiedTsUs: Int64? = nil,
        leaseOwnerHostId: String? = nil,
        heldButtonsMask: UInt8? = nil
    ) -> [SoftKvmEffect] {
        if !isLocalDragging && wasLocalDragging {
            dragSeamHysteresis.reset()
        }
        wasLocalDragging = isLocalDragging

        guard state.isPooledLocalFocus, let sessionId = activeSessionId else {
            return []
        }
        let prev = explicitPrev ?? prevCursorPoint
        let seams = Self.resolveActiveSeams(context: context)
        let calibrationMode = isCalibrationDampingActive(context: context)
        let minDwellMs = calibrationMode
            ? SoftKvmWireConstants.calibrationReCrossMinDwellMs
            : SoftKvmWireConstants.reCrossMinDwellMs

        // 每帧均更新同屏同边防反弹门控
        var blockGuardedSeam = false
        if let guardState = entryBounceGuard,
           let guardSeam = seams.first(where: {
               $0.localDisplay.displayKey == guardState.displayKey && $0.localEdge == guardState.enteredEdge
           }) {
            blockGuardedSeam = entryBounceGuard?.updateAndShouldBlock(
                seam: guardSeam,
                cursor: cursor,
                delta: delta,
                nowMs: nowMs,
                minDwellMs: minDwellMs
            ) ?? false
        }

        guard canControlledReturn || context.isCalibrationFreeCrossActive else {
            dragSeamHysteresis.reset()
            calibrationEdgeDamping.reset()
            prevCursorPoint = cursor
            return []
        }

        let activeGuardSnapshot = entryBounceGuard
        let isBlockedByBounceGuard: (SoftKvmResolvedSeam) -> Bool = { seam in
            guard let guardState = activeGuardSnapshot else {
                return false
            }
            if blockGuardedSeam
                && seam.localDisplay.displayKey == guardState.displayKey
                && seam.localEdge == guardState.enteredEdge {
                return true
            }
            return guardState.blocksColinearOppositeSeam(seam, nowMs: nowMs, minDwellMs: minDwellMs)
        }

        let applyCornerDeadzone = !calibrationMode
        let matched: (seam: SoftKvmResolvedSeam, crossPt: CGPoint)?
        if calibrationMode {
            dragSeamHysteresis.reset()
            matched = calibrationEdgeDamping.evaluate(
                seams: seams,
                blockedSeamFilter: isBlockedByBounceGuard,
                from: prev,
                to: cursor,
                delta: delta,
                nowMs: nowMs
            )
        } else {
            calibrationEdgeDamping.reset()
            if isLocalDragging {
                matched = dragSeamHysteresis.evaluate(
                    seams: seams,
                    blockedSeamFilter: isBlockedByBounceGuard,
                    from: prev,
                    to: cursor,
                    delta: delta,
                    nowMs: nowMs,
                    applyCornerDeadzone: applyCornerDeadzone
                )
            } else {
                var hitPair: (seam: SoftKvmResolvedSeam, crossPt: CGPoint)?
                for seam in seams {
                    if isBlockedByBounceGuard(seam) {
                        continue
                    }
                    if let hit = seam.crossingHitPoint(
                        from: prev,
                        to: cursor,
                        delta: delta,
                        applyCornerDeadzone: applyCornerDeadzone
                    ) {
                        hitPair = (seam, hit)
                        break
                    }
                }
                matched = hitPair
            }
        }
        guard let (seam, crossPt) = matched else {
            if !calibrationMode && dragSeamHysteresis.pendingInnerSeamKey == nil {
                let blockedBoundaries = Self.resolveBlockedLocalBoundaries(
                    context: context,
                    activeSeams: seams
                )
                if let clamped = Self.evaluateBlockedBoundaryClamp(
                    boundaries: blockedBoundaries,
                    from: prev,
                    to: cursor
                ) {
                    prevCursorPoint = clamped
                    return [.clampLocalCursorToBezel(to: clamped)]
                }
            }
            prevCursorPoint = cursor
            return []
        }

        let returnPoint = seam.mapControlledLocalToMasterReturn(cursorPoint: crossPt, isCalibrationMode: calibrationMode)
        let swept = controlledSweepTracker.drainSweep()
        let sweepButtons = preserveLeftButtonInSweep
            ? swept.buttons.filter { $0 != KvmMouseButton.left.rawValue }
            : swept.buttons

        state = .locked
        ledger.poolMode = .locked
        ledger.activeFocusHostId = ""
        ledger.sessionId = 0
        isCrossingToggleActive = false
        isCrossingArmedOnRemote = false
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        autoPoolKeepFocusUsedInCurrentLockedEpoch = false
        recentLocalFocusGuardUntilMs = 0
        entryBounceGuard = nil
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        prevCursorPoint = nil
        lastOutboundSessionEndMs = nowMs

        var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
        if !swept.keys.isEmpty || !sweepButtons.isEmpty {
            effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: sweepButtons))
        }
        effects.append(.sendCrossLeave(KvmCrossLeavePayload(
            sessionId: sessionId,
            returnDisplayKey: seam.peerDisplay.displayKey,
            returnX: Double(returnPoint.x),
            returnY: Double(returnPoint.y),
            reason: "edge_return",
            unifiedTsUs: unifiedTsUs,
            leaseOwnerHostId: leaseOwnerHostId,
            heldButtonsMask: heldButtonsMask
        )))
        return effects
    }

    mutating func handleIncomingKeyUpSweep(_ payload: KvmKeyUpSweepPayload) -> [SoftKvmEffect] {
        advanceSessionWatermark(payload.sessionId)
        let swept = controlledSweepTracker.drainSweep()
        guard !swept.keys.isEmpty || !swept.buttons.isEmpty else { return [] }
        return [.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons)]
    }

    mutating func handleIncomingControlSync(
        _ payload: KvmControlSyncPayload,
        context: SoftKvmContext,
        nowMs: Int64,
        preferredReturnPoint: CGPoint? = nil,
        localCursor: CGPoint? = nil,
        hasActiveDrag: Bool = false,
        axTrusted: Bool = true,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        advanceSessionWatermark(payload.sessionId)
        switch payload.action {
        case KvmControlSyncPayload.actionRoleSync:
            // v2 彻底废弃主从角色：收到旧版 role_sync 静默忽略保兼容
            return []

        case KvmControlSyncPayload.actionMotionLeaseSync,
             KvmControlSyncPayload.actionPollingRateSync:
            return []

        case KvmControlSyncPayload.actionCrossingModeSync:
            if case .reject(let wireReason, _) = SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: payload.crossingActive ?? false,
                effectiveEnabled: context.isEnabled,
                axTrusted: axTrusted
            ) {
                return [
                    .sendControlSync(KvmControlSyncPayload(
                        sessionId: payload.sessionId,
                        action: KvmControlSyncPayload.actionCrossingModeReject,
                        targetDisplayKey: "",
                        crossingActive: false,
                        cursorLockedOnPeer: false,
                        reason: wireReason,
                        epochMs: payload.epochMs ?? effectiveEpochNowMs,
                        kvmSymVer: 2,
                        writerHostId: context.localHostId
                    )),
                ]
            }
            let peerHostId = payload.writerHostId ?? context.peerTopology?.hostId ?? ""
            let peerOs = context.effectivePeerOs ?? "windows"

            // 对称 LWW 裁决（SYMMETRIC_KVM_SPEC §1.4）：
            // 1) epochMs 更小 -> 过期乱序旧包直接忽略；
            // 2) epochMs 相等（双端同毫秒同时按 Toggle ON）-> 异构 Mac 优先、同构小写 hostId 较小者优先；
            // 3) 水位写回延后到全部拒收门禁通过后再提交，避免拒收包污染 epoch watermark。
            let incomingEpochToCommit: Int64?
            if let epoch = payload.epochMs {
                let currentEpoch = max(ledger.poolEpochMs, lastCrossingSyncEpochMs)
                if epoch < currentEpoch {
                    return []
                }
                if epoch == currentEpoch && currentEpoch > 0 {
                    let inWriter = peerHostId.lowercased()
                    let curWriter = ledger.poolWriterHostId.lowercased()
                    if !curWriter.isEmpty && !inWriter.isEmpty {
                        if inWriter == curWriter {
                            return []
                        }
                        let curOs = ledger.poolWriterOs.isEmpty ? context.localOs : ledger.poolWriterOs
                        let incomingWins = UnifiedEventPrecedence.isHighPriorityHost(
                            localOrEventOs: peerOs,
                            otherOs: curOs,
                            eventHostId: inWriter,
                            otherHostId: curWriter
                        )
                        if !incomingWins {
                            return []
                        }
                    }
                }
                incomingEpochToCommit = epoch
            } else {
                incomingEpochToCommit = nil
            }

            let active = payload.crossingActive ?? false
            let lockedOnPeer = payload.cursorLockedOnPeer ?? false
            let isV2Sync = ((payload.kvmSymVer ?? 0) >= 2) || (payload.activeFocusHostId != nil)

            // 场景 1：Toggle OFF（双端同步退回 Locked）
            if !active && !lockedOnPeer {
                if let epoch = incomingEpochToCommit {
                    ledger.poolEpochMs = epoch
                    lastCrossingSyncEpochMs = epoch
                    if !peerHostId.isEmpty {
                        ledger.poolWriterHostId = peerHostId
                        ledger.poolWriterOs = peerOs
                    }
                }
                let wasLocked = (state == .locked)
                let wasRemoteFocus = state.isPooledRemoteFocus
                let wasPooled = state.isPooled
                let prevRemoteActive = isRemoteCrossingActive
                let restorePt = ledger.preParkCursorPoint ?? preferredReturnPoint
                let swept = controlledSweepTracker.drainSweep()

                state = .locked
                ledger.poolMode = .locked
                ledger.initiatorHostId = ""
                ledger.activeFocusHostId = ""
                ledger.sessionId = 0
                clearOutboundCrossGlareToken()
                ledger.preParkCursorPoint = nil

                isCrossingToggleActive = false
                isRemoteCrossingActive = false
                isCrossingArmedOnRemote = false
                remoteSessionWatchdogArmed = false
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                let normalizedSyncReason = (payload.reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
                let isInternalSelfHealEcho = wasLocked && (
                    normalizedSyncReason == "watchdog_timeout"
                    || normalizedSyncReason == "controlled_idle_preempt"
                    || normalizedSyncReason == "tray_reclaim"
                    || normalizedSyncReason == "manual_reclaim"
                )
                if !isInternalSelfHealEcho {
                    recentLocalFocusGuardUntilMs = 0
                }
                entryBounceGuard = nil
                prevCursorPoint = nil
                resetLocalDragSeamHysteresis()

                var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                if wasRemoteFocus {
                    effects.append(.releaseLocalInput(warpTo: restorePt))
                }
                if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                    effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                }
                let suppressDuplicateReclaimHud =
                    (payload.reason == KvmControlSyncPayload.actionEmergencyReclaim && !wasPooled)
                    || (!wasPooled && !prevRemoteActive && payload.reason == nil)
                if !suppressDuplicateReclaimHud {
                    effects.append(.notifyCrossingModeChanged(
                        active: false,
                        cursorLockedOnPeer: false,
                        reason: payload.reason
                    ))
                }
                return effects
            }

            // 场景 2：v2 对称合体开启 / 并发 LWW 收敛 / Cursor Lock 切换
            if isV2Sync {
                guard context.isEnabled else {
                    return [
                        .sendControlSync(KvmControlSyncPayload(
                            sessionId: payload.sessionId,
                            action: KvmControlSyncPayload.actionCrossingModeReject,
                            targetDisplayKey: "",
                            reason: SoftKvmToggleRejectReason.peerDisabled.rawValue,
                            epochMs: effectiveEpochNowMs,
                            kvmSymVer: 2,
                            writerHostId: context.localHostId
                        )),
                    ]
                }

                let normalizedReason = (payload.reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()

                // 铁闸 1：3×Esc 暂停自动入池期间，严禁被对端 auto_pool / auto_pool_keep_focus 静默清除或污染水位
                if active,
                   emergencyReclaimPausedAutoPool,
                   (normalizedReason == "auto_pool" || normalizedReason == "auto_pool_keep_focus") {
                    return [
                        .sendControlSync(KvmControlSyncPayload(
                            sessionId: payload.sessionId,
                            action: KvmControlSyncPayload.actionCrossingModeReject,
                            targetDisplayKey: "",
                            crossingActive: false,
                            cursorLockedOnPeer: false,
                            reason: "emergency_reclaim_paused",
                            epochMs: effectiveEpochNowMs,
                            kvmSymVer: 2,
                            writerHostId: context.localHostId
                        )),
                    ]
                }

                let targetMode: SoftKvmPoolMode = lockedOnPeer ? .pooledCursorLocked : .pooledOpen
                let focusHostId: String = {
                    if let f = payload.activeFocusHostId, !f.isEmpty { return f }
                    if !peerHostId.isEmpty { return peerHostId }
                    return context.peerTopology?.hostId ?? ""
                }()
                let focusIsLocal = focusHostId.lowercased() == context.localHostId.lowercased()
                let effectivePeerHostId = !peerHostId.isEmpty ? peerHostId : focusHostId

                let localHasActiveDisplay = context.localTopology.map {
                    $0.activeDisplayCount > 0 && $0.displays.contains(where: \.isActive)
                } ?? false

                // 铁闸 3（先于铁闸 2，与 Windows 侧 100% 对称）：
                // 任何即将进入 `.pooledRemoteFocus` 或触发防抢焦点的对端入池同步，在修改 ledger 与 state 之前必须先通过拓扑与接缝门禁
                if !focusIsLocal {
                    if let blockReason = SoftKvmTopologyGate.evaluate(
                        isPeerConnected: context.isPeerConnected,
                        peerTopology: context.peerTopology,
                        portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                        peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
                    ) {
                        let rejectReason: SoftKvmToggleRejectReason
                        switch blockReason {
                        case .peerDisconnected:
                            rejectReason = .peerDisconnected
                        case .noPeerActiveDisplay:
                            rejectReason = .noActivePeerDisplay
                        case .noSharedLayoutOrSeam:
                            rejectReason = .noOverlappingSeam
                        }
                        return [
                            .sendControlSync(KvmControlSyncPayload(
                                sessionId: payload.sessionId,
                                action: KvmControlSyncPayload.actionCrossingModeReject,
                                targetDisplayKey: "",
                                crossingActive: false,
                                cursorLockedOnPeer: false,
                                reason: rejectReason.rawValue,
                                epochMs: effectiveEpochNowMs,
                                kvmSymVer: 2,
                                writerHostId: context.localHostId
                            )),
                        ]
                    }
                    // 合法无头模式豁免：仅当本机有活跃屏幕时要求至少存在 1 条有效重叠接缝，防止进入有去无回的 .pooledRemoteFocus
                    if localHasActiveDisplay && Self.resolveActiveSeams(context: context).isEmpty {
                        return [
                            .sendControlSync(KvmControlSyncPayload(
                                sessionId: payload.sessionId,
                                action: KvmControlSyncPayload.actionCrossingModeReject,
                                targetDisplayKey: "",
                                crossingActive: false,
                                cursorLockedOnPeer: false,
                                reason: SoftKvmToggleRejectReason.noOverlappingSeam.rawValue,
                                epochMs: effectiveEpochNowMs,
                                kvmSymVer: 2,
                                writerHostId: context.localHostId
                            )),
                        ]
                    }
                }

                // 铁闸 2：扩展防抢焦点至 `.locked || .pooledLocalFocus` + `senderIdleMs` 活跃度裁决（严格 0 乒乓）
                let localIdleMs = currentLocalInputIdleMs(nowMs: nowMs)
                let isProtectedLocalFocus = (recentLocalFocusGuardUntilMs > 0 && nowMs < recentLocalFocusGuardUntilMs)
                    || (localIdleMs != nil && localIdleMs! <= SoftKvmWireConstants.autoPoolLocalFocusGuardMs)
                let canConsiderKeepLocalFocus = !lockedOnPeer
                    && !focusIsLocal
                    && localHasActiveDisplay
                    && !context.isScreenLockedOrSessionInactive
                    && !context.isSecureEventInputEnabled
                    && !autoPoolKeepFocusUsedInCurrentLockedEpoch

                var shouldKeepLocalFocus = false
                if canConsiderKeepLocalFocus {
                    if normalizedReason == "auto_pool" && (state == .locked || state.isPooledLocalFocus) {
                        if let peerIdleMs = payload.senderIdleMs {
                            if let localIdle = localIdleMs, (isProtectedLocalFocus || state.isPooledLocalFocus) {
                                if localIdle < peerIdleMs {
                                    shouldKeepLocalFocus = true
                                } else if localIdle > peerIdleMs {
                                    shouldKeepLocalFocus = false
                                } else {
                                    shouldKeepLocalFocus = UnifiedEventPrecedence.isHighPriorityHost(
                                        localOrEventOs: context.localOs,
                                        otherOs: peerOs,
                                        eventHostId: context.localHostId,
                                        otherHostId: effectivePeerHostId
                                    )
                                }
                            } else {
                                shouldKeepLocalFocus = false
                            }
                        } else {
                            // 旧版对端或对端无物理输入记录：100% 兼容既有 M5-4 / M5-5
                            shouldKeepLocalFocus = isProtectedLocalFocus
                        }
                    } else if normalizedReason == "auto_pool_keep_focus" && state.isPooledLocalFocus {
                        if let peerIdleMs = payload.senderIdleMs,
                           isProtectedLocalFocus,
                           let localIdle = localIdleMs,
                           localIdle < peerIdleMs {
                            shouldKeepLocalFocus = true
                        }
                    }
                }

                if shouldKeepLocalFocus {
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = true
                    recentLocalFocusGuardUntilMs = 0
                    let keepFocusEpoch = max((payload.epochMs ?? 0) + 1, nextMonotonicEpochMs(effectiveEpochNowMs))
                    let keepSid: UInt32
                    if state.isPooledLocalFocus, let existingSid = activeSessionId, existingSid != 0 {
                        keepSid = existingSid
                    } else {
                        let allocatedSid = allocateSessionId()
                        keepSid = (allocatedSid != 0) ? allocatedSid : 1
                    }

                    ledger.poolEpochMs = keepFocusEpoch
                    lastCrossingSyncEpochMs = keepFocusEpoch
                    ledger.poolWriterHostId = context.localHostId
                    ledger.poolWriterOs = context.localOs
                    ledger.poolMode = .pooledOpen
                    ledger.initiatorHostId = context.localHostId
                    ledger.activeFocusHostId = context.localHostId
                    ledger.sessionId = keepSid
                    clearOutboundCrossGlareToken()
                    ledger.preParkCursorPoint = nil

                    state = .pooledLocalFocus
                    isCrossingToggleActive = true
                    isRemoteCrossingActive = true
                    isCrossingArmedOnRemote = true
                    emergencyReclaimPausedAutoPool = false
                    remoteSessionWatchdogArmed = false
                    watchdogGraceUntilMs = 0
                    lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
                    entryBounceGuard = nil
                    resetLocalDragSeamHysteresis()
                    if let localCursor {
                        prevCursorPoint = localCursor
                    }

                    var effects: [SoftKvmEffect] = []
                    let seams = Self.resolveActiveSeams(context: context)
                    if !seams.isEmpty {
                        effects.append(.updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)))
                    } else {
                        effects.append(.updateOverlay(.hidden))
                    }
                    effects.append(.sendControlSync(KvmControlSyncPayload(
                        sessionId: keepSid,
                        action: KvmControlSyncPayload.actionCrossingModeSync,
                        targetDisplayKey: "",
                        crossingActive: true,
                        cursorLockedOnPeer: false,
                        reason: "auto_pool_keep_focus",
                        epochMs: keepFocusEpoch,
                        kvmSymVer: 2,
                        writerHostId: context.localHostId,
                        initiatorHostId: context.localHostId,
                        activeFocusHostId: context.localHostId,
                        senderIdleMs: localIdleMs
                    )))
                    effects.append(.notifyCrossingModeChanged(
                        active: true,
                        cursorLockedOnPeer: false,
                        reason: "auto_pool_keep_focus"
                    ))
                    return effects
                }

                // 全部门禁通过，提交 LWW epoch 水位
                if let epoch = incomingEpochToCommit {
                    ledger.poolEpochMs = epoch
                    lastCrossingSyncEpochMs = epoch
                    if !peerHostId.isEmpty {
                        ledger.poolWriterHostId = peerHostId
                        ledger.poolWriterOs = peerOs
                    }
                }

                let sid: UInt32 = (payload.sessionId != 0)
                    ? payload.sessionId
                    : (ledger.sessionId != 0 ? ledger.sessionId : allocateSessionId())
                let wasRemoteFocus = state.isPooledRemoteFocus

                ledger.poolMode = targetMode
                ledger.activeFocusHostId = focusHostId
                if let initHost = payload.initiatorHostId, !initHost.isEmpty {
                    ledger.initiatorHostId = initHost
                }
                ledger.sessionId = sid

                isCrossingToggleActive = (targetMode == .pooledOpen)
                isRemoteCrossingActive = (targetMode == .pooledOpen)
                isCrossingArmedOnRemote = (targetMode == .pooledOpen)
                if active {
                    emergencyReclaimPausedAutoPool = false
                }
                lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer

                var effects: [SoftKvmEffect] = []
                if focusIsLocal {
                    let restorePt = preferredReturnPoint ?? ledger.preParkCursorPoint
                    clearOutboundCrossGlareToken()
                    ledger.preParkCursorPoint = nil
                    watchdogGraceUntilMs = 0
                    recentLocalFocusGuardUntilMs = 0
                    state = .pooledLocalFocus
                    if wasRemoteFocus {
                        effects.append(.releaseLocalInput(warpTo: restorePt))
                    }
                    let seams = Self.resolveActiveSeams(context: context)
                    if targetMode == .pooledOpen, !seams.isEmpty {
                        effects.append(.updateOverlay(.armedLocal(seams: seams, peerHostName: context.peerHostName)))
                    } else {
                        effects.append(.updateOverlay(.hidden))
                    }
                } else {
                    // 一步直接进入 PooledRemoteFocus：保存停泊前坐标并立即隐藏停泊本机光标！
                    let parkAnchor: CGPoint
                    if let existingPark = ledger.preParkCursorPoint {
                        parkAnchor = existingPark
                    } else if let localCursor {
                        parkAnchor = localCursor
                    } else if let prevCursorPoint {
                        parkAnchor = prevCursorPoint
                    } else if let localDisp = context.localTopology?.displays.first(where: \.isActive) {
                        parkAnchor = CGPoint(
                            x: localDisp.boundsX + localDisp.boundsW / 2.0,
                            y: localDisp.boundsY + localDisp.boundsH / 2.0
                        )
                    } else {
                        parkAnchor = CGPoint(x: 640, y: 360)
                    }

                    let swept = controlledSweepTracker.drainSweep()
                    ledger.preParkCursorPoint = parkAnchor
                    clearOutboundCrossGlareToken()
                    state = .pooledRemoteFocus(sessionId: sid)
                    remoteSessionWatchdogArmed = false
                    watchdogGraceUntilMs = 0
                    recentLocalFocusGuardUntilMs = 0
                    prevCursorPoint = nil
                    entryBounceGuard = nil
                    resetLocalDragSeamHysteresis()
                    lastKeepaliveSentMs = nowMs

                    effects.append(.updateOverlay(.hidden))
                    if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                        effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                    }
                    if !wasRemoteFocus {
                        effects.append(.captureLocalInput(anchorCenter: parkAnchor))
                    }
                }

                effects.append(.notifyCrossingModeChanged(
                    active: true,
                    cursorLockedOnPeer: lockedOnPeer,
                    reason: payload.reason
                ))
                return effects
            }

            // 场景 3：向后兼容旧版 v1 crossing_mode_sync（无 kvmSymVer 与 activeFocusHostId）
            if let epoch = incomingEpochToCommit {
                ledger.poolEpochMs = epoch
                lastCrossingSyncEpochMs = epoch
                if !peerHostId.isEmpty {
                    ledger.poolWriterHostId = peerHostId
                    ledger.poolWriterOs = peerOs
                }
            }
            isRemoteCrossingActive = active
            if active {
                emergencyReclaimPausedAutoPool = false
            }
            if state.isPooledLocalFocus {
                ledger.poolMode = lockedOnPeer ? .pooledCursorLocked : (active ? .pooledOpen : .locked)
                isCrossingArmedOnRemote = active && !lockedOnPeer
                let seams = Self.resolveActiveSeams(context: context)
                var effects: [SoftKvmEffect] = []
                if active && !lockedOnPeer, !seams.isEmpty {
                    effects.append(.updateOverlay(.armedRemoteReturn(seams: seams, peerHostName: context.peerHostName)))
                } else {
                    effects.append(.updateOverlay(.hidden))
                }
                effects.append(.notifyCrossingModeChanged(
                    active: active,
                    cursorLockedOnPeer: lockedOnPeer,
                    reason: payload.reason
                ))
                return effects
            }
            return [
                .notifyCrossingModeChanged(
                    active: active,
                    cursorLockedOnPeer: lockedOnPeer,
                    reason: payload.reason
                ),
            ]

        case KvmControlSyncPayload.actionCrossingModeReject:
            let wasRemoteFocus = state.isPooledRemoteFocus
            let restorePt = ledger.preParkCursorPoint
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            var effects: [SoftKvmEffect] = []
            if state != .locked {
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                ledger.initiatorHostId = ""
                ledger.sessionId = 0
                clearOutboundCrossGlareToken()
                ledger.preParkCursorPoint = nil
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                prevCursorPoint = nil
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                effects.append(.updateOverlay(.hidden))
                if wasRemoteFocus {
                    effects.append(.releaseLocalInput(warpTo: restorePt))
                }
            }
            let normalizedRejectReason = (payload.reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            if normalizedRejectReason == "emergency_reclaim_paused" {
                emergencyReclaimPausedAutoPool = true
                return effects
            }
            let rejectReason = payload.reason.flatMap(SoftKvmToggleRejectReason.init(rawValue:)) ?? .peerDisabled
            effects.append(.notifyToggleRejected(rejectReason))
            return effects

        case KvmControlSyncPayload.actionEmergencyReclaim:
            let isExplicitUserTripleEsc = (payload.reason == KvmControlSyncPayload.actionEmergencyReclaim)
                && (payload.initiatorHostId != nil || payload.initiatorOs != nil)
            if payload.sessionId != 0,
               let curSid = activeSessionId,
               curSid != 0,
               payload.sessionId != curSid,
               !(state.isPooledLocalFocus && isExplicitUserTripleEsc) {
                return []
            }
            let wasRemoteFocus = state.isPooledRemoteFocus
            let wasLocalFocus = state.isPooledLocalFocus
            let wasPooled = state.isPooled || isCrossingToggleActive || isRemoteCrossingActive || ledger.poolMode != .locked
            let wasCursorLocked = isCursorLockedOnPeer
            let reason = payload.reason ?? "emergency_reclaim"
            let isUserTripleEsc = (reason == KvmControlSyncPayload.actionEmergencyReclaim)

            var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
            if wasRemoteFocus {
                effects.append(.releaseLocalInput(warpTo: preferredReturnPoint))
            }
            let swept = controlledSweepTracker.drainSweep()
            let hadHeldInputs = !swept.keys.isEmpty || !swept.buttons.isEmpty
            if hadHeldInputs {
                effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
            }
            let localCancelled = KvmEmergencyReclaimFormatter.buildCancelledItems(
                crossing: wasPooled,
                cursorLocked: wasCursorLocked,
                heldInputs: hadHeldInputs,
                drag: hasActiveDrag
            )
            let mergedCancelled = KvmEmergencyReclaimFormatter.mergeCancelledItems(
                remote: payload.cancelledItems,
                local: localCancelled
            )
            state = .locked
            ledger.poolMode = .locked
            ledger.activeFocusHostId = ""
            ledger.initiatorHostId = ""
            ledger.sessionId = 0
            clearOutboundCrossGlareToken()
            ledger.preParkCursorPoint = nil
            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            if isUserTripleEsc {
                emergencyReclaimPausedAutoPool = true
                recentLocalFocusGuardUntilMs = 0
            } else if wasLocalFocus {
                recentLocalFocusGuardUntilMs = max(
                    recentLocalFocusGuardUntilMs,
                    nowMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs
                )
            } else {
                recentLocalFocusGuardUntilMs = 0
            }
            lastEmergencyReclaimAtMs = nowMs
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            prevCursorPoint = nil
            tripleEscape.reset()
            if wasRemoteFocus {
                effects.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: reason,
                    epochMs: nextMonotonicEpochMs(effectiveEpochNowMs),
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: "",
                    activeFocusHostId: ""
                )))
            }
            if isUserTripleEsc {
                let effectiveInitiatorHostId = payload.initiatorHostId
                    ?? payload.writerHostId
                    ?? context.peerTopology?.hostId
                let effectiveInitiatorOs = payload.initiatorOs ?? context.effectivePeerOs
                effects.append(.notifyEmergencyReclaim(
                    reason: reason,
                    initiatorHostId: effectiveInitiatorHostId,
                    initiatorOs: effectiveInitiatorOs,
                    cancelledItems: mergedCancelled
                ))
            } else {
                effects.append(.notifyEmergencyReclaim(reason: reason))
            }
            return effects

        case KvmControlSyncPayload.actionSwitchFocusHandoff:
            _ = context
            _ = nowMs
            return []

        default:
            return []
        }
    }

    // MARK: - 5. 在途拓扑门禁对账、定时心跳（100ms）与防粘键看门狗（>1500ms）

    /// 从拓扑门禁或入站拒绝生成的 `effects` 中提取真实触发原因（按优先级：
    /// `notifyEmergencyReclaim` > `notifyCrossingModeChanged` > `sendControlSync.reason` > 上下文回退推导），
    /// 供 `SoftKvmController` 精准打点日志，杜绝误报 `local_no_active_display`。
    static func extractReconcileReason(
        from effects: [SoftKvmEffect],
        oldState: SoftKvmState,
        context: SoftKvmContext
    ) -> String {
        for effect in effects {
            if case .notifyEmergencyReclaim(let reason, _, _, _) = effect, !reason.isEmpty {
                return reason
            }
        }
        for effect in effects {
            if case .notifyCrossingModeChanged(_, _, let reason) = effect,
               let reason, !reason.isEmpty {
                return reason
            }
        }
        for effect in effects {
            if case .sendControlSync(let payload) = effect,
               let reason = payload.reason, !reason.isEmpty {
                return reason
            }
        }
        if oldState.isPooledRemoteFocus {
            return "peer_no_active_display"
        }
        if oldState.isPooledLocalFocus {
            if let localTopo = context.localTopology,
               localTopo.activeDisplayCount <= 0 || !localTopo.displays.contains(where: \.isActive) {
                return "local_no_active_display"
            }
            if let blockReason = SoftKvmTopologyGate.evaluate(
                isPeerConnected: context.isPeerConnected,
                peerTopology: context.peerTopology,
                portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
            ) {
                return (blockReason == .peerDisconnected) ? "peer_disconnected" : "no_active_peer_display"
            }
            if Self.resolveActiveSeams(context: context).isEmpty {
                return "no_overlapping_seam"
            }
            return "topology_gate_blocked"
        }
        return "topology_gate_blocked"
    }

    mutating func reconcileTopology(
        context: SoftKvmContext,
        preferredReturnPoint: CGPoint? = nil,
        nowMs: Int64,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        switch state {
        case .crossedToPeer(let sessionId):
            // 断连由断连路径处理；绝不因为本机 localTopology 为 0 活跃屏而退出（保护 0 屏无头操控对端合法场景）
            guard context.isPeerConnected else {
                return []
            }
            guard SoftKvmTopologyGate.evaluate(
                isPeerConnected: context.isPeerConnected,
                peerTopology: context.peerTopology,
                portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
            ) == .noPeerActiveDisplay else {
                return []
            }

            let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
            state = .locked
            ledger.poolMode = .locked
            ledger.activeFocusHostId = ""
            ledger.initiatorHostId = ""
            ledger.sessionId = 0
            clearOutboundCrossGlareToken()
            ledger.preParkCursorPoint = nil
            ledger.poolEpochMs = epochMs
            lastCrossingSyncEpochMs = epochMs

            isCrossingToggleActive = false
            isRemoteCrossingActive = false
            isCrossingArmedOnRemote = false
            remoteSessionWatchdogArmed = false
            watchdogGraceUntilMs = 0
            autoPoolKeepFocusUsedInCurrentLockedEpoch = false
            recentLocalFocusGuardUntilMs = 0
            entryBounceGuard = nil
            resetLocalDragSeamHysteresis()
            prevCursorPoint = nil
            tripleEscape.reset()
            lastOutboundSessionEndMs = nowMs

            return [
                .updateOverlay(.hidden),
                .releaseLocalInput(warpTo: preferredReturnPoint),
                .sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sessionId, reason: "peer_no_active_display")),
                .sendControlSync(KvmControlSyncPayload(
                    sessionId: sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: "",
                    reason: "peer_no_active_display",
                    epochMs: epochMs,
                    kvmSymVer: 2
                )),
                .sendControlSync(KvmControlSyncPayload(
                    sessionId: sessionId,
                    action: KvmControlSyncPayload.actionCrossingModeSync,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: "peer_no_active_display",
                    epochMs: epochMs,
                    kvmSymVer: 2,
                    writerHostId: context.localHostId,
                    initiatorHostId: "",
                    activeFocusHostId: ""
                )),
                .notifyEmergencyReclaim(reason: "peer_no_active_display"),
            ]

        case .armedLocal, .controlledByPeer:
            // 1) 若本机失去全部活跃屏 -> 立即排空按住键并发送 emergency_reclaim 对称退让
            if let localTopo = context.localTopology,
               localTopo.activeDisplayCount <= 0 || !localTopo.displays.contains(where: \.isActive) {
                let sid = activeSessionId ?? 0
                let swept = controlledSweepTracker.drainSweep()
                let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                ledger.initiatorHostId = ""
                ledger.sessionId = 0
                clearOutboundCrossGlareToken()
                ledger.preParkCursorPoint = nil
                ledger.poolEpochMs = epochMs
                lastCrossingSyncEpochMs = epochMs
                isCrossingToggleActive = false
                isRemoteCrossingActive = false
                isCrossingArmedOnRemote = false
                remoteSessionWatchdogArmed = false
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                prevCursorPoint = nil
                lastControlledRealInputMs = 0
                lastOutboundSessionEndMs = nowMs
                tripleEscape.reset()

                var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                    effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                }
                effects.append(.sendControlSync(KvmControlSyncPayload(
                    sessionId: sid,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: "",
                    reason: "local_no_active_display",
                    epochMs: epochMs,
                    kvmSymVer: 2
                )))
                effects.append(.notifyEmergencyReclaim(reason: "local_no_active_display"))
                return effects
            }

            // 2) 若处于开放穿越合体态且对端无活跃屏或无有效接缝 -> 退回 .locked 并同步关闸
            if ledger.poolMode != .pooledCursorLocked {
                if let blockReason = SoftKvmTopologyGate.evaluate(
                    isPeerConnected: context.isPeerConnected,
                    peerTopology: context.peerTopology,
                    portHostAllSharedDisplaysOnLocal: context.portHostAllSharedDisplaysOnLocal,
                    peerIndependentActiveDisplayCount: context.peerIndependentActiveDisplayCount
                ) {
                    let wasToggleActive = isCrossingToggleActive || ledger.poolMode != .locked
                    let swept = controlledSweepTracker.drainSweep()
                    let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
                    state = .locked
                    ledger.poolMode = .locked
                    ledger.activeFocusHostId = ""
                    ledger.initiatorHostId = ""
                    ledger.sessionId = 0
                    clearOutboundCrossGlareToken()
                    ledger.poolEpochMs = epochMs
                    lastCrossingSyncEpochMs = epochMs
                    isCrossingToggleActive = false
                    isRemoteCrossingActive = false
                    isCrossingArmedOnRemote = false
                    remoteSessionWatchdogArmed = false
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = 0
                    prevCursorPoint = nil
                    entryBounceGuard = nil
                    resetLocalDragSeamHysteresis()
                    var fx: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                    if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                        fx.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                    }
                    if wasToggleActive {
                        let reason = (blockReason == .peerDisconnected) ? "peer_disconnected" : "no_active_peer_display"
                        fx.append(.sendControlSync(KvmControlSyncPayload(
                            sessionId: 0,
                            action: KvmControlSyncPayload.actionCrossingModeSync,
                            targetDisplayKey: "",
                            crossingActive: false,
                            cursorLockedOnPeer: false,
                            reason: reason,
                            epochMs: epochMs,
                            kvmSymVer: 2,
                            writerHostId: context.localHostId,
                            initiatorHostId: "",
                            activeFocusHostId: ""
                        )))
                        fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: reason))
                    }
                    return fx
                }
                if Self.resolveActiveSeams(context: context).isEmpty && !remoteSessionWatchdogArmed {
                    let wasToggleActive = isCrossingToggleActive || ledger.poolMode != .locked
                    let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
                    state = .locked
                    ledger.poolMode = .locked
                    ledger.activeFocusHostId = ""
                    ledger.initiatorHostId = ""
                    ledger.sessionId = 0
                    clearOutboundCrossGlareToken()
                    ledger.poolEpochMs = epochMs
                    lastCrossingSyncEpochMs = epochMs
                    isCrossingToggleActive = false
                    isRemoteCrossingActive = false
                    isCrossingArmedOnRemote = false
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = 0
                    prevCursorPoint = nil
                    entryBounceGuard = nil
                    resetLocalDragSeamHysteresis()
                    var fx: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                    if wasToggleActive {
                        fx.append(.sendControlSync(KvmControlSyncPayload(
                            sessionId: 0,
                            action: KvmControlSyncPayload.actionCrossingModeSync,
                            targetDisplayKey: "",
                            crossingActive: false,
                            cursorLockedOnPeer: false,
                            reason: "no_overlapping_seam",
                            epochMs: epochMs,
                            kvmSymVer: 2,
                            writerHostId: context.localHostId,
                            initiatorHostId: "",
                            activeFocusHostId: ""
                        )))
                        fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "no_overlapping_seam"))
                    }
                    return fx
                }
            }
            return []

        case .locked, .blockedNoPeerDisplay:
            return []
        }
    }

    mutating func tick(
        nowMs: Int64,
        context: SoftKvmContext,
        transportFreshForActiveSession: Bool = false,
        mainThreadStallRecovered: Bool = false,
        epochNowMs: Int64? = nil
    ) -> [SoftKvmEffect] {
        let effectiveEpochNowMs = epochNowMs ?? nowMs
        switch state {
        case .crossedToPeer(let sessionId):
            if !context.isPeerConnected || !context.isEnabled {
                return handleDisconnectOrSystemInterrupt(reason: "peer_disconnected", nowMs: nowMs)
            }
            let topoEffects = reconcileTopology(
                context: context,
                preferredReturnPoint: nil,
                nowMs: nowMs,
                epochNowMs: effectiveEpochNowMs
            )
            if !topoEffects.isEmpty {
                return topoEffects
            }
            if nowMs - lastKeepaliveSentMs >= SoftKvmWireConstants.keepaliveIntervalMs {
                lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
                lastKeepaliveSentMs = nowMs
                let batch = makeBatch(
                    sessionId: sessionId,
                    events: [],
                    keepalive: true,
                    swapCmdCtrl: context.effectiveSwapCmdCtrl,
                    extraArmed: context.isCalibrationFreeCrossActive
                )
                return [.sendInputBatch(batch)]
            }
            return []

        case .armedLocal, .controlledByPeer:
            if !context.isPeerConnected || !context.isEnabled {
                let wasToggleActive = isCrossingToggleActive || ledger.poolMode != .locked
                let swept = controlledSweepTracker.drainSweep()
                state = .locked
                ledger.poolMode = .locked
                ledger.activeFocusHostId = ""
                ledger.initiatorHostId = ""
                ledger.sessionId = 0
                clearOutboundCrossGlareToken()
                isCrossingToggleActive = false
                isRemoteCrossingActive = false
                isCrossingArmedOnRemote = false
                remoteSessionWatchdogArmed = false
                watchdogGraceUntilMs = 0
                autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                recentLocalFocusGuardUntilMs = 0
                entryBounceGuard = nil
                resetLocalDragSeamHysteresis()
                prevCursorPoint = nil
                var fx: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                    fx.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                }
                if wasToggleActive {
                    fx.append(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "peer_disconnected"))
                }
                return fx
            }
            let topoEffects = reconcileTopology(
                context: context,
                preferredReturnPoint: nil,
                nowMs: nowMs,
                epochNowMs: effectiveEpochNowMs
            )
            if !topoEffects.isEmpty {
                return topoEffects
            }
            if remoteSessionWatchdogArmed {
                if transportFreshForActiveSession {
                    controlledSweepTracker.touch(atMs: nowMs)
                    watchdogGraceUntilMs = 0
                } else if mainThreadStallRecovered && watchdogGraceUntilMs == 0 {
                    watchdogGraceUntilMs = max(
                        watchdogGraceUntilMs,
                        nowMs + SoftKvmWireConstants.watchdogTimeoutMs
                    )
                    controlledSweepTracker.touch(atMs: nowMs)
                } else if watchdogGraceUntilMs > 0 && nowMs < watchdogGraceUntilMs {
                    // 主线程刚从长阻塞恢复，仍在宽限窗内等待已排队 0x32 排空
                } else if controlledSweepTracker.isWatchdogExpired(nowMs: nowMs) {
                    let sid = activeSessionId ?? 0
                    let swept = controlledSweepTracker.drainSweep()
                    let epochMs = nextMonotonicEpochMs(effectiveEpochNowMs)
                    state = .locked
                    ledger.poolMode = .locked
                    ledger.activeFocusHostId = ""
                    ledger.initiatorHostId = ""
                    ledger.sessionId = 0
                    clearOutboundCrossGlareToken()
                    ledger.poolEpochMs = epochMs
                    lastCrossingSyncEpochMs = epochMs
                    isCrossingToggleActive = false
                    isRemoteCrossingActive = false
                    isCrossingArmedOnRemote = false
                    remoteSessionWatchdogArmed = false
                    watchdogGraceUntilMs = 0
                    autoPoolKeepFocusUsedInCurrentLockedEpoch = false
                    recentLocalFocusGuardUntilMs = max(
                        recentLocalFocusGuardUntilMs,
                        nowMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs
                    )
                    entryBounceGuard = nil
                    calibrationEdgeDamping.reset()
                    prevCursorPoint = nil
                    lastOutboundSessionEndMs = nowMs
                    var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
                    if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                        effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
                    }
                    effects.append(.sendControlSync(KvmControlSyncPayload(
                        sessionId: sid,
                        action: KvmControlSyncPayload.actionEmergencyReclaim,
                        targetDisplayKey: "",
                        reason: "watchdog_timeout",
                        epochMs: epochMs,
                        kvmSymVer: 2
                    )))
                    effects.append(.notifyEmergencyReclaim(reason: "watchdog_timeout"))
                    return effects
                }
            }
            return []

        case .locked, .blockedNoPeerDisplay:
            return []
        }
    }

    // MARK: - 6. 断连 / 休眠 / 锁屏 / 安全输入模式 / 退出安全清理

    mutating func handleDisconnectOrSystemInterrupt(reason: String, nowMs: Int64) -> [SoftKvmEffect] {
        _ = nowMs
        let previousSession = activeSessionId
        let wasRemoteFocus = state.isPooledRemoteFocus
        let wasLocalFocus = state.isPooledLocalFocus
        let prePark = ledger.preParkCursorPoint
        _ = prePark

        state = .locked
        ledger.reset()
        clearOutboundCrossGlareToken()
        isCrossingToggleActive = false
        isRemoteCrossingActive = false
        isCrossingArmedOnRemote = false
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        autoPoolKeepFocusUsedInCurrentLockedEpoch = false
        recentLocalFocusGuardUntilMs = 0
        if reason == "peer_disconnected" || reason == "link_closed" {
            emergencyReclaimPausedAutoPool = false
        }
        lastCrossingSyncEpochMs = 0
        lastKnownPeerIsHomogeneousOs = false
        entryBounceGuard = nil
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        prevCursorPoint = nil
        tripleEscape.reset()

        var effects: [SoftKvmEffect] = [.updateOverlay(.hidden)]
        if wasRemoteFocus {
            effects.append(.releaseLocalInput(warpTo: nil))
            if let sid = previousSession {
                effects.append(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: reason)))
            }
        }
        if wasLocalFocus {
            let swept = controlledSweepTracker.drainSweep()
            if !swept.keys.isEmpty || !swept.buttons.isEmpty {
                effects.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: swept.buttons))
            }
        }
        if !wasRemoteFocus {
            effects.append(.releaseLocalInput(warpTo: nil))
        }
        if wasRemoteFocus || wasLocalFocus {
            effects.append(.notifyEmergencyReclaim(reason: reason))
        }
        return effects
    }

    // MARK: - 7. 切源自动跟随移交键鼠焦点（v2 对等无主从，双端均可触发）

    mutating func triggerSwitchFocusHandoff(
        targetDisplayKey: String,
        localCursor: CGPoint? = nil,
        context: SoftKvmContext,
        nowMs: Int64
    ) -> [SoftKvmEffect] {
        guard context.isEnabled,
              SoftKvmTopologyGate.evaluate(
                  isPeerConnected: context.isPeerConnected,
                  peerTopology: context.peerTopology,
                  portHostAllSharedDisplaysOnLocal: false,
                  peerIndependentActiveDisplayCount: nil
              ) == nil,
              let peerTopo = context.peerTopology else {
            return []
        }
        let targetDisp = peerTopo.displays.first(where: { $0.displayKey == targetDisplayKey && $0.isActive })
            ?? peerTopo.displays.first(where: \.isActive)
        guard let targetDisp else { return [] }

        let localAnchor: CGPoint
        if let localCursor {
            localAnchor = localCursor
        } else if let localDisp = context.localTopology?.displays.first(where: \.isActive) {
            localAnchor = CGPoint(
                x: localDisp.boundsX + localDisp.boundsW / 2.0,
                y: localDisp.boundsY + localDisp.boundsH / 2.0
            )
        } else {
            localAnchor = CGPoint(x: 640, y: 360)
        }

        let targetCenter = CGPoint(
            x: targetDisp.boundsX + targetDisp.boundsW / 2.0,
            y: targetDisp.boundsY + targetDisp.boundsH / 2.0
        )
        var effects = enterCrossedToPeer(
            targetDisplayKey: targetDisp.displayKey,
            entryPoint: targetCenter,
            localAnchorCenter: localAnchor,
            context: context,
            nowMs: nowMs
        )
        if let sid = activeSessionId {
            effects.append(.sendControlSync(KvmControlSyncPayload(
                sessionId: sid,
                action: KvmControlSyncPayload.actionSwitchFocusHandoff,
                targetDisplayKey: targetDisp.displayKey
            )))
        }
        return effects
    }

    /// 在拓扑刷新时消费短时待决切源移交：就绪则补发移交并清空，超时/失配则清空，尚未就绪则继续等待。
    mutating func consumePendingSwitchFocusHandoff(
        _ pending: inout PendingSwitchFocusHandoff?,
        localCursor: CGPoint? = nil,
        context: SoftKvmContext,
        switchFocusFollow: Bool,
        nowMs: Int64
    ) -> [SoftKvmEffect] {
        guard let activePending = pending else { return [] }
        switch activePending.evaluate(
            state: state,
            context: context,
            switchFocusFollow: switchFocusFollow,
            nowMs: nowMs
        ) {
        case .keepWaiting:
            return []
        case .clear:
            pending = nil
            return []
        case .execute:
            let effects = triggerSwitchFocusHandoff(
                targetDisplayKey: activePending.targetDisplayKey,
                localCursor: localCursor,
                context: context,
                nowMs: nowMs
            )
            if state.isPooledRemoteFocus {
                pending = nil
            }
            return effects
        }
    }

    // MARK: - 8. 构造 0x32 输入批次帧（支持 v1 8+12N 与 v2 28+16N 时标尾部）

    mutating func buildOutgoingBatch(
        events: [KvmInputEvent],
        swapCmdCtrl: Bool,
        nowMs: Int64,
        context: SoftKvmContext? = nil,
        timingTrailer: KvmInputTimingTrailer? = nil,
        motionLeaseClaim: Bool = false,
        senderClockSynced: Bool = false
    ) -> KvmInputBatch? {
        guard case .crossedToPeer(let sessionId) = state else { return nil }
        if let context {
            lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
        }
        lastKeepaliveSentMs = nowMs
        let effectiveSwap = swapCmdCtrl && !lastKnownPeerIsHomogeneousOs
        return makeBatch(
            sessionId: sessionId,
            events: events,
            keepalive: events.isEmpty,
            swapCmdCtrl: effectiveSwap,
            timingTrailer: timingTrailer,
            motionLeaseClaim: motionLeaseClaim,
            senderClockSynced: senderClockSynced
        )
    }

    // MARK: - 内部辅助

    private mutating func advanceSessionWatermark(_ remoteSid: UInt32) {
        guard remoteSid > 0 else { return }
        let candidate = (remoteSid == UInt32.max) ? UInt32.max : (remoteSid + 1)
        if candidate > nextSessionId {
            nextSessionId = candidate
        }
    }

    private mutating func clearOutboundCrossGlareToken() {
        ledger.lastOutboundCrossUnifiedTsUs = 0
        lastOutboundCrossLocalMs = 0
    }

    private mutating func allocateSessionId() -> UInt32 {
        let sid = nextSessionId
        nextSessionId = (nextSessionId == UInt32.max) ? 1 : (nextSessionId &+ 1)
        return sid
    }

    public mutating func advancePoolEpochWatermark(_ epochMs: Int64) {
        if epochMs > ledger.poolEpochMs {
            ledger.poolEpochMs = epochMs
        }
        if epochMs > lastCrossingSyncEpochMs {
            lastCrossingSyncEpochMs = epochMs
        }
    }

    private func nextMonotonicEpochMs(_ nowMs: Int64) -> Int64 {
        max(nowMs, max(ledger.poolEpochMs, lastCrossingSyncEpochMs) + 1)
    }

    private mutating func enterCrossedToPeer(
        targetDisplayKey: String,
        entryPoint: CGPoint,
        localAnchorCenter: CGPoint,
        context: SoftKvmContext,
        nowMs: Int64,
        unifiedTsUs: Int64? = nil,
        leaseOwnerHostId: String? = nil,
        heldButtonsMask: UInt8? = nil,
        preserveLeftButtonInSweep: Bool = false
    ) -> [SoftKvmEffect] {
        let prevSid: UInt32 = state.isPooledLocalFocus ? (activeSessionId ?? 0) : 0
        let sessionId = allocateSessionId()

        let swept = controlledSweepTracker.drainSweep()
        let sweepButtons = preserveLeftButtonInSweep
            ? swept.buttons.filter { $0 != KvmMouseButton.left.rawValue }
            : swept.buttons

        state = .pooledRemoteFocus(sessionId: sessionId)
        ledger.sessionId = sessionId
        ledger.activeFocusHostId = context.peerTopology?.hostId ?? ""
        if ledger.poolMode == .locked && isCrossingToggleActive {
            ledger.poolMode = .pooledOpen
        }
        ledger.lastOutboundCrossUnifiedTsUs = unifiedTsUs ?? 0
        lastOutboundCrossLocalMs = nowMs > 0 ? nowMs : 0
        ledger.preParkCursorPoint = localAnchorCenter

        isCrossingArmedOnRemote = isLocalCrossingChannelOpen || context.isCalibrationFreeCrossActive
        lastKnownPeerIsHomogeneousOs = context.isHomogeneousOsPeer
        remoteSessionWatchdogArmed = false
        watchdogGraceUntilMs = 0
        recentLocalFocusGuardUntilMs = 0
        entryBounceGuard = nil
        resetLocalDragSeamHysteresis()
        calibrationEdgeDamping.reset()
        prevCursorPoint = nil
        lastKeepaliveSentMs = nowMs
        tripleEscape.reset()

        let effectiveSwap = context.effectiveSwapCmdCtrl
        let enterPayload = KvmCrossEnterPayload(
            sessionId: sessionId,
            fromHostId: context.localHostId,
            targetDisplayKey: targetDisplayKey,
            entryX: Double(entryPoint.x),
            entryY: Double(entryPoint.y),
            swapCmdCtrl: effectiveSwap,
            tsMs: nowMs,
            unifiedTsUs: unifiedTsUs,
            leaseOwnerHostId: leaseOwnerHostId,
            heldButtonsMask: heldButtonsMask,
            prevSessionId: prevSid != 0 ? prevSid : nil
        )
        let initialKeepalive = makeBatch(
            sessionId: sessionId,
            events: [],
            keepalive: true,
            swapCmdCtrl: effectiveSwap,
            extraArmed: context.isCalibrationFreeCrossActive
        )
        var fx: [SoftKvmEffect] = [
            .updateOverlay(.hidden),
            .captureLocalInput(anchorCenter: localAnchorCenter),
        ]
        if !swept.keys.isEmpty || !sweepButtons.isEmpty {
            fx.append(.executeLocalKeyUpSweep(keys: swept.keys, buttons: sweepButtons))
        }
        fx.append(.sendCrossEnter(enterPayload))
        fx.append(.sendInputBatch(initialKeepalive))
        return fx
    }

    /// 对入站落点按匹配边缝执行安全内缩钳位：
    /// - 非校准常态：`edgeEntryInsetPt = 6.0`（兼容旧版 2.0pt 对端，保留合法深区落点）；
    /// - 校准期：`calibrationEntryInset`（`40 DIP * effectiveScale`，上限对应轴跨度 `25%`）防 4K 屏边缘回弹乒乓。
    private static func clampInboundPointAndMatchSeam(
        _ rawPoint: CGPoint,
        targetDisplayKey: String,
        context: SoftKvmContext,
        isCalibrationMode: Bool = false
    ) -> (point: CGPoint, matchedSeam: SoftKvmResolvedSeam?) {
        let seams = Self.resolveActiveSeams(context: context)
        guard !seams.isEmpty else {
            return (rawPoint, nil)
        }
        var candidates = seams.filter { $0.localDisplay.displayKey == targetDisplayKey }
        if candidates.isEmpty && seams.count == 1 {
            candidates = seams
        }
        guard !candidates.isEmpty else {
            return (rawPoint, nil)
        }

        let matched = candidates.min { lhs, rhs in
            let dl = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: rawPoint,
                display: lhs.localDisplay,
                edge: lhs.localEdge
            )
            let dr = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: rawPoint,
                display: rhs.localDisplay,
                edge: rhs.localEdge
            )
            return dl < dr
        } ?? candidates[0]

        let disp = matched.localDisplay
        let minX = disp.boundsX
        let maxX = disp.boundsX + max(disp.boundsW - 1.0, 0.0)
        let minY = disp.boundsY
        let maxY = disp.boundsY + max(disp.boundsH - 1.0, 0.0)
        let inset = isCalibrationMode
            ? SoftKvmResolvedSeam.calibrationEntryInset(for: disp, enteringEdge: matched.localEdge)
            : SoftKvmWireConstants.edgeEntryInsetPt

        let clampedX = PeerLayoutEngine.clamp(Double(rawPoint.x), min: minX, max: maxX)
        let clampedY = PeerLayoutEngine.clamp(Double(rawPoint.y), min: minY, max: maxY)

        let finalPoint: CGPoint
        switch matched.localEdge {
        case .left:
            finalPoint = CGPoint(
                x: PeerLayoutEngine.clamp(max(clampedX, minX + inset), min: minX, max: maxX),
                y: clampedY
            )
        case .right:
            finalPoint = CGPoint(
                x: PeerLayoutEngine.clamp(min(clampedX, disp.boundsX + disp.boundsW - inset), min: minX, max: maxX),
                y: clampedY
            )
        case .top:
            finalPoint = CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(max(clampedY, minY + inset), min: minY, max: maxY)
            )
        case .bottom:
            finalPoint = CGPoint(
                x: clampedX,
                y: PeerLayoutEngine.clamp(min(clampedY, disp.boundsY + disp.boundsH - inset), min: minY, max: maxY)
            )
        }
        return (finalPoint, matched)
    }

    private func canEmitOrphanReclaim(nowMs: Int64) -> Bool {
        guard let lastEnd = lastOutboundSessionEndMs else { return true }
        return (nowMs - lastEnd) >= SoftKvmWireConstants.orphanReclaimGraceMs
    }

    private func makeBatch(
        sessionId: UInt32,
        events: [KvmInputEvent],
        keepalive: Bool,
        swapCmdCtrl: Bool,
        extraArmed: Bool = false,
        timingTrailer: KvmInputTimingTrailer? = nil,
        motionLeaseClaim: Bool = false,
        senderClockSynced: Bool = false
    ) -> KvmInputBatch {
        var flags: KvmBatchFlags = []
        if keepalive { flags.insert(.keepalive) }
        if swapCmdCtrl { flags.insert(.swapCmdCtrl) }
        if isLocalCrossingChannelOpen || extraArmed {
            flags.insert(.crossingArmedOnRemote)
        }
        if timingTrailer != nil {
            flags.insert(.hasTimingTrailer)
        }
        if motionLeaseClaim {
            flags.insert(.motionLeaseClaim)
        }
        if senderClockSynced {
            flags.insert(.senderClockSynced)
        }
        return KvmInputBatch(sessionId: sessionId, flags: flags, events: events, timingTrailer: timingTrailer)
    }
}

/// 滚轮事件在对称 PooledLocalFocus 下的 MotionLease 纵深防御分类策略：
/// 1. 真实物理 Mac 触控板/妙控鼠/USB·蓝牙鼠进入 `.cghidEventTap` 时内核 IOHID 的 `eventSourceUnixProcessID` 恒为 0，
///    在进入用户态滚轮工具（如挂在 `.cgAnnotatedSessionEventTap` 的 Mos 4.4.1）之前即完成完整 MotionLease 与惯性仲裁；
/// 2. 凡 `sourceUnixPid != 0` 均为用户态平滑/增强工具（Mos/LinearMouse/SmoothScroll 等）重投回 `.cghidEventTap` 的帧
///    （含 `mayBegin(0x80)`/`ended` 零增量帧、`scrollPhase=1/2/4/8`、`momentumPhase=3` 及数秒长滑行帧），
///    必须无副作用放行、绝不记本地物理输入、绝不抢对端租约、绝不触发自杀环。
public enum SoftKvmScrollWheelLeasePolicy {
    /// 保留的历史常量（兼容参考；当前策略对所有 `sourceUnixPid != 0` 用户态重投帧无窗长限制直接无副作用放行）
    public static let remoteWheelSyntheticEchoWindowUs: Int64 = 450_000

    public enum LocalFocusWheelDisposition: Equatable, Sendable {
        /// 真实物理滚轮/触控板手势（`sourceUnixPid == 0`）：正常参与 MotionLease 竞争/获锁与本地活跃记账
        case evaluateAsPhysicalAction
        /// 真实硬件零增量帧（`sourceUnixPid == 0 && !hasNonZeroDelta`）：非物理动作，对端持锁期吞掉，否则按常规空帧处理
        case zeroDeltaNonAction
        /// 真实硬件触控板/Magic Mouse 脱手惯性滑行帧（`sourceUnixPid == 0 && momentumPhase != 0 && scrollPhase == 0`）：
        /// 对端持锁或对端解耦期直接吞掉；本机直控期直接放行且不调用 tryAcquireOrContinue 续期，不误抢对端锁
        case inertialMomentumCoasting
        /// 用户态平滑/增强工具重投滚轮帧（`sourceUnixPid != 0`，不论相位、是否零增量或滑行时长）：
        /// 直接无副作用放行（不记本地输入、不抢锁、不重绑本地光标）
        case passthroughSyntheticEchoWithoutLease
    }

    public static func classifyInPooledLocalFocus(
        hasNonZeroDelta: Bool,
        sourceUnixPid: Int64,
        scrollPhase: Int64,
        momentumPhase: Int64,
        nowMonoUs: Int64,
        lastRemoteWheelInjectMonoUs: Int64
    ) -> LocalFocusWheelDisposition {
        if sourceUnixPid != 0 {
            return .passthroughSyntheticEchoWithoutLease
        }
        guard hasNonZeroDelta else { return .zeroDeltaNonAction }
        if momentumPhase != 0 && scrollPhase == 0 {
            return .inertialMomentumCoasting
        }
        return .evaluateAsPhysicalAction
    }
}
