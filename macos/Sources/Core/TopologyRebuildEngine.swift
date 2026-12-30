import ColorSync
import CoreGraphics
import Darwin
import Foundation
import IOKit

// MARK: - (A) 实时系统显示拓扑快照与 IOKit 物理链路探测

/// 当前 macOS 外接显示拓扑只读快照（仅做只读采样，不做任何后台监听或自动触发）
struct MacTopologySnapshot: Equatable, Sendable {
    /// `CGGetOnlineDisplayList` 中所有 `CGDisplayIsBuiltin(id) == 0` 的在线外接屏 ID
    let externalDisplayIds: [CGDirectDisplayID]
    /// IOKit 中 `Transport.Downstream == "HDMI"` 的在线外接帧缓冲数量
    let activeHdmiCount: Int
    /// IOKit 中 `Transport.Downstream == "DP"` 的在线外接帧缓冲数量
    let activeDpCount: Int

    init(
        externalDisplayIds: [CGDirectDisplayID],
        activeHdmiCount: Int,
        activeDpCount: Int
    ) {
        self.externalDisplayIds = externalDisplayIds
        self.activeHdmiCount = max(0, activeHdmiCount)
        self.activeDpCount = max(0, activeDpCount)
    }

    var externalCount: Int { externalDisplayIds.count }
    var hasDpExternal: Bool { activeDpCount > 0 }
    var hasHdmiExternal: Bool { activeHdmiCount > 0 }
}

/// macOS CoreGraphics + IOKit 显示物理链路只读探测器
enum DisplayTransportInspector {
    private typealias CoreDisplayInfoFn = @convention(c) (CGDirectDisplayID) -> Unmanaged<CFDictionary>?

    private static let coreDisplayInfoFn: CoreDisplayInfoFn? = {
        let rtldDefault = UnsafeMutableRawPointer(bitPattern: -2)
        let coreDisplay = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY)
        guard let sym = coreDisplay.flatMap({ dlsym($0, "CoreDisplay_DisplayCreateInfoDictionary") })
            ?? dlsym(rtldDefault, "CoreDisplay_DisplayCreateInfoDictionary") else {
            return nil
        }
        return unsafeBitCast(sym, to: CoreDisplayInfoFn.self)
    }()

    /// 采集当前系统的智能外接显示器列表及扣除普通非智能外接屏后的物理链路（HDMI / DP）数量
    static func captureSnapshot() -> MacTopologySnapshot {
        let partitioned = captureOnlineExternalDisplayIdsPartitioned()
        let ioKitData = captureIOKitFramebuffers()
        let rawCounts = countTransports(downstreams: ioKitData.downstreams)

        let smartTransports = partitioned.smart.map {
            resolveTransportFamily(for: $0, framebuffers: ioKitData.framebuffers)
        }
        let nonSmartTransports = partitioned.nonSmart.map {
            resolveTransportFamily(for: $0, framebuffers: ioKitData.framebuffers)
        }
        let adjusted = adjustedSmartTransportCounts(
            rawCounts: rawCounts,
            smartDisplayTransports: smartTransports,
            nonSmartExternalTransports: nonSmartTransports
        )
        return MacTopologySnapshot(
            externalDisplayIds: partitioned.smart,
            activeHdmiCount: adjusted.hdmi,
            activeDpCount: adjusted.dp
        )
    }

    /// Cross-device handoff requires a fresh, active scanout and a stable identity.
    /// Never count cached descriptors, soft-off slots or unrelated displays as proof.
    static func observeHandoff(id: String) -> HandoffFrame {
        let outputs = captureOnlineExternalDisplayIdsPartitioned().smart
        let io = captureIOKitFramebuffers()
        let active = outputs.compactMap { display -> HandoffFrame.Output? in
            guard CGDisplayIsActive(display) != 0, CGDisplayIsOnline(display) != 0,
                  CGDisplayIsAsleep(display) == 0, CGDisplayIsInMirrorSet(display) == 0,
                  let mode = CGDisplayCopyDisplayMode(display), mode.pixelWidth > 1, mode.pixelHeight > 1,
                  let uuid = CGDisplayCreateUUIDFromDisplayID(display)?.takeRetainedValue(),
                  let rawKey = CFUUIDCreateString(nil, uuid) as String?,
                  let key = DisplayIdentityMapper.normalizeUUID(rawKey) else { return nil }
            return HandoffFrame.Output(key: key,
                transport: resolveTransportFamily(for: display, framebuffers: io.framebuffers))
        }
        var ids = [CGDirectDisplayID](repeating: 0, count: 32)
        var count: UInt32 = 0
        let builtin = CGGetActiveDisplayList(UInt32(ids.count), &ids, &count) == .success
            && ids.prefix(Int(count)).contains { CGDisplayIsBuiltin($0) != 0 && CGDisplayIsAsleep($0) == 0 }
        return HandoffFrame.observation(id: id, active: active, builtin: builtin)
    }

    /// 从已解析的 `[SystemDisplayInfo]` 构建仅含白名单智能外接屏的拓扑快照（纯函数，便于单测与上层复用）
    static func captureSnapshot(from displays: [SystemDisplayInfo]) -> MacTopologySnapshot {
        let onlineSmart = displays.filter { $0.isOnline && $0.isSmartMonitor }
        let hdmi = onlineSmart.filter { $0.transportFamily == .hdmi }.count
        let dp = onlineSmart.filter { $0.transportFamily == .dp }.count
        return MacTopologySnapshot(
            externalDisplayIds: onlineSmart.map(\.id),
            activeHdmiCount: hdmi,
            activeDpCount: dp
        )
    }

    /// 从 IOKit 原始外接链路计数中扣除普通非智能外接屏（如 `0x61A9:0x27B2`）占用的 HDMI/DP 链路，
    /// 防止普通外接屏干扰拓扑重建的链路判断与收敛计数（纯函数，便于单测）。
    static func adjustedSmartTransportCounts(
        rawCounts: (hdmi: Int, dp: Int),
        smartDisplayTransports: [DisplayTransportFamily?],
        nonSmartExternalTransports: [DisplayTransportFamily?]
    ) -> (hdmi: Int, dp: Int) {
        guard !smartDisplayTransports.isEmpty else {
            return (0, 0)
        }

        let knownSmartHdmi = smartDisplayTransports.filter { $0 == .hdmi }.count
        let knownSmartDp = smartDisplayTransports.filter { $0 == .dp }.count
        let unknownSmartCount = smartDisplayTransports.filter { $0 == nil }.count

        // 所有在线智能屏均已精确识别到物理链路族时，直接采用智能屏链路统计（彻底隔离普通外接屏）
        if unknownSmartCount == 0 {
            return (knownSmartHdmi, knownSmartDp)
        }

        // 部分智能屏链路族未知时，从 IOKit 原始总数中扣除已知普通外接屏占用的链路，且不低于已知智能屏数量
        let knownNonSmartHdmi = nonSmartExternalTransports.filter { $0 == .hdmi }.count
        let knownNonSmartDp = nonSmartExternalTransports.filter { $0 == .dp }.count
        let deductedHdmi = max(knownSmartHdmi, max(0, rawCounts.hdmi - knownNonSmartHdmi))
        let deductedDp = max(knownSmartDp, max(0, rawCounts.dp - knownNonSmartDp))
        return (deductedHdmi, deductedDp)
    }

    /// 统计 `Transport.Downstream` 原始字符串列表中的 HDMI / DP 数量（纯函数，便于单测）
    static func countTransports(downstreams: [String]) -> (hdmi: Int, dp: Int) {
        var hdmi = 0
        var dp = 0
        for raw in downstreams {
            switch raw.trimmingCharacters(in: .whitespacesAndNewlines).uppercased() {
            case "HDMI":
                hdmi += 1
            case "DP":
                dp += 1
            default:
                break
            }
        }
        return (hdmi, dp)
    }

    private static func captureOnlineExternalDisplayIdsPartitioned() -> (smart: [CGDirectDisplayID], nonSmart: [CGDirectDisplayID]) {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success, count > 0 else {
            return ([], [])
        }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else {
            return ([], [])
        }
        var smart: [CGDirectDisplayID] = []
        var nonSmart: [CGDirectDisplayID] = []
        for id in ids.prefix(Int(count)) where CGDisplayIsBuiltin(id) == 0 {
            // 仅统计白名单智能外接屏：普通外接屏（如 0x61A9:0x27B2）单独归入 nonSmart 供链路扣除
            if SmartMonitorCatalog.isSupportedSmartMonitor(
                vendorId: CGDisplayVendorNumber(id),
                modelId: CGDisplayModelNumber(id)
            ) {
                smart.append(id)
            } else {
                nonSmart.append(id)
            }
        }
        return (smart, nonSmart)
    }

    private struct FramebufferEntry {
        let normalizedPath: String
        let downstream: String
    }

    private static func captureIOKitFramebuffers() -> (downstreams: [String], framebuffers: [FramebufferEntry]) {
        var downstreams: [String] = []
        var framebuffers: [FramebufferEntry] = []
        var matchedAnyFramebuffer = false

        // 优先直接匹配 Apple Silicon 帧缓冲 IOMobileFramebuffer（含 IOMobileFramebufferShim 子类）
        if let matching = IOServiceMatching("IOMobileFramebuffer") {
            var iterator: io_iterator_t = 0
            if IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS {
                defer { IOObjectRelease(iterator) }
                var entry = IOIteratorNext(iterator)
                while entry != 0 {
                    matchedAnyFramebuffer = true
                    if let downstream = readDownstreamTransport(from: entry) {
                        downstreams.append(downstream)
                        if let path = normalizedRegistryPath(for: entry) {
                            framebuffers.append(FramebufferEntry(normalizedPath: path, downstream: downstream))
                        }
                    }
                    IOObjectRelease(entry)
                    entry = IOIteratorNext(iterator)
                }
            }
        }

        // 兼容回退：若当前平台无 IOMobileFramebuffer 服务（如部分 Intel/特殊驱动），遍历 IOService 树查找 Transport 字典
        if !matchedAnyFramebuffer {
            var fallbackIterator: io_iterator_t = 0
            let kr = IORegistryCreateIterator(
                kIOMainPortDefault,
                kIOServicePlane,
                IOOptionBits(kIORegistryIterateRecursively),
                &fallbackIterator
            )
            if kr == KERN_SUCCESS {
                defer { IOObjectRelease(fallbackIterator) }
                var visitedIds = Set<UInt64>()
                var entry = IOIteratorNext(fallbackIterator)
                while entry != 0 {
                    var entryId: UInt64 = 0
                    let gotId = IORegistryEntryGetRegistryEntryID(entry, &entryId) == KERN_SUCCESS
                    if (!gotId || visitedIds.insert(entryId).inserted),
                       let downstream = readDownstreamTransport(from: entry) {
                        downstreams.append(downstream)
                        if let path = normalizedRegistryPath(for: entry) {
                            framebuffers.append(FramebufferEntry(normalizedPath: path, downstream: downstream))
                        }
                    }
                    IOObjectRelease(entry)
                    entry = IOIteratorNext(fallbackIterator)
                }
            }
        }

        return (downstreams, framebuffers)
    }

    private static func normalizedRegistryPath(for entry: io_registry_entry_t) -> String? {
        var pathBuffer = [CChar](repeating: 0, count: 512)
        guard IORegistryEntryGetPath(entry, kIOServicePlane, &pathBuffer) == KERN_SUCCESS else { return nil }
        let path = String(cString: pathBuffer)
        let normalized = path.hasPrefix("IOService:") ? String(path.dropFirst("IOService:".count)) : path
        return normalized.isEmpty ? nil : normalized
    }

    private static func resolveTransportFamily(
        for id: CGDirectDisplayID,
        framebuffers: [FramebufferEntry]
    ) -> DisplayTransportFamily? {
        guard let fn = coreDisplayInfoFn,
              let unmanaged = fn(id),
              let infoDict = unmanaged.takeRetainedValue() as? [String: Any] else {
            return nil
        }
        let sinkFlag = (infoDict["IODisplayIsHDMISink"] as? NSNumber)?.boolValue
        let location = infoDict["IODisplayLocation"] as? String
        var downstream: String?
        if let location, !location.isEmpty {
            let normalizedLocation = location.hasPrefix("IOService:")
                ? String(location.dropFirst("IOService:".count))
                : location
            if let matched = framebuffers.first(where: {
                normalizedLocation.hasPrefix($0.normalizedPath) || $0.normalizedPath.hasPrefix(normalizedLocation)
            }) {
                downstream = matched.downstream
            }
        }
        return DisplayTransportClassifier.classify(
            isHDMISink: sinkFlag,
            ioDisplayLocation: location,
            downstream: downstream
        )
    }

    /// 仅读取当前节点自身的 `Transport` 字典中的 `Downstream` 字段（避免递归读取父节点导致重复计数）
    private static func readDownstreamTransport(from entry: io_registry_entry_t) -> String? {
        guard let unmanaged = IORegistryEntryCreateCFProperty(
            entry,
            "Transport" as CFString,
            kCFAllocatorDefault,
            0
        ) else {
            return nil
        }
        let value = unmanaged.takeRetainedValue()
        guard let dict = value as? [String: Any],
              let downstream = dict["Downstream"] as? String else {
            return nil
        }
        return downstream
    }
}

// MARK: - (B) 显示器角色规划器（纯函数，100% 可单元测试）

/// 显示器在本次拓扑重建中的期望归属方（默认 `.unspecified` 保持既有双屏规划完全兼容）
enum TopologyExpectedOwnership: Equatable, Sendable {
    case unspecified
    case local
    case peer(returnSourceId: Int?)
}

/// 参与拓扑重建规划的显示器候选信息
struct TopologyMonitorCandidate: Equatable, Sendable {
    let id: UUID
    let name: String
    /// 当前输入源 ID：`23/24` 为 HDMI，`29/30` 为 DP/USB-C，`nil` 表示刚从电视主页唤醒或尚未读到
    let currentSource: Int?
    /// 关联的 macOS 物理显示器 ID
    let linkedDisplayId: CGDirectDisplayID?
    /// 是否在线可达（`bleReady || adbOnline`）
    let isReachable: Bool
    /// 本机在该显示器上锁定的物理端口（`PORT_HOST` 租约 / 自动软断开 pin）；当显示器正停留在异机输入时，
    /// 用它推断本机侧应持有的端口，避免盲目回退 `29` / `23`
    let lockedLocalPort: Int?
    /// 显示器上报的已插视频线端口集合（`nil` 表示未知；仅 `PortHostSync.detectablePorts` 内端口可被检测）
    let pluggedPorts: Set<Int>?
    /// 期望归属方：用于区分本机屏与异机屏，避免误抢 Windows 屏或对已收敛拓扑做无意义重建
    let expectedOwnership: TopologyExpectedOwnership
    /// 显式在线且处于活动输出状态；`nil` 时规划器回退至 `linkedDisplayId` 是否在 `snapshot.externalDisplayIds` 中
    let isDisplayOnlineAndActive: Bool?
    /// 是否在本机侧处于软断开状态
    let isSoftDisconnected: Bool

    init(
        id: UUID,
        name: String,
        currentSource: Int?,
        linkedDisplayId: CGDirectDisplayID?,
        isReachable: Bool,
        lockedLocalPort: Int? = nil,
        pluggedPorts: Set<Int>? = nil,
        expectedOwnership: TopologyExpectedOwnership = .unspecified,
        isDisplayOnlineAndActive: Bool? = nil,
        isSoftDisconnected: Bool = false
    ) {
        self.id = id
        self.name = name
        self.currentSource = currentSource
        self.linkedDisplayId = linkedDisplayId
        self.isReachable = isReachable
        self.lockedLocalPort = lockedLocalPort
        self.pluggedPorts = pluggedPorts
        self.expectedOwnership = expectedOwnership
        self.isDisplayOnlineAndActive = isDisplayOnlineAndActive
        self.isSoftDisconnected = isSoftDisconnected
    }
}

/// 拓扑重建角色规划结果
enum TopologyRebuildPlan: Equatable, Sendable {
    case insufficientMonitors(reason: String)
    /// 所有期望属本机的可达显示器已在线且活动，直接短路成功，避免多余 HPD 抖动
    case alreadyConverged(onlineLocalMonitorIds: [UUID])
    /// 本机无在线持锁外接屏且仅 1 台期望属本机的显示器离线，直接唤醒单屏而不触碰异机屏
    case directWakeSingle(monitorId: UUID, targetSource: Int)
    /// HDMI 当前在线占住双管线，释放 HDMI 锁以唤醒挂起的 DP/USB-C 屏
    case hdmiAndDp(hdmiMonitorId: UUID, hdmiSource: Int, dpMonitorId: UUID, dpTargetSource: Int)
    /// DP/USB-C 当前在线占住双管线，释放 DP 锁以唤醒挂起的 HDMI 屏
    case dpAndHdmi(dpMonitorId: UUID, dpSource: Int, hdmiMonitorId: UUID, hdmiTargetSource: Int)
    /// 双 DP/USB-C 错峰重握手（先释放已在 Mac 在线的 secondMonitor，唤醒未在线的 firstMonitor）
    case dualDpStagger(firstMonitorId: UUID, firstSource: Int, secondMonitorId: UUID, secondSource: Int)
}

/// 根据显示器在线状态、输入源和 macOS 当前显示拓扑生成执行计划（纯函数）
enum TopologyRolePlanner {
    struct BorrowedPeerRestoreTarget: Equatable, Sendable {
        let monitorId: UUID
        let returnPeerSourceId: Int
    }

    static let hdmiSources: Set<Int> = [23, 24]
    static let dpSources: Set<Int> = [29, 30]

    static func isHdmiSource(_ source: Int?) -> Bool {
        guard let source else { return false }
        return hdmiSources.contains(source)
    }

    static func isDpSource(_ source: Int?) -> Bool {
        guard let source else { return false }
        return dpSources.contains(source)
    }

    /// 若计划为完成重握手临时借用了异机屏作为持锁方，返回待恢复至异机输入源的目标信息
    static func borrowedPeerRestoreTarget(
        for plan: TopologyRebuildPlan,
        candidates: [TopologyMonitorCandidate]
    ) -> BorrowedPeerRestoreTarget? {
        let heldMonitorId: UUID
        switch plan {
        case .hdmiAndDp(let hdmiMonitorId, _, _, _):
            heldMonitorId = hdmiMonitorId
        case .dpAndHdmi(let dpMonitorId, _, _, _):
            heldMonitorId = dpMonitorId
        case .dualDpStagger(_, _, let secondMonitorId, _):
            heldMonitorId = secondMonitorId
        case .insufficientMonitors, .alreadyConverged, .directWakeSingle:
            return nil
        }
        guard let candidate = candidates.first(where: { $0.id == heldMonitorId }),
              case .peer(let returnSourceId) = candidate.expectedOwnership,
              let src = returnSourceId else {
            return nil
        }
        return BorrowedPeerRestoreTarget(monitorId: candidate.id, returnPeerSourceId: src)
    }

    static func plan(
        candidates: [TopologyMonitorCandidate],
        snapshot: MacTopologySnapshot
    ) -> TopologyRebuildPlan {
        let reachable = candidates.filter(\.isReachable)

        let isOnlineOnMac: (TopologyMonitorCandidate) -> Bool = { candidate in
            if let explicit = candidate.isDisplayOnlineAndActive {
                return explicit
            }
            guard let displayId = candidate.linkedDisplayId else { return false }
            return snapshot.externalDisplayIds.contains(displayId)
        }

        let localOwned = reachable.filter {
            if case .local = $0.expectedOwnership { return true }
            return false
        }
        let nonPeerReachable = reachable.filter {
            if case .peer = $0.expectedOwnership { return false }
            return !$0.isSoftDisconnected
        }
        let targetLocalMonitors = !localOwned.isEmpty ? localOwned : nonPeerReachable
        let hasExplicitLocal = !localOwned.isEmpty

        if hasExplicitLocal || (candidates.count >= 2 && reachable.count >= 2) {
            if !targetLocalMonitors.isEmpty {
                let allOnline = targetLocalMonitors.allSatisfy(isOnlineOnMac)
                let onlinePeerCount = reachable.filter {
                    if case .peer = $0.expectedOwnership { return true }
                    return false
                }.filter(isOnlineOnMac).count
                let availableOnlineForLocal = max(0, snapshot.externalCount - onlinePeerCount)
                let allExplicitlyNotOffline = targetLocalMonitors.allSatisfy { $0.isDisplayOnlineAndActive != false }
                let knownLinkedIdsPresent = targetLocalMonitors.allSatisfy { candidate in
                    if candidate.isDisplayOnlineAndActive == true { return true }
                    guard let did = candidate.linkedDisplayId else { return true }
                    return snapshot.externalDisplayIds.contains(did)
                }
                let countCoversAll = availableOnlineForLocal >= targetLocalMonitors.count
                    && allExplicitlyNotOffline
                    && (
                        snapshot.externalCount >= 2
                        || (targetLocalMonitors.count == 1 && knownLinkedIdsPresent && targetLocalMonitors[0].linkedDisplayId != nil)
                    )
                if allOnline || countCoversAll {
                    return .alreadyConverged(onlineLocalMonitorIds: targetLocalMonitors.map(\.id))
                }
            }

            if snapshot.externalCount == 0,
               targetLocalMonitors.count == 1,
               let singleLocal = targetLocalMonitors.first,
               !isOnlineOnMac(singleLocal) {
                return .directWakeSingle(
                    monitorId: singleLocal.id,
                    targetSource: resolvedLocalSource(for: singleLocal)
                )
            }
        }

        guard candidates.count >= 2, reachable.count >= 2 else {
            return .insufficientMonitors(
                reason: "至少需要 2 台显示器已通过蓝牙或无线 ADB 连接（若某台显示器已休眠，请先按遥控器电源键点亮）"
            )
        }

        let hdmiCandidates = reachable.filter { isHdmiSource($0.currentSource) }
        let dpCandidates = reachable.filter { isDpSource($0.currentSource) }

        // 优先级 1：硬件输入源已明确区分出至少 1 台 HDMI (23/24) + 1 台 DP/USB-C (29/30)
        // 直接以显示器自身硬件输入源确定各自角色，避免 macOS 复用旧 CGDirectDisplayID 导致误判，
        // 再由 IOKit 真实物理链路数量决定当前占锁方（hold）与挂起待唤醒方（wake）。
        if !hdmiCandidates.isEmpty && !dpCandidates.isEmpty {
            if snapshot.activeDpCount >= 1 && snapshot.activeHdmiCount == 0 {
                let dp = dpCandidates.first(where: { isOnlineOnMac($0) }) ?? dpCandidates[0]
                let hdmi = hdmiCandidates.first(where: { !isOnlineOnMac($0) }) ?? hdmiCandidates[0]
                return .dpAndHdmi(
                    dpMonitorId: dp.id,
                    dpSource: dp.currentSource!,
                    hdmiMonitorId: hdmi.id,
                    hdmiTargetSource: hdmi.currentSource!
                )
            }
            if snapshot.activeHdmiCount >= 1 && snapshot.activeDpCount == 0 {
                let hdmi = hdmiCandidates.first(where: { isOnlineOnMac($0) }) ?? hdmiCandidates[0]
                let dp = dpCandidates.first(where: { !isOnlineOnMac($0) }) ?? dpCandidates[0]
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmi.currentSource!,
                    dpMonitorId: dp.id,
                    dpTargetSource: dp.currentSource!
                )
            }
            // IOKit 未明确偏向单侧（例如 0 台外接或双屏已在线重刷）
            let onlineDp = dpCandidates.first(where: { isOnlineOnMac($0) })
            let onlineHdmi = hdmiCandidates.first(where: { isOnlineOnMac($0) })
            if let dp = onlineDp, onlineHdmi == nil {
                let hdmi = hdmiCandidates.first(where: { !isOnlineOnMac($0) }) ?? hdmiCandidates[0]
                return .dpAndHdmi(
                    dpMonitorId: dp.id,
                    dpSource: dp.currentSource!,
                    hdmiMonitorId: hdmi.id,
                    hdmiTargetSource: hdmi.currentSource!
                )
            }
            let hdmi = onlineHdmi ?? hdmiCandidates[0]
            let dp = dpCandidates.first(where: { !isOnlineOnMac($0) }) ?? dpCandidates[0]
            return .hdmiAndDp(
                hdmiMonitorId: hdmi.id,
                hdmiSource: hdmi.currentSource!,
                dpMonitorId: dp.id,
                dpTargetSource: dp.currentSource!
            )
        }

        // 优先级 2：Mac IOKit 明确仅有 HDMI 在线、无 DP 在线
        if snapshot.activeHdmiCount >= 1 && snapshot.activeDpCount == 0 {
            let hdmi = reachable.first(where: { isHdmiSource($0.currentSource) && isOnlineOnMac($0) })
                ?? (snapshot.externalCount == 1 ? reachable.first(where: { isOnlineOnMac($0) }) : nil)
                ?? reachable.first(where: { isHdmiSource($0.currentSource) })
            if let hdmi {
                let peers = reachable.filter { $0.id != hdmi.id }
                if let dp = peers.first(where: { !isOnlineOnMac($0) && isDpSource($0.currentSource) })
                    ?? peers.first(where: { !isOnlineOnMac($0) })
                    ?? peers.first(where: { isDpSource($0.currentSource) })
                    ?? peers.first {
                    let hdmiSource = resolvedHdmiSource(for: hdmi)
                    let dpTargetSource = resolvedDpSource(for: dp)
                    return .hdmiAndDp(
                        hdmiMonitorId: hdmi.id,
                        hdmiSource: hdmiSource,
                        dpMonitorId: dp.id,
                        dpTargetSource: dpTargetSource
                    )
                }
            }
        }

        // 优先级 3：Mac IOKit 明确仅有 DP 在线、无 HDMI 在线
        if snapshot.activeDpCount >= 1 && snapshot.activeHdmiCount == 0 {
            // 双 DP 场景：先释放当前在线的 DP 屏，唤醒未在线的 DP 屏
            if dpCandidates.count >= 2 {
                let onlineDp = dpCandidates.first(where: { isOnlineOnMac($0) }) ?? dpCandidates[1]
                let offlineDp = dpCandidates.first(where: { $0.id != onlineDp.id && !isOnlineOnMac($0) })
                    ?? dpCandidates.first(where: { $0.id != onlineDp.id })!
                return .dualDpStagger(
                    firstMonitorId: offlineDp.id,
                    firstSource: dualDpPlanSource(for: offlineDp),
                    secondMonitorId: onlineDp.id,
                    secondSource: dualDpPlanSource(for: onlineDp)
                )
            }

            // 存在已知 HDMI 源候选（另一台为 nil，如 DP 屏尚未读到源但已作为唯一 DP 屏在 Mac 亮起）
            if let hdmi = hdmiCandidates.first(where: { !isOnlineOnMac($0) }) ?? hdmiCandidates.first,
               let hdmiSource = hdmi.currentSource {
                let peers = reachable.filter { $0.id != hdmi.id }
                if let dp = peers.first(where: { isOnlineOnMac($0) }) ?? peers.first {
                    let dpSource = resolvedDpSource(for: dp)
                    return .dpAndHdmi(
                        dpMonitorId: dp.id,
                        dpSource: dpSource,
                        hdmiMonitorId: hdmi.id,
                        hdmiTargetSource: hdmiSource
                    )
                }
            }

            // 其余（1 台 DP + 1 台 nil 或双 nil）：错峰重握手，始终对当前 isOnlineOnMac 的那台执行 hold
            let heldOnline = reachable.first(where: { isOnlineOnMac($0) && isDpSource($0.currentSource) })
                ?? reachable.first(where: { isOnlineOnMac($0) })
                ?? reachable.first(where: { isDpSource($0.currentSource) })
                ?? reachable[1]
            let waking = reachable.first(where: { $0.id != heldOnline.id && !isOnlineOnMac($0) })
                ?? reachable.first(where: { $0.id != heldOnline.id })
                ?? reachable[0]
            return .dualDpStagger(
                firstMonitorId: waking.id,
                firstSource: dualDpPlanSource(for: waking),
                secondMonitorId: heldOnline.id,
                secondSource: dualDpPlanSource(for: heldOnline)
            )
        }

        // 优先级 4：snapshot 无活跃外接或双在线兜底
        if let hdmi = hdmiCandidates.first(where: { isOnlineOnMac($0) }) ?? hdmiCandidates.first,
           let hdmiSource = hdmi.currentSource {
            let nonHdmiPeers = reachable.filter { $0.id != hdmi.id && !isHdmiSource($0.currentSource) }
            if let dp = nonHdmiPeers.first(where: { !isOnlineOnMac($0) }) ?? nonHdmiPeers.first {
                let dpTargetSource = resolvedDpSource(for: dp)
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmiSource,
                    dpMonitorId: dp.id,
                    dpTargetSource: dpTargetSource
                )
            }
        }

        let first = reachable.first(where: { !isOnlineOnMac($0) }) ?? reachable[0]
        let second = reachable.first(where: { $0.id != first.id && isOnlineOnMac($0) })
            ?? reachable.first(where: { $0.id != first.id })
            ?? reachable[1]
        let firstSource = dualDpPlanSource(for: first)
        let secondSource = dualDpPlanSource(for: second)
        return .dualDpStagger(
            firstMonitorId: first.id,
            firstSource: firstSource,
            secondMonitorId: second.id,
            secondSource: secondSource
        )
    }

    /// 解析单屏直接唤醒的本机目标端口：优先本机锁定端口，其次当前已知输入源，最后回退 `29`
    private static func resolvedLocalSource(for candidate: TopologyMonitorCandidate) -> Int {
        if isDpSource(candidate.lockedLocalPort) || isHdmiSource(candidate.lockedLocalPort) {
            return candidate.lockedLocalPort!
        }
        if isDpSource(candidate.currentSource) || isHdmiSource(candidate.currentSource) {
            return candidate.currentSource!
        }
        return normalizedPlanSource(candidate.currentSource, fallback: 29)
    }

    /// 解析 DP 族端口：当前源已在 DP 族则沿用；否则（如停留在异机 HDMI 输入）优先本机锁定端口，最后回退 `29`
    private static func resolvedDpSource(for candidate: TopologyMonitorCandidate) -> Int {
        if isDpSource(candidate.currentSource) { return candidate.currentSource! }
        if isDpSource(candidate.lockedLocalPort) { return candidate.lockedLocalPort! }
        return 29
    }

    /// 解析 HDMI 族端口：当前源已在 HDMI 族则沿用；否则优先本机锁定端口，最后回退 `23`
    private static func resolvedHdmiSource(for candidate: TopologyMonitorCandidate) -> Int {
        if isHdmiSource(candidate.currentSource) { return candidate.currentSource! }
        if isHdmiSource(candidate.lockedLocalPort) { return candidate.lockedLocalPort! }
        return 23
    }

    /// 双 DP 错峰计划源：当前源在 DP 族则沿用；否则若本机锁定端口属 DP 族则采用它；其余保持原有规范化行为
    private static func dualDpPlanSource(for candidate: TopologyMonitorCandidate) -> Int {
        if !isDpSource(candidate.currentSource), isDpSource(candidate.lockedLocalPort) {
            return candidate.lockedLocalPort!
        }
        return normalizedPlanSource(candidate.currentSource, fallback: 29)
    }

    private static func normalizedPlanSource(_ source: Int?, fallback: Int) -> Int {
        guard let source, SourceItem.all.contains(where: { $0.id == source }) else {
            return fallback
        }
        return source
    }
}

// MARK: - (C) ADB 侧 HpdDirectTool.jar 兜底执行器

/// 当显示器仅无线 ADB 在线，或旧版蓝牙 APK 返回 `unknown_command` 时的 ADB 侧原子租约兜底执行器
enum HpdAdbRunner {
    static let cacheDir = "/data/data/mitv.service/cache"
    static let jarPath = cacheDir + "/HpdDirectTool.jar"

    private static let ioQueue = DispatchQueue(
        label: "com.midisplay.hpd.adb",
        qos: .userInitiated,
        attributes: .concurrent
    )

    private struct FallbackLease {
        let token: UUID
        let registerKey: String
        let originalValue: Int
        let watchdog: DispatchWorkItem
    }

    private static let stateLock = NSLock()
    private static var deployedAddresses: Set<String> = []
    private static var activeFallbackLeases: [String: FallbackLease] = [:]

    /// 将输入源 ID 映射为 HpdDirectTool 端口模式字符串（`"hdmi"` / `"dp"` / `"auto"`）
    static func mode(for source: Int) -> String {
        switch source {
        case 23, 24:
            return "hdmi"
        case 29, 30:
            return "dp"
        default:
            return "auto"
        }
    }

    /// 按需将应用包内置的 `HpdDirectTool.jar` 推送到 `/sdcard` 并借 TvService 复制进私有缓存目录
    @discardableResult
    static func deployJarIfNeeded(address: String) -> Bool {
        guard let normalized = Config.normalize(address) else { return false }

        stateLock.lock()
        let alreadyDeployed = deployedAddresses.contains(normalized)
        stateLock.unlock()
        if alreadyDeployed {
            return true
        }

        guard let localPath = Bundle.main.url(forResource: "HpdDirectTool", withExtension: "jar")?.path else {
            return false
        }
        guard Adb.push(localPath, "/sdcard/HpdDirectTool.jar", address: normalized) else {
            return false
        }
        _ = Adb.tvServiceRun(["cp", "/sdcard/HpdDirectTool.jar", jarPath], address: normalized)

        stateLock.lock()
        deployedAddresses.insert(normalized)
        stateLock.unlock()
        return true
    }

    /// 异步触发 HPD 租约保持（设备端 `hold` 会休眠至租约到期或收到 `release`，绝不阻塞调用方）
    static func hold(mode: String, leaseMs: Int, address: String) {
        guard let normalized = Config.normalize(address) else { return }
        let clampedLease = min(max(leaseMs, 500), 15_000)

        ioQueue.async {
            if deployJarIfNeeded(address: normalized) {
                _ = Adb.tvServiceRun([
                    "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
                    "HpdDirectTool", "hold", mode, "\(clampedLease)",
                ], address: normalized)
            } else {
                // 极端兜底：本地 Bundle 无 HpdDirectTool.jar 时，回退 MtkDirectTool 翻转并启动本地安全看门狗还原
                startMtkFallbackHold(mode: mode, leaseMs: clampedLease, address: normalized)
            }
        }
    }

    /// 立即释放 HPD 租约并恢复原始寄存器值
    static func release(mode: String, address: String) {
        guard let normalized = Config.normalize(address) else { return }

        // 若当前存在本地 MtkDirectTool 兜底租约，优先取消看门狗并立即写回原值
        if let lease = takeFallbackLease(address: normalized, mode: mode) {
            lease.watchdog.cancel()
            writeMtkRegister(key: lease.registerKey, value: lease.originalValue, address: normalized)
            return
        }

        if deployJarIfNeeded(address: normalized) {
            _ = Adb.tvServiceRun([
                "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
                "HpdDirectTool", "release", mode,
            ], address: normalized)
        }
    }

    /// 异步触发单次 HPD 脉冲（翻转保持 `holdMs` 后由设备端自动还原）
    static func pulse(mode: String, holdMs: Int, address: String) {
        guard let normalized = Config.normalize(address) else { return }
        let clampedHold = min(max(holdMs, 300), 5_000)

        ioQueue.async {
            if deployJarIfNeeded(address: normalized) {
                _ = Adb.tvServiceRun([
                    "CLASSPATH=\(jarPath)", "/system/bin/app_process", cacheDir,
                    "HpdDirectTool", "pulse", mode, "\(clampedHold)",
                ], address: normalized)
            } else {
                // 极端兜底：经 MtkDirectTool 执行一次性读取-翻转-延时-还原
                runMtkFallbackPulse(mode: mode, holdMs: clampedHold, address: normalized)
            }
        }
    }

    // MARK: - MtkDirectTool 极端兜底辅助

    private static func edidRegisterKey(for mode: String) -> String {
        switch mode.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "dp":
            return "g_fusion_picture__dp_edid_version"
        default:
            return "g_fusion_picture__hdmi_edid_version"
        }
    }

    private static func alternateEdidValue(for key: String, original: Int) -> Int {
        if key == "g_fusion_picture__dp_edid_version" {
            // DP EDID: 0=DEFAULT, 1=NO_DSC (DP 1.4), 2=DSC (DP 1.4 DSC)
            return original == 2 ? 1 : (original == 1 ? 2 : 1)
        } else {
            // HDMI EDID: 0=1.4, 1=2.0, 2=AUTO, 3=2.1（降档到 0 可释放 HDMI 2.1 FRL 带宽锁）
            return original > 0 ? 0 : 1
        }
    }

    private static func leaseMapKey(address: String, mode: String) -> String {
        "\(address)#\(edidRegisterKey(for: mode))"
    }

    private static func takeFallbackLease(address: String, mode: String) -> FallbackLease? {
        let key = leaseMapKey(address: address, mode: mode)
        stateLock.lock()
        defer { stateLock.unlock() }
        return activeFallbackLeases.removeValue(forKey: key)
    }

    private static func writeMtkRegister(key: String, value: Int, address: String) {
        _ = Adb.tvServiceRun([
            "CLASSPATH=\(Mtk.jarPath)", "/system/bin/app_process", Mtk.cacheDir,
            "MtkDirectTool", "set", key, "\(value)", "3",
        ], address: address)
        Mtk.refreshPQ(address: address)
    }

    private static func startMtkFallbackHold(mode: String, leaseMs: Int, address: String) {
        let regKey = edidRegisterKey(for: mode)
        guard let original = Mtk.readRegister(regKey, address: address) else { return }
        let alt = alternateEdidValue(for: regKey, original: original)
        let mapKey = leaseMapKey(address: address, mode: mode)
        let token = UUID()

        let watchdog = DispatchWorkItem {
            stateLock.lock()
            let current = activeFallbackLeases[mapKey]
            let shouldRestore = current?.token == token
            if shouldRestore {
                activeFallbackLeases.removeValue(forKey: mapKey)
            }
            stateLock.unlock()
            if shouldRestore {
                writeMtkRegister(key: regKey, value: original, address: address)
            }
        }

        stateLock.lock()
        activeFallbackLeases[mapKey]?.watchdog.cancel()
        activeFallbackLeases[mapKey] = FallbackLease(
            token: token,
            registerKey: regKey,
            originalValue: original,
            watchdog: watchdog
        )
        stateLock.unlock()

        writeMtkRegister(key: regKey, value: alt, address: address)
        ioQueue.asyncAfter(deadline: .now() + .milliseconds(leaseMs), execute: watchdog)
    }

    private static func runMtkFallbackPulse(mode: String, holdMs: Int, address: String) {
        let regKey = edidRegisterKey(for: mode)
        guard let original = Mtk.readRegister(regKey, address: address) else { return }
        let alt = alternateEdidValue(for: regKey, original: original)
        writeMtkRegister(key: regKey, value: alt, address: address)
        Thread.sleep(forTimeInterval: Double(holdMs) / 1000.0)
        writeMtkRegister(key: regKey, value: original, address: address)
    }
}

// MARK: - (D) 闭环事件驱动拓扑重建协调器（零后台自动触发、零固定死等）

/// 拓扑重建闭环状态（供 UI 直接绑定展示）
enum TopologyRebuildPhase: Equatable, Sendable {
    case idle
    case releasingHdmiLock       // "正在释放 HDMI 带宽锁…"
    case wakingDpDisplay         // "正在唤醒 DP 屏幕握手…"
    case waitingDpEnumeration    // "等待 Mac 锁定 DP 管线…"
    case restoringHdmi           // "正在恢复 HDMI 满血输出…"
    case releasingDpLock         // "正在释放 DP 带宽锁…"
    case wakingHdmiDisplay       // "正在唤醒 HDMI 屏幕握手…"
    case waitingHdmiEnumeration  // "等待 Mac 锁定 HDMI 管线…"
    case restoringDp             // "正在恢复 DP 满血输出…"
    case verifyingTopology       // "正在校验双屏拓扑…"
    case succeeded               // "✓ 双屏显示拓扑已重建"
    case failed(String)

    var isRunning: Bool {
        switch self {
        case .releasingHdmiLock, .wakingDpDisplay, .waitingDpEnumeration, .restoringHdmi,
             .releasingDpLock, .wakingHdmiDisplay, .waitingHdmiEnumeration, .restoringDp,
             .verifyingTopology:
            return true
        case .idle, .succeeded, .failed:
            return false
        }
    }

    var statusText: String {
        switch self {
        case .idle:
            return ""
        case .releasingHdmiLock:
            return "正在释放 HDMI 带宽锁…"
        case .wakingDpDisplay:
            return "正在唤醒 DP 屏幕握手…"
        case .waitingDpEnumeration:
            return "等待 Mac 锁定 DP 管线…"
        case .restoringHdmi:
            return "正在恢复 HDMI 满血输出…"
        case .releasingDpLock:
            return "正在释放 DP 带宽锁…"
        case .wakingHdmiDisplay:
            return "正在唤醒 HDMI 屏幕握手…"
        case .waitingHdmiEnumeration:
            return "等待 Mac 锁定 HDMI 管线…"
        case .restoringDp:
            return "正在恢复 DP 满血输出…"
        case .verifyingTopology:
            return "正在校验双屏拓扑…"
        case .succeeded:
            return "✓ 双屏显示拓扑已重建"
        case .failed(let reason):
            return reason
        }
    }
}

/// 可注入的底层驱动接口（生产接入真实 IOKit / BLE / ADB，单测注入虚拟时钟与模拟设备）
struct TopologyRebuildDriver: Sendable {
    let captureTopology: @Sendable () -> MacTopologySnapshot
    let holdHpd: @Sendable (_ monitorId: UUID, _ source: Int, _ leaseMs: Int) async -> Bool
    let releaseHpd: @Sendable (_ monitorId: UUID, _ source: Int) async -> Void
    let switchSource: @Sendable (_ monitorId: UUID, _ source: Int) async -> Bool
    let pulseHpd: @Sendable (_ monitorId: UUID, _ source: Int, _ holdMs: Int) async -> Bool
    let sleepMs: @Sendable (_ ms: Int) async -> Void

    init(
        captureTopology: @escaping @Sendable () -> MacTopologySnapshot = {
            DisplayTransportInspector.captureSnapshot()
        },
        holdHpd: @escaping @Sendable (_ monitorId: UUID, _ source: Int, _ leaseMs: Int) async -> Bool,
        releaseHpd: @escaping @Sendable (_ monitorId: UUID, _ source: Int) async -> Void,
        switchSource: @escaping @Sendable (_ monitorId: UUID, _ source: Int) async -> Bool,
        pulseHpd: @escaping @Sendable (_ monitorId: UUID, _ source: Int, _ holdMs: Int) async -> Bool,
        sleepMs: @escaping @Sendable (_ ms: Int) async -> Void = { ms in
            guard ms > 0 else { return }
            try? await Task.sleep(nanoseconds: UInt64(ms) * 1_000_000)
        }
    ) {
        self.captureTopology = captureTopology
        self.holdHpd = holdHpd
        self.releaseHpd = releaseHpd
        self.switchSource = switchSource
        self.pulseHpd = pulseHpd
        self.sleepMs = sleepMs
    }
}

/// 拓扑重建闭环时序参数（经实机验证的生产默认值，单测亦可按需覆盖）
struct TopologyRebuildTiming: Equatable, Sendable {
    /// 显示器本地看门狗最大租约（默认 12s，确保覆盖前置缓冲 + 最慢 8.0s 枚举窗口而不提前抢先还原）
    var hdmiLeaseMs: Int
    /// 下发带宽释放后到拉起待唤醒屏前的前置缓冲（默认 600ms）
    var afterHdmiDropLeadMs: Int
    /// Mac 拓扑采样周期（默认 200ms）
    var pollIntervalMs: Int
    /// 待唤醒屏被枚举上线后连续稳定采样次数（默认 4 × 200ms = 800ms）
    var dpStableRequiredTicks: Int
    /// 最长等待待唤醒屏上线窗口（默认 8.0s；一旦提前稳定即刻退出，绝不死等）
    var dpWaitTimeoutMs: Int
    /// 若等待达到该阈值待唤醒屏仍未上线，自动补发 1 次 HPD 脉冲催醒休眠 Sink（默认 2.2s）
    var dpRepulseAfterMs: Int
    /// 释放租约后等待双外接屏 `externalCount >= 2` 的收敛窗口（默认 8.0s）
    var finalConvergenceTimeoutMs: Int
    /// 持锁屏当前正显示异机输入时，先切回本机输入源后等待其握手稳定的缓冲（默认 1.2s；仅当已知当前源 != 本机源时才触发）
    var preSwitchHoldSettleMs: Int
    /// 释放租约后观察异步 HPD 重训练是否真正开始的窗口（默认 1.5s；窗口内一旦见到 `externalCount < 2` 立即转入收敛等待）
    var postReleaseSettleMs: Int

    init(
        hdmiLeaseMs: Int = 12_000,
        afterHdmiDropLeadMs: Int = 600,
        pollIntervalMs: Int = 200,
        dpStableRequiredTicks: Int = 4,
        dpWaitTimeoutMs: Int = 8_000,
        dpRepulseAfterMs: Int = 2_200,
        finalConvergenceTimeoutMs: Int = 8_000,
        preSwitchHoldSettleMs: Int = 1_200,
        postReleaseSettleMs: Int = 1_500
    ) {
        self.hdmiLeaseMs = hdmiLeaseMs
        self.afterHdmiDropLeadMs = afterHdmiDropLeadMs
        self.pollIntervalMs = pollIntervalMs
        self.dpStableRequiredTicks = dpStableRequiredTicks
        self.dpWaitTimeoutMs = dpWaitTimeoutMs
        self.dpRepulseAfterMs = dpRepulseAfterMs
        self.finalConvergenceTimeoutMs = finalConvergenceTimeoutMs
        self.preSwitchHoldSettleMs = preSwitchHoldSettleMs
        self.postReleaseSettleMs = postReleaseSettleMs
    }

    static let `default` = TopologyRebuildTiming()
}

/// 事件驱动闭环拓扑重建执行器（仅由用户主动点击触发，无任何后台自动猜测或定时器）
struct TopologyRebuildCoordinator: Sendable {
    private static let defaultPulseHoldMs = 800
    private static let finalStableRequiredTicks = 3
    static let convergenceFailedMessage =
        "已完成重握手，但 Mac 仍未同时识别到 2 台外接显示器（请检查视频线连接与显示器开机状态）"

    private enum SequenceMode {
        case hdmiAndDp
        case dpAndHdmi
        case dualDpStagger

        var releasingPhase: TopologyRebuildPhase {
            switch self {
            case .dpAndHdmi:
                return .releasingDpLock
            case .hdmiAndDp, .dualDpStagger:
                return .releasingHdmiLock
            }
        }

        var wakingPhase: TopologyRebuildPhase {
            switch self {
            case .dpAndHdmi:
                return .wakingHdmiDisplay
            case .hdmiAndDp, .dualDpStagger:
                return .wakingDpDisplay
            }
        }

        var waitingPhase: TopologyRebuildPhase {
            switch self {
            case .dpAndHdmi:
                return .waitingHdmiEnumeration
            case .hdmiAndDp, .dualDpStagger:
                return .waitingDpEnumeration
            }
        }

        var restoringPhase: TopologyRebuildPhase {
            switch self {
            case .dpAndHdmi:
                return .restoringDp
            case .hdmiAndDp, .dualDpStagger:
                return .restoringHdmi
            }
        }
    }

    init() {}

    /// 实例调用入口（转发至静态实现）
    func run(
        plan: TopologyRebuildPlan,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming = .default,
        currentSourceByMonitorId: [UUID: Int] = [:],
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void = { _ in }
    ) async -> TopologyRebuildPhase {
        await Self.run(
            plan: plan,
            driver: driver,
            timing: timing,
            currentSourceByMonitorId: currentSourceByMonitorId,
            onPhase: onPhase
        )
    }

    /// 执行一次性手动闭环拓扑重建，强保证租约 100% 释放
    static func run(
        plan: TopologyRebuildPlan,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming = .default,
        currentSourceByMonitorId: [UUID: Int] = [:],
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void = { _ in }
    ) async -> TopologyRebuildPhase {
        func emit(_ phase: TopologyRebuildPhase) -> TopologyRebuildPhase {
            onPhase(phase)
            return phase
        }

        switch plan {
        case .insufficientMonitors(let reason):
            return emit(.failed(reason))

        case .alreadyConverged:
            return emit(.succeeded)

        case .directWakeSingle(let monitorId, let targetSource):
            return await runDirectWakeSingle(
                monitorId: monitorId,
                targetSource: targetSource,
                driver: driver,
                timing: timing,
                currentSourceByMonitorId: currentSourceByMonitorId,
                onPhase: onPhase
            )

        case .hdmiAndDp(let hdmiMonitorId, let hdmiSource, let dpMonitorId, let dpTargetSource):
            return await runStaggeredSequence(
                heldMonitorId: hdmiMonitorId,
                heldSource: hdmiSource,
                wakingMonitorId: dpMonitorId,
                wakingTargetSource: dpTargetSource,
                holdFailureMessage: "无法向 HDMI 显示器下发带宽释放指令",
                mode: .hdmiAndDp,
                driver: driver,
                timing: timing,
                currentSourceByMonitorId: currentSourceByMonitorId,
                onPhase: onPhase
            )

        case .dpAndHdmi(let dpMonitorId, let dpSource, let hdmiMonitorId, let hdmiTargetSource):
            return await runStaggeredSequence(
                heldMonitorId: dpMonitorId,
                heldSource: dpSource,
                wakingMonitorId: hdmiMonitorId,
                wakingTargetSource: hdmiTargetSource,
                holdFailureMessage: "无法向 DP 显示器下发带宽释放指令",
                mode: .dpAndHdmi,
                driver: driver,
                timing: timing,
                currentSourceByMonitorId: currentSourceByMonitorId,
                onPhase: onPhase
            )

        case .dualDpStagger(let firstMonitorId, let firstSource, let secondMonitorId, let secondSource):
            return await runStaggeredSequence(
                heldMonitorId: secondMonitorId,
                heldSource: secondSource,
                wakingMonitorId: firstMonitorId,
                wakingTargetSource: firstSource,
                holdFailureMessage: "无法向第 2 台显示器下发错峰释放指令",
                mode: .dualDpStagger,
                driver: driver,
                timing: timing,
                currentSourceByMonitorId: currentSourceByMonitorId,
                onPhase: onPhase
            )
        }
    }

    private static func runStaggeredSequence(
        heldMonitorId: UUID,
        heldSource: Int,
        wakingMonitorId: UUID,
        wakingTargetSource: Int,
        holdFailureMessage: String,
        mode: SequenceMode,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming,
        currentSourceByMonitorId: [UUID: Int],
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void
    ) async -> TopologyRebuildPhase {
        func finish(_ phase: TopologyRebuildPhase) -> TopologyRebuildPhase {
            onPhase(phase)
            return phase
        }

        // Step 1: 持有租约释放带宽锁 / 并发竞争
        onPhase(mode.releasingPhase)

        // Step 1a: 持锁屏当前正显示异机输入（如 Windows HDMI）时，非活动 DP/HDMI 口下发 EDID 翻转不会产生真实 HPD 掉线，
        // 必须先把它切回本机输入源。仅当已知当前源明确不等于本机源时触发（未知/相等则保持原调用轨迹）。
        if let current = currentSourceByMonitorId[heldMonitorId], current != heldSource {
            _ = await driver.switchSource(heldMonitorId, heldSource)
            if timing.preSwitchHoldSettleMs > 0 {
                await driver.sleepMs(timing.preSwitchHoldSettleMs)
            }
            if Task.isCancelled {
                return finish(.failed("已取消双屏拓扑重建"))
            }
        }

        let leaseAcquired = await driver.holdHpd(heldMonitorId, heldSource, timing.hdmiLeaseMs)
        guard leaseAcquired else {
            return finish(.failed(holdFailureMessage))
        }

        // 强保证：从此刻起无论成功、超时或 Task 取消，退出前若尚未释放租约必定调用一次 releaseHpd
        var leaseReleased = false
        func ensureLeaseReleased() async {
            guard !leaseReleased else { return }
            leaseReleased = true
            await driver.releaseHpd(heldMonitorId, heldSource)
        }

        // Step 2: 等待前置缓冲，让 Mac Crossbar 释放占锁屏的 dual pipe 管线
        if timing.afterHdmiDropLeadMs > 0 {
            await driver.sleepMs(timing.afterHdmiDropLeadMs)
        }
        if Task.isCancelled {
            await ensureLeaseReleased()
            return finish(.failed("已取消双屏拓扑重建"))
        }

        let baselineAfterHold = driver.captureTopology()
        let isWakingDisplayDetected: (MacTopologySnapshot) -> Bool = { snap in
            switch mode {
            case .hdmiAndDp:
                return snap.hasDpExternal || snap.externalCount >= 2
            case .dpAndHdmi:
                return snap.hasHdmiExternal || snap.externalCount >= 2
            case .dualDpStagger:
                if baselineAfterHold.externalCount == 0 {
                    return snap.hasDpExternal || snap.externalCount >= 1
                }
                return snap.externalCount >= 2 || snap.activeDpCount > baselineAfterHold.activeDpCount
            }
        }

        // Step 3: 唤醒目标屏（仅切入目标输入源把停留在主页/设置页的显示器拉回前台，不立即发 HPD 脉冲以免打断 Crossbar 自动分配）
        onPhase(mode.wakingPhase)
        _ = await driver.switchSource(wakingMonitorId, wakingTargetSource)
        if Task.isCancelled {
            await ensureLeaseReleased()
            return finish(.failed("已取消双屏拓扑重建"))
        }

        // Step 4: 事件驱动闭环轮询等待待唤醒屏枚举并连续稳住 dpStableRequiredTicks 拍（零多余死等）
        onPhase(mode.waitingPhase)
        let pollInterval = max(1, timing.pollIntervalMs)
        let requiredStableTicks = max(1, timing.dpStableRequiredTicks)
        var waitedMs = 0
        var stableTicks = 0
        var didRepulse = false

        while waitedMs < timing.dpWaitTimeoutMs {
            let stepMs = min(pollInterval, timing.dpWaitTimeoutMs - waitedMs)
            await driver.sleepMs(stepMs)
            waitedMs += stepMs

            if Task.isCancelled {
                await ensureLeaseReleased()
                return finish(.failed("已取消双屏拓扑重建"))
            }

            let snap = driver.captureTopology()
            if isWakingDisplayDetected(snap) {
                stableTicks += 1
                if stableTicks >= requiredStableTicks {
                    break
                }
            } else {
                stableTicks = 0
                if !didRepulse && timing.dpRepulseAfterMs > 0 && waitedMs >= timing.dpRepulseAfterMs {
                    didRepulse = true
                    _ = await driver.pulseHpd(wakingMonitorId, wakingTargetSource, defaultPulseHoldMs)
                    if Task.isCancelled {
                        await ensureLeaseReleased()
                        return finish(.failed("已取消双屏拓扑重建"))
                    }
                }
            }
        }

        // Step 5: 立即归还占锁屏租约，恢复满血输出
        onPhase(mode.restoringPhase)
        await ensureLeaseReleased()

        if Task.isCancelled {
            return finish(.failed("已取消双屏拓扑重建"))
        }

        // Step 6: 校验双外接屏最终收敛（连续 3 ticks externalCount >= 2 即立刻成功返回）
        onPhase(.verifyingTopology)
        var verifyWaitedMs = 0
        var convergedTicks = 0

        // Step 6a: 租约释放后的 HPD 重训练是异步的——先观察 postReleaseSettleMs，
        // 若期间出现 externalCount < 2（重训练真正开始）立即转入收敛等待，避免在掉线前误判成功；
        // 若整个窗口始终 externalCount >= 2，则视为稳定，直接成功。
        if timing.postReleaseSettleMs > 0 {
            var settleWaitedMs = 0
            var dipObserved = false
            while true {
                if Task.isCancelled {
                    return finish(.failed("已取消双屏拓扑重建"))
                }
                if driver.captureTopology().externalCount < 2 {
                    dipObserved = true
                    break
                }
                if settleWaitedMs >= timing.postReleaseSettleMs {
                    break
                }
                let stepMs = min(pollInterval, timing.postReleaseSettleMs - settleWaitedMs)
                await driver.sleepMs(stepMs)
                settleWaitedMs += stepMs
            }
            if !dipObserved {
                return finish(.succeeded)
            }
        }

        while true {
            if Task.isCancelled {
                return finish(.failed("已取消双屏拓扑重建"))
            }

            if driver.captureTopology().externalCount >= 2 {
                convergedTicks += 1
                if convergedTicks >= finalStableRequiredTicks {
                    return finish(.succeeded)
                }
            } else {
                convergedTicks = 0
            }

            if verifyWaitedMs >= timing.finalConvergenceTimeoutMs {
                break
            }

            let stepMs = min(pollInterval, timing.finalConvergenceTimeoutMs - verifyWaitedMs)
            await driver.sleepMs(stepMs)
            verifyWaitedMs += stepMs
        }

        return finish(.failed(convergenceFailedMessage))
    }

    private static func runDirectWakeSingle(
        monitorId: UUID,
        targetSource: Int,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming,
        currentSourceByMonitorId: [UUID: Int],
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void
    ) async -> TopologyRebuildPhase {
        func finish(_ phase: TopologyRebuildPhase) -> TopologyRebuildPhase {
            onPhase(phase)
            return phase
        }

        let isHdmi = TopologyRolePlanner.isHdmiSource(targetSource)
        onPhase(isHdmi ? .wakingHdmiDisplay : .wakingDpDisplay)
        _ = await driver.switchSource(monitorId, targetSource)
        if Task.isCancelled {
            return finish(.failed("已取消双屏拓扑重建"))
        }

        onPhase(isHdmi ? .waitingHdmiEnumeration : .waitingDpEnumeration)
        let pollInterval = max(1, timing.pollIntervalMs)
        let requiredStableTicks = max(1, timing.dpStableRequiredTicks)
        let alreadyOnTargetSource = currentSourceByMonitorId[monitorId] == targetSource
        var waitedMs = 0
        var stableTicks = 0
        var didPulse = false

        while waitedMs < timing.dpWaitTimeoutMs {
            let stepMs = min(pollInterval, timing.dpWaitTimeoutMs - waitedMs)
            await driver.sleepMs(stepMs)
            waitedMs += stepMs

            if Task.isCancelled {
                return finish(.failed("已取消双屏拓扑重建"))
            }

            if driver.captureTopology().externalCount >= 1 {
                stableTicks += 1
                if stableTicks >= requiredStableTicks {
                    return finish(.succeeded)
                }
            } else {
                stableTicks = 0
                let shouldPulse = !didPulse && (
                    alreadyOnTargetSource
                    || (timing.dpRepulseAfterMs > 0 && waitedMs >= timing.dpRepulseAfterMs)
                )
                if shouldPulse {
                    didPulse = true
                    _ = await driver.pulseHpd(monitorId, targetSource, defaultPulseHoldMs)
                    if Task.isCancelled {
                        return finish(.failed("已取消双屏拓扑重建"))
                    }
                }
            }
        }

        return finish(.failed(convergenceFailedMessage))
    }
}

// MARK: - (D2) 本机主动切入后的休眠唤醒监护（零固定盲打脉冲，仅超时仍离线时补发 1 次 HPD pulse）

enum LocalSwitchWakeOutcome: Equatable, Sendable {
    case cameOnline(waitedMs: Int)
    case pulsedHpd(succeeded: Bool, waitedMs: Int)
    case skippedSoftDisconnected
    case cancelled
}

enum LocalSwitchWakeMonitor {
    static let defaultTimeoutMs: Int = 2_200
    static let defaultPollIntervalMs: Int = 150
    static let defaultPulseHoldMs: Int = 800

    static func monitorAndPulseIfDormant(
        timeoutMs: Int = defaultTimeoutMs,
        pollIntervalMs: Int = defaultPollIntervalMs,
        pulseHoldMs: Int = defaultPulseHoldMs,
        isDisplayOnlineAndActive: @escaping @Sendable () async -> Bool,
        isSoftDisconnected: @escaping @Sendable () async -> Bool,
        isTopologyRebuildActive: @escaping @Sendable () async -> Bool,
        sendHpdPulse: @escaping @Sendable (Int) async -> Bool,
        sleepMs: @escaping @Sendable (Int) async -> Void = { ms in
            guard ms > 0 else { return }
            try? await Task.sleep(nanoseconds: UInt64(ms) * 1_000_000)
        }
    ) async -> LocalSwitchWakeOutcome {
        let step = max(1, pollIntervalMs)
        let deadlineMs = max(0, timeoutMs)
        var waitedMs = 0

        while true {
            if Task.isCancelled {
                return .cancelled
            }
            if await isTopologyRebuildActive() {
                return .cancelled
            }
            if await isSoftDisconnected() {
                return .skippedSoftDisconnected
            }
            if await isDisplayOnlineAndActive() {
                return .cameOnline(waitedMs: waitedMs)
            }
            if waitedMs >= deadlineMs {
                break
            }
            let delta = min(step, deadlineMs - waitedMs)
            await sleepMs(delta)
            waitedMs += delta
        }

        if Task.isCancelled {
            return .cancelled
        }
        if await isTopologyRebuildActive() {
            return .cancelled
        }
        if await isSoftDisconnected() {
            return .skippedSoftDisconnected
        }
        if await isDisplayOnlineAndActive() {
            return .cameOnline(waitedMs: waitedMs)
        }
        let ok = await sendHpdPulse(pulseHoldMs)
        return .pulsedHpd(succeeded: ok, waitedMs: waitedMs)
    }
}


// MARK: - (E) 还原软断开屏幕的 WindowServer 上线等待（纯逻辑，可单测）

extension TopologyRebuildCoordinator {
    /// 等待刚被重新启用的软断开屏幕全部被 WindowServer 重新挂载上线。
    /// - 首次轮询即全部在线时立即返回（零额外开销）；
    /// - 否则按 `pollIntervalMs` 步进轮询，直到全部在线（返回 `true`）、`timeoutMs` 耗尽或 Task 取消（返回 `false`）。
    static func waitForRestoredDisplaysOnline(
        displayIds: [CGDirectDisplayID],
        timeoutMs: Int = 2_500,
        pollIntervalMs: Int = 50,
        isDisplayOnline: (CGDirectDisplayID) -> Bool,
        sleepMs: (Int) async -> Void = { ms in
            guard ms > 0 else { return }
            try? await Task.sleep(nanoseconds: UInt64(ms) * 1_000_000)
        }
    ) async -> Bool {
        guard !displayIds.isEmpty else { return true }
        let step = max(1, pollIntervalMs)
        var waitedMs = 0
        while true {
            if displayIds.allSatisfy(isDisplayOnline) {
                return true
            }
            if Task.isCancelled || waitedMs >= timeoutMs {
                return false
            }
            let stepMs = min(step, timeoutMs - waitedMs)
            await sleepMs(stepMs)
            waitedMs += stepMs
        }
    }
}

// MARK: - (F) 拓扑重建失败原因诊断（纯函数，可单测）

enum TopologyRebuildDiagnostics {
    /// 取计划中「待唤醒屏」及其目标端口
    static func wakingTarget(of plan: TopologyRebuildPlan) -> (monitorId: UUID, source: Int)? {
        switch plan {
        case .insufficientMonitors, .alreadyConverged:
            return nil
        case .directWakeSingle(let monitorId, let targetSource):
            return (monitorId, targetSource)
        case .hdmiAndDp(_, _, let dpMonitorId, let dpTargetSource):
            return (dpMonitorId, dpTargetSource)
        case .dpAndHdmi(_, _, let hdmiMonitorId, let hdmiTargetSource):
            return (hdmiMonitorId, hdmiTargetSource)
        case .dualDpStagger(let firstMonitorId, let firstSource, _, _):
            return (firstMonitorId, firstSource)
        }
    }

    /// 重握手后仍未收敛时，若待唤醒屏上报的已插端口集合明确不含其可检测的目标端口，
    /// 将通用收敛失败文案替换为精准的「视频线未插紧」提示；否则原样返回 `defaultReason`。
    static func failureReason(
        plan: TopologyRebuildPlan,
        candidates: [TopologyMonitorCandidate],
        defaultReason: String
    ) -> String {
        guard let target = wakingTarget(of: plan),
              let candidate = candidates.first(where: { $0.id == target.monitorId }),
              let plugged = candidate.pluggedPorts,
              PortHostSync.detectablePorts.contains(target.source),
              !plugged.contains(target.source) else {
            return defaultReason
        }
        let sourceName = SourceItem.all.first(where: { $0.id == target.source })?.name ?? "端口 \(target.source)"
        return "已完成重握手，但「\(candidate.name)」的 \(sourceName) 未检测到视频线连接（可能接口松动或未插紧），请检查视频线连接"
    }

    /// 候选屏摘要（用于规划日志），如 `竖屏(src=29,locked=29,plugged=23/29)`；未知值以 `-` 表示
    static func describe(candidates: [TopologyMonitorCandidate]) -> String {
        let items = candidates.map { c -> String in
            let src = c.currentSource.map(String.init) ?? "-"
            let locked = c.lockedLocalPort.map(String.init) ?? "-"
            let plugged: String
            if let ports = c.pluggedPorts {
                plugged = ports.isEmpty ? "none" : ports.sorted().map(String.init).joined(separator: "/")
            } else {
                plugged = "-"
            }
            return "\(c.name)(src=\(src),locked=\(locked),plugged=\(plugged))"
        }
        return "[" + items.joined(separator: ", ") + "]"
    }
}
