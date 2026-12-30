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
        let version = try c.decodeIfPresent(Int.self, forKey: .version) ?? 1
        let unifiedLayout = try? c.decodeIfPresent(UnifiedWorkspaceLayout.self, forKey: .unifiedLayout)
        let rememberedDisplayOrigins = PeerRememberedOrigin.decodeLossyDictionary(
            from: c,
            forKey: .rememberedDisplayOrigins
        )
        let manualDiagonalInches = (try? c.decodeIfPresent([String: Double].self, forKey: .manualDiagonalInches)) ?? [:]
        let decodedTopo = try? c.decodeIfPresent(PhysicalTopologyConfig.self, forKey: .physicalTopology)
        let raw = PersistedDisplayWorkspace(
            version: version,
            unifiedLayout: unifiedLayout,
            rememberedDisplayOrigins: rememberedDisplayOrigins,
            manualDiagonalInches: manualDiagonalInches,
            physicalTopology: (decodedTopo?.isDefaultEmpty ?? true) ? nil : decodedTopo
        )
        self = DisplayWorkspaceStore.sanitize(raw).workspace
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
        if let loaded = Self.readWorkspace(from: storageURL) {
            self.workspace = loaded.workspace
            if loaded.hadInvalidKeys {
                _ = Self.writeWorkspaceAtomically(loaded.workspace, to: storageURL)
            }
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
        if let loaded = Self.readWorkspace(from: storageURL) {
            workspace = loaded.workspace
            persistedOnDisk = true
            lock.unlock()
            if loaded.hadInvalidKeys {
                _ = Self.writeWorkspaceAtomically(loaded.workspace, to: storageURL)
            }
            return loaded.workspace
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
                var migrated = Self.sanitize(PersistedDisplayWorkspace(
                    version: 1,
                    unifiedLayout: legacyLayout,
                    rememberedDisplayOrigins: legacyOrigins,
                    manualDiagonalInches: [:]
                )).workspace
                migrated.rememberedDisplayOrigins = Self.pruneRememberedOrigins(migrated.rememberedDisplayOrigins)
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
        var normalized = Self.sanitize(snapshot).workspace
        normalized.rememberedDisplayOrigins = Self.pruneRememberedOrigins(normalized.rememberedDisplayOrigins)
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
        saveAuthoritativeUserLayout(layout)
    }

    /// 权威用户布局写入（画布拖拽应用、实屏校准确认、稳态系统设置拖动、胜出远端 0x11）：
    /// - 写入本机/活跃屏幕权威物理槽位（含 `rotationDegrees` 与 `widthMm/heightMm`）；
    /// - 对同 `mergedGroup` 非活跃兄弟端点**绝不抹除**，而是中心对齐同步至共享物理槽位并保留兄弟自身尺寸与旋转角；
    /// - 若携带 `canonicalOrigins`，按每键 LWW 合并。
    @discardableResult
    func saveAuthoritativeUserLayout(
        _ layout: UnifiedWorkspaceLayout?,
        canonicalStampMs: Int64? = nil
    ) -> Bool {
        let sanitizedLayout = layout.map(Self.sanitizeLayout)
        lock.lock()
        workspace.unifiedLayout = sanitizedLayout
        if let topo = sanitizedLayout?.physicalTopology, !topo.isDefaultEmpty {
            if let existing = workspace.physicalTopology {
                if PhysicalTopologyConfig.shouldAccept(incoming: topo, over: existing) {
                    workspace.physicalTopology = topo
                }
            } else {
                workspace.physicalTopology = topo
            }
        }
        if let sanitizedLayout {
            let effectiveTopology = Self.effectivePhysicalTopology(
                stored: workspace.physicalTopology,
                layout: sanitizedLayout.physicalTopology
            )
            if let incomingCanonical = sanitizedLayout.canonicalOrigins, !incomingCanonical.isEmpty {
                _ = Self.mergeCanonicalOriginMap(incomingCanonical, into: &workspace.rememberedDisplayOrigins)
            }
            Self.applyAuthoritativeRememberedOrigins(
                from: sanitizedLayout,
                canonicalStampMs: canonicalStampMs,
                physicalTopology: effectiveTopology,
                into: &workspace.rememberedDisplayOrigins
            )
            if let incomingCanonical = sanitizedLayout.canonicalOrigins, !incomingCanonical.isEmpty {
                _ = Self.mergeCanonicalOriginMap(incomingCanonical, into: &workspace.rememberedDisplayOrigins)
            }
            let activeKeys = Set(sanitizedLayout.displays.map(\.id))
            let protected = Self.protectedKeysWithMergedSiblings(
                activeKeys: activeKeys,
                physicalTopology: effectiveTopology
            )
            workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(
                workspace.rememberedDisplayOrigins,
                protectedKeys: protected
            )
        }
        workspace = Self.sanitize(workspace).workspace
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    /// 运行时投影布局写入（常规拓扑刷新、0x10 拓扑同步、切源收敛）：
    /// - 更新运行时活跃视图 `workspace.unifiedLayout` 与 LWW 物理拓扑；
    /// - 对已存在的权威常量键 **100% 只读**（绝不覆写坐标、尺寸、旋转角或时间戳）；
    /// - 仅对完全缺失的新键补种初始值（优先中心对齐同 `mergedGroup` 兄弟槽位）；
    /// - 若携带 `canonicalOrigins`，按每键 LWW 合并（绝不回退本机更新条目）。
    @discardableResult
    func saveRuntimeProjectedLayout(_ layout: UnifiedWorkspaceLayout?) -> Bool {
        let sanitizedLayout = layout.map(Self.sanitizeLayout)
        lock.lock()
        workspace.unifiedLayout = sanitizedLayout
        if let topo = sanitizedLayout?.physicalTopology, !topo.isDefaultEmpty {
            if let existing = workspace.physicalTopology {
                if PhysicalTopologyConfig.shouldAccept(incoming: topo, over: existing) {
                    workspace.physicalTopology = topo
                }
            } else {
                workspace.physicalTopology = topo
            }
        }
        if let sanitizedLayout {
            let effectiveTopology = Self.effectivePhysicalTopology(
                stored: workspace.physicalTopology,
                layout: sanitizedLayout.physicalTopology
            )
            if let incomingCanonical = sanitizedLayout.canonicalOrigins, !incomingCanonical.isEmpty {
                _ = Self.mergeCanonicalOriginMap(incomingCanonical, into: &workspace.rememberedDisplayOrigins)
            }
            Self.seedMissingRememberedOrigins(
                from: sanitizedLayout,
                physicalTopology: effectiveTopology,
                into: &workspace.rememberedDisplayOrigins
            )
            let activeKeys = Set(sanitizedLayout.displays.map(\.id))
            let protected = Self.protectedKeysWithMergedSiblings(
                activeKeys: activeKeys,
                physicalTopology: effectiveTopology
            )
            workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(
                workspace.rememberedDisplayOrigins,
                protectedKeys: protected
            )
        }
        workspace = Self.sanitize(workspace).workspace
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    /// 显式按每键 LWW 合并远端 `0x11` 携带的 `canonicalOrigins`（不修改运行时 `unifiedLayout`）。
    @discardableResult
    func mergeCanonicalOrigins(
        _ incoming: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> Bool {
        guard !incoming.isEmpty else { return true }
        lock.lock()
        let changed = Self.mergeCanonicalOriginMap(incoming, into: &workspace.rememberedDisplayOrigins)
        guard changed else {
            lock.unlock()
            return true
        }
        let effectiveTopology = Self.effectivePhysicalTopology(
            stored: workspace.physicalTopology,
            layout: physicalTopology ?? workspace.unifiedLayout?.physicalTopology
        )
        let activeKeys = Set((workspace.unifiedLayout?.displays ?? []).map(\.id))
        let protected = Self.protectedKeysWithMergedSiblings(
            activeKeys: activeKeys,
            physicalTopology: effectiveTopology
        )
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(
            workspace.rememberedDisplayOrigins,
            protectedKeys: protected
        )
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
        }
        // 合组时绝不抹除任一端点的权威原点记忆；若一端活跃/较新而另一端缺失，仅同步补种共享槽位。
        if let normalized {
            Self.syncMissingMergedGroupEndpoints(
                for: workspace.unifiedLayout,
                physicalTopology: normalized,
                into: &workspace.rememberedDisplayOrigins
            )
            let activeKeys = Set((workspace.unifiedLayout?.displays ?? []).map(\.id))
            let protected = Self.protectedKeysWithMergedSiblings(
                activeKeys: activeKeys,
                physicalTopology: normalized
            )
            workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(
                workspace.rememberedDisplayOrigins,
                protectedKeys: protected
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
    func saveRememberedDisplayOrigins(_ origins: [String: PeerRememberedOrigin]) -> Bool {
        let filteredOrigins = origins.filter { key, val in
            !PeerLayoutEngine.isInvalidCompositeOriginKey(key) && val.xMm.isFinite && val.yMm.isFinite
        }
        lock.lock()
        let activeKeys = Set((workspace.unifiedLayout?.displays ?? []).map(\.id))
        let effectiveTopology = Self.effectivePhysicalTopology(
            stored: workspace.physicalTopology,
            layout: workspace.unifiedLayout?.physicalTopology
        )
        let protected = Self.protectedKeysWithMergedSiblings(
            activeKeys: activeKeys,
            physicalTopology: effectiveTopology
        )
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(filteredOrigins, protectedKeys: protected)
        workspace = Self.sanitize(workspace).workspace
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
            guard !PeerLayoutEngine.isInvalidCompositeOriginKey(key),
                  value.xMm.isFinite, value.yMm.isFinite else { continue }
            workspace.rememberedDisplayOrigins[key] = value
        }
        let activeKeys = Set((workspace.unifiedLayout?.displays ?? []).map(\.id))
        let effectiveTopology = Self.effectivePhysicalTopology(
            stored: workspace.physicalTopology,
            layout: workspace.unifiedLayout?.physicalTopology
        )
        let protected = Self.protectedKeysWithMergedSiblings(
            activeKeys: activeKeys,
            physicalTopology: effectiveTopology
        )
        workspace = Self.sanitize(workspace).workspace
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(
            workspace.rememberedDisplayOrigins,
            protectedKeys: protected
        )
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
        if PeerLayoutEngine.isInvalidDisplayKey(trimmedKey) {
            lock.lock()
            let cleaned = Self.sanitize(workspace)
            workspace = cleaned.workspace
            let snapshot = cleaned.changed ? cleaned.workspace : nil
            lock.unlock()
            if let snapshot {
                let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
                lock.lock()
                persistedOnDisk = ok
                lock.unlock()
            }
            return false
        }
        lock.lock()
        workspace = Self.sanitize(workspace).workspace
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
        workspace.rememberedDisplayOrigins = rememberedDisplayOrigins
        workspace = Self.sanitize(workspace).workspace
        workspace.rememberedDisplayOrigins = Self.pruneRememberedOrigins(workspace.rememberedDisplayOrigins)
        let snapshot = workspace
        lock.unlock()
        let ok = Self.writeWorkspaceAtomically(snapshot, to: storageURL)
        lock.lock()
        persistedOnDisk = ok
        lock.unlock()
        return ok
    }

    // MARK: - Ghost Key Sanitization & Internal Helpers

    static func sanitize(_ workspace: PersistedDisplayWorkspace) -> (workspace: PersistedDisplayWorkspace, changed: Bool) {
        var out = workspace
        var changed = false

        let filteredOrigins = out.rememberedDisplayOrigins.filter { key, val in
            !PeerLayoutEngine.isInvalidCompositeOriginKey(key) && val.xMm.isFinite && val.yMm.isFinite
        }
        if filteredOrigins.count != out.rememberedDisplayOrigins.count {
            out.rememberedDisplayOrigins = filteredOrigins
            changed = true
        }

        let filteredDiagonals = out.manualDiagonalInches.filter { key, _ in
            !PeerLayoutEngine.isInvalidDisplayKey(key)
        }
        if filteredDiagonals.count != out.manualDiagonalInches.count {
            out.manualDiagonalInches = filteredDiagonals
            changed = true
        }

        if let layout = out.unifiedLayout {
            let cleanedLayout = sanitizeLayout(layout)
            if cleanedLayout != layout {
                out.unifiedLayout = cleanedLayout
                changed = true
            }
        }

        return (workspace: out, changed: changed)
    }

    private static func sanitizeLayout(_ layout: UnifiedWorkspaceLayout) -> UnifiedWorkspaceLayout {
        var cleaned = layout
        let filteredDisplays = cleaned.displays.filter { !PeerLayoutEngine.isInvalidDisplayKey($0.displayKey) }
        if filteredDisplays.count != cleaned.displays.count {
            cleaned.displays = filteredDisplays
        }
        if let origins = cleaned.canonicalOrigins {
            let filteredOrigins = origins.filter { key, val in
                !PeerLayoutEngine.isInvalidCompositeOriginKey(key) && val.xMm.isFinite && val.yMm.isFinite
            }
            if filteredOrigins.count != origins.count {
                cleaned.canonicalOrigins = filteredOrigins.isEmpty ? nil : filteredOrigins
            }
        }
        return cleaned
    }

    private static func rawJsonContainsInvalidKeys(_ data: Data) -> Bool {
        guard let root = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            return false
        }
        if let origins = root["rememberedDisplayOrigins"] as? [String: Any],
           origins.keys.contains(where: PeerLayoutEngine.isInvalidCompositeOriginKey) {
            return true
        }
        if let diagonals = root["manualDiagonalInches"] as? [String: Any],
           diagonals.keys.contains(where: PeerLayoutEngine.isInvalidDisplayKey) {
            return true
        }
        if let layout = root["unifiedLayout"] as? [String: Any] {
            if let canonical = layout["canonicalOrigins"] as? [String: Any],
               canonical.keys.contains(where: PeerLayoutEngine.isInvalidCompositeOriginKey) {
                return true
            }
            if let displays = layout["displays"] as? [[String: Any]],
               displays.contains(where: { PeerLayoutEngine.isInvalidDisplayKey(($0["displayKey"] as? String) ?? "") }) {
                return true
            }
        }
        return false
    }

    private static func effectivePhysicalTopology(
        stored: PhysicalTopologyConfig?,
        layout: PhysicalTopologyConfig?
    ) -> PhysicalTopologyConfig? {
        if let stored, !stored.isDefaultEmpty { return stored }
        if let layout, !layout.isDefaultEmpty { return layout }
        return nil
    }

    static func mergeCanonicalOriginMap(
        _ incoming: [String: PeerRememberedOrigin],
        into storage: inout [String: PeerRememberedOrigin]
    ) -> Bool {
        var changed = false
        let invalidExistingKeys = storage.keys.filter { PeerLayoutEngine.isInvalidCompositeOriginKey($0) }
        for badKey in invalidExistingKeys {
            storage.removeValue(forKey: badKey)
            changed = true
        }
        for (key, rawInc) in incoming {
            guard !PeerLayoutEngine.isInvalidCompositeOriginKey(key),
                  rawInc.xMm.isFinite, rawInc.yMm.isFinite else { continue }
            let incHasValidSize = (rawInc.widthMm.map { $0.isFinite && $0 > 0 } == true)
                && (rawInc.heightMm.map { $0.isFinite && $0 > 0 } == true)
            let incLogicalW = rawInc.logicalWidth.flatMap { $0 > 0 ? $0 : nil }
            let incLogicalH = rawInc.logicalHeight.flatMap { $0 > 0 ? $0 : nil }
            let inc = PeerRememberedOrigin(
                xMm: rawInc.xMm,
                yMm: rawInc.yMm,
                updatedAtMs: rawInc.updatedAtMs,
                widthMm: incHasValidSize ? rawInc.widthMm : nil,
                heightMm: incHasValidSize ? rawInc.heightMm : nil,
                rotationDegrees: rawInc.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees),
                logicalWidth: incLogicalW,
                logicalHeight: incLogicalH
            )
            guard let local = storage[key] else {
                storage[key] = inc
                changed = true
                continue
            }
            let incTs = inc.updatedAtMs ?? 0
            let locTs = local.updatedAtMs ?? 0
            let localHasValidSize = (local.widthMm.map { $0.isFinite && $0 > 0 } == true)
                && (local.heightMm.map { $0.isFinite && $0 > 0 } == true)
            if incTs > locTs {
                var next = inc
                if next.rotationDegrees == nil, let localRot = local.rotationDegrees {
                    next.rotationDegrees = PeerRememberedOrigin.normalizeRotationDegrees(localRot)
                }
                if !incHasValidSize && localHasValidSize {
                    next.widthMm = local.widthMm
                    next.heightMm = local.heightMm
                }
                if next.logicalWidth == nil, let lw = local.logicalWidth, lw > 0 {
                    next.logicalWidth = lw
                }
                if next.logicalHeight == nil, let lh = local.logicalHeight, lh > 0 {
                    next.logicalHeight = lh
                }
                if local != next {
                    storage[key] = next
                    changed = true
                }
            } else if incTs == locTs {
                var merged = local
                var backfilled = false
                if merged.rotationDegrees == nil, let rot = inc.rotationDegrees {
                    merged.rotationDegrees = rot
                    backfilled = true
                }
                if !localHasValidSize && incHasValidSize {
                    merged.widthMm = inc.widthMm
                    merged.heightMm = inc.heightMm
                    backfilled = true
                }
                if merged.logicalWidth == nil, let lw = inc.logicalWidth, lw > 0 {
                    merged.logicalWidth = lw
                    backfilled = true
                }
                if merged.logicalHeight == nil, let lh = inc.logicalHeight, lh > 0 {
                    merged.logicalHeight = lh
                    backfilled = true
                }
                if backfilled && merged != local {
                    storage[key] = merged
                    changed = true
                }
            }
        }
        return changed
    }

    static func applyAuthoritativeRememberedOrigins(
        from layout: UnifiedWorkspaceLayout,
        canonicalStampMs: Int64? = nil,
        physicalTopology: PhysicalTopologyConfig? = nil,
        into storage: inout [String: PeerRememberedOrigin]
    ) {
        let invalidExistingKeys = storage.keys.filter { PeerLayoutEngine.isInvalidCompositeOriginKey($0) }
        for badKey in invalidExistingKeys {
            storage.removeValue(forKey: badKey)
        }
        guard !layout.displays.isEmpty else { return }
        let explicitStamp: Int64? = (canonicalStampMs.flatMap { $0 > 0 ? $0 : nil })
            ?? (layout.updatedAtMs > 0 ? layout.updatedAtMs : nil)
        let activeKeys = Set(layout.displays.map(\.id))

        for disp in layout.displays {
            guard !PeerLayoutEngine.isInvalidCompositeOriginKey(disp.id),
                  disp.xMm.isFinite, disp.yMm.isFinite else { continue }
            let prevOwn = storage[disp.id]
            let ownMoved: Bool = prevOwn.map {
                !$0.xMm.isFinite || !$0.yMm.isFinite
                    || abs(disp.xMm - $0.xMm) > 1.0
                    || abs(disp.yMm - $0.yMm) > 1.0
            } ?? false
            let effectiveStamp = explicitStamp ?? (ownMoved ? nil : prevOwn?.updatedAtMs)
            let validW = (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil
            let validH = (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil
            let validLogicalW = (disp.logicalW.isFinite && disp.logicalW > 0)
                ? Int(disp.logicalW.rounded())
                : prevOwn?.logicalWidth
            let validLogicalH = (disp.logicalH.isFinite && disp.logicalH > 0)
                ? Int(disp.logicalH.rounded())
                : prevOwn?.logicalHeight
            storage[disp.id] = PeerRememberedOrigin(
                xMm: disp.xMm,
                yMm: disp.yMm,
                updatedAtMs: effectiveStamp,
                widthMm: validW,
                heightMm: validH,
                rotationDegrees: PeerRememberedOrigin.normalizeRotationDegrees(disp.rotationDegrees),
                logicalWidth: validLogicalW,
                logicalHeight: validLogicalH
            )

            guard let physicalTopology, !physicalTopology.mergedGroups.isEmpty else { continue }
            let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
            guard let group = physicalTopology.mergedGroup(containingEndpoint: ep) else { continue }
            let dispHasSize = (validW != nil && validH != nil)

            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                if parsed.hostId == disp.hostId && parsed.displayKey == disp.displayKey { continue }
                let sibKey = "\(parsed.hostId)#\(parsed.displayKey)"
                guard !PeerLayoutEngine.isInvalidCompositeOriginKey(sibKey) else { continue }
                if activeKeys.contains(sibKey) { continue }

                let existing = storage[sibKey]
                if let sib = existing,
                   dispHasSize,
                   let sibW = sib.widthMm, let sibH = sib.heightMm,
                   sibW.isFinite, sibH.isFinite, sibW > 0, sibH > 0 {
                    let syncedX = PeerLayoutEngine.round1(disp.xMm + (disp.widthMm - sibW) * 0.5)
                    let syncedY = PeerLayoutEngine.round1(disp.yMm + (disp.heightMm - sibH) * 0.5)
                    storage[sibKey] = PeerRememberedOrigin(
                        xMm: syncedX,
                        yMm: syncedY,
                        updatedAtMs: effectiveStamp ?? sib.updatedAtMs,
                        widthMm: sibW,
                        heightMm: sibH,
                        rotationDegrees: sib.rotationDegrees,
                        logicalWidth: sib.logicalWidth,
                        logicalHeight: sib.logicalHeight
                    )
                } else {
                    storage[sibKey] = PeerRememberedOrigin(
                        xMm: disp.xMm,
                        yMm: disp.yMm,
                        updatedAtMs: effectiveStamp ?? existing?.updatedAtMs,
                        widthMm: existing?.widthMm,
                        heightMm: existing?.heightMm,
                        rotationDegrees: existing?.rotationDegrees,
                        logicalWidth: existing?.logicalWidth,
                        logicalHeight: existing?.logicalHeight
                    )
                }
            }
        }
    }

    private static func seedMissingRememberedOrigins(
        from layout: UnifiedWorkspaceLayout,
        physicalTopology: PhysicalTopologyConfig?,
        into storage: inout [String: PeerRememberedOrigin]
    ) {
        let invalidExistingKeys = storage.keys.filter { PeerLayoutEngine.isInvalidCompositeOriginKey($0) }
        for badKey in invalidExistingKeys {
            storage.removeValue(forKey: badKey)
        }
        guard !layout.displays.isEmpty else { return }
        let layoutStamp: Int64? = layout.updatedAtMs > 0 ? layout.updatedAtMs : nil

        for disp in layout.displays {
            guard !PeerLayoutEngine.isInvalidCompositeOriginKey(disp.id),
                  disp.xMm.isFinite, disp.yMm.isFinite else { continue }
            // 已有权威记录：100% 只读，严禁修改任何字段
            guard storage[disp.id] == nil else { continue }

            let validW = (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil
            let validH = (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil
            let validLogicalW = (disp.logicalW.isFinite && disp.logicalW > 0) ? Int(disp.logicalW.rounded()) : nil
            let validLogicalH = (disp.logicalH.isFinite && disp.logicalH > 0) ? Int(disp.logicalH.rounded()) : nil
            let normRot = PeerRememberedOrigin.normalizeRotationDegrees(disp.rotationDegrees)

            // 优先从同 mergedGroup 已有权威兄弟槽位中心对齐补种
            var seededFromSibling: PeerRememberedOrigin?
            if let physicalTopology, !physicalTopology.mergedGroups.isEmpty {
                let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
                if let group = physicalTopology.mergedGroup(containingEndpoint: ep) {
                    var bestSib: PeerRememberedOrigin?
                    for candidateEp in group.endpointKeys {
                        guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                        if parsed.hostId == disp.hostId && parsed.displayKey == disp.displayKey { continue }
                        let sibKey = "\(parsed.hostId)#\(parsed.displayKey)"
                        guard !PeerLayoutEngine.isInvalidCompositeOriginKey(sibKey),
                              let sib = storage[sibKey], sib.xMm.isFinite, sib.yMm.isFinite else { continue }
                        if bestSib == nil || (sib.updatedAtMs ?? 0) > (bestSib?.updatedAtMs ?? 0) {
                            bestSib = sib
                        }
                    }
                    if let sib = bestSib {
                        let xMm: Double
                        let yMm: Double
                        if let w = validW, let h = validH,
                           let sibW = sib.widthMm, let sibH = sib.heightMm,
                           sibW.isFinite, sibH.isFinite, sibW > 0, sibH > 0 {
                            xMm = PeerLayoutEngine.round1(sib.xMm + (sibW - w) * 0.5)
                            yMm = PeerLayoutEngine.round1(sib.yMm + (sibH - h) * 0.5)
                        } else {
                            xMm = sib.xMm
                            yMm = sib.yMm
                        }
                        seededFromSibling = PeerRememberedOrigin(
                            xMm: xMm,
                            yMm: yMm,
                            updatedAtMs: sib.updatedAtMs ?? layoutStamp,
                            widthMm: validW,
                            heightMm: validH,
                            rotationDegrees: normRot,
                            logicalWidth: validLogicalW,
                            logicalHeight: validLogicalH
                        )
                    }
                }
            }

            storage[disp.id] = seededFromSibling ?? PeerRememberedOrigin(
                xMm: disp.xMm,
                yMm: disp.yMm,
                updatedAtMs: layoutStamp,
                widthMm: validW,
                heightMm: validH,
                rotationDegrees: normRot,
                logicalWidth: validLogicalW,
                logicalHeight: validLogicalH
            )
        }
    }

    private static func syncMissingMergedGroupEndpoints(
        for layout: UnifiedWorkspaceLayout?,
        physicalTopology: PhysicalTopologyConfig,
        into storage: inout [String: PeerRememberedOrigin]
    ) {
        guard !physicalTopology.mergedGroups.isEmpty else { return }
        let activeById: [String: UnifiedDisplayPlacement] = Dictionary(
            (layout?.displays ?? []).map { ($0.id, $0) },
            uniquingKeysWith: { first, _ in first }
        )

        for group in physicalTopology.mergedGroups {
            var anchorRecord: PeerRememberedOrigin?
            var anchorIsActive = false

            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                let fullId = "\(parsed.hostId)#\(parsed.displayKey)"
                let activeDisp = activeById[fullId]
                let storedRec = storage[fullId]
                let candidateRec: PeerRememberedOrigin? = {
                    if let rec = storedRec, rec.xMm.isFinite, rec.yMm.isFinite {
                        return rec
                    }
                    if let disp = activeDisp, disp.xMm.isFinite, disp.yMm.isFinite {
                        return PeerRememberedOrigin(
                            xMm: disp.xMm,
                            yMm: disp.yMm,
                            updatedAtMs: (layout?.updatedAtMs ?? 0) > 0 ? layout?.updatedAtMs : nil,
                            widthMm: (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil,
                            heightMm: (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil,
                            rotationDegrees: PeerRememberedOrigin.normalizeRotationDegrees(disp.rotationDegrees)
                        )
                    }
                    return nil
                }()
                guard let rec = candidateRec else { continue }
                let isActive = (activeDisp != nil)
                if anchorRecord == nil
                    || (isActive && !anchorIsActive)
                    || (isActive == anchorIsActive && (rec.updatedAtMs ?? 0) > (anchorRecord?.updatedAtMs ?? 0)) {
                    anchorRecord = rec
                    anchorIsActive = isActive
                }
            }

            guard let anchor = anchorRecord else { continue }
            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                let fullId = "\(parsed.hostId)#\(parsed.displayKey)"
                guard !PeerLayoutEngine.isInvalidCompositeOriginKey(fullId),
                      storage[fullId] == nil else { continue }
                storage[fullId] = PeerRememberedOrigin(
                    xMm: anchor.xMm,
                    yMm: anchor.yMm,
                    updatedAtMs: anchor.updatedAtMs,
                    widthMm: nil,
                    heightMm: nil,
                    rotationDegrees: nil
                )
            }
        }
    }

    private static func protectedKeysWithMergedSiblings(
        activeKeys: Set<String>,
        physicalTopology: PhysicalTopologyConfig?
    ) -> Set<String> {
        guard let physicalTopology, !physicalTopology.mergedGroups.isEmpty, !activeKeys.isEmpty else {
            return activeKeys
        }
        var protected = activeKeys
        for group in physicalTopology.mergedGroups {
            let groupFullIds: [String] = group.endpointKeys.compactMap { ep in
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(ep) else { return nil }
                return "\(parsed.hostId)#\(parsed.displayKey)"
            }
            if groupFullIds.contains(where: { activeKeys.contains($0) }) {
                for id in groupFullIds {
                    protected.insert(id)
                }
            }
        }
        return protected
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

    private static func readWorkspace(from url: URL) -> (workspace: PersistedDisplayWorkspace, hadInvalidKeys: Bool)? {
        guard FileManager.default.fileExists(atPath: url.path),
              let data = try? Data(contentsOf: url),
              let decoded = try? JSONDecoder().decode(PersistedDisplayWorkspace.self, from: data) else {
            return nil
        }
        let cleaned = Self.sanitize(decoded)
        let hadInvalid = cleaned.changed || Self.rawJsonContainsInvalidKeys(data)
        return (workspace: cleaned.workspace, hadInvalidKeys: hadInvalid)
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
        let validRemembered = rememberedLocalDisplayKeys.filter { !PeerLayoutEngine.isInvalidDisplayKey($0) }
        guard !validRemembered.isEmpty else {
            return false
        }
        let validActive = activeLocalDisplayKeys.filter { !PeerLayoutEngine.isInvalidDisplayKey($0) }
        return validActive.isStrictSubset(of: validRemembered)
    }

    func remainingFreezeMs(nowMs: Int64) -> Int64 {
        max(0, freezeUntilMs - nowMs)
    }
}
