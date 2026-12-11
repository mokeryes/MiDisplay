import CoreGraphics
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
    /// 采集当前系统的外接显示器列表及 IOKit 物理链路（HDMI / DP）数量
    static func captureSnapshot() -> MacTopologySnapshot {
        let externalIds = captureOnlineExternalDisplayIds()
        let counts = captureIOKitTransportCounts()
        return MacTopologySnapshot(
            externalDisplayIds: externalIds,
            activeHdmiCount: counts.hdmi,
            activeDpCount: counts.dp
        )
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

    private static func captureOnlineExternalDisplayIds() -> [CGDirectDisplayID] {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success, count > 0 else {
            return []
        }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else {
            return []
        }
        return ids.prefix(Int(count)).filter { CGDisplayIsBuiltin($0) == 0 }
    }

    private static func captureIOKitTransportCounts() -> (hdmi: Int, dp: Int) {
        var downstreams: [String] = []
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
                    }
                    IOObjectRelease(entry)
                    entry = IOIteratorNext(fallbackIterator)
                }
            }
        }

        return countTransports(downstreams: downstreams)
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

    init(
        id: UUID,
        name: String,
        currentSource: Int?,
        linkedDisplayId: CGDirectDisplayID?,
        isReachable: Bool
    ) {
        self.id = id
        self.name = name
        self.currentSource = currentSource
        self.linkedDisplayId = linkedDisplayId
        self.isReachable = isReachable
    }
}

/// 拓扑重建角色规划结果
enum TopologyRebuildPlan: Equatable, Sendable {
    case insufficientMonitors(reason: String)
    case hdmiAndDp(hdmiMonitorId: UUID, hdmiSource: Int, dpMonitorId: UUID, dpTargetSource: Int)
    case dualDpStagger(firstMonitorId: UUID, firstSource: Int, secondMonitorId: UUID, secondSource: Int)
}

/// 根据显示器在线状态、输入源和 macOS 当前显示拓扑生成执行计划（纯函数）
enum TopologyRolePlanner {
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

    static func plan(
        candidates: [TopologyMonitorCandidate],
        snapshot: MacTopologySnapshot
    ) -> TopologyRebuildPlan {
        let reachable = candidates.filter(\.isReachable)
        guard candidates.count >= 2, reachable.count >= 2 else {
            return .insufficientMonitors(
                reason: "至少需要 2 台显示器已通过蓝牙或无线 ADB 连接（若某台显示器已休眠，请先按遥控器电源键点亮）"
            )
        }

        let isOnlineOnMac: (TopologyMonitorCandidate) -> Bool = { candidate in
            guard let displayId = candidate.linkedDisplayId else { return false }
            return snapshot.externalDisplayIds.contains(displayId)
        }

        // 优先处理典型锁死态：Mac IOKit 明确仅有 1 台外接屏且唯一在线链路为 HDMI（activeDpCount == 0）
        // 若某台可达候选已在 Mac 外接列表亮起，它必然是独占 HDMI 管线的显示器；
        // 另一台可达候选（优先未在线者）必然是待唤醒的 DP/USB-C 屏（即便其 currentSource 残留历史 23/24 或 nil）。
        if snapshot.externalCount == 1,
           snapshot.activeHdmiCount == 1,
           snapshot.activeDpCount == 0,
           let hdmi = reachable.first(where: { isOnlineOnMac($0) }) {
            let peers = reachable.filter { $0.id != hdmi.id }
            if let dp = peers.first(where: { !isOnlineOnMac($0) && isDpSource($0.currentSource) })
                ?? peers.first(where: { !isOnlineOnMac($0) })
                ?? peers.first(where: { isDpSource($0.currentSource) })
                ?? peers.first {
                let hdmiSource = (hdmi.currentSource == 24) ? 24 : 23
                let dpTargetSource = isDpSource(dp.currentSource) ? dp.currentSource! : 29
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmiSource,
                    dpMonitorId: dp.id,
                    dpTargetSource: dpTargetSource
                )
            }
        }

        // 规则 1：某台在线候选明确处于 HDMI (23/24)，优先挑选已在 Mac 在线亮起的那台；
        // 另一台处于 DP/USB-C (29/30) 或 nil（刚唤醒停在电视主页）；
        // 若所有候选均残留 HDMI 源（nonHdmiPeers 为空）但 Mac 仅识别到 HDMI 且无 DP，仍把另一台按 DP(29) 唤醒。
        if let hdmi = reachable.first(where: { isHdmiSource($0.currentSource) && isOnlineOnMac($0) })
            ?? reachable.first(where: { isHdmiSource($0.currentSource) }),
           let hdmiSource = hdmi.currentSource {
            let nonHdmiPeers = reachable.filter { $0.id != hdmi.id && !isHdmiSource($0.currentSource) }
            if let dp = nonHdmiPeers.first(where: { !isOnlineOnMac($0) }) ?? nonHdmiPeers.first {
                let dpTargetSource = isDpSource(dp.currentSource) ? dp.currentSource! : 29
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmiSource,
                    dpMonitorId: dp.id,
                    dpTargetSource: dpTargetSource
                )
            }
            if snapshot.activeHdmiCount >= 1,
               snapshot.activeDpCount == 0,
               let dp = reachable.first(where: { $0.id != hdmi.id && !isOnlineOnMac($0) })
                   ?? reachable.first(where: { $0.id != hdmi.id }) {
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmiSource,
                    dpMonitorId: dp.id,
                    dpTargetSource: 29
                )
            }
        }

        // 规则 2：一台已知为 DP/USB-C (29/30)，另一台为 nil 但其 linkedDisplayId 已在 Mac 外接列表亮起，
        // 且 Mac 当前仅识别到 HDMI（无 DP） -> 已亮起的那台为 HDMI 屏（默认 23），另一台为 DP 屏
        if snapshot.activeHdmiCount >= 1 && snapshot.activeDpCount == 0,
           let dp = reachable.first(where: { isDpSource($0.currentSource) }),
           let dpSource = dp.currentSource,
           let hdmi = reachable.first(where: {
               $0.id != dp.id && $0.currentSource == nil && isOnlineOnMac($0)
           }) {
            return .hdmiAndDp(
                hdmiMonitorId: hdmi.id,
                hdmiSource: 23,
                dpMonitorId: dp.id,
                dpTargetSource: dpSource
            )
        }

        // 规则 3：Mac 当前仅有 1 台外接屏且为 HDMI，且某台在线候选关联了该外接屏 ID
        if snapshot.externalCount == 1,
           snapshot.activeHdmiCount == 1,
           let singleExternalId = snapshot.externalDisplayIds.first,
           let hdmi = reachable.first(where: { $0.linkedDisplayId == singleExternalId }) {
            let peers = reachable.filter { $0.id != hdmi.id }
            if let dp = peers.first(where: { isDpSource($0.currentSource) }) ?? peers.first {
                let hdmiSource = (hdmi.currentSource == 24) ? 24 : 23
                let dpTargetSource = (dp.currentSource == 30) ? 30 : 29
                return .hdmiAndDp(
                    hdmiMonitorId: hdmi.id,
                    hdmiSource: hdmiSource,
                    dpMonitorId: dp.id,
                    dpTargetSource: dpTargetSource
                )
            }
        }

        // 规则 4：双 DP / 无 HDMI 占线场景 -> 错峰脉冲重握手，优先唤醒当前未出现在 Mac 外接列表的那台
        let first = reachable.first(where: { !isOnlineOnMac($0) }) ?? reachable[0]
        let second = reachable.first(where: { $0.id != first.id }) ?? reachable[1]
        let firstSource = normalizedPlanSource(first.currentSource, fallback: 29)
        let secondSource = normalizedPlanSource(second.currentSource, fallback: 29)
        return .dualDpStagger(
            firstMonitorId: first.id,
            firstSource: firstSource,
            secondMonitorId: second.id,
            secondSource: secondSource
        )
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
    case verifyingTopology       // "正在校验双屏拓扑…"
    case succeeded               // "✓ 双屏显示拓扑已重建"
    case failed(String)

    var isRunning: Bool {
        switch self {
        case .releasingHdmiLock, .wakingDpDisplay, .waitingDpEnumeration, .restoringHdmi, .verifyingTopology:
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
    /// 显示器本地看门狗最大租约（默认 12s，确保覆盖前置缓冲 + 最慢 7.5s 枚举窗口而不提前抢先还原）
    var hdmiLeaseMs: Int
    /// 下发 HDMI 降档后到拉起 DP 前的前置缓冲（默认 600ms）
    var afterHdmiDropLeadMs: Int
    /// Mac 拓扑采样周期（默认 200ms）
    var pollIntervalMs: Int
    /// DP 被枚举上线后连续稳定采样次数（默认 4 × 200ms = 800ms）
    var dpStableRequiredTicks: Int
    /// 最长等待 DP 上线窗口（默认 7.5s；一旦提前稳定即刻退出，绝不死等）
    var dpWaitTimeoutMs: Int
    /// 若等待达到该阈值 DP 仍未上线，自动补发 1 次 HPD 脉冲催醒 Link Training（默认 2.6s）
    var dpRepulseAfterMs: Int
    /// 释放 HDMI 租约后等待双外接屏 `externalCount >= 2` 的收敛窗口（默认 6.0s）
    var finalConvergenceTimeoutMs: Int

    init(
        hdmiLeaseMs: Int = 12_000,
        afterHdmiDropLeadMs: Int = 600,
        pollIntervalMs: Int = 200,
        dpStableRequiredTicks: Int = 4,
        dpWaitTimeoutMs: Int = 7_500,
        dpRepulseAfterMs: Int = 2_600,
        finalConvergenceTimeoutMs: Int = 6_000
    ) {
        self.hdmiLeaseMs = hdmiLeaseMs
        self.afterHdmiDropLeadMs = afterHdmiDropLeadMs
        self.pollIntervalMs = pollIntervalMs
        self.dpStableRequiredTicks = dpStableRequiredTicks
        self.dpWaitTimeoutMs = dpWaitTimeoutMs
        self.dpRepulseAfterMs = dpRepulseAfterMs
        self.finalConvergenceTimeoutMs = finalConvergenceTimeoutMs
    }

    static let `default` = TopologyRebuildTiming()
}

/// 事件驱动闭环拓扑重建执行器（仅由用户主动点击触发，无任何后台自动猜测或定时器）
struct TopologyRebuildCoordinator: Sendable {
    private static let defaultPulseHoldMs = 800
    private static let finalStableRequiredTicks = 2
    private static let convergenceFailedMessage =
        "已完成重握手，但 Mac 仍未同时识别到 2 台外接显示器（请检查视频线连接与显示器开机状态）"

    init() {}

    /// 实例调用入口（转发至静态实现）
    func run(
        plan: TopologyRebuildPlan,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming = .default,
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void = { _ in }
    ) async -> TopologyRebuildPhase {
        await Self.run(plan: plan, driver: driver, timing: timing, onPhase: onPhase)
    }

    /// 执行一次性手动闭环拓扑重建，强保证租约 100% 释放
    static func run(
        plan: TopologyRebuildPlan,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming = .default,
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void = { _ in }
    ) async -> TopologyRebuildPhase {
        func emit(_ phase: TopologyRebuildPhase) -> TopologyRebuildPhase {
            onPhase(phase)
            return phase
        }

        switch plan {
        case .insufficientMonitors(let reason):
            return emit(.failed(reason))

        case .hdmiAndDp(let hdmiMonitorId, let hdmiSource, let dpMonitorId, let dpTargetSource):
            return await runStaggeredSequence(
                heldMonitorId: hdmiMonitorId,
                heldSource: hdmiSource,
                wakingMonitorId: dpMonitorId,
                wakingTargetSource: dpTargetSource,
                holdFailureMessage: "无法向 HDMI 显示器下发带宽释放指令",
                isDualDp: false,
                driver: driver,
                timing: timing,
                onPhase: onPhase
            )

        case .dualDpStagger(let firstMonitorId, let firstSource, let secondMonitorId, let secondSource):
            return await runStaggeredSequence(
                heldMonitorId: secondMonitorId,
                heldSource: secondSource,
                wakingMonitorId: firstMonitorId,
                wakingTargetSource: firstSource,
                holdFailureMessage: "无法向第 2 台显示器下发错峰释放指令",
                isDualDp: true,
                driver: driver,
                timing: timing,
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
        isDualDp: Bool,
        driver: TopologyRebuildDriver,
        timing: TopologyRebuildTiming,
        onPhase: @escaping @Sendable (TopologyRebuildPhase) -> Void
    ) async -> TopologyRebuildPhase {
        func finish(_ phase: TopologyRebuildPhase) -> TopologyRebuildPhase {
            onPhase(phase)
            return phase
        }

        // Step 1: 持有租约释放带宽锁 / 并发竞争
        onPhase(.releasingHdmiLock)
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

        // Step 2: 等待前置缓冲，让 Mac 释放 HDMI 带宽管线
        if timing.afterHdmiDropLeadMs > 0 {
            await driver.sleepMs(timing.afterHdmiDropLeadMs)
        }
        if Task.isCancelled {
            await ensureLeaseReleased()
            return finish(.failed("已取消双屏拓扑重建"))
        }

        let baselineAfterHold = driver.captureTopology()
        let isWakingDisplayDetected: (MacTopologySnapshot) -> Bool = { snap in
            if isDualDp {
                if baselineAfterHold.externalCount == 0 {
                    return snap.hasDpExternal || snap.externalCount >= 1
                }
                return snap.externalCount >= 2 || snap.activeDpCount > baselineAfterHold.activeDpCount
            } else {
                return snap.hasDpExternal || snap.externalCount >= 2
            }
        }

        // Step 3: 唤醒目标 DP 屏（切入目标输入源；若尚未在线则触发 HPD 脉冲）
        onPhase(.wakingDpDisplay)
        _ = await driver.switchSource(wakingMonitorId, wakingTargetSource)
        let afterSwitch = driver.captureTopology()
        if !isWakingDisplayDetected(afterSwitch) {
            _ = await driver.pulseHpd(wakingMonitorId, wakingTargetSource, defaultPulseHoldMs)
        }
        if Task.isCancelled {
            await ensureLeaseReleased()
            return finish(.failed("已取消双屏拓扑重建"))
        }

        // Step 4: 事件驱动闭环轮询等待 DP 枚举并连续稳住 dpStableRequiredTicks 拍（零多余死等）
        onPhase(.waitingDpEnumeration)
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

        // Step 5: 立即归还 HDMI / 第 2 台租约，恢复满血输出
        onPhase(.restoringHdmi)
        await ensureLeaseReleased()

        if Task.isCancelled {
            return finish(.failed("已取消双屏拓扑重建"))
        }

        // Step 6: 校验双外接屏最终收敛（连续 2 ticks externalCount >= 2 即立刻成功返回）
        onPhase(.verifyingTopology)
        var verifyWaitedMs = 0
        var convergedTicks = 0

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
}
