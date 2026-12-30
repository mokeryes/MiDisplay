import CoreGraphics
import Foundation

// MARK: - 独立物理工作区持久化模型（display_workspace.json）

/// 每主机端点独立托管的显示模式参数（Layer 2：不跨 `mergedGroup` 兄弟复制，仅在旋转时自动转置宽高）。
struct DisplayModeCustody: Equatable, Sendable {
    var logicalWidth: Int?
    var logicalHeight: Int?
    var pixelWidth: Int?
    var pixelHeight: Int?
    var preferHiDPI: Bool?
    var refreshRateHz: Int?
    /// 可选面板最大原生像素尺寸（用于缺失端点初次补种时识别 2K/4K 面板的 1080p 非 HiDPI 塌缩）。
    var nativePixelWidth: Int?
    var nativePixelHeight: Int?
    /// 可选最优默认模式刷新率（防塌缩升格为 2560×1440 HiDPI 时的最高可用 Hz）。
    var fallbackRefreshRateHz: Int?

    init(
        logicalWidth: Int? = nil,
        logicalHeight: Int? = nil,
        pixelWidth: Int? = nil,
        pixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        refreshRateHz: Int? = nil,
        nativePixelWidth: Int? = nil,
        nativePixelHeight: Int? = nil,
        fallbackRefreshRateHz: Int? = nil
    ) {
        self.logicalWidth = logicalWidth.flatMap { $0 > 0 ? $0 : nil }
        self.logicalHeight = logicalHeight.flatMap { $0 > 0 ? $0 : nil }
        self.pixelWidth = pixelWidth.flatMap { $0 > 0 ? $0 : nil }
        self.pixelHeight = pixelHeight.flatMap { $0 > 0 ? $0 : nil }
        self.preferHiDPI = preferHiDPI
        self.refreshRateHz = refreshRateHz.flatMap { $0 > 0 ? $0 : nil }
        self.nativePixelWidth = nativePixelWidth.flatMap { $0 > 0 ? $0 : nil }
        self.nativePixelHeight = nativePixelHeight.flatMap { $0 > 0 ? $0 : nil }
        self.fallbackRefreshRateHz = fallbackRefreshRateHz.flatMap { $0 > 0 ? $0 : nil }
    }
}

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
    /// - 写入本机/活跃屏幕权威物理槽位（含 `rotationDegrees`、`widthMm/heightMm` 与 Layer 2 模式托管）；
    /// - 对同 `mergedGroup` 非活跃兄弟端点**绝不抹除**：强制同步共享物理槽位、物理方向与 `rotationDegrees`，
    ///   同时严格保留兄弟独立的分辨率/HiDPI/刷新率并按目标旋转角自动转置宽高；
    /// - 若携带 `canonicalOrigins`，按每键 LWW 合并并传播同组最新物理方向/槽位。
    @discardableResult
    func saveAuthoritativeUserLayout(
        _ layout: UnifiedWorkspaceLayout?,
        canonicalStampMs: Int64? = nil,
        modeHints: [String: DisplayModeCustody] = [:]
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
                _ = Self.mergeCanonicalOriginMap(
                    incomingCanonical,
                    physicalTopology: effectiveTopology,
                    into: &workspace.rememberedDisplayOrigins
                )
            }
            Self.applyAuthoritativeRememberedOrigins(
                from: sanitizedLayout,
                canonicalStampMs: canonicalStampMs,
                physicalTopology: effectiveTopology,
                modeHints: modeHints,
                into: &workspace.rememberedDisplayOrigins
            )
            if let incomingCanonical = sanitizedLayout.canonicalOrigins, !incomingCanonical.isEmpty {
                _ = Self.mergeCanonicalOriginMap(
                    incomingCanonical,
                    physicalTopology: effectiveTopology,
                    into: &workspace.rememberedDisplayOrigins
                )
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
    /// - 仅对完全缺失的新键补种初始值（优先中心对齐同 `mergedGroup` 兄弟槽位，并拦截 2K/4K 面板 1080p 非 HiDPI 塌缩）；
    /// - 若携带 `canonicalOrigins`，按每键 LWW 合并（绝不回退本机更新条目）。
    @discardableResult
    func saveRuntimeProjectedLayout(
        _ layout: UnifiedWorkspaceLayout?,
        modeHints: [String: DisplayModeCustody] = [:]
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
                _ = Self.mergeCanonicalOriginMap(
                    incomingCanonical,
                    physicalTopology: effectiveTopology,
                    into: &workspace.rememberedDisplayOrigins
                )
            }
            Self.seedMissingRememberedOrigins(
                from: sanitizedLayout,
                physicalTopology: effectiveTopology,
                modeHints: modeHints,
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
        let effectiveTopology = Self.effectivePhysicalTopology(
            stored: workspace.physicalTopology,
            layout: physicalTopology ?? workspace.unifiedLayout?.physicalTopology
        )
        let changed = Self.mergeCanonicalOriginMap(
            incoming,
            physicalTopology: effectiveTopology,
            into: &workspace.rememberedDisplayOrigins
        )
        guard changed else {
            lock.unlock()
            return true
        }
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

    private static func alignedOptionalIntPair(
        _ w: Int?,
        _ h: Int?,
        forRotation deg: Int?
    ) -> (Int?, Int?) {
        let cw = w.flatMap { $0 > 0 ? $0 : nil }
        let ch = h.flatMap { $0 > 0 ? $0 : nil }
        guard let lw = cw, let lh = ch else { return (cw, ch) }
        guard let deg else { return (lw, lh) }
        let aligned = PeerRememberedOrigin.alignedDimensions(lw, lh, forRotation: deg)
        return (aligned.0, aligned.1)
    }

    private static func alignedOptionalPhysicalPair(
        _ w: Double?,
        _ h: Double?,
        forRotation deg: Int?
    ) -> (Double?, Double?) {
        guard let cw = w, let ch = h, cw.isFinite, ch.isFinite, cw > 0, ch > 0 else {
            return (nil, nil)
        }
        guard let deg else { return (cw, ch) }
        let aligned = PeerRememberedOrigin.alignedPhysicalSize(cw, ch, forRotation: deg)
        return (aligned.0, aligned.1)
    }

    static func mergeCanonicalOriginMap(
        _ incoming: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig? = nil,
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
            let incPixelW = rawInc.pixelWidth.flatMap { $0 > 0 ? $0 : nil }
            let incPixelH = rawInc.pixelHeight.flatMap { $0 > 0 ? $0 : nil }
            let incHz = rawInc.refreshRateHz.flatMap { $0 > 0 ? $0 : nil }
            let inc = PeerRememberedOrigin(
                xMm: rawInc.xMm,
                yMm: rawInc.yMm,
                updatedAtMs: rawInc.updatedAtMs,
                widthMm: incHasValidSize ? rawInc.widthMm : nil,
                heightMm: incHasValidSize ? rawInc.heightMm : nil,
                rotationDegrees: rawInc.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees),
                logicalWidth: incLogicalW,
                logicalHeight: incLogicalH,
                pixelWidth: incPixelW,
                pixelHeight: incPixelH,
                preferHiDPI: rawInc.preferHiDPI,
                refreshRateHz: incHz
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
                let winningRot = next.rotationDegrees
                if !incHasValidSize && localHasValidSize {
                    let alignedPhys = alignedOptionalPhysicalPair(local.widthMm, local.heightMm, forRotation: winningRot)
                    next.widthMm = alignedPhys.0
                    next.heightMm = alignedPhys.1
                }
                // Carry over any omitted Layer 2 fields from local and align carried-over dimensions to winning rotation parity.
                let incHasLogical = (next.logicalWidth != nil && next.logicalHeight != nil)
                if !incHasLogical {
                    let rawLW = next.logicalWidth ?? local.logicalWidth
                    let rawLH = next.logicalHeight ?? local.logicalHeight
                    let alignedL = alignedOptionalIntPair(rawLW, rawLH, forRotation: winningRot)
                    next.logicalWidth = alignedL.0
                    next.logicalHeight = alignedL.1
                }
                let incHasPixel = (next.pixelWidth != nil && next.pixelHeight != nil)
                if !incHasPixel {
                    let rawPW = next.pixelWidth ?? local.pixelWidth
                    let rawPH = next.pixelHeight ?? local.pixelHeight
                    let alignedP = alignedOptionalIntPair(rawPW, rawPH, forRotation: winningRot)
                    next.pixelWidth = alignedP.0
                    next.pixelHeight = alignedP.1
                }
                if next.preferHiDPI == nil {
                    next.preferHiDPI = local.preferHiDPI
                }
                if next.refreshRateHz == nil, let localHz = local.refreshRateHz, localHz > 0 {
                    next.refreshRateHz = localHz
                }
                if local != next {
                    storage[key] = next
                    changed = true
                }
            } else if incTs == locTs {
                var merged = local
                var backfilled = false
                let rotationWasNil = (merged.rotationDegrees == nil)
                if merged.rotationDegrees == nil, let rot = inc.rotationDegrees {
                    merged.rotationDegrees = rot
                    backfilled = true
                }
                let effRot = merged.rotationDegrees
                if rotationWasNil, let effRot {
                    if let lw = merged.widthMm, let lh = merged.heightMm, lw.isFinite, lh.isFinite, lw > 0, lh > 0 {
                        let alignedPhys = PeerRememberedOrigin.alignedPhysicalSize(lw, lh, forRotation: effRot)
                        merged.widthMm = alignedPhys.0
                        merged.heightMm = alignedPhys.1
                    }
                    if let llw = merged.logicalWidth, let llh = merged.logicalHeight, llw > 0, llh > 0 {
                        let alignedL = PeerRememberedOrigin.alignedDimensions(llw, llh, forRotation: effRot)
                        merged.logicalWidth = alignedL.0
                        merged.logicalHeight = alignedL.1
                    }
                    if let lpw = merged.pixelWidth, let lph = merged.pixelHeight, lpw > 0, lph > 0 {
                        let alignedP = PeerRememberedOrigin.alignedDimensions(lpw, lph, forRotation: effRot)
                        merged.pixelWidth = alignedP.0
                        merged.pixelHeight = alignedP.1
                    }
                }
                if !localHasValidSize && incHasValidSize {
                    let alignedPhys = alignedOptionalPhysicalPair(inc.widthMm, inc.heightMm, forRotation: effRot)
                    merged.widthMm = alignedPhys.0
                    merged.heightMm = alignedPhys.1
                    backfilled = true
                }
                if (merged.logicalWidth == nil || merged.logicalHeight == nil),
                   let ilw = inc.logicalWidth, let ilh = inc.logicalHeight, ilw > 0, ilh > 0 {
                    let alignedL = alignedOptionalIntPair(ilw, ilh, forRotation: effRot)
                    if merged.logicalWidth == nil { merged.logicalWidth = alignedL.0; backfilled = true }
                    if merged.logicalHeight == nil { merged.logicalHeight = alignedL.1; backfilled = true }
                } else {
                    if merged.logicalWidth == nil, let lw = inc.logicalWidth, lw > 0 {
                        merged.logicalWidth = lw
                        backfilled = true
                    }
                    if merged.logicalHeight == nil, let lh = inc.logicalHeight, lh > 0 {
                        merged.logicalHeight = lh
                        backfilled = true
                    }
                }
                if (merged.pixelWidth == nil || merged.pixelHeight == nil),
                   let ipw = inc.pixelWidth, let iph = inc.pixelHeight, ipw > 0, iph > 0 {
                    let alignedP = alignedOptionalIntPair(ipw, iph, forRotation: effRot)
                    if merged.pixelWidth == nil { merged.pixelWidth = alignedP.0; backfilled = true }
                    if merged.pixelHeight == nil { merged.pixelHeight = alignedP.1; backfilled = true }
                } else {
                    if merged.pixelWidth == nil, let pw = inc.pixelWidth, pw > 0 {
                        merged.pixelWidth = pw
                        backfilled = true
                    }
                    if merged.pixelHeight == nil, let ph = inc.pixelHeight, ph > 0 {
                        merged.pixelHeight = ph
                        backfilled = true
                    }
                }
                if merged.preferHiDPI == nil, let hidpi = inc.preferHiDPI {
                    merged.preferHiDPI = hidpi
                    backfilled = true
                }
                if merged.refreshRateHz == nil, let hz = inc.refreshRateHz, hz > 0 {
                    merged.refreshRateHz = hz
                    backfilled = true
                }
                if backfilled && merged != local {
                    storage[key] = merged
                    changed = true
                }
            }
        }

        // Post-LWW mergedGroup physical propagation:
        // Newer endpoint propagates Layer 1 (rotation, physical size parity, center-aligned xMm/yMm, updatedAtMs)
        // to older sibling endpoints in the same mergedGroup while preserving sibling's independent Layer 2 custody
        // (auto-transposing sibling's logical/pixel W↔H parity to match anchor's rotation).
        if let physicalTopology, !physicalTopology.mergedGroups.isEmpty {
            for group in physicalTopology.mergedGroups {
                var groupKeys: [String] = []
                groupKeys.reserveCapacity(group.endpointKeys.count)
                var seen = Set<String>()
                for rawEp in group.endpointKeys {
                    guard let parsed = PhysicalTopologyConfig.parseEndpointKey(rawEp) else { continue }
                    let fullId = "\(parsed.hostId)#\(parsed.displayKey)"
                    guard !PeerLayoutEngine.isInvalidCompositeOriginKey(fullId),
                          storage[fullId] != nil,
                          seen.insert(fullId).inserted else { continue }
                    groupKeys.append(fullId)
                }
                guard groupKeys.count >= 2 else { continue }

                var anchorKey: String?
                var anchorRec: PeerRememberedOrigin?
                var anchorTs: Int64 = Int64.min
                for fullId in groupKeys.sorted() {
                    guard let rec = storage[fullId] else { continue }
                    let ts = rec.updatedAtMs ?? 0
                    if anchorRec == nil || ts > anchorTs {
                        anchorKey = fullId
                        anchorRec = rec
                        anchorTs = ts
                    }
                }
                guard let resolvedAnchorKey = anchorKey, let anchor = anchorRec else { continue }
                let anchorRot = anchor.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees)
                let anchorPhys = alignedOptionalPhysicalPair(anchor.widthMm, anchor.heightMm, forRotation: anchorRot)

                for sibKey in groupKeys where sibKey != resolvedAnchorKey {
                    guard let sib = storage[sibKey] else { continue }
                    let sibTs = sib.updatedAtMs ?? 0
                    guard sibTs < anchorTs else { continue }

                    let targetRot = anchorRot ?? sib.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees)
                    let sibHasValidSize = (sib.widthMm.map { $0.isFinite && $0 > 0 } == true)
                        && (sib.heightMm.map { $0.isFinite && $0 > 0 } == true)
                    let alignedSibPhys: (Double?, Double?) = sibHasValidSize
                        ? alignedOptionalPhysicalPair(sib.widthMm, sib.heightMm, forRotation: targetRot)
                        : anchorPhys

                    let syncedX: Double
                    let syncedY: Double
                    if let aw = anchorPhys.0, let ah = anchorPhys.1,
                       let sw = alignedSibPhys.0, let sh = alignedSibPhys.1 {
                        syncedX = PeerLayoutEngine.round1(anchor.xMm + (aw - sw) * 0.5)
                        syncedY = PeerLayoutEngine.round1(anchor.yMm + (ah - sh) * 0.5)
                    } else {
                        syncedX = anchor.xMm
                        syncedY = anchor.yMm
                    }

                    let alignedSibLogical = alignedOptionalIntPair(sib.logicalWidth, sib.logicalHeight, forRotation: targetRot)
                    let alignedSibPixel = alignedOptionalIntPair(sib.pixelWidth, sib.pixelHeight, forRotation: targetRot)

                    let updatedSib = PeerRememberedOrigin(
                        xMm: syncedX,
                        yMm: syncedY,
                        updatedAtMs: anchor.updatedAtMs,
                        widthMm: alignedSibPhys.0,
                        heightMm: alignedSibPhys.1,
                        rotationDegrees: targetRot,
                        logicalWidth: alignedSibLogical.0,
                        logicalHeight: alignedSibLogical.1,
                        pixelWidth: alignedSibPixel.0,
                        pixelHeight: alignedSibPixel.1,
                        preferHiDPI: sib.preferHiDPI,
                        refreshRateHz: sib.refreshRateHz
                    )
                    if updatedSib != sib {
                        storage[sibKey] = updatedSib
                        changed = true
                    }
                }
            }
        }
        return changed
    }

    static func applyAuthoritativeRememberedOrigins(
        from layout: UnifiedWorkspaceLayout,
        canonicalStampMs: Int64? = nil,
        physicalTopology: PhysicalTopologyConfig? = nil,
        modeHints: [String: DisplayModeCustody] = [:],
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
            let hint = modeHints[disp.id]
            let targetRot = PeerRememberedOrigin.normalizeRotationDegrees(disp.rotationDegrees)
            let ownMoved: Bool = prevOwn.map {
                !$0.xMm.isFinite || !$0.yMm.isFinite
                    || abs(disp.xMm - $0.xMm) > 1.0
                    || abs(disp.yMm - $0.yMm) > 1.0
            } ?? false
            let effectiveStamp = explicitStamp ?? (ownMoved ? nil : prevOwn?.updatedAtMs)
            let rawValidW = (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil
            let rawValidH = (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil
            let validPhys = alignedOptionalPhysicalPair(rawValidW, rawValidH, forRotation: targetRot)
            let validW = validPhys.0 ?? rawValidW
            let validH = validPhys.1 ?? rawValidH

            let rawLogicalW: Int? = hint?.logicalWidth
                ?? ((disp.logicalW.isFinite && disp.logicalW > 0) ? Int(disp.logicalW.rounded()) : prevOwn?.logicalWidth)
            let rawLogicalH: Int? = hint?.logicalHeight
                ?? ((disp.logicalH.isFinite && disp.logicalH > 0) ? Int(disp.logicalH.rounded()) : prevOwn?.logicalHeight)
            let alignedLogical = alignedOptionalIntPair(rawLogicalW, rawLogicalH, forRotation: targetRot)

            let rawPixelW: Int? = hint?.pixelWidth ?? prevOwn?.pixelWidth
            let rawPixelH: Int? = hint?.pixelHeight ?? prevOwn?.pixelHeight
            let alignedPixel = alignedOptionalIntPair(rawPixelW, rawPixelH, forRotation: targetRot)

            let resolvedPreferHiDPI = hint?.preferHiDPI ?? prevOwn?.preferHiDPI
            let resolvedRefreshRateHz = hint?.refreshRateHz ?? prevOwn?.refreshRateHz

            storage[disp.id] = PeerRememberedOrigin(
                xMm: disp.xMm,
                yMm: disp.yMm,
                updatedAtMs: effectiveStamp,
                widthMm: validW,
                heightMm: validH,
                rotationDegrees: targetRot,
                logicalWidth: alignedLogical.0,
                logicalHeight: alignedLogical.1,
                pixelWidth: alignedPixel.0,
                pixelHeight: alignedPixel.1,
                preferHiDPI: resolvedPreferHiDPI,
                refreshRateHz: resolvedRefreshRateHz
            )

            guard let physicalTopology, !physicalTopology.mergedGroups.isEmpty else { continue }
            let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
            guard let group = physicalTopology.mergedGroup(containingEndpoint: ep) else { continue }

            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                if parsed.hostId == disp.hostId && parsed.displayKey == disp.displayKey { continue }
                let sibKey = "\(parsed.hostId)#\(parsed.displayKey)"
                guard !PeerLayoutEngine.isInvalidCompositeOriginKey(sibKey) else { continue }
                if activeKeys.contains(sibKey) { continue }

                let existing = storage[sibKey]
                let sibHasValidSize = (existing?.widthMm.map { $0.isFinite && $0 > 0 } == true)
                    && (existing?.heightMm.map { $0.isFinite && $0 > 0 } == true)
                let alignedSibPhys: (Double?, Double?) = sibHasValidSize
                    ? alignedOptionalPhysicalPair(existing?.widthMm, existing?.heightMm, forRotation: targetRot)
                    : (validW, validH)

                let syncedX: Double
                let syncedY: Double
                if let dw = validW, let dh = validH,
                   let sw = alignedSibPhys.0, let sh = alignedSibPhys.1 {
                    syncedX = PeerLayoutEngine.round1(disp.xMm + (dw - sw) * 0.5)
                    syncedY = PeerLayoutEngine.round1(disp.yMm + (dh - sh) * 0.5)
                } else {
                    syncedX = disp.xMm
                    syncedY = disp.yMm
                }

                // Preserve sibling's independent Layer 2 custody; ONLY transpose W↔H parity to match targetRot.
                let alignedSibLogical = alignedOptionalIntPair(
                    existing?.logicalWidth,
                    existing?.logicalHeight,
                    forRotation: targetRot
                )
                let alignedSibPixel = alignedOptionalIntPair(
                    existing?.pixelWidth,
                    existing?.pixelHeight,
                    forRotation: targetRot
                )

                storage[sibKey] = PeerRememberedOrigin(
                    xMm: syncedX,
                    yMm: syncedY,
                    updatedAtMs: effectiveStamp ?? existing?.updatedAtMs,
                    widthMm: alignedSibPhys.0,
                    heightMm: alignedSibPhys.1,
                    rotationDegrees: targetRot,
                    logicalWidth: alignedSibLogical.0,
                    logicalHeight: alignedSibLogical.1,
                    pixelWidth: alignedSibPixel.0,
                    pixelHeight: alignedSibPixel.1,
                    preferHiDPI: existing?.preferHiDPI,
                    refreshRateHz: existing?.refreshRateHz
                )
            }
        }
    }

    static func seedMissingRememberedOrigins(
        from layout: UnifiedWorkspaceLayout,
        physicalTopology: PhysicalTopologyConfig?,
        modeHints: [String: DisplayModeCustody] = [:],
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

            let hint = modeHints[disp.id]
            let rawValidW = (disp.widthMm.isFinite && disp.widthMm > 0) ? disp.widthMm : nil
            let rawValidH = (disp.heightMm.isFinite && disp.heightMm > 0) ? disp.heightMm : nil
            var effectiveRot = PeerRememberedOrigin.normalizeRotationDegrees(disp.rotationDegrees)

            // 优先从同 mergedGroup 已有权威兄弟槽位中心对齐补种（并继承兄弟权威旋转角）
            var bestSib: PeerRememberedOrigin?
            if let physicalTopology, !physicalTopology.mergedGroups.isEmpty {
                let ep = PhysicalTopologyConfig.endpointKey(hostId: disp.hostId, displayKey: disp.displayKey)
                if let group = physicalTopology.mergedGroup(containingEndpoint: ep) {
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
                }
            }
            if let sibRot = bestSib?.rotationDegrees {
                effectiveRot = PeerRememberedOrigin.normalizeRotationDegrees(sibRot)
            }

            let alignedPhys = alignedOptionalPhysicalPair(rawValidW, rawValidH, forRotation: effectiveRot)
            let validW = alignedPhys.0 ?? rawValidW
            let validH = alignedPhys.1 ?? rawValidH

            var logicalW: Int? = hint?.logicalWidth
                ?? ((disp.logicalW.isFinite && disp.logicalW > 0) ? Int(disp.logicalW.rounded()) : nil)
            var logicalH: Int? = hint?.logicalHeight
                ?? ((disp.logicalH.isFinite && disp.logicalH > 0) ? Int(disp.logicalH.rounded()) : nil)
            var pixelW: Int? = hint?.pixelWidth
            var pixelH: Int? = hint?.pixelHeight
            var preferHiDPI: Bool? = hint?.preferHiDPI
            var refreshRateHz: Int? = hint?.refreshRateHz

            // Anti-collapse guard for macOS external >= 2K/4K panels:
            // Never seed a collapsed non-HiDPI <= 1920x1080 mode as authoritative custody.
            if !disp.isBuiltin && disp.hostOs.lowercased() == "macos",
               let lw = logicalW, let lh = logicalH, lw > 0, lh > 0 {
                let maxNativePx = max(hint?.nativePixelWidth ?? 0, hint?.nativePixelHeight ?? 0)
                let isCurrentHiDPI: Bool = {
                    if let p = preferHiDPI { return p }
                    if let pw = pixelW, let ph = pixelH {
                        return pw >= lw * 2 && ph >= lh * 2
                    }
                    return false
                }()
                let isCollapsed1080p = max(lw, lh) <= 1920 && min(lw, lh) <= 1080 && !isCurrentHiDPI
                if maxNativePx >= 2560 && isCollapsed1080p {
                    let promoted = PeerRememberedOrigin.alignedDimensions(2560, 1440, forRotation: effectiveRot)
                    logicalW = promoted.0
                    logicalH = promoted.1
                    pixelW = nil
                    pixelH = nil
                    preferHiDPI = true
                    if let fallbackHz = hint?.fallbackRefreshRateHz, fallbackHz > 0 {
                        refreshRateHz = fallbackHz
                    }
                }
            }

            let alignedL = alignedOptionalIntPair(logicalW, logicalH, forRotation: effectiveRot)
            let alignedP = alignedOptionalIntPair(pixelW, pixelH, forRotation: effectiveRot)

            if let sib = bestSib {
                let xMm: Double
                let yMm: Double
                let alignedSibPhys = alignedOptionalPhysicalPair(sib.widthMm, sib.heightMm, forRotation: effectiveRot)
                if let w = validW, let h = validH,
                   let sibW = alignedSibPhys.0, let sibH = alignedSibPhys.1,
                   sibW.isFinite, sibH.isFinite, sibW > 0, sibH > 0 {
                    xMm = PeerLayoutEngine.round1(sib.xMm + (sibW - w) * 0.5)
                    yMm = PeerLayoutEngine.round1(sib.yMm + (sibH - h) * 0.5)
                } else {
                    xMm = sib.xMm
                    yMm = sib.yMm
                }
                storage[disp.id] = PeerRememberedOrigin(
                    xMm: xMm,
                    yMm: yMm,
                    updatedAtMs: sib.updatedAtMs ?? layoutStamp,
                    widthMm: validW,
                    heightMm: validH,
                    rotationDegrees: effectiveRot,
                    logicalWidth: alignedL.0,
                    logicalHeight: alignedL.1,
                    pixelWidth: alignedP.0,
                    pixelHeight: alignedP.1,
                    preferHiDPI: preferHiDPI,
                    refreshRateHz: refreshRateHz
                )
            } else {
                storage[disp.id] = PeerRememberedOrigin(
                    xMm: disp.xMm,
                    yMm: disp.yMm,
                    updatedAtMs: layoutStamp,
                    widthMm: validW,
                    heightMm: validH,
                    rotationDegrees: effectiveRot,
                    logicalWidth: alignedL.0,
                    logicalHeight: alignedL.1,
                    pixelWidth: alignedP.0,
                    pixelHeight: alignedP.1,
                    preferHiDPI: preferHiDPI,
                    refreshRateHz: refreshRateHz
                )
            }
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
            let anchorRot = anchor.rotationDegrees.map(PeerRememberedOrigin.normalizeRotationDegrees)
            let alignedAnchorPhys = alignedOptionalPhysicalPair(anchor.widthMm, anchor.heightMm, forRotation: anchorRot)
            for candidateEp in group.endpointKeys {
                guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
                let fullId = "\(parsed.hostId)#\(parsed.displayKey)"
                guard !PeerLayoutEngine.isInvalidCompositeOriginKey(fullId),
                      storage[fullId] == nil else { continue }
                storage[fullId] = PeerRememberedOrigin(
                    xMm: anchor.xMm,
                    yMm: anchor.yMm,
                    updatedAtMs: anchor.updatedAtMs,
                    widthMm: alignedAnchorPhys.0,
                    heightMm: alignedAnchorPhys.1,
                    rotationDegrees: anchorRot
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
