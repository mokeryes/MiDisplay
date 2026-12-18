import CoreGraphics
import Foundation

// MARK: - 单机异构 PPI 物理毫米本地接缝重映射引擎（纯逻辑，零硬件依赖，100% 可单测）

/// 本地接缝重映射运行参数（支持防回弹冷却窗、方向滞回与异构 PPI 推荐阈值配置）
struct LocalSeamWarpConfig: Equatable, Sendable {
    /// 触发一次接缝重映射后的防回弹冷却窗（毫秒，默认 100ms，典型区间 80~120ms）
    var cooldownMs: Int64
    /// 方向滞回阈值（逻辑点/像素）：重映射后指针须远离接缝至少该距离，才允许再次触发同接缝重映射
    var hysteresisDistancePx: Double
    /// 落入目标屏时的最小内缩偏移（避免指针精确停留在 0px 边界立即触发 OS 抖动）
    var entryInsetPx: Double
    /// 异构 PPI 推荐开启阈值（默认 0.05，即相邻本机屏 PPI 差严格大于 5% 才推荐）
    var ppiRecommendationThreshold: Double
    /// 物理毫米接缝判定最大间距（默认复用 PeerLayoutEngine.seamTouchGapMaxMm = 15mm）
    var seamTouchGapMaxMm: Double
    /// 物理毫米接缝判定最小重叠长度（默认复用 PeerLayoutEngine.seamMinOverlapMm = 20mm）
    var seamMinOverlapMm: Double
    /// 最小生效重映射偏移阈值（默认 0.0，设为正值时仅当偏移达到阈值才返回重映射目标）
    var minWarpDeltaPx: Double

    static let `default` = LocalSeamWarpConfig()

    init(
        cooldownMs: Int64 = 100,
        hysteresisDistancePx: Double = 12.0,
        entryInsetPx: Double = 1.0,
        ppiRecommendationThreshold: Double = 0.05,
        seamTouchGapMaxMm: Double = PeerLayoutEngine.seamTouchGapMaxMm,
        seamMinOverlapMm: Double = PeerLayoutEngine.seamMinOverlapMm,
        minWarpDeltaPx: Double = 0.0
    ) {
        self.cooldownMs = max(0, cooldownMs)
        self.hysteresisDistancePx = max(0.0, hysteresisDistancePx.isFinite ? hysteresisDistancePx : 12.0)
        self.entryInsetPx = max(0.0, entryInsetPx.isFinite ? entryInsetPx : 1.0)
        self.ppiRecommendationThreshold = max(0.0, ppiRecommendationThreshold.isFinite ? ppiRecommendationThreshold : 0.05)
        self.seamTouchGapMaxMm = max(0.0, seamTouchGapMaxMm.isFinite ? seamTouchGapMaxMm : PeerLayoutEngine.seamTouchGapMaxMm)
        self.seamMinOverlapMm = max(0.0, seamMinOverlapMm.isFinite ? seamMinOverlapMm : PeerLayoutEngine.seamMinOverlapMm)
        self.minWarpDeltaPx = max(0.0, minWarpDeltaPx.isFinite ? minWarpDeltaPx : 0.0)
    }
}

/// 本地接缝重映射所使用的显示器几何描述（统一封装 OS 指针坐标系 + 物理毫米坐标系）
struct LocalSeamDisplay: Equatable, Identifiable, Sendable {
    let hostId: String
    let displayKey: String
    let boundsX: Double
    let boundsY: Double
    let boundsW: Double
    let boundsH: Double
    let xMm: Double
    let yMm: Double
    let widthMm: Double
    let heightMm: Double
    let pixelWidth: Int
    let pixelHeight: Int
    let isActive: Bool

    var id: String { "\(hostId)#\(displayKey)" }
    var maxBoundsX: Double { boundsX + boundsW }
    var maxBoundsY: Double { boundsY + boundsH }
    var maxXMm: Double { xMm + widthMm }
    var maxYMm: Double { yMm + heightMm }

    /// 水平有效 PPI（指针坐标系像素 / (物理宽 mm / 25.4)）
    var effectivePpiX: Double {
        let px = boundsW > 0 ? boundsW : Double(pixelWidth)
        return LocalSeamWarpEngine.effectivePpi(pixels: px, millimeters: widthMm)
    }

    /// 垂直有效 PPI（指针坐标系像素 / (物理高 mm / 25.4)）
    var effectivePpiY: Double {
        let px = boundsH > 0 ? boundsH : Double(pixelHeight)
        return LocalSeamWarpEngine.effectivePpi(pixels: px, millimeters: heightMm)
    }

    /// 物理像素水平 PPI（若未提供 pixelWidth 则回退至 effectivePpiX）
    var physicalPpiX: Double {
        let px = pixelWidth > 0 ? Double(pixelWidth) : boundsW
        return LocalSeamWarpEngine.effectivePpi(pixels: px, millimeters: widthMm)
    }

    /// 物理像素垂直 PPI（若未提供 pixelHeight 则回退至 effectivePpiY）
    var physicalPpiY: Double {
        let px = pixelHeight > 0 ? Double(pixelHeight) : boundsH
        return LocalSeamWarpEngine.effectivePpi(pixels: px, millimeters: heightMm)
    }

    init(
        hostId: String,
        displayKey: String,
        boundsX: Double,
        boundsY: Double,
        boundsW: Double,
        boundsH: Double,
        xMm: Double,
        yMm: Double,
        widthMm: Double,
        heightMm: Double,
        pixelWidth: Int = 0,
        pixelHeight: Int = 0,
        isActive: Bool = true
    ) {
        self.hostId = hostId
        self.displayKey = displayKey
        self.boundsX = boundsX
        self.boundsY = boundsY
        self.boundsW = boundsW
        self.boundsH = boundsH
        self.xMm = xMm
        self.yMm = yMm
        self.widthMm = widthMm
        self.heightMm = heightMm
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.isActive = isActive
    }

    init(placement: UnifiedDisplayPlacement, descriptor: PeerDisplayDescriptor) {
        self.init(
            hostId: placement.hostId,
            displayKey: placement.displayKey,
            boundsX: descriptor.boundsX,
            boundsY: descriptor.boundsY,
            boundsW: descriptor.boundsW > 0 ? descriptor.boundsW : placement.logicalW,
            boundsH: descriptor.boundsH > 0 ? descriptor.boundsH : placement.logicalH,
            xMm: placement.xMm,
            yMm: placement.yMm,
            widthMm: placement.widthMm > 0 ? placement.widthMm : descriptor.orientedWidthMm,
            heightMm: placement.heightMm > 0 ? placement.heightMm : descriptor.orientedHeightMm,
            pixelWidth: descriptor.pixelWidth,
            pixelHeight: descriptor.pixelHeight,
            isActive: descriptor.isActive
        )
    }

    /// 从 `UnifiedWorkspaceLayout` 与本机 `PeerHostTopology` 构造仅属于本机的活跃屏集合
    static func buildLocalDisplays(
        layout: UnifiedWorkspaceLayout,
        localTopology: PeerHostTopology
    ) -> [LocalSeamDisplay] {
        var descByKey: [String: PeerDisplayDescriptor] = [:]
        for d in localTopology.displays where d.isActive {
            descByKey[d.displayKey] = d
        }
        var result: [LocalSeamDisplay] = []
        var seenKeys = Set<String>()
        for placement in layout.displays where placement.hostId == localTopology.hostId {
            guard seenKeys.insert(placement.displayKey).inserted else { continue }
            guard let desc = descByKey[placement.displayKey] else { continue }
            result.append(LocalSeamDisplay(placement: placement, descriptor: desc))
        }
        return result
    }

    /// 半开区间 `[minX, maxX) x [minY, maxY)` 命中判定（与 CoreGraphics / Win32 坐标约定一致）
    func contains(_ point: CGPoint) -> Bool {
        guard boundsW > 0, boundsH > 0,
              point.x.isFinite, point.y.isFinite else {
            return false
        }
        let x = Double(point.x)
        let y = Double(point.y)
        return x >= boundsX && x < maxBoundsX && y >= boundsY && y < maxBoundsY
    }

    /// 闭区间 `[minX, maxX] x [minY, maxY]` 兜底命中（用于指针紧贴外边缘时）
    func containsInclusive(_ point: CGPoint) -> Bool {
        guard boundsW > 0, boundsH > 0,
              point.x.isFinite, point.y.isFinite else {
            return false
        }
        let x = Double(point.x)
        let y = Double(point.y)
        return x >= boundsX && x <= maxBoundsX && y >= boundsY && y <= maxBoundsY
    }

    /// 计算指针距离指定屏幕边缘的内侧深入距离（逻辑点/像素，在屏内时 >= 0）
    func depthFromEdge(_ edge: PeerScreenEdge, point: CGPoint) -> Double {
        let x = Double(point.x)
        let y = Double(point.y)
        switch edge {
        case .left:
            return x - boundsX
        case .right:
            return maxBoundsX - x
        case .top:
            return y - boundsY
        case .bottom:
            return maxBoundsY - y
        }
    }
}

/// 单机同主机（`intraHost`）相邻屏幕物理接缝描述
struct LocalIntraHostSeam: Equatable, Identifiable, Sendable {
    let seamId: String
    let hostId: String
    let axis: WorkspaceSeamAxis
    let displayAKey: String
    let displayBKey: String
    let edgeOnA: PeerScreenEdge
    let edgeOnB: PeerScreenEdge
    let overlapStartMm: Double
    let overlapEndMm: Double
    let gapMm: Double

    var id: String { seamId }
    var overlapLengthMm: Double { max(0.0, overlapEndMm - overlapStartMm) }

    /// 若该接缝连接 `sourceKey -> targetKey`，返回 `(sourceEdge, targetEdge)`
    func edges(from sourceKey: String, to targetKey: String) -> (sourceEdge: PeerScreenEdge, targetEdge: PeerScreenEdge)? {
        if displayAKey == sourceKey && displayBKey == targetKey {
            return (edgeOnA, edgeOnB)
        }
        if displayBKey == sourceKey && displayAKey == targetKey {
            return (edgeOnB, edgeOnA)
        }
        return nil
    }
}

/// 一次本地接缝重映射的计算输出
struct LocalSeamWarpResult: Equatable, Sendable {
    let sourceDisplayKey: String
    let targetDisplayKey: String
    let seamId: String
    let axis: WorkspaceSeamAxis
    let sourceEdge: PeerScreenEdge
    let targetEdge: PeerScreenEdge
    let mappedPhysicalMm: Double
    let warpedPoint: CGPoint
    let originalPoint: CGPoint
    let deltaAlongSeamPx: Double
}

/// 防回弹冷却窗 + 方向滞回锁存状态
struct LocalSeamHysteresisLatch: Equatable, Sendable {
    let seamId: String
    let sourceDisplayKey: String
    let targetDisplayKey: String
    let sourceExitEdge: PeerScreenEdge
    let targetEntryEdge: PeerScreenEdge
    let warpTimestampMs: Int64
    var hasClearedHysteresis: Bool
}

/// 单机异构 PPI 物理毫米本地接缝重映射状态机（纯 Swift 值类型，零 OS 副作用，时钟注入）
struct LocalSeamWarpEngine: Equatable, Sendable {
    static let millimetersPerInch: Double = 25.4
    static let defaultPpiRecommendationThreshold: Double = 0.05
    private static let ppiThresholdEpsilon: Double = 1e-9

    var config: LocalSeamWarpConfig
    var isEnabled: Bool
    private(set) var localHostId: String
    private(set) var displays: [LocalSeamDisplay]
    private(set) var intraHostSeams: [LocalIntraHostSeam]
    private(set) var lastPoint: CGPoint?
    private(set) var lastDisplayKey: String?
    private(set) var activeLatch: LocalSeamHysteresisLatch?

    init(
        localHostId: String = "",
        displays: [LocalSeamDisplay] = [],
        config: LocalSeamWarpConfig = .default,
        isEnabled: Bool = true
    ) {
        self.config = config
        self.isEnabled = isEnabled
        self.localHostId = localHostId
        self.displays = []
        self.intraHostSeams = []
        self.lastPoint = nil
        self.lastDisplayKey = nil
        self.activeLatch = nil
        if !displays.isEmpty {
            updateDisplays(displays, localHostId: localHostId)
        }
    }

    // MARK: - Soft KVM 绝对互斥门控

    /// 当 Soft KVM 处于 `CrossedToPeer` 或 `ControlledByPeer` 时，本地接缝重映射必须 100% 静音让位；
    /// Toggle 模式下 `.armedLocal` 属于常态开闸待命，不再静音本机多屏异构 PPI 接缝重映射，
    /// 仅当命中跨机共享边（`isHittingCrossDeviceSeam == true`）时让位给跨屏穿越。
    static func isSuppressed(
        by softKvmState: SoftKvmState,
        isHittingCrossDeviceSeam: Bool = false
    ) -> Bool {
        if isHittingCrossDeviceSeam {
            return true
        }
        switch softKvmState {
        case .crossedToPeer, .controlledByPeer:
            return true
        case .locked, .blockedNoPeerDisplay, .armedLocal:
            return false
        }
    }

    // MARK: - 有效 PPI 与异构 PPI 推荐判定

    /// 计算有效 PPI：`pixels / (millimeters / 25.4)`；非法/非有限输入安全返回 0
    static func effectivePpi(pixels: Double, millimeters: Double) -> Double {
        guard pixels.isFinite, millimeters.isFinite, pixels > 0.0, millimeters > 0.0 else {
            return 0.0
        }
        let ppi = pixels / (millimeters / millimetersPerInch)
        return ppi.isFinite ? ppi : 0.0
    }

    /// 相对 PPI 差值：`abs(ppiA - ppiB) / max(ppiA, ppiB)`；非法输入安全返回 0
    static func relativePpiDifference(_ ppiA: Double, _ ppiB: Double) -> Double {
        guard ppiA.isFinite, ppiB.isFinite, ppiA > 0.0, ppiB > 0.0 else {
            return 0.0
        }
        let denom = max(ppiA, ppiB)
        guard denom > 0.0 else { return 0.0 }
        let diff = abs(ppiA - ppiB) / denom
        return diff.isFinite ? diff : 0.0
    }

    /// 当任意一对同主机（`intraHost`）相邻本机屏的有效 PPI 差严格大于 `threshold`（默认 `5%`）时推荐开启本地接缝重映射
    static func shouldRecommendLocalSeamWarp(
        displays: [LocalSeamDisplay],
        localHostId: String? = nil,
        threshold: Double = defaultPpiRecommendationThreshold,
        touchGapMaxMm: Double = PeerLayoutEngine.seamTouchGapMaxMm,
        minOverlapMm: Double = PeerLayoutEngine.seamMinOverlapMm
    ) -> Bool {
        let seams = resolveIntraHostSeams(
            displays: displays,
            localHostId: localHostId,
            touchGapMaxMm: touchGapMaxMm,
            minOverlapMm: minOverlapMm
        )
        guard !seams.isEmpty else { return false }

        var byId: [String: LocalSeamDisplay] = [:]
        for d in displays where d.isActive {
            byId["\(d.hostId)#\(d.displayKey)"] = d
        }

        let safeThreshold = max(0.0, threshold.isFinite ? threshold : defaultPpiRecommendationThreshold)
        for seam in seams {
            guard let a = byId["\(seam.hostId)#\(seam.displayAKey)"],
                  let b = byId["\(seam.hostId)#\(seam.displayBKey)"] else {
                continue
            }
            let diffX = relativePpiDifference(a.effectivePpiX, b.effectivePpiX)
            let diffY = relativePpiDifference(a.effectivePpiY, b.effectivePpiY)
            if max(diffX, diffY) > safeThreshold + ppiThresholdEpsilon {
                return true
            }
        }
        return false
    }

    /// 基于 `UnifiedDisplayPlacement` 判定是否推荐开启本地接缝重映射（仅检查 `intraHost` 相邻屏，忽略跨机屏）
    static func shouldRecommendLocalSeamWarp(
        displays: [UnifiedDisplayPlacement],
        localHostId: String? = nil,
        threshold: Double = defaultPpiRecommendationThreshold
    ) -> Bool {
        let converted = displays.map { p in
            LocalSeamDisplay(
                hostId: p.hostId,
                displayKey: p.displayKey,
                boundsX: 0.0,
                boundsY: 0.0,
                boundsW: p.logicalW,
                boundsH: p.logicalH,
                xMm: p.xMm,
                yMm: p.yMm,
                widthMm: p.widthMm,
                heightMm: p.heightMm,
                isActive: true
            )
        }
        return shouldRecommendLocalSeamWarp(
            displays: converted,
            localHostId: localHostId,
            threshold: threshold
        )
    }

    /// 基于本机 `PeerDisplayDescriptor`（OS 坐标邻接）判定是否推荐开启本地接缝重映射
    static func shouldRecommendLocalSeamWarp(
        displays: [PeerDisplayDescriptor],
        threshold: Double = defaultPpiRecommendationThreshold
    ) -> Bool {
        let active = displays.filter { $0.isActive }
        guard active.count >= 2 else { return false }

        let safeThreshold = max(0.0, threshold.isFinite ? threshold : defaultPpiRecommendationThreshold)
        let osEdgeTouchTolerancePx = 2.0

        for i in 0..<(active.count - 1) {
            for j in (i + 1)..<active.count {
                let a = active[i]
                let b = active[j]
                let aW = a.boundsW > 0 ? a.boundsW : Double(a.pixelWidth)
                let aH = a.boundsH > 0 ? a.boundsH : Double(a.pixelHeight)
                let bW = b.boundsW > 0 ? b.boundsW : Double(b.pixelWidth)
                let bH = b.boundsH > 0 ? b.boundsH : Double(b.pixelHeight)
                guard aW > 0, aH > 0, bW > 0, bH > 0 else { continue }

                let vOverlap = min(a.boundsY + aH, b.boundsY + bH) - max(a.boundsY, b.boundsY)
                let hOverlap = min(a.boundsX + aW, b.boundsX + bW) - max(a.boundsX, b.boundsX)

                let verticallyAdjacent = vOverlap > 0.0 && (
                    abs((a.boundsX + aW) - b.boundsX) <= osEdgeTouchTolerancePx ||
                    abs((b.boundsX + bW) - a.boundsX) <= osEdgeTouchTolerancePx
                )
                let horizontallyAdjacent = hOverlap > 0.0 && (
                    abs((a.boundsY + aH) - b.boundsY) <= osEdgeTouchTolerancePx ||
                    abs((b.boundsY + bH) - a.boundsY) <= osEdgeTouchTolerancePx
                )
                guard verticallyAdjacent || horizontallyAdjacent else { continue }

                let ppiAX = effectivePpi(pixels: aW, millimeters: a.orientedWidthMm)
                let ppiBX = effectivePpi(pixels: bW, millimeters: b.orientedWidthMm)
                let ppiAY = effectivePpi(pixels: aH, millimeters: a.orientedHeightMm)
                let ppiBY = effectivePpi(pixels: bH, millimeters: b.orientedHeightMm)
                if max(relativePpiDifference(ppiAX, ppiBX), relativePpiDifference(ppiAY, ppiBY))
                    > safeThreshold + ppiThresholdEpsilon {
                    return true
                }
            }
        }
        return false
    }

    // MARK: - 同主机（intraHost）接缝解析与物理毫米线性重映射

    /// 解析仅属于同一主机（`intraHost`）的相邻物理接缝；自动过滤跨机屏与非活跃屏
    static func resolveIntraHostSeams(
        displays: [LocalSeamDisplay],
        localHostId: String? = nil,
        touchGapMaxMm: Double = PeerLayoutEngine.seamTouchGapMaxMm,
        minOverlapMm: Double = PeerLayoutEngine.seamMinOverlapMm
    ) -> [LocalIntraHostSeam] {
        var seen = Set<String>()
        var filtered: [LocalSeamDisplay] = []
        filtered.reserveCapacity(displays.count)

        for d in displays {
            guard d.isActive,
                  !d.hostId.isEmpty,
                  !d.displayKey.isEmpty,
                  d.widthMm.isFinite, d.heightMm.isFinite,
                  d.widthMm > 0.0, d.heightMm > 0.0,
                  d.xMm.isFinite, d.yMm.isFinite else {
                continue
            }
            if let localHostId, !localHostId.isEmpty, d.hostId != localHostId {
                continue
            }
            guard seen.insert(d.id).inserted else { continue }
            filtered.append(d)
        }

        guard filtered.count >= 2 else { return [] }

        let safeGapMax = max(0.0, touchGapMaxMm.isFinite ? touchGapMaxMm : PeerLayoutEngine.seamTouchGapMaxMm)
        let safeOverlapMin = max(0.0, minOverlapMm.isFinite ? minOverlapMm : PeerLayoutEngine.seamMinOverlapMm)

        var seams: [LocalIntraHostSeam] = []
        for i in 0..<(filtered.count - 1) {
            for j in (i + 1)..<filtered.count {
                // 严格限制仅处理同主机（intraHost）接缝，绝不干预跨机接缝
                guard filtered[i].hostId == filtered[j].hostId else { continue }

                let firstIsI = filtered[i].displayKey <= filtered[j].displayKey
                let a = firstIsI ? filtered[i] : filtered[j]
                let b = firstIsI ? filtered[j] : filtered[i]

                let vOverlapStart = max(a.yMm, b.yMm)
                let vOverlapEnd = min(a.maxYMm, b.maxYMm)
                let vOverlap = vOverlapEnd - vOverlapStart

                let hOverlapStart = max(a.xMm, b.xMm)
                let hOverlapEnd = min(a.maxXMm, b.maxXMm)
                let hOverlap = hOverlapEnd - hOverlapStart

                struct Candidate {
                    let axis: WorkspaceSeamAxis
                    let edgeA: PeerScreenEdge
                    let edgeB: PeerScreenEdge
                    let gapMm: Double
                    let overlapStartMm: Double
                    let overlapEndMm: Double
                }

                var candidates: [Candidate] = []
                if vOverlap >= safeOverlapMin {
                    let gapRight = abs(b.xMm - a.maxXMm)
                    if gapRight <= safeGapMax {
                        candidates.append(Candidate(
                            axis: .vertical, edgeA: .right, edgeB: .left,
                            gapMm: gapRight, overlapStartMm: vOverlapStart, overlapEndMm: vOverlapEnd
                        ))
                    }
                    let gapLeft = abs(a.xMm - b.maxXMm)
                    if gapLeft <= safeGapMax {
                        candidates.append(Candidate(
                            axis: .vertical, edgeA: .left, edgeB: .right,
                            gapMm: gapLeft, overlapStartMm: vOverlapStart, overlapEndMm: vOverlapEnd
                        ))
                    }
                }
                if hOverlap >= safeOverlapMin {
                    let gapBottom = abs(b.yMm - a.maxYMm)
                    if gapBottom <= safeGapMax {
                        candidates.append(Candidate(
                            axis: .horizontal, edgeA: .bottom, edgeB: .top,
                            gapMm: gapBottom, overlapStartMm: hOverlapStart, overlapEndMm: hOverlapEnd
                        ))
                    }
                    let gapTop = abs(a.yMm - b.maxYMm)
                    if gapTop <= safeGapMax {
                        candidates.append(Candidate(
                            axis: .horizontal, edgeA: .top, edgeB: .bottom,
                            gapMm: gapTop, overlapStartMm: hOverlapStart, overlapEndMm: hOverlapEnd
                        ))
                    }
                }

                guard let best = candidates.min(by: { lhs, rhs in
                    if abs(lhs.gapMm - rhs.gapMm) > 1e-6 {
                        return lhs.gapMm < rhs.gapMm
                    }
                    return (lhs.overlapEndMm - lhs.overlapStartMm) > (rhs.overlapEndMm - rhs.overlapStartMm)
                }) else {
                    continue
                }

                let seamId = "\(a.hostId)#\(a.displayKey):\(best.edgeA.rawValue)->\(b.hostId)#\(b.displayKey):\(best.edgeB.rawValue)"
                seams.append(LocalIntraHostSeam(
                    seamId: seamId,
                    hostId: a.hostId,
                    axis: best.axis,
                    displayAKey: a.displayKey,
                    displayBKey: b.displayKey,
                    edgeOnA: best.edgeA,
                    edgeOnB: best.edgeB,
                    overlapStartMm: best.overlapStartMm,
                    overlapEndMm: best.overlapEndMm,
                    gapMm: best.gapMm
                ))
            }
        }
        seams.sort { $0.seamId < $1.seamId }
        return seams
    }

    /// 物理毫米坐标 `uMm` 线性映射到目标屏坐标：
    /// `dstCoord = dstOrigin + clamp((uMm - dstStartMm) / dstExtentMm, 0, 1) * dstExtent`
    /// 对 `dstExtentMm <= 0`、`dstExtent <= 0` 或非有限值安全兜底返回 `nil`，严禁产生 `NaN` / `Inf`。
    static func mapPhysicalMmToTarget(
        uMm: Double,
        targetOrigin: Double,
        targetExtent: Double,
        targetStartMm: Double,
        targetExtentMm: Double
    ) -> Double? {
        guard uMm.isFinite,
              targetOrigin.isFinite,
              targetExtent.isFinite,
              targetStartMm.isFinite,
              targetExtentMm.isFinite,
              targetExtent > 0.0,
              targetExtentMm > 0.0 else {
            return nil
        }
        let ratio = PeerLayoutEngine.clamp((uMm - targetStartMm) / targetExtentMm, min: 0.0, max: 1.0)
        let mapped = targetOrigin + ratio * targetExtent
        return mapped.isFinite ? mapped : nil
    }

    /// 将源屏沿接缝轴的坐标换算为全局物理毫米 `uMm`，再线性映射到目标屏坐标（零 `NaN`/`Inf` 保证）
    static func mapSourceCoordToTarget(
        sourceCoord: Double,
        sourceOrigin: Double,
        sourceExtent: Double,
        sourceStartMm: Double,
        sourceExtentMm: Double,
        targetOrigin: Double,
        targetExtent: Double,
        targetStartMm: Double,
        targetExtentMm: Double
    ) -> (mappedMm: Double, targetCoord: Double)? {
        guard sourceCoord.isFinite,
              sourceOrigin.isFinite,
              sourceExtent.isFinite,
              sourceStartMm.isFinite,
              sourceExtentMm.isFinite,
              sourceExtent > 0.0,
              sourceExtentMm > 0.0 else {
            return nil
        }
        let srcRatio = PeerLayoutEngine.clamp((sourceCoord - sourceOrigin) / sourceExtent, min: 0.0, max: 1.0)
        let uMm = sourceStartMm + srcRatio * sourceExtentMm
        guard uMm.isFinite,
              let targetCoord = mapPhysicalMmToTarget(
                uMm: uMm,
                targetOrigin: targetOrigin,
                targetExtent: targetExtent,
                targetStartMm: targetStartMm,
                targetExtentMm: targetExtentMm
              ) else {
            return nil
        }
        return (uMm, targetCoord)
    }

    // MARK: - 拓扑更新与运行时状态管理

    /// 更新本机显示器集合并重新解析 `intraHost` 接缝（自动过滤非 `localHostId` 屏幕）
    mutating func updateDisplays(_ newDisplays: [LocalSeamDisplay], localHostId: String) {
        self.localHostId = localHostId
        let scoped = newDisplays.filter { d in
            d.isActive && (localHostId.isEmpty || d.hostId == localHostId)
        }
        self.displays = scoped
        self.intraHostSeams = Self.resolveIntraHostSeams(
            displays: scoped,
            localHostId: localHostId.isEmpty ? nil : localHostId,
            touchGapMaxMm: config.seamTouchGapMaxMm,
            minOverlapMm: config.seamMinOverlapMm
        )
        // 若此前追踪的屏幕已不在当前拓扑中，重置追踪避免悬空状态
        let validKeys = Set(scoped.map { $0.displayKey })
        if let lastKey = lastDisplayKey, !validKeys.contains(lastKey) {
            resetTracking()
        } else if let latch = activeLatch,
                  !validKeys.contains(latch.sourceDisplayKey) || !validKeys.contains(latch.targetDisplayKey) {
            activeLatch = nil
        }
    }

    /// 直接从 `UnifiedWorkspaceLayout` 与本机 `PeerHostTopology` 同步本机接缝拓扑
    mutating func updateLayout(_ layout: UnifiedWorkspaceLayout, localTopology: PeerHostTopology) {
        let localDisplays = LocalSeamDisplay.buildLocalDisplays(layout: layout, localTopology: localTopology)
        updateDisplays(localDisplays, localHostId: localTopology.hostId)
    }

    mutating func resetTracking() {
        lastPoint = nil
        lastDisplayKey = nil
        activeLatch = nil
    }

    // MARK: - 指针移动处理（带 Soft KVM 静音门控 + 防回弹冷却窗 + 方向滞回）

    /// 使用 `SoftKvmState` 处理一次本机指针移动事件
    mutating func processCursorMove(
        to currentPoint: CGPoint,
        nowMs: Int64,
        softKvmState: SoftKvmState,
        isHittingCrossDeviceSeam: Bool = false
    ) -> LocalSeamWarpResult? {
        processCursorMove(
            to: currentPoint,
            nowMs: nowMs,
            isSuppressedBySoftKvm: Self.isSuppressed(
                by: softKvmState,
                isHittingCrossDeviceSeam: isHittingCrossDeviceSeam
            )
        )
    }

    /// 处理一次本机指针移动事件：
    /// - 当 `isSuppressedBySoftKvm == true` 时 100% 静音让位（立即返回 `nil`，不修改坐标、不污染任何内部状态）；
    /// - 当检测到跨越本机 `intraHost` 接缝且通过冷却窗与方向滞回门控时，返回精确重映射后的目标坐标。
    mutating func processCursorMove(
        to currentPoint: CGPoint,
        nowMs: Int64,
        isSuppressedBySoftKvm: Bool
    ) -> LocalSeamWarpResult? {
        // 1. Soft KVM 互斥门控：处于 CrossedToPeer / ControlledByPeer 或命中跨机共享边时静音让位并清空追踪基准，
        // 避免返回 Locked/ArmedLocal 时拿跨屏前旧坐标误触发接缝跳转
        if isSuppressedBySoftKvm {
            lastPoint = nil
            lastDisplayKey = nil
            return nil
        }
        guard isEnabled else {
            lastPoint = nil
            lastDisplayKey = nil
            return nil
        }
        guard currentPoint.x.isFinite,
              currentPoint.y.isFinite else {
            return nil
        }

        guard let currentDisplay = displayContaining(currentPoint) else {
            return nil
        }

        // 2. 更新现有方向滞回锁存（指针朝目标屏或源屏远离接缝 >= hysteresisDistancePx 后解除滞回）
        updateHysteresisLatch(on: currentDisplay, point: currentPoint)

        guard let prevPoint = lastPoint,
              let prevDisplayKey = lastDisplayKey else {
            lastPoint = currentPoint
            lastDisplayKey = currentDisplay.displayKey
            return nil
        }

        // 同一块屏幕内部移动：仅刷新指针记录
        if prevDisplayKey == currentDisplay.displayKey {
            lastPoint = currentPoint
            return nil
        }

        // 3. 跨屏移动：查找源屏与目标屏之间的 `intraHost` 接缝
        guard let srcDisplay = display(forKey: prevDisplayKey),
              let (seam, sourceEdge, targetEdge) = findIntraHostSeam(from: srcDisplay.displayKey, to: currentDisplay.displayKey) else {
            lastPoint = currentPoint
            lastDisplayKey = currentDisplay.displayKey
            return nil
        }

        // 4. 防回弹冷却窗 + 方向滞回检查
        if let latch = activeLatch {
            let elapsedMs = nowMs >= latch.warpTimestampMs ? (nowMs - latch.warpTimestampMs) : 0
            let inCooldown = elapsedMs < config.cooldownMs

            let isSameSeam = (latch.seamId == seam.seamId)
            if inCooldown && isSameSeam {
                // 冷却窗内同一接缝严禁再次重映射
                lastPoint = currentPoint
                lastDisplayKey = currentDisplay.displayKey
                return nil
            }
            if isSameSeam && !latch.hasClearedHysteresis {
                // 尚未远离接缝超过滞回距离：无论正向还是反向抖动均静音不重映射
                lastPoint = currentPoint
                lastDisplayKey = currentDisplay.displayKey
                return nil
            }
        }

        // 5. 计算跨接缝坐标并执行物理毫米线性映射
        guard let warped = computeWarpedPoint(
            prevPoint: prevPoint,
            currentPoint: currentPoint,
            source: srcDisplay,
            target: currentDisplay,
            axis: seam.axis,
            sourceEdge: sourceEdge,
            targetEdge: targetEdge
        ) else {
            lastPoint = currentPoint
            lastDisplayKey = currentDisplay.displayKey
            return nil
        }

        let deltaAlongSeam: Double = (seam.axis == .vertical)
            ? Double(warped.point.y - currentPoint.y)
            : Double(warped.point.x - currentPoint.x)

        if abs(deltaAlongSeam) < config.minWarpDeltaPx {
            lastPoint = currentPoint
            lastDisplayKey = currentDisplay.displayKey
            return nil
        }

        // 6. 生效重映射：记录目标屏与接缝方向，开启防回弹冷却窗 + 方向滞回锁存
        let entryDepth = currentDisplay.depthFromEdge(targetEdge, point: warped.point)
        let alreadyCleared = config.hysteresisDistancePx <= 0.0 || entryDepth >= config.hysteresisDistancePx

        activeLatch = LocalSeamHysteresisLatch(
            seamId: seam.seamId,
            sourceDisplayKey: srcDisplay.displayKey,
            targetDisplayKey: currentDisplay.displayKey,
            sourceExitEdge: sourceEdge,
            targetEntryEdge: targetEdge,
            warpTimestampMs: nowMs,
            hasClearedHysteresis: alreadyCleared
        )
        lastPoint = warped.point
        lastDisplayKey = currentDisplay.displayKey

        return LocalSeamWarpResult(
            sourceDisplayKey: srcDisplay.displayKey,
            targetDisplayKey: currentDisplay.displayKey,
            seamId: seam.seamId,
            axis: seam.axis,
            sourceEdge: sourceEdge,
            targetEdge: targetEdge,
            mappedPhysicalMm: warped.mappedMm,
            warpedPoint: warped.point,
            originalPoint: currentPoint,
            deltaAlongSeamPx: deltaAlongSeam
        )
    }

    // MARK: - 内部几何辅助

    private func display(forKey key: String) -> LocalSeamDisplay? {
        displays.first { $0.displayKey == key }
    }

    private func displayContaining(_ point: CGPoint) -> LocalSeamDisplay? {
        if let exact = displays.first(where: { $0.contains(point) }) {
            return exact
        }
        return displays.first(where: { $0.containsInclusive(point) })
    }

    private func findIntraHostSeam(
        from sourceKey: String,
        to targetKey: String
    ) -> (seam: LocalIntraHostSeam, sourceEdge: PeerScreenEdge, targetEdge: PeerScreenEdge)? {
        for seam in intraHostSeams {
            if let edges = seam.edges(from: sourceKey, to: targetKey) {
                return (seam, edges.sourceEdge, edges.targetEdge)
            }
        }
        return nil
    }

    private mutating func updateHysteresisLatch(on display: LocalSeamDisplay, point: CGPoint) {
        guard var latch = activeLatch else { return }
        if display.displayKey == latch.targetDisplayKey {
            let depth = display.depthFromEdge(latch.targetEntryEdge, point: point)
            if depth >= config.hysteresisDistancePx {
                latch.hasClearedHysteresis = true
                activeLatch = latch
            }
        } else if display.displayKey == latch.sourceDisplayKey {
            let depth = display.depthFromEdge(latch.sourceExitEdge, point: point)
            if depth >= config.hysteresisDistancePx {
                latch.hasClearedHysteresis = true
                activeLatch = latch
            }
        } else {
            // 进入第三块屏幕，解除旧接缝滞回锁存
            activeLatch = nil
        }
    }

    private func computeWarpedPoint(
        prevPoint: CGPoint,
        currentPoint: CGPoint,
        source: LocalSeamDisplay,
        target: LocalSeamDisplay,
        axis: WorkspaceSeamAxis,
        sourceEdge: PeerScreenEdge,
        targetEdge: PeerScreenEdge
    ) -> (point: CGPoint, mappedMm: Double)? {
        let inset = config.entryInsetPx

        switch axis {
        case .vertical:
            // 左右接缝：计算线段 prevPoint -> currentPoint 与源屏出口垂直边的交点 Y
            let edgeX: Double = (sourceEdge == .right) ? source.maxBoundsX : source.boundsX
            let dx = Double(currentPoint.x - prevPoint.x)
            let crossY: Double
            if abs(dx) > 1e-6 {
                let t = PeerLayoutEngine.clamp((edgeX - Double(prevPoint.x)) / dx, min: 0.0, max: 1.0)
                crossY = Double(prevPoint.y) + t * Double(currentPoint.y - prevPoint.y)
            } else {
                crossY = Double(prevPoint.y)
            }

            guard let mapped = Self.mapSourceCoordToTarget(
                sourceCoord: crossY,
                sourceOrigin: source.boundsY,
                sourceExtent: source.boundsH,
                sourceStartMm: source.yMm,
                sourceExtentMm: source.heightMm,
                targetOrigin: target.boundsY,
                targetExtent: target.boundsH,
                targetStartMm: target.yMm,
                targetExtentMm: target.heightMm
            ) else {
                return nil
            }

            let safeInset = min(inset, target.boundsW * 0.25)
            let minTargetX = target.boundsX + safeInset
            let maxTargetX = max(minTargetX, target.maxBoundsX - safeInset)
            let preferredX: Double
            if targetEdge == .left {
                preferredX = max(Double(currentPoint.x), minTargetX)
            } else {
                preferredX = min(Double(currentPoint.x), maxTargetX)
            }
            let clampedX = PeerLayoutEngine.clamp(preferredX, min: minTargetX, max: maxTargetX)
            let maxValidY = target.boundsH > 1.0 ? (target.maxBoundsY - 1.0) : target.maxBoundsY
            let clampedY = PeerLayoutEngine.clamp(mapped.targetCoord, min: target.boundsY, max: maxValidY)
            guard clampedX.isFinite, clampedY.isFinite else { return nil }
            return (CGPoint(x: clampedX, y: clampedY), mapped.mappedMm)

        case .horizontal:
            // 上下接缝：计算线段 prevPoint -> currentPoint 与源屏出口水平边的交点 X
            let edgeY: Double = (sourceEdge == .bottom) ? source.maxBoundsY : source.boundsY
            let dy = Double(currentPoint.y - prevPoint.y)
            let crossX: Double
            if abs(dy) > 1e-6 {
                let t = PeerLayoutEngine.clamp((edgeY - Double(prevPoint.y)) / dy, min: 0.0, max: 1.0)
                crossX = Double(prevPoint.x) + t * Double(currentPoint.x - prevPoint.x)
            } else {
                crossX = Double(prevPoint.x)
            }

            guard let mapped = Self.mapSourceCoordToTarget(
                sourceCoord: crossX,
                sourceOrigin: source.boundsX,
                sourceExtent: source.boundsW,
                sourceStartMm: source.xMm,
                sourceExtentMm: source.widthMm,
                targetOrigin: target.boundsX,
                targetExtent: target.boundsW,
                targetStartMm: target.xMm,
                targetExtentMm: target.widthMm
            ) else {
                return nil
            }

            let safeInset = min(inset, target.boundsH * 0.25)
            let minTargetY = target.boundsY + safeInset
            let maxTargetY = max(minTargetY, target.maxBoundsY - safeInset)
            let preferredY: Double
            if targetEdge == .top {
                preferredY = max(Double(currentPoint.y), minTargetY)
            } else {
                preferredY = min(Double(currentPoint.y), maxTargetY)
            }
            let maxValidX = target.boundsW > 1.0 ? (target.maxBoundsX - 1.0) : target.maxBoundsX
            let clampedX = PeerLayoutEngine.clamp(mapped.targetCoord, min: target.boundsX, max: maxValidX)
            let clampedY = PeerLayoutEngine.clamp(preferredY, min: minTargetY, max: maxTargetY)
            guard clampedX.isFinite, clampedY.isFinite else { return nil }
            return (CGPoint(x: clampedX, y: clampedY), mapped.mappedMm)
        }
    }
}
