import CoreGraphics
import Foundation

// MARK: - Module B: Structural Active-Set Write Gate & Cross-Host Sandwich Guard

enum OsDisplayChangeGateDecision: Equatable, Sendable {
    case initialBaseline
    case activeSetChanged(added: Set<String>, removed: Set<String>)
    case suppressedWindow
    case allowStationaryOsEdit(rotationChangedKeys: Set<String>)
}

/// 稳态 OS 设置修改检测所需的显示模式签名（覆盖分辨率、HiDPI 与刷新率变化）。
struct DisplayModeSignature: Equatable, Sendable {
    let logicalWidth: Int
    let logicalHeight: Int
    let pixelWidth: Int
    let pixelHeight: Int
    let isHiDPI: Bool
    let refreshRateHz: Int?

    init(
        logicalWidth: Int,
        logicalHeight: Int,
        pixelWidth: Int,
        pixelHeight: Int,
        isHiDPI: Bool,
        refreshRateHz: Int? = nil
    ) {
        self.logicalWidth = logicalWidth
        self.logicalHeight = logicalHeight
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.isHiDPI = isHiDPI
        self.refreshRateHz = refreshRateHz.flatMap { $0 > 0 ? $0 : nil }
    }
}

struct DisplayWriteGateState: Equatable, Sendable {
    private(set) var hasInitialized: Bool
    private(set) var lastStableActiveDisplayKeys: Set<String>
    private(set) var lastStableRotations: [String: Int]
    private(set) var lastStableModeSignatures: [String: DisplayModeSignature]
    private(set) var lastModeChangedKeys: Set<String>

    init(
        hasInitialized: Bool = false,
        lastStableActiveDisplayKeys: Set<String> = [],
        lastStableRotations: [String: Int] = [:],
        lastStableModeSignatures: [String: DisplayModeSignature] = [:]
    ) {
        self.hasInitialized = hasInitialized
        self.lastStableActiveDisplayKeys = lastStableActiveDisplayKeys
        self.lastStableRotations = lastStableRotations.mapValues(PeerRememberedOrigin.normalizeRotationDegrees)
        self.lastStableModeSignatures = lastStableModeSignatures
        self.lastModeChangedKeys = []
    }

    /// 结构性写门控：
    /// - 首次基线初始化 -> `.initialBaseline`（绝不覆写权威常量）；
    /// - 只要活跃屏集合发生变化（无论 6s 抑制定时器是否已过期，或用户按了显示器物理 OSD 按钮）-> `.activeSetChanged`（100% 阻断常量写入）；
    /// - 处于抑制/校准/休眠唤醒窗口 -> `.suppressedWindow`（阻断常量写入，且绝不覆写基线）；
    /// - 仅当活跃屏集合严格稳定且未受抑制时 -> `.allowStationaryOsEdit`（同时记录 `lastModeChangedKeys` 覆盖分辨率/HiDPI/Hz 变化）。
    mutating func evaluateOsDisplayChange(
        currentActiveDisplayKeys: Set<String>,
        currentRotations: [String: Int],
        currentModeSignatures: [String: DisplayModeSignature] = [:],
        isSuppressed: Bool
    ) -> OsDisplayChangeGateDecision {
        let normalizedRotations = currentRotations.mapValues(PeerRememberedOrigin.normalizeRotationDegrees)

        if !hasInitialized {
            hasInitialized = true
            lastStableActiveDisplayKeys = currentActiveDisplayKeys
            lastStableRotations = normalizedRotations
            lastStableModeSignatures = currentModeSignatures
            lastModeChangedKeys = []
            return .initialBaseline
        }

        if currentActiveDisplayKeys != lastStableActiveDisplayKeys {
            let added = currentActiveDisplayKeys.subtracting(lastStableActiveDisplayKeys)
            let removed = lastStableActiveDisplayKeys.subtracting(currentActiveDisplayKeys)
            lastStableActiveDisplayKeys = currentActiveDisplayKeys
            lastStableRotations = normalizedRotations
            lastStableModeSignatures = currentModeSignatures
            lastModeChangedKeys = []
            return .activeSetChanged(added: added, removed: removed)
        }

        if isSuppressed {
            // 抑制窗口内的变化属于程序自身操作的余波，基线保持不动（与 C++ EvaluateOsDisplayChange 保持一致）。
            lastModeChangedKeys = []
            return .suppressedWindow
        }

        var rotationChangedKeys = Set<String>()
        var modeChangedKeys = Set<String>()
        for key in currentActiveDisplayKeys {
            if let nextRot = normalizedRotations[key],
               let prevRot = lastStableRotations[key],
               nextRot != prevRot {
                rotationChangedKeys.insert(key)
            }
            if let nextMode = currentModeSignatures[key],
               let prevMode = lastStableModeSignatures[key],
               nextMode != prevMode {
                modeChangedKeys.insert(key)
            }
        }
        lastStableRotations = normalizedRotations
        if !currentModeSignatures.isEmpty {
            lastStableModeSignatures = currentModeSignatures
        }
        lastModeChangedKeys = modeChangedKeys
        return .allowStationaryOsEdit(rotationChangedKeys: rotationChangedKeys)
    }
}

struct CrossHostSandwichAxes: Equatable, Sendable {
    var xSandwiched: Bool
    var ySandwiched: Bool

    var isSandwiched: Bool { xSandwiched || ySandwiched }

    static let none = CrossHostSandwichAxes(xSandwiched: false, ySandwiched: false)
}

struct StationaryOsEditResult: Equatable, Sendable {
    let layout: UnifiedWorkspaceLayout
    let sandwichAxes: CrossHostSandwichAxes
    let updatedCanonicalOrigins: [String: PeerRememberedOrigin]
}

// MARK: - Module D: Convergence-Settled Deterministic OS Layout Projection Readiness

enum OsProjectionReadiness: Equatable, Sendable {
    case deferPendingMissing(missingKeys: Set<String>)
    case readyToProject(isSandwiched: Bool)
}

enum LocalOriginProjectionGuardDecision: Equatable, Sendable {
    case skipPartialSubset(missingPhysicalKeys: Set<String>)
    case apply(usePermanentOption: Bool, downgradedReason: String?)
}

enum ColdStartCustodyDecision: Equatable, Sendable {
    case skipNoCanonicalRecords
    case skipAlreadyConverged
    case deferWhileBusy(reason: String)
    case deferPartialSubset(missingPhysicalKeys: Set<String>)
    case project(isSandwiched: Bool, hasRotationOrModeDrift: Bool, hasOriginDrift: Bool)
}

/// 热插拔/唤醒后外接屏旋转角与显示模式（逻辑分辨率/像素/HiDPI/刷新率）自愈恢复动作（纯值类型，可单元测试）。
struct DisplayRotationModeRecoveryAction: Equatable, Sendable {
    let displayId: CGDirectDisplayID
    let displayKey: String
    let targetRotationDegrees: Int?
    let effectiveRotationDegrees: Int
    let targetLogicalWidth: Int?
    let targetLogicalHeight: Int?
    let targetPixelWidth: Int?
    let targetPixelHeight: Int?
    let preferHiDPI: Bool?
    let targetRefreshRateHz: Int?

    init(
        displayId: CGDirectDisplayID,
        displayKey: String,
        targetRotationDegrees: Int?,
        effectiveRotationDegrees: Int? = nil,
        targetLogicalWidth: Int?,
        targetLogicalHeight: Int?,
        targetPixelWidth: Int? = nil,
        targetPixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        targetRefreshRateHz: Int? = nil
    ) {
        self.displayId = displayId
        self.displayKey = displayKey
        self.targetRotationDegrees = targetRotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees)
        self.effectiveRotationDegrees = PeerRememberedOrigin.normalizeRotationDegrees(
            effectiveRotationDegrees ?? targetRotationDegrees ?? 0
        )
        self.targetLogicalWidth = targetLogicalWidth.flatMap { $0 > 0 ? $0 : nil }
        self.targetLogicalHeight = targetLogicalHeight.flatMap { $0 > 0 ? $0 : nil }
        self.targetPixelWidth = targetPixelWidth.flatMap { $0 > 0 ? $0 : nil }
        self.targetPixelHeight = targetPixelHeight.flatMap { $0 > 0 ? $0 : nil }
        self.preferHiDPI = preferHiDPI
        self.targetRefreshRateHz = targetRefreshRateHz.flatMap { $0 > 0 ? $0 : nil }
    }
}

enum DisplayConvergenceEvaluator {
    static let defaultMaxMissingWaitMs: Int64 = 1800
    static let kSandwichTouchGapMm: Double = 15.0
    static let kSandwichMinBandOverlapMm: Double = 20.0

    private struct CanonicalRect {
        let key: String
        let minX: Double
        let minY: Double
        let width: Double
        let height: Double

        var maxX: Double { minX + width }
        var maxY: Double { minY + height }
        var midX: Double { minX + width * 0.5 }
        var midY: Double { minY + height * 0.5 }
    }

    /// 跨机夹心检测（与 Windows C++ `DisplayConvergence.h` 严格 1:1 对齐）：
    /// - 常量：`kSandwichTouchGapMm = 15.0`，`kSandwichMinBandOverlapMm = 20.0`；
    /// - 对称覆盖两种视角：
    ///   1) 两块活跃本机屏 `(A, B)` 之间夹有一块异机物理屏 `M`（垂直/水平带双向重叠均 `>= 20mm`，且 `M` 严格位于 `(A, B)` 之间）；
    ///   2) 单块活跃本机屏 `L` 两侧各有一块异机物理屏在 `<= 15mm` 贴合容差内夹击（与 C++ `DetectCrossHostSandwichPerDisplay` 完全一致）。
    static func detectCrossHostSandwich(
        activeLocalKeys: Set<String>,
        localHostId: String,
        canonicalOrigins: [String: PeerRememberedOrigin],
        currentLayout: UnifiedWorkspaceLayout?,
        physicalTopology: PhysicalTopologyConfig?
    ) -> CrossHostSandwichAxes {
        guard !activeLocalKeys.isEmpty, !localHostId.isEmpty else {
            return .none
        }

        let effectiveTopology = (physicalTopology?.isDefaultEmpty == false ? physicalTopology : nil)
            ?? (currentLayout?.physicalTopology?.isDefaultEmpty == false ? currentLayout?.physicalTopology : nil)

        let layoutById: [String: UnifiedDisplayPlacement] = Dictionary(
            (currentLayout?.displays ?? []).map { ($0.id, $0) },
            uniquingKeysWith: { first, _ in first }
        )

        func makeRect(forId id: String) -> CanonicalRect? {
            let rec = canonicalOrigins[id]
            let disp = layoutById[id]
            let xMm: Double?
            let yMm: Double?
            if let rec, rec.xMm.isFinite, rec.yMm.isFinite {
                xMm = rec.xMm
                yMm = rec.yMm
            } else if let disp, disp.xMm.isFinite, disp.yMm.isFinite {
                xMm = disp.xMm
                yMm = disp.yMm
            } else {
                xMm = nil
                yMm = nil
            }
            let wMm: Double? = {
                if let w = rec?.widthMm, w.isFinite, w > 0 { return w }
                if let w = disp?.widthMm, w.isFinite, w > 0 { return w }
                return nil
            }()
            let hMm: Double? = {
                if let h = rec?.heightMm, h.isFinite, h > 0 { return h }
                if let h = disp?.heightMm, h.isFinite, h > 0 { return h }
                return nil
            }()
            guard let x = xMm, let y = yMm, let w = wMm, let h = hMm else { return nil }
            return CanonicalRect(key: id, minX: x, minY: y, width: w, height: h)
        }

        var localRects: [CanonicalRect] = []
        localRects.reserveCapacity(activeLocalKeys.count)
        var activeLocalGroupIds = Set<String>()

        for displayKey in activeLocalKeys {
            let fullId = "\(localHostId)#\(displayKey)"
            if let rect = makeRect(forId: fullId) {
                localRects.append(rect)
            }
            if let topo = effectiveTopology {
                let ep = PhysicalTopologyConfig.endpointKey(hostId: localHostId, displayKey: displayKey)
                if let grp = topo.mergedGroup(containingEndpoint: ep) {
                    activeLocalGroupIds.insert(grp.groupId)
                }
            }
        }
        guard !localRects.isEmpty else { return .none }

        var offHostRects: [CanonicalRect] = []
        var seenOffHostKeys = Set<String>()

        // 1) mergedGroups 中当前非本机活跃的共享物理屏（activePortId 指向对端，或本机端点不在线而存在权威槽位）
        if let topo = effectiveTopology {
            for group in topo.mergedGroups {
                if activeLocalGroupIds.contains(group.groupId) { continue }
                let activePort = group.activePortId.flatMap { pid in
                    group.ports.first(where: { $0.portId == pid })
                }
                let explicitlyLocal = (activePort?.hostId == localHostId)
                let explicitlyPeer = (activePort?.hostId != nil && activePort?.hostId != localHostId)

                let parsedEndpoints = group.endpointKeys.compactMap(PhysicalTopologyConfig.parseEndpointKey)
                let peerIds = parsedEndpoints
                    .filter { $0.hostId != localHostId }
                    .map { "\($0.hostId)#\($0.displayKey)" }
                let localIds = parsedEndpoints
                    .filter { $0.hostId == localHostId }
                    .map { "\($0.hostId)#\($0.displayKey)" }

                // 如果 activePort 指向对端，或者该合组有对端端点且本机端点未激活（如物理 OSD 按钮切走）
                guard explicitlyPeer || (!explicitlyLocal && !peerIds.isEmpty) else { continue }

                var chosenRect: CanonicalRect?
                for candidateId in peerIds + localIds {
                    if let rect = makeRect(forId: candidateId) {
                        chosenRect = rect
                        break
                    }
                }
                if let rect = chosenRect, seenOffHostKeys.insert("grp:\(group.groupId)").inserted {
                    offHostRects.append(rect)
                }
            }
        }

        // 2) 当前布局中归属对端且未在本机活跃的屏幕（覆盖独立对端屏与未合组对端屏）
        for disp in currentLayout?.displays ?? [] where disp.hostId != localHostId {
            let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
            if let grp = effectiveTopology?.mergedGroup(containingEndpoint: ep) {
                if activeLocalGroupIds.contains(grp.groupId) { continue }
                if !seenOffHostKeys.insert("grp:\(grp.groupId)").inserted { continue }
            } else {
                if !seenOffHostKeys.insert(disp.id).inserted { continue }
            }
            if let rect = makeRect(forId: disp.id) {
                offHostRects.append(rect)
            }
        }

        // 3) 若未传入 currentLayout（例如仅提供 canonicalOrigins 的纯常量评估场景），兜底收集异机权威槽位
        if currentLayout == nil {
            for fullId in canonicalOrigins.keys {
                guard let hashIdx = fullId.firstIndex(of: "#") else { continue }
                let hostId = String(fullId[..<hashIdx])
                let displayKey = String(fullId[fullId.index(after: hashIdx)...])
                guard !hostId.isEmpty, !displayKey.isEmpty, hostId != localHostId else { continue }
                let ep = PhysicalTopologyConfig.endpointKey(hostId: hostId, displayKey: displayKey)
                if let grp = effectiveTopology?.mergedGroup(containingEndpoint: ep) {
                    if activeLocalGroupIds.contains(grp.groupId) { continue }
                    let activePort = grp.activePortId.flatMap { pid in
                        grp.ports.first(where: { $0.portId == pid })
                    }
                    if activePort?.hostId == localHostId { continue }
                    if !seenOffHostKeys.insert("grp:\(grp.groupId)").inserted { continue }
                } else {
                    if !seenOffHostKeys.insert(fullId).inserted { continue }
                }
                if let rect = makeRect(forId: fullId) {
                    offHostRects.append(rect)
                }
            }
        }

        guard !offHostRects.isEmpty else { return .none }

        var xSandwiched = false
        var ySandwiched = false
        let touchGap = kSandwichTouchGapMm
        let minBandOverlap = kSandwichMinBandOverlapMm

        // A) 两块本机活跃屏 (A, B) 之间夹有异机物理屏 M
        if localRects.count >= 2 {
            for i in 0..<(localRects.count - 1) {
                for j in (i + 1)..<localRects.count {
                    let a = localRects[i]
                    let b = localRects[j]

                    let aLeft = a.minX < b.minX || (a.minX == b.minX && a.maxX <= b.maxX)
                    let left = aLeft ? a : b
                    let right = aLeft ? b : a

                    let aTop = a.minY < b.minY || (a.minY == b.minY && a.maxY <= b.maxY)
                    let top = aTop ? a : b
                    let bottom = aTop ? b : a

                    for m in offHostRects {
                        if !xSandwiched {
                            let xSeparated = left.maxX <= right.minX + touchGap
                                && (right.minX - left.maxX > touchGap)
                            let mBetweenX = m.midX > left.minX
                                && m.midX < right.maxX
                                && m.maxX > left.minX + touchGap
                                && m.minX < right.maxX - touchGap
                                && m.midX > left.maxX - touchGap
                                && m.midX < right.minX + touchGap
                                && m.maxX > left.maxX
                                && m.minX < right.minX
                            let vOverlapLeft = min(left.maxY, m.maxY) - max(left.minY, m.minY)
                            let vOverlapRight = min(right.maxY, m.maxY) - max(right.minY, m.minY)
                            if xSeparated && mBetweenX
                                && vOverlapLeft >= minBandOverlap
                                && vOverlapRight >= minBandOverlap {
                                xSandwiched = true
                            }
                        }

                        if !ySandwiched {
                            let ySeparated = top.maxY <= bottom.minY + touchGap
                                && (bottom.minY - top.maxY > touchGap)
                            let mBetweenY = m.midY > top.minY
                                && m.midY < bottom.maxY
                                && m.maxY > top.minY + touchGap
                                && m.minY < bottom.maxY - touchGap
                                && m.midY > top.maxY - touchGap
                                && m.midY < bottom.minY + touchGap
                                && m.maxY > top.maxY
                                && m.minY < bottom.minY
                            let hOverlapTop = min(top.maxX, m.maxX) - max(top.minX, m.minX)
                            let hOverlapBottom = min(bottom.maxX, m.maxX) - max(bottom.minX, m.minX)
                            if ySeparated && mBetweenY
                                && hOverlapTop >= minBandOverlap
                                && hOverlapBottom >= minBandOverlap {
                                ySandwiched = true
                            }
                        }

                        if xSandwiched && ySandwiched {
                            return CrossHostSandwichAxes(xSandwiched: true, ySandwiched: true)
                        }
                    }
                }
            }
        }

        // B) 单块本机活跃屏 L 两侧被两块异机物理屏夹击（对称镜像 C++ DetectCrossHostSandwichPerDisplay）
        if offHostRects.count >= 2 && !(xSandwiched && ySandwiched) {
            for lr in localRects {
                var offLeft = false
                var offRight = false
                var offAbove = false
                var offBelow = false
                for m in offHostRects {
                    let vOverlap = min(lr.maxY, m.maxY) - max(lr.minY, m.minY)
                    if vOverlap >= minBandOverlap {
                        if abs(lr.minX - m.maxX) <= touchGap { offLeft = true }
                        if abs(m.minX - lr.maxX) <= touchGap { offRight = true }
                    }
                    let hOverlap = min(lr.maxX, m.maxX) - max(lr.minX, m.minX)
                    if hOverlap >= minBandOverlap {
                        if abs(lr.minY - m.maxY) <= touchGap { offAbove = true }
                        if abs(m.minY - lr.maxY) <= touchGap { offBelow = true }
                    }
                }
                if offLeft && offRight { xSandwiched = true }
                if offAbove && offBelow { ySandwiched = true }
                if xSandwiched && ySandwiched {
                    return CrossHostSandwichAxes(xSandwiched: true, ySandwiched: true)
                }
            }
        }

        return CrossHostSandwichAxes(xSandwiched: xSandwiched, ySandwiched: ySandwiched)
    }

    /// 稳态 OS 设置修改更新：
    /// - 仅在结构性写门控返回 `.allowStationaryOsEdit` 时调用；
    /// - 无夹心时：常规更新本机各屏 `(xMm, yMm)`、方向尺寸与 `rotationDegrees` 并同步非活跃合组兄弟；
    /// - 存在跨机夹心时：冻结被夹心轴的权威坐标（如 `xSandwiched` 冻结 `xMm`），仅应用非夹心轴相对位移（如 `ΔyMm`）
    ///   以及实际发生的 `rotationDegrees` / 方向尺寸变更；绝不推离权威对端屏！
    static func applyStationaryOsChange(
        existingLayout: UnifiedWorkspaceLayout?,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology?,
        canonicalOrigins: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig?,
        updatedAtMs: Int64,
        modeHints: [String: DisplayModeCustody] = [:]
    ) -> StationaryOsEditResult {
        let effectiveTopology = (physicalTopology?.isDefaultEmpty == false ? physicalTopology : nil)
            ?? (existingLayout?.physicalTopology?.isDefaultEmpty == false ? existingLayout?.physicalTopology : nil)

        let activeLocalKeys = Set(localTopology.displays.filter(\.isActive).map(\.displayKey))
        let sandwich = detectCrossHostSandwich(
            activeLocalKeys: activeLocalKeys,
            localHostId: localTopology.hostId,
            canonicalOrigins: canonicalOrigins,
            currentLayout: existingLayout,
            physicalTopology: effectiveTopology
        )

        let existingDisplays = existingLayout?.displays ?? []
        let existingLocalByKey: [String: UnifiedDisplayPlacement] = Dictionary(
            existingDisplays.filter { $0.hostId == localTopology.hostId }.map { ($0.displayKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )

        let rawOsLocals = PeerLayoutEngine.convertHostTopologyToMmPlacements(
            topology: localTopology,
            anchorOriginMm: .zero
        )

        func canonicalPoint(for item: UnifiedDisplayPlacement) -> CGPoint? {
            if let rec = canonicalOrigins[item.id], rec.xMm.isFinite, rec.yMm.isFinite {
                return CGPoint(x: rec.xMm, y: rec.yMm)
            }
            if let prev = existingLocalByKey[item.displayKey], prev.xMm.isFinite, prev.yMm.isFinite {
                return CGPoint(x: prev.xMm, y: prev.yMm)
            }
            return nil
        }

        let anchorItem = rawOsLocals.first(where: { $0.isPrimary && canonicalPoint(for: $0) != nil })
            ?? rawOsLocals.first(where: { canonicalPoint(for: $0) != nil })
            ?? rawOsLocals.first

        let dx: Double
        let dy: Double
        if let anchor = anchorItem, let anchorCanon = canonicalPoint(for: anchor) {
            dx = Double(anchorCanon.x) - anchor.xMm
            dy = Double(anchorCanon.y) - anchor.yMm
        } else {
            dx = 0.0
            dy = 0.0
        }

        let updatedLocals: [UnifiedDisplayPlacement] = rawOsLocals.map { item in
            let freshX = PeerLayoutEngine.round1(item.xMm + dx)
            let freshY = PeerLayoutEngine.round1(item.yMm + dy)
            let canon = canonicalPoint(for: item)

            let finalX: Double
            let finalY: Double
            if sandwich.xSandwiched, let canon {
                finalX = PeerLayoutEngine.round1(Double(canon.x))
            } else {
                finalX = freshX
            }
            if sandwich.ySandwiched, let canon {
                finalY = PeerLayoutEngine.round1(Double(canon.y))
            } else {
                finalY = freshY
            }

            var copy = item
            copy.xMm = finalX
            copy.yMm = finalY
            return copy
        }

        // 用更新后的本机坐标作为种子，复用 reconcileUnifiedLayout 合并对端活跃屏并严格零踢飞保护权威对端屏
        let existingPeers = existingDisplays.filter { $0.hostId != localTopology.hostId }
        let seedLayout = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: updatedAtMs,
            updatedByHostId: localTopology.hostId,
            applyToSystem: false,
            displays: updatedLocals + existingPeers,
            physicalTopology: effectiveTopology
        )

        var updatedOrigins = canonicalOrigins
        let localOnlyAuthoritative = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: updatedAtMs,
            updatedByHostId: localTopology.hostId,
            applyToSystem: false,
            displays: updatedLocals,
            physicalTopology: effectiveTopology
        )
        DisplayWorkspaceStore.applyAuthoritativeRememberedOrigins(
            from: localOnlyAuthoritative,
            canonicalStampMs: updatedAtMs,
            physicalTopology: effectiveTopology,
            modeHints: modeHints,
            into: &updatedOrigins
        )

        let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: seedLayout,
            localTopology: localTopology,
            peerTopology: peerTopology,
            updatedByHostId: localTopology.hostId,
            updatedAtMs: updatedAtMs,
            rememberedOriginRecords: updatedOrigins,
            physicalTopology: effectiveTopology
        )

        return StationaryOsEditResult(
            layout: reconciled,
            sandwichAxes: sandwich,
            updatedCanonicalOrigins: updatedOrigins
        )
    }

    /// 计算本机期望在线的 `displayKey` 集合：
    /// - `mergedGroup.activePortId` 明确指向本机的所有本机端点均属于期望在线集合；
    /// - 当前活跃且不属于“指向对端的 mergedGroup”的所有独立/内建屏均属于期望在线集合；
    /// - `mergedGroup.activePortId` 指向对端的屏幕不属于本机期望集合。
    static func desiredLocalActiveKeys(
        localHostId: String,
        physicalTopology: PhysicalTopologyConfig?,
        observedLocalActiveKeys: Set<String>,
        localDescriptors: [PeerDisplayDescriptor]
    ) -> Set<String> {
        var desired = Set<String>()
        var peerOwnedLocalKeys = Set<String>()

        if let topo = physicalTopology, !topo.mergedGroups.isEmpty {
            for group in topo.mergedGroups {
                let localGroupKeys: [String] = group.endpointKeys.compactMap { ep in
                    guard let parsed = PhysicalTopologyConfig.parseEndpointKey(ep),
                          parsed.hostId == localHostId else { return nil }
                    return parsed.displayKey
                }
                guard !localGroupKeys.isEmpty else { continue }
                guard let activePortId = group.activePortId, !activePortId.isEmpty,
                      let activePort = group.ports.first(where: { $0.portId == activePortId }),
                      let ownerHostId = activePort.hostId, !ownerHostId.isEmpty else {
                    continue
                }
                if ownerHostId == localHostId {
                    if let ep = activePort.endpointKey,
                       let parsed = PhysicalTopologyConfig.parseEndpointKey(ep),
                       parsed.hostId == localHostId {
                        desired.insert(parsed.displayKey)
                    } else {
                        for k in localGroupKeys {
                            desired.insert(k)
                        }
                    }
                } else {
                    for k in localGroupKeys {
                        peerOwnedLocalKeys.insert(k)
                    }
                }
            }
        }

        for key in observedLocalActiveKeys where !peerOwnedLocalKeys.contains(key) {
            desired.insert(key)
        }
        for desc in localDescriptors where desc.isActive && !peerOwnedLocalKeys.contains(desc.displayKey) {
            desired.insert(desc.displayKey)
        }

        return desired
    }

    /// 评估当前是否已收敛到可确定性投影回 OS 的终态：
    /// - 若存在尚未到达的期望本机屏且等待时长 `< maxWaitMs`（默认 1800ms），返回 `.deferPendingMissing` 避免中途错写；
    /// - 当全部期望本机屏就绪或超时达到 `maxWaitMs` 时，返回 `.readyToProject(isSandwiched:)`。
    static func evaluateOsProjectionReadiness(
        localHostId: String,
        physicalTopology: PhysicalTopologyConfig?,
        observedLocalActiveKeys: Set<String>,
        localDescriptors: [PeerDisplayDescriptor],
        canonicalOrigins: [String: PeerRememberedOrigin],
        currentLayout: UnifiedWorkspaceLayout?,
        elapsedSinceFirstMissingMs: Int64,
        maxWaitMs: Int64 = defaultMaxMissingWaitMs
    ) -> OsProjectionReadiness {
        let desired = desiredLocalActiveKeys(
            localHostId: localHostId,
            physicalTopology: physicalTopology,
            observedLocalActiveKeys: observedLocalActiveKeys,
            localDescriptors: localDescriptors
        )
        let missing = desired.subtracting(observedLocalActiveKeys)
        if !missing.isEmpty && elapsedSinceFirstMissingMs < maxWaitMs {
            return .deferPendingMissing(missingKeys: missing)
        }
        let sandwich = detectCrossHostSandwich(
            activeLocalKeys: observedLocalActiveKeys,
            localHostId: localHostId,
            canonicalOrigins: canonicalOrigins,
            currentLayout: currentLayout,
            physicalTopology: physicalTopology
        )
        return .readyToProject(isSandwiched: sandwich.isSandwiched)
    }

    /// 提取当前真正归属本机且可参与跨机夹心检测/投影的活跃工作区屏 key 集合（剔除仍物理在线但已切至对端的 `offHostDisplayIds` 与非法键）。
    static func effectiveActiveLocalDisplayKeys(
        from displays: [SystemDisplayInfo],
        offHostDisplayIds: Set<CGDirectDisplayID>
    ) -> Set<String> {
        Set(
            displays.compactMap { disp in
                guard disp.isWorkspaceCalibratable,
                      disp.isActive,
                      !offHostDisplayIds.contains(disp.id),
                      !DisplayIdentityMapper.isInvalidDisplayKey(disp.stableSettingsKey) else {
                    return nil
                }
                return disp.stableSettingsKey
            }
        )
    }

    /// 局部子集 `.permanently` 写破坏硬性安全护栏：
    /// - 若准备写入 `CGConfigureDisplayOrigin` 的集合只是当前物理活跃工作区屏幕的真子集，绝对禁止 `usePermanentOption == true`；
    /// - 未开启 `allowSessionFallbackOnPartialSubset` 时直接跳过，开启时降级为 `.forSession` 并标注 `"partial_subset"`；
    /// - 全覆盖但存在跨机夹心时，将 `.permanently` 降级为 `.forSession` 并标注 `"cross_host_sandwich"`。
    static func evaluateLocalOriginProjectionGuard(
        projectedDisplayKeys: Set<String>,
        activeWorkspaceDisplayKeys: Set<String>,
        requestedPermanent: Bool,
        isSandwiched: Bool,
        allowSessionFallbackOnPartialSubset: Bool = false
    ) -> LocalOriginProjectionGuardDecision {
        let missingPhysical = activeWorkspaceDisplayKeys.subtracting(projectedDisplayKeys)
        if !missingPhysical.isEmpty {
            if allowSessionFallbackOnPartialSubset {
                return .apply(usePermanentOption: false, downgradedReason: "partial_subset")
            }
            return .skipPartialSubset(missingPhysicalKeys: missingPhysical)
        }
        if requestedPermanent && isSandwiched {
            return .apply(usePermanentOption: false, downgradedReason: "cross_host_sandwich")
        }
        return .apply(usePermanentOption: requestedPermanent, downgradedReason: nil)
    }

    /// 冷启动 / 更新重启 / 会话认证后的权威物理布局主动接管决策（纯函数，可单元测试）：
    /// - 无本机有效权威记录 -> `.skipNoCanonicalRecords`；
    /// - 校准 / 唤醒冻结 / Handoff 忙态 -> `.deferWhileBusy`；
    /// - 存在仍物理在线的异机屏子集 -> `.deferPartialSubset`；
    /// - 旋转/模式与多屏坐标投影均已对齐 -> `.skipAlreadyConverged`；
    /// - 检测到偏差 -> `.project(isSandwiched:hasRotationOrModeDrift:hasOriginDrift:)`。
    static func shouldScheduleColdStartCustodyProjection(
        localHostId: String,
        allActiveWorkspaceDisplays: [SystemDisplayInfo],
        offHostDisplayIds: Set<CGDirectDisplayID>,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology?,
        canonicalOrigins: [String: PeerRememberedOrigin],
        currentLayout: UnifiedWorkspaceLayout?,
        physicalTopology: PhysicalTopologyConfig?,
        isCalibrationActive: Bool = false,
        isWakeFrozen: Bool = false,
        isHandoffInProgress: Bool = false
    ) -> ColdStartCustodyDecision {
        guard !localHostId.isEmpty else {
            return .skipNoCanonicalRecords
        }
        let localPrefix = "\(localHostId)#"
        let hasValidCanonicalRecord = canonicalOrigins.contains { entry in
            guard entry.key.hasPrefix(localPrefix) else { return false }
            let displayKey = String(entry.key.dropFirst(localPrefix.count))
            return !DisplayIdentityMapper.isInvalidDisplayKey(displayKey)
                && entry.value.xMm.isFinite
                && entry.value.yMm.isFinite
        }
        guard hasValidCanonicalRecord else {
            return .skipNoCanonicalRecords
        }

        if isCalibrationActive {
            return .deferWhileBusy(reason: "calibration")
        }
        if isWakeFrozen {
            return .deferWhileBusy(reason: "wake_freeze")
        }
        if isHandoffInProgress {
            return .deferWhileBusy(reason: "handoff")
        }

        let allPhysicalDisplays = allActiveWorkspaceDisplays.filter {
            $0.isWorkspaceCalibratable
                && $0.isActive
                && !DisplayIdentityMapper.isInvalidDisplayKey($0.stableSettingsKey)
        }
        let allPhysicalKeys = Set(allPhysicalDisplays.map(\.stableSettingsKey))
        let activeLocalDisplays = allPhysicalDisplays.filter { !offHostDisplayIds.contains($0.id) }
        if activeLocalDisplays.isEmpty {
            return .skipAlreadyConverged
        }
        let activeLocalKeys = Set(activeLocalDisplays.map(\.stableSettingsKey))
        let missingPhysical = allPhysicalKeys.subtracting(activeLocalKeys)
        if !missingPhysical.isEmpty {
            return .deferPartialSubset(missingPhysicalKeys: missingPhysical)
        }

        let recoveryActions = planRotationAndModeRecovery(
            localHostId: localHostId,
            activeDisplays: activeLocalDisplays,
            canonicalOrigins: canonicalOrigins,
            excludedDisplayIds: offHostDisplayIds
        )
        let hasRotationOrModeDrift = !recoveryActions.isEmpty

        var hasOriginDrift = false
        if activeLocalDisplays.count >= 2 {
            let peerOnlyExisting: UnifiedWorkspaceLayout? = currentLayout.map { current in
                UnifiedWorkspaceLayout(
                    v: current.v,
                    updatedAtMs: current.updatedAtMs,
                    updatedByHostId: current.updatedByHostId,
                    applyToSystem: false,
                    displays: current.displays.filter { $0.hostId != localHostId },
                    physicalTopology: current.physicalTopology
                )
            }
            let deterministicLayout = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: peerOnlyExisting,
                localTopology: localTopology,
                peerTopology: peerTopology,
                updatedByHostId: localHostId,
                updatedAtMs: currentLayout?.updatedAtMs ?? 0,
                rememberedOriginRecords: canonicalOrigins,
                physicalTopology: physicalTopology
            )
            var localDisplaySizes: [String: CGSize] = [:]
            localDisplaySizes.reserveCapacity(activeLocalDisplays.count)
            for disp in activeLocalDisplays {
                let w = disp.bounds.width > 0 ? disp.bounds.width : CGFloat(disp.width)
                let h = disp.bounds.height > 0 ? disp.bounds.height : CGFloat(disp.height)
                localDisplaySizes[disp.stableSettingsKey] = CGSize(width: w, height: h)
            }
            let primaryKey = activeLocalDisplays.first(where: \.isMain)?.stableSettingsKey
            let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
                layout: deterministicLayout,
                hostId: localHostId,
                localDisplaySizes: localDisplaySizes,
                primaryDisplayKey: primaryKey
            )
            if projected.count == activeLocalDisplays.count {
                let projectedByKey = Dictionary(
                    projected.map { ($0.displayKey, $0) },
                    uniquingKeysWith: { first, _ in first }
                )
                for disp in activeLocalDisplays {
                    guard let item = projectedByKey[disp.stableSettingsKey] else { continue }
                    let curX = disp.bounds.origin.x.isFinite ? Int(disp.bounds.origin.x.rounded()) : 0
                    let curY = disp.bounds.origin.y.isFinite ? Int(disp.bounds.origin.y.rounded()) : 0
                    if abs(curX - item.osX) > 1 || abs(curY - item.osY) > 1 {
                        hasOriginDrift = true
                        break
                    }
                }
            }
        }

        if !hasRotationOrModeDrift && !hasOriginDrift {
            return .skipAlreadyConverged
        }

        let sandwich = detectCrossHostSandwich(
            activeLocalKeys: activeLocalKeys,
            localHostId: localHostId,
            canonicalOrigins: canonicalOrigins,
            currentLayout: currentLayout,
            physicalTopology: physicalTopology
        )
        return .project(
            isSandwiched: sandwich.isSandwiched,
            hasRotationOrModeDrift: hasRotationOrModeDrift,
            hasOriginDrift: hasOriginDrift
        )
    }

    /// 评估当前活跃外接物理屏（支持单屏及多屏 `activeDisplays.count >= 1`）是否发生旋转角丢失、分辨率塌缩、HiDPI 丢失或刷新率跌落，
    /// 并输出确定性 3-Stage 恢复计划（纯函数，可单元测试）：
    /// - 严格忽略内置屏、非活跃屏、非物理屏、非法幽灵键以及 `excludedDisplayIds` 中的异机屏；
    /// - 旋转检查：对比 `canonicalOrigins["\(localHostId)#\(displayKey)"]?.rotationDegrees` 与当前 `normalizedRotation`；
    /// - 模式检查：
    ///   1) 权威记录含有效 `logicalWidth`/`logicalHeight` 时，自动按 `effectiveRotationDegrees` 转置宽高奇偶性；
    ///      若旋转变更、逻辑宽高偏差 `> 8pt`、HiDPI 状态不符或刷新率偏差 `> 1Hz`（含 `144Hz -> 60Hz`），均触发 Stage 2 恢复；
    ///   2) 尚无 `logicalWidth` 权威记录，但面板为 `>= 2K/4K`（`panelMaxPixel` 或 `nativePixel >= 2560`）且当前处于非 HiDPI `<= 1920×1080` 塌缩态时，
    ///      按 `effectiveRotationDegrees` 恢复至最优默认 `2560×1440`（横屏）/ `1440×2560`（竖屏）+ `preferHiDPI = true`。
    static func planRotationAndModeRecovery(
        localHostId: String,
        activeDisplays: [SystemDisplayInfo],
        canonicalOrigins: [String: PeerRememberedOrigin],
        excludedDisplayIds: Set<CGDirectDisplayID> = []
    ) -> [DisplayRotationModeRecoveryAction] {
        guard !localHostId.isEmpty else { return [] }
        var actions: [DisplayRotationModeRecoveryAction] = []
        for disp in activeDisplays {
            let displayKey = disp.stableSettingsKey
            guard !excludedDisplayIds.contains(disp.id),
                  !disp.isBuiltin,
                  disp.isActive,
                  disp.isPhysical,
                  !DisplayIdentityMapper.isInvalidDisplayKey(displayKey) else {
                continue
            }

            let canon = canonicalOrigins["\(localHostId)#\(displayKey)"]
            let currentRot = disp.normalizedRotation
            var targetRotationDegrees: Int?
            if let targetRot = canon?.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees),
               currentRot != targetRot {
                targetRotationDegrees = targetRot
            }
            let effectiveRot = targetRotationDegrees ?? currentRot

            let roundedBoundsW = disp.bounds.width.isFinite ? Int(disp.bounds.width.rounded()) : 0
            let roundedBoundsH = disp.bounds.height.isFinite ? Int(disp.bounds.height.rounded()) : 0
            let curW = roundedBoundsW > 0 ? roundedBoundsW : disp.width
            let curH = roundedBoundsH > 0 ? roundedBoundsH : disp.height
            let curIsHiDPI = (curW > 0 && curH > 0 && disp.nativePixelWidth >= curW * 2 && disp.nativePixelHeight >= curH * 2)
            let curHz = disp.refreshRateHz

            var targetLogicalWidth: Int?
            var targetLogicalHeight: Int?
            var targetPixelWidth: Int?
            var targetPixelHeight: Int?
            var targetPreferHiDPI: Bool?
            var targetRefreshRateHz: Int?

            if let rw = canon?.logicalWidth, let rh = canon?.logicalHeight, rw > 0, rh > 0 {
                let (alignedW, alignedH) = PeerRememberedOrigin.alignedDimensions(rw, rh, forRotation: effectiveRot)
                let alignedPx: (Int, Int)? = {
                    guard let pw = canon?.pixelWidth, let ph = canon?.pixelHeight, pw > 0, ph > 0 else { return nil }
                    return PeerRememberedOrigin.alignedDimensions(pw, ph, forRotation: effectiveRot)
                }()
                let logicalMismatch = abs(curW - alignedW) > 8 || abs(curH - alignedH) > 8
                let hidpiMismatch: Bool = {
                    guard let wantHiDPI = canon?.preferHiDPI else { return false }
                    return curIsHiDPI != wantHiDPI
                }()
                let hzMismatch: Bool = {
                    guard let wantHz = canon?.refreshRateHz, wantHz > 0 else { return false }
                    guard let curHz, curHz > 0 else { return true }
                    return abs(curHz - wantHz) > 1
                }()

                if targetRotationDegrees != nil || logicalMismatch || hidpiMismatch || hzMismatch {
                    targetLogicalWidth = alignedW
                    targetLogicalHeight = alignedH
                    targetPixelWidth = alignedPx?.0
                    targetPixelHeight = alignedPx?.1
                    targetPreferHiDPI = canon?.preferHiDPI
                    targetRefreshRateHz = canon?.refreshRateHz
                }
            } else {
                let maxPanelPx = max(
                    max(disp.panelMaxPixelWidth ?? 0, disp.panelMaxPixelHeight ?? 0),
                    max(disp.nativePixelWidth, disp.nativePixelHeight)
                )
                let isCollapsedNonHiDPI1080p = curW > 0 && curH > 0
                    && max(curW, curH) <= 1920 && min(curW, curH) <= 1080
                    && !curIsHiDPI

                if maxPanelPx >= 2560 && isCollapsedNonHiDPI1080p {
                    let (expW, expH) = PeerRememberedOrigin.alignedDimensions(2560, 1440, forRotation: effectiveRot)
                    targetLogicalWidth = expW
                    targetLogicalHeight = expH
                    targetPreferHiDPI = canon?.preferHiDPI ?? true
                    targetRefreshRateHz = canon?.refreshRateHz
                } else if curW > 0 && curH > 0 {
                    let hidpiMismatch: Bool = {
                        guard let wantHiDPI = canon?.preferHiDPI else { return false }
                        return curIsHiDPI != wantHiDPI
                    }()
                    let hzMismatch: Bool = {
                        guard let wantHz = canon?.refreshRateHz, wantHz > 0 else { return false }
                        guard let curHz, curHz > 0 else { return true }
                        return abs(curHz - wantHz) > 1
                    }()
                    if targetRotationDegrees != nil || hidpiMismatch || hzMismatch {
                        let (expW, expH) = PeerRememberedOrigin.alignedDimensions(curW, curH, forRotation: effectiveRot)
                        targetLogicalWidth = expW
                        targetLogicalHeight = expH
                        targetPreferHiDPI = canon?.preferHiDPI
                        targetRefreshRateHz = canon?.refreshRateHz
                    }
                }
            }

            if targetRotationDegrees != nil || (targetLogicalWidth != nil && targetLogicalHeight != nil) {
                actions.append(DisplayRotationModeRecoveryAction(
                    displayId: disp.id,
                    displayKey: displayKey,
                    targetRotationDegrees: targetRotationDegrees,
                    effectiveRotationDegrees: effectiveRot,
                    targetLogicalWidth: targetLogicalWidth,
                    targetLogicalHeight: targetLogicalHeight,
                    targetPixelWidth: targetPixelWidth,
                    targetPixelHeight: targetPixelHeight,
                    preferHiDPI: targetPreferHiDPI,
                    targetRefreshRateHz: targetRefreshRateHz
                ))
            }
        }
        return actions
    }
}
