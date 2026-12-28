import CoreGraphics
import Foundation

// MARK: - 独立物理工作区持久化模型（display_workspace.json）

struct PersistedDisplayWorkspace: Codable, Equatable, Sendable {
    var version: Int
    var unifiedLayout: UnifiedWorkspaceLayout?
    var rememberedDisplayOrigins: [String: PeerRememberedOrigin]
    var manualDiagonalInches: [String: Double]
    var physicalTopology: PhysicalTopologyConfig?

    init(
        version: Int = 1,
        unifiedLayout: UnifiedWorkspaceLayout? = nil,
        rememberedDisplayOrigins: [String: PeerRememberedOrigin] = [:],
        manualDiagonalInches: [String: Double] = [:],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) {
        self.version = version
        self.unifiedLayout = unifiedLayout
        self.rememberedDisplayOrigins = rememberedDisplayOrigins
        self.manualDiagonalInches = manualDiagonalInches
        self.physicalTopology = (physicalTopology?.isDefaultEmpty ?? true) ? nil : physicalTopology
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.version = try c.decodeIfPresent(Int.self, forKey: .version) ?? 1
        self.unifiedLayout = try? c.decodeIfPresent(UnifiedWorkspaceLayout.self, forKey: .unifiedLayout)
        self.rememberedDisplayOrigins = (try? c.decodeIfPresent([String: PeerRememberedOrigin].self, forKey: .rememberedDisplayOrigins)) ?? [:]
        self.manualDiagonalInches = (try? c.decodeIfPresent([String: Double].self, forKey: .manualDiagonalInches)) ?? [:]
        let decodedTopo = try? c.decodeIfPresent(PhysicalTopologyConfig.self, forKey: .physicalTopology)
        self.physicalTopology = (decodedTopo?.isDefaultEmpty ?? true) ? nil : decodedTopo
    }
}

/// 独立物理工作区存储（与双机配对身份 `peer_identity.json` 解耦）：
/// - 持久化单机/双机多屏毫米校准布局、历史屏幕原点记忆与手动英寸校准覆盖；
/// - 首次升级时支持从旧版 `peer_identity.json` 无损、幂等自动迁移至 `display_workspace.json`。
final class DisplayWorkspaceStore {
    static let defaultFilename = "display_workspace.json"
    static let maxRememberedOriginEntries = 32

    let storageURL: URL
    private let lock = NSLock()
    private var workspace: PersistedDisplayWorkspace
    private var persistedOnDisk: Bool

    static var defaultStorageURL: URL {
        if let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first {
            return appSupport
                .appendingPathComponent("MiDisplay", isDirectory: true)
                .appendingPathComponent(defaultFilename, isDirectory: false)
        }
        return URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("MiDisplay-\(defaultFilename)", isDirectory: false)
    }

    init(storageURL: URL = DisplayWorkspaceStore.defaultStorageURL) {
        self.storageURL = storageURL
        if let existing = Self.readWorkspace(from: storageURL) {
            self.workspace = existing
            self.persistedOnDisk = true
        } else {
            self.workspace = PersistedDisplayWorkspace()
            self.persistedOnDisk = false
        }
    }

    /// 独立工作区是否已成功持久化落盘至 `storageURL`。
    var isPersistedOnDisk: Bool {
        lock.lock()
        let persisted = persistedOnDisk
        lock.unlock()
        guard persisted else { return false }
        var isDir: ObjCBool = false
        return FileManager.default.fileExists(atPath: storageURL.path, isDirectory: &isDir) && !isDir.boolValue
    }

    var currentWorkspace: PersistedDisplayWorkspace {
        lock.lock()
        defer { lock.unlock() }
        return workspace
    }

    var unifiedLayout: UnifiedWorkspaceLayout? {
        lock.lock()
        defer { lock.unlock() }
        return workspace.unifiedLayout
    }

    var rememberedDisplayOrigins: [String: PeerRememberedOrigin] {
        lock.lock()
        defer { lock.unlock() }
        return workspace.rememberedDisplayOrigins
    }

    var rememberedDisplayOriginPoints: [String: CGPoint] {
        lock.lock()
        defer { lock.unlock() }
        var out: [String: CGPoint] = [:]
        out.reserveCapacity(workspace.rememberedDisplayOrigins.count)
        for (key, origin) in workspace.rememberedDisplayOrigins {
            out[key] = CGPoint(x: origin.xMm, y: origin.yMm)
        }
        return out
    }

    var manualDiagonalInches: [String: Double] {
        lock.lock()
        defer { lock.unlock() }
        return workspace.manualDiagonalInches
    }

    var physicalTopology: PhysicalTopologyConfig? {
        lock.lock()
        defer { lock.unlock() }
        return workspace.physicalTopology
    }

    /// 加载独立工作区；若 `display_workspace.json` 尚不存在且旧版 `peer_identity.json`（或传入的 `legacyConfig`）
    /// 中包含非空的 `unifiedLayout` 或 `rememberedDisplayOrigins`，则无损幂等自动迁移并原子落盘。
    @discardableResult
    func loadWorkspace(legacyConfig: PeerPersistedConfig? = nil) -> PersistedDisplayWorkspace {
        lock.lock()
        if let existing = Self.readWorkspace(from: storageURL) {
            workspace = existing
            persistedOnDisk = true
            lock.unlock()
            return existing
        }

        let resolvedLegacy: PeerPersistedConfig? = {
            if let legacyConfig {
                return legacyConfig
            }
            let siblingIdentityURL = storageURL
                .deletingLastPathComponent()
                .appendingPathComponent("peer_identity.json", isDirectory: false)
            guard let data = try? Data(contentsOf: siblingIdentityURL) else { return nil }
            return try? JSONDecoder().decode(PeerPersistedConfig.self, from: data)
        }()

        if let legacy = resolvedLegacy {
            let legacyLayout = legacy.unifiedLayout
            let legacyOrigins = legacy.rememberedDisplayOrigins ?? [:]
            if legacyLayout != nil || !legacyOrigins.isEmpty {
                let migrated = PersistedDisplayWorkspace(
                    version: 1,
                    unifiedLayout: legacyLayout,
                    rememberedDisplayOrigins: Self.pruneRememberedOrigins(legacyOrigins),
                    manualDiagonalInches: [:]
                )
                workspace = migrated
                lock.unlock()
                let saved = Self.writeWorkspaceAtomically(migrated, to: storageURL)
                lock.lock()
                persistedOnDisk = saved
                lock.unlock()
                return migrated
            }
        }

        let empty = workspace
        persistedOnDisk = false
        lock.unlock()
        return empty
    }

    @discardableResult
    func save(_ snapshot: PersistedDisplayWorkspace) -> Bool {
        var normalized = snapshot
        normalized.rememberedDisplayOrigins = Self.pruneRememberedOrigins(snapshot.rememberedDisplayOrigins)
        lock.lock()
        workspace = normalized
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(normalized, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    @discardableResult
    func saveUnifiedLayout(_ layout: UnifiedWorkspaceLayout?) -> Bool {
        lock.lock()
        workspace.unifiedLayout = layout
        if let topo = layout?.physicalTopology, !topo.isDefaultEmpty {
            if let existing = workspace.physicalTopology {
                if PhysicalTopologyConfig.shouldAccept(incoming: topo, over: existing) {
                    workspace.physicalTopology = topo
                }
            } else {
                workspace.physicalTopology = topo
            }
        }
        if let layout {
            Self.mergeRememberedOrigins(
                from: layout,
                physicalTopology: workspace.physicalTopology,
                into: &workspace.rememberedDisplayOrigins
            )
        }
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    @discardableResult
    func savePhysicalTopology(_ config: PhysicalTopologyConfig?) -> Bool {
        lock.lock()
        let normalized = (config?.isDefaultEmpty ?? true) ? nil : config
        workspace.physicalTopology = normalized
        if var layout = workspace.unifiedLayout {
            layout.physicalTopology = normalized
            workspace.unifiedLayout = layout
            if let normalized {
                Self.pruneStaleInactiveSiblingOrigins(
                    for: layout,
                    movedDisplayIds: [],
                    physicalTopology: normalized,
                    into: &workspace.rememberedDisplayOrigins
                )
            }
        }
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    @discardableResult
    func saveRememberedDisplayOrigins(_ origins: [String: PeerRememberedOrigin]) -> Bool {
        lock.lock()
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(origins)
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    @discardableResult
    func upsertRememberedDisplayOrigins(_ origins: [String: PeerRememberedOrigin]) -> Bool {
        guard !origins.isEmpty else { return true }
        lock.lock()
        for (key, value) in origins {
            workspace.rememberedDisplayOrigins[key] = value
        }
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(workspace.rememberedDisplayOrigins)
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    @discardableResult
    func setManualDiagonalInches(_ inches: Double?, forDisplayKey displayKey: String) -> Bool {
        let trimmedKey = displayKey.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmedKey.isEmpty else { return false }
        lock.lock()
        if let inches, inches.isFinite, inches > 0 {
            workspace.manualDiagonalInches[trimmedKey] = inches
        } else {
            workspace.manualDiagonalInches.removeValue(forKey: trimmedKey)
        }
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    /// 原子更新布局与记忆原点（用于解绑时单次落盘裁剪远端条目并完整保留本机校准）。
    @discardableResult
    func replaceWorkspaceState(
        unifiedLayout: UnifiedWorkspaceLayout?,
        rememberedDisplayOrigins: [String: PeerRememberedOrigin]
    ) -> Bool {
        lock.lock()
        workspace.unifiedLayout = unifiedLayout
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(rememberedDisplayOrigins)
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    // MARK: - Internal Helpers

    private static func mergeRememberedOrigins(
        from layout: UnifiedWorkspaceLayout,
        physicalTopology: PhysicalTopologyConfig? = nil,
        into storage: inout [String: PeerRememberedOrigin]
    ) {
        guard !layout.displays.isEmpty else { return }
        let incomingStamp: Int64? = layout.updatedAtMs > 0 ? layout.updatedAtMs : nil
        var activeKeys: Set<String> = []
        activeKeys.reserveCapacity(layout.displays.count)
        var movedDisplayIds: Set<String> = []

        for disp in layout.displays {
            guard !disp.hostId.isEmpty, !disp.displayKey.isEmpty,
                  disp.xMm.isFinite, disp.yMm.isFinite else { continue }
            activeKeys.insert(disp.id)
            let prevOwn = storage[disp.id]
            let ownMoved: Bool = prevOwn.map {
                !$0.xMm.isFinite || !$0.yMm.isFinite
                    || abs(disp.xMm - $0.xMm) > 1.0
                    || abs(disp.yMm - $0.yMm) > 1.0
            } ?? false
            if ownMoved {
                movedDisplayIds.insert(disp.id)
            }
            let effectiveStamp = incomingStamp ?? (ownMoved ? nil : prevOwn?.updatedAtMs)
            storage[disp.id] = PeerRememberedOrigin(
                xMm: disp.xMm,
                yMm: disp.yMm,
                updatedAtMs: effectiveStamp,
                widthMm: (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil,
                heightMm: (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil
            )
        }

        let effectiveTopology = (physicalTopology?.isDefaultEmpty == false ? physicalTopology : nil)
            ?? (layout.physicalTopology?.isDefaultEmpty == false ? layout.physicalTopology : nil)
        if let effectiveTopology {
            pruneStaleInactiveSiblingOrigins(
                for: layout,
                movedDisplayIds: movedDisplayIds,
                physicalTopology: effectiveTopology,
                into: &storage
            )
        }
        storage = pruneRememberedOrigins(storage, protectedKeys: activeKeys)
    }

    private static func pruneStaleInactiveSiblingOrigins(
        for layout: UnifiedWorkspaceLayout,
        movedDisplayIds: Set<String>,
        physicalTopology: PhysicalTopologyConfig,
        into storage: inout [String: PeerRememberedOrigin]
    ) {
        guard !layout.displays.isEmpty, !physicalTopology.mergedGroups.isEmpty else { return }
        let activeKeys = Set(layout.displays.map(\.id))
        let threshold = PeerLayoutEngine.siblingRelocationThresholdMm

        for disp in layout.displays {
            guard !disp.hostId.isEmpty, !disp.displayKey.isEmpty,
                  disp.xMm.isFinite, disp.yMm.isFinite else { continue }
            let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
            guard let group = physicalTopology.mergedGroup(containingEndpoint: ep) else { continue }
            let ownMoved = movedDisplayIds.contains(disp.id)
            let dispHasSize = disp.widthMm.isFinite && disp.heightMm.isFinite && disp.widthMm > 0 && disp.heightMm > 0

            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                if parsed.hostId == disp.hostId && parsed.displayKey == disp.displayKey { continue }
                let sibKey = "\(parsed.hostId)#\(parsed.displayKey)"
                if activeKeys.contains(sibKey) { continue }
                guard let sibRem = storage[sibKey] else { continue }

                let shouldEvict: Bool
                if ownMoved || !sibRem.xMm.isFinite || !sibRem.yMm.isFinite {
                    shouldEvict = true
                } else if dispHasSize,
                          let sibW = sibRem.widthMm, let sibH = sibRem.heightMm,
                          sibW.isFinite, sibH.isFinite, sibW > 0, sibH > 0 {
                    let sameOrientation = (sibW >= sibH) == (disp.widthMm >= disp.heightMm)
                    if sameOrientation {
                        let expectedX = disp.xMm + (disp.widthMm - sibW) * 0.5
                        let expectedY = disp.yMm + (disp.heightMm - sibH) * 0.5
                        shouldEvict = abs(sibRem.xMm - expectedX) > threshold
                            || abs(sibRem.yMm - expectedY) > threshold
                    } else {
                        let dispCenterX = disp.xMm + disp.widthMm * 0.5
                        let dispCenterY = disp.yMm + disp.heightMm * 0.5
                        let sibCenterX = sibRem.xMm + sibW * 0.5
                        let sibCenterY = sibRem.yMm + sibH * 0.5
                        shouldEvict = abs(sibCenterX - dispCenterX) > threshold
                            || abs(sibCenterY - dispCenterY) > threshold
                    }
                } else {
                    shouldEvict = abs(sibRem.xMm - disp.xMm) > threshold
                        || abs(sibRem.yMm - disp.yMm) > threshold
                }

                if shouldEvict {
                    storage.removeValue(forKey: sibKey)
                }
            }
        }
    }

    private static func pruneRememberedOrigins(
        _ map: [String: PeerRememberedOrigin],
        protectedKeys: Set<String> = []
    ) -> [String: PeerRememberedOrigin] {
        guard map.count > maxRememberedOriginEntries else { return map }
        let kept = map.sorted { lhs, rhs in
            let la = protectedKeys.contains(lhs.key)
            let ra = protectedKeys.contains(rhs.key)
            if la != ra { return la }
            let lt = lhs.value.updatedAtMs ?? 0
            let rt = rhs.value.updatedAtMs ?? 0
            if lt != rt { return lt > rt }
            return lhs.key < rhs.key
        }.prefix(maxRememberedOriginEntries)
        return Dictionary(uniqueKeysWithValues: kept.map { ($0.key, $0.value) })
    }

    private static func readWorkspace(from url: URL) -> PersistedDisplayWorkspace? {
        guard FileManager.default.fileExists(atPath: url.path),
              let data = try? Data(contentsOf: url),
              let decoded = try? JSONDecoder().decode(PersistedDisplayWorkspace.self, from: data) else {
            return nil
        }
        return decoded
    }

    @discardableResult
    private static func writeWorkspaceAtomically(_ workspace: PersistedDisplayWorkspace, to url: URL) -> Bool {
        let fm = FileManager.default
        let dir = url.deletingLastPathComponent()
        var isDir: ObjCBool = false
        if !fm.fileExists(atPath: dir.path, isDirectory: &isDir) {
            do {
                try fm.createDirectory(at: dir, withIntermediateDirectories: true)
            } catch {
                AppLogger.shared.warning("DisplayWorkspaceStore 创建目录失败 (\(dir.path)): \(error)", category: .peer)
                return false
            }
        } else if !isDir.boolValue {
            AppLogger.shared.warning("DisplayWorkspaceStore 目标父路径不是目录 (\(dir.path))", category: .peer)
            return false
        }

        let data: Data
        do {
            data = try JSONEncoder().encode(workspace)
        } catch {
            AppLogger.shared.warning("DisplayWorkspaceStore 编码工作区快照失败: \(error)", category: .peer)
            return false
        }

        let tmpURL = dir.appendingPathComponent(".\(url.lastPathComponent).tmp.\(UUID().uuidString)", isDirectory: false)
        do {
            try data.write(to: tmpURL, options: .atomic)
            try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: tmpURL.path)
            if fm.fileExists(atPath: url.path) {
                _ = try fm.replaceItemAt(url, withItemAt: tmpURL, backupItemName: nil, options: [])
            } else {
                try fm.moveItem(at: tmpURL, to: url)
            }
            try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
            return true
        } catch {
            try? fm.removeItem(at: tmpURL)
            AppLogger.shared.warning("DisplayWorkspaceStore 写盘失败 (\(url.path)): \(error)", category: .peer)
            return false
        }
    }
}

// MARK: - 休眠唤醒 8.0s 拓扑冻结门控器

/// 休眠与唤醒阶段保护已校准毫米布局的纯值类型状态机：
/// - 睡眠期间及唤醒后默认 `8000ms` 窗口内，禁止用 OS 临时坐标破坏性重建毫米布局；
/// - 冻结窗内若当前在线本机屏仅为历史已记忆本机屏的真子集（例如 HDMI 先醒、DP 慢醒未上线），
///   延迟广播残缺拓扑至对端；一旦全部记忆屏到齐或冻结窗到期，立即放行收敛。
struct WakeTopologyFreezeGate: Equatable, Sendable {
    static let defaultWakeWindowMs: Int64 = 8000

    private(set) var isSleeping: Bool
    private(set) var sleepStartedAtMs: Int64?
    private(set) var freezeUntilMs: Int64

    init(
        isSleeping: Bool = false,
        sleepStartedAtMs: Int64? = nil,
        freezeUntilMs: Int64 = 0
    ) {
        self.isSleeping = isSleeping
        self.sleepStartedAtMs = sleepStartedAtMs
        self.freezeUntilMs = freezeUntilMs
    }

    mutating func enterSleep(nowMs: Int64) {
        isSleeping = true
        sleepStartedAtMs = nowMs
    }

    mutating func handleWake(nowMs: Int64, windowMs: Int64 = WakeTopologyFreezeGate.defaultWakeWindowMs) {
        isSleeping = false
        sleepStartedAtMs = nil
        let effectiveWindow = max(0, windowMs)
        let target = nowMs + effectiveWindow
        if target > freezeUntilMs {
            freezeUntilMs = target
        }
    }

    mutating func extendSuppression(durationMs: Int64, nowMs: Int64) {
        guard durationMs > 0 else { return }
        let target = nowMs + durationMs
        if target > freezeUntilMs {
            freezeUntilMs = target
        }
    }

    /// 睡眠中或尚处于冻结窗口（`nowMs < freezeUntilMs`）时返回 `true`，
    /// 阻止 `updateLocalClusterFromOsChange` 用半残的临时 OS 坐标冲毁已校准物理布局。
    func shouldSuppressDestructiveOsResynthesis(nowMs: Int64) -> Bool {
        isSleeping || nowMs < freezeUntilMs
    }

    /// 处于冻结窗口内且当前在线本机屏仅为历史已记忆本机屏的真子集时返回 `true`，
    /// 延迟广播残缺拓扑；当全部记忆屏上线或冻结窗到期时立即返回 `false` 放行收敛。
    func shouldDeferPartialTopologyBroadcast(
        activeLocalDisplayKeys: Set<String>,
        rememberedLocalDisplayKeys: Set<String>,
        nowMs: Int64
    ) -> Bool {
        guard shouldSuppressDestructiveOsResynthesis(nowMs: nowMs) else {
            return false
        }
        guard !rememberedLocalDisplayKeys.isEmpty else {
            return false
        }
        return activeLocalDisplayKeys.isStrictSubset(of: rememberedLocalDisplayKeys)
    }

    func remainingFreezeMs(nowMs: Int64) -> Int64 {
        max(0, freezeUntilMs - nowMs)
    }
}
