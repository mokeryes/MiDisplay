import Foundation

// MARK: - 1. UnifiedEventPrecedence（ε 误差窗内异构 Mac 优先 / 同构小 hostId 优先严格全序比较器，SYMMETRIC_KVM_SPEC §2.3, §7.1.1）

/// 统一时间轴事件先后裁决与三元组严格全序化约工具。
public enum UnifiedEventPrecedence {
    /// 判定 `event` 所在主机在双机配对集合中是否为高优先决胜端：
    /// - 异构配对（`macos` ↔ `windows`）：固定 `macos` 为高优先端；
    /// - 同构配对（`macos` ↔ `macos` 或 `windows` ↔ `windows`）：归一化小写 `hostId` 字典序较小端为高优先端。
    public static func isHighPriorityHost(
        localOrEventOs: String,
        otherOs: String,
        eventHostId: String,
        otherHostId: String
    ) -> Bool {
        let osA = PeerWireConstants.normalizeOsTag(localOrEventOs) ?? localOrEventOs.lowercased()
        let osB = PeerWireConstants.normalizeOsTag(otherOs) ?? otherOs.lowercased()
        if osA != osB {
            if osA == "macos" { return true }
            if osB == "macos" { return false }
        }
        let idA = eventHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let idB = otherHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return idA < idB
    }

    /// 成对事件先后比较公理（Pairwise Event Precedence Axiom）：
    /// - 同源（`hostIdA == hostIdB` 忽略大小写）：严格按 `seqA` vs `seqB` 保单机因果序（不套用跨机误差窗 `ε`）；
    /// - 跨源：`|tsA - tsB| > ε` 按时间戳较小者在前；`|tsA - tsB| <= ε` 异构 `macos` 优先，同构小写 `hostId` 较小者优先。
    public static func compare(
        tsA: Int64, osA: String, hostIdA: String, seqA: UInt32,
        tsB: Int64, osB: String, hostIdB: String, seqB: UInt32,
        epsilonUs: Int64
    ) -> ComparisonResult {
        let idA = hostIdA.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let idB = hostIdB.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()

        if idA == idB {
            if seqA < seqB { return .orderedAscending }
            if seqA > seqB { return .orderedDescending }
            if tsA < tsB { return .orderedAscending }
            if tsA > tsB { return .orderedDescending }
            return .orderedSame
        }

        let eps = UInt64(max(0, epsilonUs))
        let absDiff: UInt64 = (tsA >= tsB)
            ? UInt64(bitPattern: tsA &- tsB)
            : UInt64(bitPattern: tsB &- tsA)

        if absDiff > eps {
            return tsA < tsB ? .orderedAscending : .orderedDescending
        }

        let aWins = isHighPriorityHost(
            localOrEventOs: osA,
            otherOs: osB,
            eventHostId: idA,
            otherHostId: idB
        )
        return aWins ? .orderedAscending : .orderedDescending
    }

    /// 优先偏移排序三元组 `K(e) = (effectiveTsUs, prioRank, seq)`（SYMMETRIC_KVM_SPEC §2.3.2）。
    ///
    /// - 高优先端（`isPriorityHost == true`）：`(unifiedTsUs - ε, 0, sourceSeq)`；
    /// - 次优先端（`isPriorityHost == false`）：`(unifiedTsUs, 1, sourceSeq)`。
    /// 在双机配对与同源单调时间戳钳位前提下，按字典序排序与 `compare(...)` 100% 逻辑等价且满足严格全序。
    @inline(__always)
    public static func sortKey(
        unifiedTsUs: Int64,
        isPriorityHost: Bool,
        sourceSeq: UInt32,
        epsilonUs: Int64
    ) -> (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32) {
        let eps = max(0, epsilonUs)
        if isPriorityHost {
            return (effectiveTsUs: unifiedTsUs &- eps, prioRank: 0, seq: sourceSeq)
        }
        return (effectiveTsUs: unifiedTsUs, prioRank: 1, seq: sourceSeq)
    }

    @inline(__always)
    public static func isSortKeyLess(
        _ lhs: (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32),
        _ rhs: (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32)
    ) -> Bool {
        if lhs.effectiveTsUs != rhs.effectiveTsUs {
            return lhs.effectiveTsUs < rhs.effectiveTsUs
        }
        if lhs.prioRank != rhs.prioRank {
            return lhs.prioRank < rhs.prioRank
        }
        return lhs.seq < rhs.seq
    }
}

// MARK: - 2. MotionLeaseArbiter（双鼠标 0ms 乐观获锁 + 150ms / 拖拽期 100% 互斥仲裁器，SYMMETRIC_KVM_SPEC §3.1, §7.1.1）

public enum MotionLeaseDecision: Sendable, Equatable {
    /// 候选鼠获得新租约或续期现有租约，允许执行本帧动作。
    /// 若在飞行 RTT 抢占窗内抢占了另一只乐观持锁鼠，`preemptedHostId` 与 `buttonsToReleaseForPreempted` 指示需清理的乐观按键。
    case granted(
        isNewLease: Bool,
        preemptedHostId: String?,
        buttonsToReleaseForPreempted: UInt8
    )
    /// 非持锁鼠处于运动/拖拽互斥期内或抢占竞败，必须在底层钩子 100% 吞掉忽略。
    case swallowIgnore(
        currentHolderHostId: String,
        shouldNotifyHolderSync: Bool
    )

    public var isGranted: Bool {
        if case .granted = self { return true }
        return false
    }

    public var isSwallowed: Bool {
        if case .swallowIgnore = self { return true }
        return false
    }

    public var preemptedHostId: String? {
        if case .granted(_, let hostId, _) = self { return hostId }
        return nil
    }

    public var buttonsToReleaseForPreempted: UInt8 {
        if case .granted(_, _, let mask) = self { return mask }
        return 0
    }
}

/// 双鼠标 `MotionLease` 乐观仲裁器。
public struct MotionLeaseArbiter: Sendable, Equatable {
    public static let idleTimeoutUs: Int64 = 150_000
    public static let minRaceWindowUs: Int64 = 6_000
    public static let maxRaceWindowUs: Int64 = 60_000

    public static func raceWindowUs(minRttUs: Int64) -> Int64 {
        min(max(minRttUs + 4_000, minRaceWindowUs), maxRaceWindowUs)
    }

    public private(set) var holderHostId: String = ""
    public private(set) var holderOs: String = ""
    public private(set) var leaseStartUnifiedTsUs: Int64 = 0
    public private(set) var leaseAcquiredMonoUs: Int64 = 0
    public private(set) var lastActivityMonoUs: Int64 = 0
    public private(set) var holderButtonsMask: UInt8 = 0

    public init() {}

    /// 查询 `nowMonoUs` 时刻是否仍存在有效持锁鼠标；
    /// 当 `holderButtonsMask != 0`（拖拽/按住鼠标键期间）租约永不过期。
    public func activeHolder(atMonoUs nowMonoUs: Int64) -> String? {
        guard !holderHostId.isEmpty else { return nil }
        if holderButtonsMask != 0 {
            return holderHostId
        }
        if nowMonoUs >= lastActivityMonoUs && (nowMonoUs - lastActivityMonoUs) >= Self.idleTimeoutUs {
            return nil
        }
        return holderHostId
    }

    /// 便捷判断：当前租约是否正由对端鼠标持有。
    public func isHeldByPeer(_ peerHostId: String, atMonoUs nowMonoUs: Int64) -> Bool {
        guard let active = activeHolder(atMonoUs: nowMonoUs) else { return false }
        return active.lowercased() == peerHostId.lowercased()
    }

    /// 尝试获取、续期或抢占双鼠 `MotionLease`。
    ///
    /// 遵循 SYMMETRIC_KVM_SPEC §3.1.2 四条铁律：
    /// 1. 静止/到期态（`activeHolder == nil`）下有效物理动作 `0 ms` 乐观获锁；
    /// 2. 飞行 RTT 竞争窗内（`nowMonoUs - leaseAcquiredMonoUs <= raceWindowUs`）由 `UnifiedEventPrecedence` 决胜，胜方立即抢占并输出败方需释放的乐观按键掩码；
    /// 3. 活跃期（`< 150 ms` 或 `holderButtonsMask != 0`）另一只鼠标 100% 返回 `.swallowIgnore`；
    /// 4. 持锁鼠自身任意动作（含松开最后鼠标键）均刷新 `lastActivityMonoUs`，确保松键后完整进入 150 ms 冷静窗。
    public mutating func tryAcquireOrContinue(
        candidateHostId: String,
        candidateOs: String,
        otherHostId: String,
        otherOs: String,
        eventUnifiedTsUs: Int64,
        nowMonoUs: Int64,
        buttonsMaskAfter: UInt8,
        isPhysicalAction: Bool,
        epsilonUs: Int64,
        raceWindowUs: Int64
    ) -> MotionLeaseDecision {
        let currentActive = activeHolder(atMonoUs: nowMonoUs)

        // 1. 租约空闲或已自然到期：有效物理动作 0ms 乐观获锁
        guard let active = currentActive else {
            guard isPhysicalAction else {
                holderHostId = ""
                holderOs = ""
                holderButtonsMask = 0
                return .swallowIgnore(currentHolderHostId: "", shouldNotifyHolderSync: false)
            }
            holderHostId = candidateHostId
            holderOs = PeerWireConstants.normalizeOsTag(candidateOs) ?? candidateOs.lowercased()
            leaseStartUnifiedTsUs = eventUnifiedTsUs
            leaseAcquiredMonoUs = nowMonoUs
            lastActivityMonoUs = nowMonoUs
            holderButtonsMask = buttonsMaskAfter
            return .granted(isNewLease: true, preemptedHostId: nil, buttonsToReleaseForPreempted: 0)
        }

        // 2. 候选鼠正是当前持锁者：续期并更新按键掩码
        if active.lowercased() == candidateHostId.lowercased() {
            holderButtonsMask = buttonsMaskAfter
            lastActivityMonoUs = nowMonoUs
            return .granted(isNewLease: false, preemptedHostId: nil, buttonsToReleaseForPreempted: 0)
        }

        // 3. 另一只非持锁鼠标到来
        guard isPhysicalAction else {
            return .swallowIgnore(currentHolderHostId: active, shouldNotifyHolderSync: false)
        }

        // 检查是否落在飞行 RTT 抢占竞争窗口内
        let sinceAcquire = nowMonoUs - leaseAcquiredMonoUs
        let inRaceWindow = sinceAcquire >= 0 && sinceAcquire <= max(0, raceWindowUs)
        if inRaceWindow {
            let effectiveHolderOs = holderOs.isEmpty ? otherOs : holderOs
            let cmp = UnifiedEventPrecedence.compare(
                tsA: eventUnifiedTsUs, osA: candidateOs, hostIdA: candidateHostId, seqA: 0,
                tsB: leaseStartUnifiedTsUs, osB: effectiveHolderOs, hostIdB: active, seqB: 0,
                epsilonUs: epsilonUs
            )
            if cmp == .orderedAscending {
                let preemptedHost = active
                let preemptedButtons = holderButtonsMask
                holderHostId = candidateHostId
                holderOs = PeerWireConstants.normalizeOsTag(candidateOs) ?? candidateOs.lowercased()
                leaseStartUnifiedTsUs = eventUnifiedTsUs
                leaseAcquiredMonoUs = nowMonoUs
                lastActivityMonoUs = nowMonoUs
                holderButtonsMask = buttonsMaskAfter
                return .granted(
                    isNewLease: true,
                    preemptedHostId: preemptedHost,
                    buttonsToReleaseForPreempted: preemptedButtons
                )
            }
            // 候选鼠竞败：通知持锁方同步租约归属令其源头停发
            return .swallowIgnore(currentHolderHostId: active, shouldNotifyHolderSync: true)
        }

        // 4. 正常运动/拖拽互斥期：100% 吞掉忽略
        return .swallowIgnore(currentHolderHostId: active, shouldNotifyHolderSync: false)
    }

    /// 跨屏越界显式继承租约（由 `0x30 KvmCrossEnter` 携带的 `leaseOwnerHostId` 与 `heldButtonsMask` 调用，确保跨缝不断流）。
    public mutating func inheritLease(
        holderHostId: String,
        holderOs: String = "",
        leaseStartUnifiedTsUs: Int64,
        nowMonoUs: Int64,
        heldButtonsMask: UInt8
    ) {
        guard !holderHostId.isEmpty else { return }
        self.holderHostId = holderHostId
        self.holderOs = PeerWireConstants.normalizeOsTag(holderOs) ?? holderOs.lowercased()
        self.leaseStartUnifiedTsUs = leaseStartUnifiedTsUs
        self.leaseAcquiredMonoUs = nowMonoUs
        self.lastActivityMonoUs = nowMonoUs
        self.holderButtonsMask = heldButtonsMask
    }

    /// 接收对端 `0x34 motion_lease_sync` 时的镜像对账（空闲采纳或飞行 RTT 窗内按 `UnifiedEventPrecedence` 决胜）。
    public mutating func applyRemoteLeaseSync(
        leaseOwnerHostId: String,
        leaseOwnerOs: String,
        leaseStartUnifiedTsUs: Int64,
        localHostId: String,
        localOs: String,
        nowMonoUs: Int64,
        epsilonUs: Int64,
        raceWindowUs: Int64
    ) -> (accepted: Bool, buttonsToReleaseForLocal: UInt8) {
        guard !leaseOwnerHostId.isEmpty else {
            return (false, 0)
        }
        let decision = tryAcquireOrContinue(
            candidateHostId: leaseOwnerHostId,
            candidateOs: leaseOwnerOs,
            otherHostId: localHostId,
            otherOs: localOs,
            eventUnifiedTsUs: leaseStartUnifiedTsUs,
            nowMonoUs: nowMonoUs,
            buttonsMaskAfter: 0,
            isPhysicalAction: true,
            epsilonUs: epsilonUs,
            raceWindowUs: raceWindowUs
        )
        switch decision {
        case .granted(_, let preemptedHost, let buttonsToRelease):
            let releaseLocal = (preemptedHost?.lowercased() == localHostId.lowercased()) ? buttonsToRelease : 0
            return (true, releaseLocal)
        case .swallowIgnore:
            return (false, 0)
        }
    }

    public mutating func reset() {
        holderHostId = ""
        holderOs = ""
        leaseStartUnifiedTsUs = 0
        leaseAcquiredMonoUs = 0
        lastActivityMonoUs = 0
        holderButtonsMask = 0
    }
}

// MARK: - 3. PerSourceKeyTracker（双源 256-bit 按键位图 + 修饰键 OR-Gate 并集 + 分源/全量 Sweep，SYMMETRIC_KVM_SPEC §4.4）

/// 零堆分配 256-bit USB HID Usage 位图（32 Bytes 内联存储）。
public struct HidBitSet256: Sendable, Equatable {
    private var w0: UInt64 = 0
    private var w1: UInt64 = 0
    private var w2: UInt64 = 0
    private var w3: UInt64 = 0

    public init() {}

    public var isEmpty: Bool {
        (w0 | w1 | w2 | w3) == 0
    }

    public mutating func set(_ bit: UInt8) {
        let shift = UInt64(bit & 63)
        let mask: UInt64 = 1 &<< shift
        switch bit >> 6 {
        case 0: w0 |= mask
        case 1: w1 |= mask
        case 2: w2 |= mask
        default: w3 |= mask
        }
    }

    public mutating func clear(_ bit: UInt8) {
        let shift = UInt64(bit & 63)
        let mask: UInt64 = ~(1 &<< shift)
        switch bit >> 6 {
        case 0: w0 &= mask
        case 1: w1 &= mask
        case 2: w2 &= mask
        default: w3 &= mask
        }
    }

    public func test(_ bit: UInt8) -> Bool {
        let shift = UInt64(bit & 63)
        let mask: UInt64 = 1 &<< shift
        switch bit >> 6 {
        case 0: return (w0 & mask) != 0
        case 1: return (w1 & mask) != 0
        case 2: return (w2 & mask) != 0
        default: return (w3 & mask) != 0
        }
    }

    public func union(_ other: HidBitSet256) -> HidBitSet256 {
        var out = HidBitSet256()
        out.w0 = w0 | other.w0
        out.w1 = w1 | other.w1
        out.w2 = w2 | other.w2
        out.w3 = w3 | other.w3
        return out
    }

    public func subtracting(_ other: HidBitSet256) -> HidBitSet256 {
        var out = HidBitSet256()
        out.w0 = w0 & ~other.w0
        out.w1 = w1 & ~other.w1
        out.w2 = w2 & ~other.w2
        out.w3 = w3 & ~other.w3
        return out
    }

    public mutating func clearAll() {
        w0 = 0
        w1 = 0
        w2 = 0
        w3 = 0
    }

    /// 按升序导出全部置位 USB HID Usage（天然先普通键 `0x04..0xDF`、后修饰键 `0xE0..0xE7`）。
    public func setBits() -> [UInt16] {
        guard !isEmpty else { return [] }
        var result: [UInt16] = []
        let words: (UInt64, UInt64, UInt64, UInt64) = (w0, w1, w2, w3)
        func drain(_ word: UInt64, base: UInt16) {
            var remaining = word
            while remaining != 0 {
                let tz = UInt16(remaining.trailingZeroBitCount)
                result.append(base + tz)
                remaining &= remaining &- 1
            }
        }
        drain(words.0, base: 0)
        drain(words.1, base: 64)
        drain(words.2, base: 128)
        drain(words.3, base: 192)
        return result
    }
}

/// 双键盘独立按键状态机与修饰键 OR-Gate 逻辑并集追踪器（总计 `3 × 32B = 96 Bytes` 内联零堆碎片）。
public struct PerSourceKeyTracker: Sendable, Equatable {
    public enum KeySource: UInt8, Sendable, Equatable, Hashable {
        case local = 0
        case remote = 1
    }

    public struct KeyTransition: Sendable, Equatable {
        /// 是否应向 OS 注入本条边沿事件（修饰键已被另一盘按住或松开时仍被另一盘按住时为 `false`）
        public let shouldEmitOsEvent: Bool
        /// 若 `shouldEmitOsEvent == true`，发往 OS 的按下/抬起方向
        public let emitIsDown: Bool
        /// 本次更新后双源修饰键并集（`heldModifiers(local) ∪ heldModifiers(remote)`）
        public let unionModifiers: Set<UInt16>
    }

    public private(set) var heldLocal = HidBitSet256()
    public private(set) var heldRemote = HidBitSet256()
    public private(set) var injectedOsState = HidBitSet256()

    public init() {}

    /// 记录指定源的按键按下/松开，执行修饰键 OR-Gate 引用计数并返回 OS 边沿发射指令与当前修饰键并集。
    public mutating func onKey(
        source: KeySource,
        hidUsage: UInt16,
        isDown: Bool
    ) -> KeyTransition {
        guard hidUsage <= 0xFF else {
            return KeyTransition(
                shouldEmitOsEvent: true,
                emitIsDown: isDown,
                unionModifiers: unionHeldModifiers()
            )
        }
        let bit = UInt8(hidUsage)
        let isModifier = HidKeyMap.isModifier(hidUsage)
        var shouldEmit = false

        if isDown {
            switch source {
            case .local: heldLocal.set(bit)
            case .remote: heldRemote.set(bit)
            }
            if isModifier {
                if !injectedOsState.test(bit) {
                    injectedOsState.set(bit)
                    shouldEmit = true
                }
            } else {
                // 普通键重叠敲击：允许盘 B 触发新的 KeyDown，由最后一个源松开时发送配对 KeyUp
                injectedOsState.set(bit)
                shouldEmit = true
            }
        } else {
            switch source {
            case .local: heldLocal.clear(bit)
            case .remote: heldRemote.clear(bit)
            }
            if !heldLocal.test(bit) && !heldRemote.test(bit) {
                if injectedOsState.test(bit) {
                    injectedOsState.clear(bit)
                    shouldEmit = true
                }
            }
        }

        return KeyTransition(
            shouldEmitOsEvent: shouldEmit,
            emitIsDown: isDown,
            unionModifiers: unionHeldModifiers()
        )
    }

    public func isHeld(_ hidUsage: UInt16, source: KeySource) -> Bool {
        guard hidUsage <= 0xFF else { return false }
        let bit = UInt8(hidUsage)
        switch source {
        case .local: return heldLocal.test(bit)
        case .remote: return heldRemote.test(bit)
        }
    }

    public func isInjectedInOs(_ hidUsage: UInt16) -> Bool {
        guard hidUsage <= 0xFF else { return false }
        return injectedOsState.test(UInt8(hidUsage))
    }

    public var hasAnyHeldKeys: Bool {
        !heldLocal.isEmpty || !heldRemote.isEmpty || !injectedOsState.isEmpty
    }

    /// 导出指定源当前按住的修饰键集合（`0xE0..0xE7`）。
    public func heldModifiers(for source: KeySource) -> Set<UInt16> {
        let bits = (source == .local) ? heldLocal : heldRemote
        var out = Set<UInt16>()
        for usage in UInt16(0xE0)...UInt16(0xE7) {
            if bits.test(UInt8(usage)) {
                out.insert(usage)
            }
        }
        return out
    }

    /// 导出双源修饰键并集 `heldModifiers(.local) ∪ heldModifiers(.remote)`（供 `HidKeyMap.synthesizeEventFlags` 合成）。
    public func unionHeldModifiers() -> Set<UInt16> {
        let combined = heldLocal.union(heldRemote)
        var out = Set<UInt16>()
        for usage in UInt16(0xE0)...UInt16(0xE7) {
            if combined.test(UInt8(usage)) {
                out.insert(usage)
            }
        }
        return out
    }

    /// 分源清理远端键（用于收到 `0x33 KvmKeyUpSweep` 或网络闪断）：
    /// 仅清零 `heldRemote`，并仅对 `heldRemote \ heldLocal` 中未在本机物理按住的键生成 `KeyUp` 列表。
    public mutating func sweepRemoteOnly() -> [UInt16] {
        let toRelease = heldRemote.subtracting(heldLocal)
        heldRemote.clearAll()
        injectedOsState = injectedOsState.subtracting(toRelease)
        return toRelease.setBits()
    }

    /// 分源清理本机键：仅清零 `heldLocal`，并对 `heldLocal \ heldRemote` 生成 `KeyUp` 列表。
    public mutating func sweepLocalOnly() -> [UInt16] {
        let toRelease = heldLocal.subtracting(heldRemote)
        heldLocal.clearAll()
        injectedOsState = injectedOsState.subtracting(toRelease)
        return toRelease.setBits()
    }

    /// 全量清理（跨屏移交、Toggle OFF、`3×Esc`）：
    /// 对 `injectedOsState ∪ heldLocal ∪ heldRemote` 生成全量 `KeyUp` 列表并清零全部位图。
    public mutating func sweepAll() -> [UInt16] {
        let toRelease = injectedOsState.union(heldLocal).union(heldRemote)
        heldLocal.clearAll()
        heldRemote.clearAll()
        injectedOsState.clearAll()
        return toRelease.setBits()
    }
}

// MARK: - 4. UnifiedKeyMergeQueue（双键盘 500ms 共现检测 + Δ_hold 微滑窗严格全序定序队列，SYMMETRIC_KVM_SPEC §4.2）

/// 双键盘微滑窗时间戳定序队列。
public struct UnifiedKeyMergeQueue: Sendable, Equatable {
    public static let coActiveWindowUs: Int64 = 500_000
    public static let minHoldWindowUs: Int64 = 2_000
    public static let maxHoldWindowUs: Int64 = 8_000
    public static let holdSafetyMarginUs: Int64 = 1_500
    public static let maxQueueDepth: Int = 64

    public struct Entry: Sendable, Equatable {
        public let source: PerSourceKeyTracker.KeySource
        public let hidUsage: UInt16
        public let isDown: Bool
        public let isRepeat: Bool
        public let unifiedTsUs: Int64
        public let sourceSeq: UInt32
        public let isPriorityHost: Bool
        public let enqueueMonoUs: Int64
        public let effectiveTsUs: Int64
        public let prioRank: UInt8

        public var sortKey: (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32) {
            (effectiveTsUs, prioRank, sourceSeq)
        }
    }

    public enum EnqueueResult: Sendable, Equatable {
        /// 单盘 0ms 快径直通（队列为空且对立盘距上次到达已超过 500ms）
        case directPassthrough(Entry)
        /// 双盘共现定序态：已入队并即时冲刷出 0..N 条已就绪（到期/对立源水位超越/64 容量阀）事件
        case buffered(readyToEmit: [Entry])
    }

    private struct WatermarkKey: Sendable, Equatable {
        let effectiveTsUs: Int64
        let prioRank: UInt8
        let seq: UInt32

        var tuple: (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32) {
            (effectiveTsUs, prioRank, seq)
        }
    }

    private var entries: [Entry] = []
    public private(set) var lastArrivalMonoUsLocal: Int64?
    public private(set) var lastArrivalMonoUsRemote: Int64?
    private var lastUnifiedTsLocal: Int64?
    private var lastUnifiedTsRemote: Int64?
    private var latestWatermarkLocal: WatermarkKey?
    private var latestWatermarkRemote: WatermarkKey?

    public init() {
        entries.reserveCapacity(Self.maxQueueDepth)
    }

    public var count: Int { entries.count }
    public var isEmpty: Bool { entries.isEmpty }
    public var pendingEntries: [Entry] { entries }

    /// 计算动态微滑窗驻留时长 `Δ_hold = clamp(floor(minRttUs / 2) + 1500, 2000, 8000) μs`。
    public static func holdWindowUs(minRttUs: Int64) -> Int64 {
        let half = max(0, minRttUs) >> 1
        let raw = half + holdSafetyMarginUs
        return min(max(raw, minHoldWindowUs), maxHoldWindowUs)
    }

    /// 判定在 `nowMonoUs` 时刻双盘是否处于 500 ms 共现期。
    public func isCoActive(atMonoUs nowMonoUs: Int64) -> Bool {
        guard let localTs = lastArrivalMonoUsLocal,
              let remoteTs = lastArrivalMonoUsRemote else {
            return false
        }
        return (nowMonoUs - localTs) <= Self.coActiveWindowUs
            && (nowMonoUs - remoteTs) <= Self.coActiveWindowUs
    }

    /// 判定对指定源在 `nowMonoUs` 时刻是否满足单盘 0ms 快径直通条件（队列为空且对立盘 `> 500 ms` 未活跃）。
    public func isSingleSourceFastPath(
        for source: PerSourceKeyTracker.KeySource,
        atMonoUs nowMonoUs: Int64
    ) -> Bool {
        guard entries.isEmpty else { return false }
        let oppositeLast = (source == .local) ? lastArrivalMonoUsRemote : lastArrivalMonoUsLocal
        guard let oppositeLast else { return true }
        return (nowMonoUs - oppositeLast) > Self.coActiveWindowUs
    }

    /// 供高精度 1ms 定时器调度：返回队首事件的到期单调微秒时刻。
    public func nextDeadlineMonoUs(minRttUs: Int64) -> Int64? {
        guard let head = entries.first else { return nil }
        return head.enqueueMonoUs + Self.holdWindowUs(minRttUs: minRttUs)
    }

    /// 仅记录某源的到达活跃时间与水位（例如单盘本机原生放行时更新活跃窗口，不入队也不二次注入）。
    public mutating func noteDirectActivity(
        source: PerSourceKeyTracker.KeySource,
        unifiedTsUs: Int64,
        sourceSeq: UInt32,
        isPriorityHost: Bool,
        nowMonoUs: Int64,
        epsilonUs: Int64
    ) {
        let clampedTs = clampMonotonicTimestamp(unifiedTsUs, for: source)
        let key = UnifiedEventPrecedence.sortKey(
            unifiedTsUs: clampedTs,
            isPriorityHost: isPriorityHost,
            sourceSeq: sourceSeq,
            epsilonUs: epsilonUs
        )
        let wm = WatermarkKey(effectiveTsUs: key.effectiveTsUs, prioRank: key.prioRank, seq: key.seq)
        switch source {
        case .local:
            lastArrivalMonoUsLocal = nowMonoUs
            latestWatermarkLocal = wm
        case .remote:
            lastArrivalMonoUsRemote = nowMonoUs
            latestWatermarkRemote = wm
        }
    }

    /// 推入一条本机或远端按键事件：
    /// - 满足单盘快径时 `0 ms` 返回 `.directPassthrough(entry)`；
    /// - 否则按三元组严格全序入队，并立即执行 `drainReady`（到期 / 对立源水位超越 / 64 容量阀）。
    public mutating func enqueue(
        source: PerSourceKeyTracker.KeySource,
        hidUsage: UInt16,
        isDown: Bool,
        isRepeat: Bool = false,
        unifiedTsUs: Int64,
        sourceSeq: UInt32,
        isPriorityHost: Bool,
        nowMonoUs: Int64,
        epsilonUs: Int64,
        minRttUs: Int64
    ) -> EnqueueResult {
        let clampedTs = clampMonotonicTimestamp(unifiedTsUs, for: source)
        let key = UnifiedEventPrecedence.sortKey(
            unifiedTsUs: clampedTs,
            isPriorityHost: isPriorityHost,
            sourceSeq: sourceSeq,
            epsilonUs: epsilonUs
        )
        let wm = WatermarkKey(effectiveTsUs: key.effectiveTsUs, prioRank: key.prioRank, seq: key.seq)

        let oppositeLast = (source == .local) ? lastArrivalMonoUsRemote : lastArrivalMonoUsLocal
        let oppositeRecentlyActive: Bool = {
            guard let oppositeLast else { return false }
            return (nowMonoUs - oppositeLast) <= Self.coActiveWindowUs
        }()

        switch source {
        case .local:
            lastArrivalMonoUsLocal = nowMonoUs
            latestWatermarkLocal = wm
        case .remote:
            lastArrivalMonoUsRemote = nowMonoUs
            latestWatermarkRemote = wm
        }

        let entry = Entry(
            source: source,
            hidUsage: hidUsage,
            isDown: isDown,
            isRepeat: isRepeat,
            unifiedTsUs: clampedTs,
            sourceSeq: sourceSeq,
            isPriorityHost: isPriorityHost,
            enqueueMonoUs: nowMonoUs,
            effectiveTsUs: key.effectiveTsUs,
            prioRank: key.prioRank
        )

        // 单盘快径：队列为空且对立盘 > 500ms 未活跃 -> 0ms 直通
        if !oppositeRecentlyActive && entries.isEmpty {
            return .directPassthrough(entry)
        }

        insertSorted(entry)
        let ready = drainReady(nowMonoUs: nowMonoUs, minRttUs: minRttUs)
        return .buffered(readyToEmit: ready)
    }

    /// 冲刷所有已满足出队条件的队首事件（驻留满 `Δ_hold` / 对立源水位超越 / 队列深度超 64）。
    public mutating func drainReady(nowMonoUs: Int64, minRttUs: Int64) -> [Entry] {
        guard !entries.isEmpty else { return [] }
        let holdUs = Self.holdWindowUs(minRttUs: minRttUs)
        var ready: [Entry] = []

        while let head = entries.first {
            let holdExpired = (nowMonoUs - head.enqueueMonoUs) >= holdUs
            let depthExceeded = entries.count > Self.maxQueueDepth

            let oppositeWatermark = (head.source == .local) ? latestWatermarkRemote : latestWatermarkLocal
            let overtakenByOpposite: Bool = {
                guard let wm = oppositeWatermark else { return false }
                return UnifiedEventPrecedence.isSortKeyLess(head.sortKey, wm.tuple)
            }()

            if holdExpired || overtakenByOpposite || depthExceeded {
                ready.append(entries.removeFirst())
            } else {
                break
            }
        }
        return ready
    }

    /// 无条件按严格全序排空全部暂存事件（用于跨屏移交前安全冲刷或关闭前清理）。
    public mutating func flushAll() -> [Entry] {
        let out = entries
        entries.removeAll(keepingCapacity: true)
        return out
    }

    public mutating func reset() {
        entries.removeAll(keepingCapacity: true)
        lastArrivalMonoUsLocal = nil
        lastArrivalMonoUsRemote = nil
        lastUnifiedTsLocal = nil
        lastUnifiedTsRemote = nil
        latestWatermarkLocal = nil
        latestWatermarkRemote = nil
    }

    // MARK: - 内部辅助

    private mutating func clampMonotonicTimestamp(
        _ tsUs: Int64,
        for source: PerSourceKeyTracker.KeySource
    ) -> Int64 {
        let largeNegativeJumpThresholdUs: Int64 = 1_000_000
        switch source {
        case .local:
            if let prev = lastUnifiedTsLocal, tsUs + largeNegativeJumpThresholdUs < prev {
                lastUnifiedTsLocal = tsUs
                latestWatermarkLocal = nil
                return tsUs
            }
            let clamped = lastUnifiedTsLocal.map { max($0, tsUs) } ?? tsUs
            lastUnifiedTsLocal = clamped
            return clamped
        case .remote:
            if let prev = lastUnifiedTsRemote, tsUs + largeNegativeJumpThresholdUs < prev {
                lastUnifiedTsRemote = tsUs
                latestWatermarkRemote = nil
                return tsUs
            }
            let clamped = lastUnifiedTsRemote.map { max($0, tsUs) } ?? tsUs
            lastUnifiedTsRemote = clamped
            return clamped
        }
    }

    private mutating func insertSorted(_ entry: Entry) {
        var lo = 0
        var hi = entries.count
        let targetKey = entry.sortKey
        while lo < hi {
            let mid = (lo + hi) >> 1
            if UnifiedEventPrecedence.isSortKeyLess(targetKey, entries[mid].sortKey) {
                hi = mid
            } else {
                lo = mid + 1
            }
        }
        entries.insert(entry, at: lo)
    }
}

// MARK: - 5. 四象限双向文件拖拽 0x2B(enter) 零角色门控路由谓词（SYMMETRIC_KVM_SPEC §6.1.1）

enum SymmetricDragInboundRoute: Equatable, Sendable {
    /// 本机物理左键正在远端拖拽并将远端文件拖回本机 -> ReverseInboundDrag
    case reverseInboundDrag
    /// 对端物理鼠标将对端文件正向跨入本机 -> ClipboardAndFileSync 正向接收
    case forwardClipboardAndFileSync
}

enum SymmetricDragRoutingPolicy {
    static let focusReturnGraceMs: Int64 = 500

    /// 基于实时本机物理左键远端拖拽挂起态与当前焦点态路由入站 `0x2B(enter)`（彻底零角色门控）。
    static func routeIncomingDragEnter(
        state: SoftKvmState,
        localPhysicalLeftDownInRemote: Bool,
        nowMs: Int64,
        lastInboundFocusReturnMs: Int64
    ) -> SymmetricDragInboundRoute {
        let isReverseDragBackToLocal: Bool
        if state.isPooledRemoteFocus && localPhysicalLeftDownInRemote {
            isReverseDragBackToLocal = true
        } else if (state.isPooledLocalFocus || state == .locked)
            && localPhysicalLeftDownInRemote
            && nowMs >= lastInboundFocusReturnMs
            && (nowMs - lastInboundFocusReturnMs) <= focusReturnGraceMs {
            isReverseDragBackToLocal = true
        } else {
            isReverseDragBackToLocal = false
        }
        return isReverseDragBackToLocal ? .reverseInboundDrag : .forwardClipboardAndFileSync
    }
}
