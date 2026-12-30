import CoreGraphics
import Foundation

// MARK: - Hex 编解码辅助（供 FileTreeWalker 等模块复用）

extension Data {
    init?(peerHexString hex: String) {
        let trimmed = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.count % 2 == 0 else { return nil }
        var bytes: [UInt8] = []
        bytes.reserveCapacity(trimmed.count / 2)
        var idx = trimmed.startIndex
        while idx < trimmed.endIndex {
            let nextIdx = trimmed.index(idx, offsetBy: 2)
            guard let byte = UInt8(trimmed[idx..<nextIdx], radix: 16) else {
                return nil
            }
            bytes.append(byte)
            idx = nextIdx
        }
        self.init(bytes)
    }

    var peerHexLowercased: String {
        map { String(format: "%02x", $0) }.joined()
    }
}

// MARK: - Peer Synergy v2 身份持久化与错误定义（无 6 位配对码、无线缆会话加密、向后兼容 v1 JSON）

enum PeerCryptoError: Error, Equatable, CustomStringConvertible {
    case payloadTooLarge(Int)
    case handshakeRejected(String)
    case invalidHandshakeMessage(String)
    case untrustedPeer

    var description: String {
        switch self {
        case .payloadTooLarge(let size):
            return "frame payload too large: \(size)"
        case .handshakeRejected(let msg):
            return "handshake rejected: \(msg)"
        case .invalidHandshakeMessage(let msg):
            return "invalid handshake message: \(msg)"
        case .untrustedPeer:
            return "untrusted peer"
        }
    }
}

struct TrustedPeerRecord: Codable, Equatable, Sendable {
    var peerHostId: String
    var peerHostName: String
    var peerOs: String
    var peerIdPubHex: String
    var pairedAtMs: Int64

    init(
        peerHostId: String,
        peerHostName: String,
        peerOs: String,
        peerIdPubHex: String = "",
        pairedAtMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.peerHostId = peerHostId
        self.peerHostName = peerHostName
        self.peerOs = peerOs.lowercased()
        self.peerIdPubHex = peerIdPubHex
        self.pairedAtMs = pairedAtMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.peerHostId = try c.decode(String.self, forKey: .peerHostId)
        self.peerHostName = try c.decodeIfPresent(String.self, forKey: .peerHostName) ?? ""
        self.peerOs = (try c.decodeIfPresent(String.self, forKey: .peerOs) ?? "windows").lowercased()
        self.peerIdPubHex = try c.decodeIfPresent(String.self, forKey: .peerIdPubHex) ?? ""
        self.pairedAtMs = try c.decodeIfPresent(Int64.self, forKey: .pairedAtMs) ?? 0
    }
}

struct PeerRememberedOrigin: Codable, Equatable, Sendable {
    var xMm: Double
    var yMm: Double
    var updatedAtMs: Int64?
    var widthMm: Double?
    var heightMm: Double?
    var rotationDegrees: Int?
    var logicalWidth: Int?
    var logicalHeight: Int?
    var pixelWidth: Int?
    var pixelHeight: Int?
    var preferHiDPI: Bool?
    var refreshRateHz: Int?

    private enum CodingKeys: String, CodingKey {
        case xMm, yMm, updatedAtMs, widthMm, heightMm, rotationDegrees
        case logicalWidth, logicalHeight, pixelWidth, pixelHeight, preferHiDPI, refreshRateHz
    }

    static func normalizeRotationDegrees(_ deg: Int) -> Int {
        let v = ((deg % 360) + 360) % 360
        return ((v + 45) / 90 % 4) * 90
    }

    static func isPortraitRotation(_ deg: Int) -> Bool {
        let norm = normalizeRotationDegrees(deg)
        return norm == 90 || norm == 270
    }

    static func alignedDimensions(_ w: Int, _ h: Int, forRotation deg: Int) -> (Int, Int) {
        guard w > 0, h > 0, w != h else { return (w, h) }
        let wantPortrait = isPortraitRotation(deg)
        let currentlyPortrait = h > w
        return (wantPortrait != currentlyPortrait) ? (h, w) : (w, h)
    }

    static func alignedPhysicalSize(_ w: Double, _ h: Double, forRotation deg: Int) -> (Double, Double) {
        guard w.isFinite, h.isFinite, w > 0, h > 0, abs(w - h) > 1e-6 else { return (w, h) }
        let wantPortrait = isPortraitRotation(deg)
        let currentlyPortrait = h > w
        return (wantPortrait != currentlyPortrait) ? (h, w) : (w, h)
    }

    init(
        xMm: Double,
        yMm: Double,
        updatedAtMs: Int64? = nil,
        widthMm: Double? = nil,
        heightMm: Double? = nil,
        rotationDegrees: Int? = nil,
        logicalWidth: Int? = nil,
        logicalHeight: Int? = nil,
        pixelWidth: Int? = nil,
        pixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        refreshRateHz: Int? = nil
    ) {
        self.xMm = xMm
        self.yMm = yMm
        self.updatedAtMs = updatedAtMs
        self.widthMm = (widthMm.map { $0.isFinite && $0 > 0 } == true) ? widthMm : nil
        self.heightMm = (heightMm.map { $0.isFinite && $0 > 0 } == true) ? heightMm : nil
        self.rotationDegrees = rotationDegrees.map(Self.normalizeRotationDegrees)
        self.logicalWidth = logicalWidth.flatMap { $0 > 0 ? $0 : nil }
        self.logicalHeight = logicalHeight.flatMap { $0 > 0 ? $0 : nil }
        self.pixelWidth = pixelWidth.flatMap { $0 > 0 ? $0 : nil }
        self.pixelHeight = pixelHeight.flatMap { $0 > 0 ? $0 : nil }
        self.preferHiDPI = preferHiDPI
        self.refreshRateHz = refreshRateHz.flatMap { $0 > 0 ? $0 : nil }
    }

    private struct DynamicStringCodingKey: CodingKey {
        var stringValue: String
        var intValue: Int? { nil }

        init?(stringValue: String) {
            self.stringValue = stringValue
        }

        init?(intValue: Int) {
            return nil
        }
    }

    /// 逐键容错解码 `[String: PeerRememberedOrigin]`：单条损坏或幽灵键时仅跳过该条，避免整张权威表被 `try?` 静默丢弃。
    static func decodeLossyDictionary<K: CodingKey>(
        from container: KeyedDecodingContainer<K>,
        forKey key: K
    ) -> [String: PeerRememberedOrigin] {
        guard let nested = try? container.nestedContainer(keyedBy: DynamicStringCodingKey.self, forKey: key) else {
            return [:]
        }
        var out: [String: PeerRememberedOrigin] = [:]
        out.reserveCapacity(nested.allKeys.count)
        for entryKey in nested.allKeys {
            guard !PeerLayoutEngine.isInvalidCompositeOriginKey(entryKey.stringValue) else { continue }
            if let value = try? nested.decode(PeerRememberedOrigin.self, forKey: entryKey),
               value.xMm.isFinite, value.yMm.isFinite {
                out[entryKey.stringValue] = value
            }
        }
        return out
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.xMm = try c.decode(Double.self, forKey: .xMm)
        self.yMm = try c.decode(Double.self, forKey: .yMm)
        self.updatedAtMs = try c.decodeIfPresent(Int64.self, forKey: .updatedAtMs)
        let w = try c.decodeIfPresent(Double.self, forKey: .widthMm)
        let h = try c.decodeIfPresent(Double.self, forKey: .heightMm)
        self.widthMm = (w.map { $0.isFinite && $0 > 0 } == true) ? w : nil
        self.heightMm = (h.map { $0.isFinite && $0 > 0 } == true) ? h : nil
        if let rawRot = try c.decodeIfPresent(Int.self, forKey: .rotationDegrees), rawRot >= 0 {
            self.rotationDegrees = Self.normalizeRotationDegrees(rawRot)
        } else {
            self.rotationDegrees = nil
        }
        let lw = try c.decodeIfPresent(Int.self, forKey: .logicalWidth)
        let lh = try c.decodeIfPresent(Int.self, forKey: .logicalHeight)
        self.logicalWidth = (lw.map { $0 > 0 } == true) ? lw : nil
        self.logicalHeight = (lh.map { $0 > 0 } == true) ? lh : nil
        let pw = try c.decodeIfPresent(Int.self, forKey: .pixelWidth)
        let ph = try c.decodeIfPresent(Int.self, forKey: .pixelHeight)
        self.pixelWidth = (pw.map { $0 > 0 } == true) ? pw : nil
        self.pixelHeight = (ph.map { $0 > 0 } == true) ? ph : nil
        self.preferHiDPI = try c.decodeIfPresent(Bool.self, forKey: .preferHiDPI)
        let hz = try c.decodeIfPresent(Int.self, forKey: .refreshRateHz)
        self.refreshRateHz = (hz.map { $0 > 0 } == true) ? hz : nil
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(xMm, forKey: .xMm)
        try c.encode(yMm, forKey: .yMm)
        try c.encodeIfPresent(updatedAtMs, forKey: .updatedAtMs)
        if let w = widthMm, w.isFinite, w > 0 {
            try c.encode(w, forKey: .widthMm)
        }
        if let h = heightMm, h.isFinite, h > 0 {
            try c.encode(h, forKey: .heightMm)
        }
        if let rot = rotationDegrees {
            try c.encode(Self.normalizeRotationDegrees(rot), forKey: .rotationDegrees)
        }
        if let lw = logicalWidth, lw > 0 {
            try c.encode(lw, forKey: .logicalWidth)
        }
        if let lh = logicalHeight, lh > 0 {
            try c.encode(lh, forKey: .logicalHeight)
        }
        if let pw = pixelWidth, pw > 0 {
            try c.encode(pw, forKey: .pixelWidth)
        }
        if let ph = pixelHeight, ph > 0 {
            try c.encode(ph, forKey: .pixelHeight)
        }
        if let hidpi = preferHiDPI {
            try c.encode(hidpi, forKey: .preferHiDPI)
        }
        if let hz = refreshRateHz, hz > 0 {
            try c.encode(hz, forKey: .refreshRateHz)
        }
    }
}

struct PeerPersistedConfig: Codable, Equatable, Sendable {
    var hostId: String
    var identityPrivateKeyRawHex: String
    var pairedPeer: TrustedPeerRecord?
    /// 保留旧 v1 字段仅用于无损反序列化既有 `peer_identity.json`
    var sharedLayout: SharedPeerLayout?
    var unifiedLayout: UnifiedWorkspaceLayout?
    var lastClockBiasMs: Int64
    var rememberedDisplayOrigins: [String: PeerRememberedOrigin]?

    init(
        hostId: String,
        identityPrivateKeyRawHex: String = "",
        pairedPeer: TrustedPeerRecord? = nil,
        sharedLayout: SharedPeerLayout? = nil,
        unifiedLayout: UnifiedWorkspaceLayout? = nil,
        lastClockBiasMs: Int64 = 0,
        rememberedDisplayOrigins: [String: PeerRememberedOrigin]? = nil
    ) {
        self.hostId = hostId
        self.identityPrivateKeyRawHex = identityPrivateKeyRawHex
        self.pairedPeer = pairedPeer
        self.sharedLayout = sharedLayout
        self.unifiedLayout = unifiedLayout
        self.lastClockBiasMs = lastClockBiasMs
        self.rememberedDisplayOrigins = rememberedDisplayOrigins
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decodeIfPresent(String.self, forKey: .hostId) ?? UUID().uuidString.lowercased()
        self.identityPrivateKeyRawHex = try c.decodeIfPresent(String.self, forKey: .identityPrivateKeyRawHex) ?? ""
        self.pairedPeer = try c.decodeIfPresent(TrustedPeerRecord.self, forKey: .pairedPeer)
        self.sharedLayout = try? c.decodeIfPresent(SharedPeerLayout.self, forKey: .sharedLayout)
        self.unifiedLayout = try? c.decodeIfPresent(UnifiedWorkspaceLayout.self, forKey: .unifiedLayout)
        self.lastClockBiasMs = try c.decodeIfPresent(Int64.self, forKey: .lastClockBiasMs) ?? 0
        let decodedOrigins = PeerRememberedOrigin.decodeLossyDictionary(
            from: c,
            forKey: .rememberedDisplayOrigins
        )
        self.rememberedDisplayOrigins = decodedOrigins.isEmpty ? nil : decodedOrigins
    }
}

final class PeerIdentityStore {
    let storageURL: URL
    let workspaceStore: DisplayWorkspaceStore
    private let lock = NSLock()
    private var config: PeerPersistedConfig

    static var defaultStorageURL: URL {
        if let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first {
            return appSupport
                .appendingPathComponent("MiDisplay", isDirectory: true)
                .appendingPathComponent("peer_identity.json", isDirectory: false)
        }
        return URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("MiDisplay-peer_identity.json", isDirectory: false)
    }

    init(
        storageURL: URL = PeerIdentityStore.defaultStorageURL,
        workspaceStore: DisplayWorkspaceStore? = nil
    ) {
        self.storageURL = storageURL
        let resolvedWorkspaceStore = workspaceStore ?? DisplayWorkspaceStore(
            storageURL: storageURL
                .deletingLastPathComponent()
                .appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false)
        )
        self.workspaceStore = resolvedWorkspaceStore
        self.config = Self.loadOrCreatePersistedConfig(
            from: storageURL,
            workspaceStore: resolvedWorkspaceStore
        )
    }

    /// 重新加载（或初始化）身份配置，触发旧版 `peer_identity.json` 向独立 `display_workspace.json`
    /// 的无损幂等迁移，并将 `workspaceStore` 的最新物理布局与原点记忆回填至内存视图。
    @discardableResult
    func loadOrCreateConfig() -> PeerPersistedConfig {
        let loaded = Self.loadOrCreatePersistedConfig(
            from: storageURL,
            workspaceStore: workspaceStore
        )
        lock.lock()
        config = loaded
        lock.unlock()
        return loaded
    }

    private static func loadOrCreatePersistedConfig(
        from storageURL: URL,
        workspaceStore: DisplayWorkspaceStore
    ) -> PeerPersistedConfig {
        var loadedConfig: PeerPersistedConfig
        if let data = try? Data(contentsOf: storageURL),
           let decoded = try? JSONDecoder().decode(PeerPersistedConfig.self, from: data),
           !decoded.hostId.isEmpty {
            loadedConfig = decoded
        } else {
            loadedConfig = PeerPersistedConfig(
                hostId: UUID().uuidString.lowercased(),
                pairedPeer: nil,
                sharedLayout: nil,
                unifiedLayout: nil,
                lastClockBiasMs: 0
            )
            writeConfig(identityOnlySnapshot(loadedConfig), to: storageURL)
        }

        let workspace = workspaceStore.loadWorkspace(legacyConfig: loadedConfig)
        loadedConfig.unifiedLayout = workspace.unifiedLayout
        loadedConfig.rememberedDisplayOrigins = workspace.rememberedDisplayOrigins.isEmpty
            ? nil
            : workspace.rememberedDisplayOrigins
        return loadedConfig
    }

    var hostId: String {
        lock.lock()
        defer { lock.unlock() }
        return config.hostId
    }

    var pairedPeer: TrustedPeerRecord? {
        lock.lock()
        defer { lock.unlock() }
        return config.pairedPeer
    }

    var unifiedLayout: UnifiedWorkspaceLayout? {
        lock.lock()
        defer { lock.unlock() }
        return config.unifiedLayout
    }

    var lastClockBiasMs: Int64 {
        lock.lock()
        defer { lock.unlock() }
        return config.lastClockBiasMs
    }

    var rememberedDisplayOrigins: [String: CGPoint] {
        lock.lock()
        defer { lock.unlock() }
        guard let map = config.rememberedDisplayOrigins else { return [:] }
        var out: [String: CGPoint] = [:]
        out.reserveCapacity(map.count)
        for (key, origin) in map {
            out[key] = CGPoint(x: origin.xMm, y: origin.yMm)
        }
        return out
    }

    var rememberedDisplayOriginRecords: [String: PeerRememberedOrigin] {
        lock.lock()
        defer { lock.unlock() }
        return config.rememberedDisplayOrigins ?? [:]
    }

    var manualDiagonalInches: [String: Double] {
        workspaceStore.manualDiagonalInches
    }

    func savePairedPeer(_ peer: TrustedPeerRecord) {
        lock.lock()
        config.pairedPeer = peer
        let fullSnapshot = config
        lock.unlock()
        let snapshot = workspaceStore.isPersistedOnDisk
            ? Self.identityOnlySnapshot(fullSnapshot)
            : fullSnapshot
        Self.writeConfig(snapshot, to: storageURL)
    }

    func clearPairedPeer(nowMs: Int64 = PeerLayoutEngine.currentEpochMs()) {
        lock.lock()
        let localHostId = config.hostId
        config.pairedPeer = nil
        config.sharedLayout = nil
        config.lastClockBiasMs = 0

        let currentLayout = workspaceStore.unifiedLayout ?? config.unifiedLayout
        let currentOrigins = workspaceStore.rememberedDisplayOrigins.isEmpty
            ? (config.rememberedDisplayOrigins ?? [:])
            : workspaceStore.rememberedDisplayOrigins
        let stripped = PeerLayoutEngine.stripRemotePeerDisplaysOnUnpair(
            from: currentLayout,
            localHostId: localHostId,
            rememberedOrigins: currentOrigins,
            nowMs: nowMs
        )
        config.unifiedLayout = stripped.layout
        config.rememberedDisplayOrigins = stripped.rememberedOrigins.isEmpty ? nil : stripped.rememberedOrigins
        let fullSnapshot = config
        lock.unlock()

        let workspaceSaved = workspaceStore.replaceWorkspaceState(
            unifiedLayout: stripped.layout,
            rememberedDisplayOrigins: stripped.rememberedOrigins
        )
        let identitySnapshot = workspaceSaved
            ? Self.identityOnlySnapshot(fullSnapshot)
            : fullSnapshot
        Self.writeConfig(identitySnapshot, to: storageURL)
    }

    /// 兼容性包装：转发至权威用户布局写入（`saveAuthoritativeUserLayout`）。
    /// 应用层代码请显式区分 `saveAuthoritativeUserLayout`（权威写）与 `saveRuntimeProjectedLayout`（运行时只读投影写）。
    func saveUnifiedLayout(_ layout: UnifiedWorkspaceLayout?) {
        saveAuthoritativeUserLayout(layout)
    }

    func saveAuthoritativeUserLayout(
        _ layout: UnifiedWorkspaceLayout?,
        canonicalStampMs: Int64? = nil,
        modeHints: [String: DisplayModeCustody] = [:]
    ) {
        let workspaceSaved = workspaceStore.saveAuthoritativeUserLayout(
            layout,
            canonicalStampMs: canonicalStampMs,
            modeHints: modeHints
        )
        let synced = workspaceStore.currentWorkspace
        lock.lock()
        config.unifiedLayout = synced.unifiedLayout
        config.rememberedDisplayOrigins = synced.rememberedDisplayOrigins.isEmpty
            ? nil
            : synced.rememberedDisplayOrigins
        let fallbackSnapshot = workspaceSaved ? nil : config
        lock.unlock()
        if let fallbackSnapshot {
            Self.writeConfig(fallbackSnapshot, to: storageURL)
        }
    }

    func saveRuntimeProjectedLayout(
        _ layout: UnifiedWorkspaceLayout?,
        modeHints: [String: DisplayModeCustody] = [:]
    ) {
        let workspaceSaved = workspaceStore.saveRuntimeProjectedLayout(layout, modeHints: modeHints)
        let synced = workspaceStore.currentWorkspace
        lock.lock()
        config.unifiedLayout = synced.unifiedLayout
        config.rememberedDisplayOrigins = synced.rememberedDisplayOrigins.isEmpty
            ? nil
            : synced.rememberedDisplayOrigins
        let fallbackSnapshot = workspaceSaved ? nil : config
        lock.unlock()
        if let fallbackSnapshot {
            Self.writeConfig(fallbackSnapshot, to: storageURL)
        }
    }

    @discardableResult
    func mergeCanonicalOrigins(
        _ incoming: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> Bool {
        let workspaceSaved = workspaceStore.mergeCanonicalOrigins(incoming, physicalTopology: physicalTopology)
        let synced = workspaceStore.rememberedDisplayOrigins
        lock.lock()
        config.rememberedDisplayOrigins = synced.isEmpty ? nil : synced
        let fallbackSnapshot = workspaceSaved ? nil : config
        lock.unlock()
        if let fallbackSnapshot {
            Self.writeConfig(fallbackSnapshot, to: storageURL)
        }
        return workspaceSaved
    }

    func saveRememberedDisplayOrigins(_ origins: [String: PeerRememberedOrigin]) {
        let workspaceSaved = workspaceStore.saveRememberedDisplayOrigins(origins)
        let synced = workspaceStore.rememberedDisplayOrigins
        lock.lock()
        config.rememberedDisplayOrigins = synced.isEmpty ? nil : synced
        let fallbackSnapshot = workspaceSaved ? nil : config
        lock.unlock()
        if let fallbackSnapshot {
            Self.writeConfig(fallbackSnapshot, to: storageURL)
        }
    }

    func upsertRememberedDisplayOrigins(_ origins: [String: PeerRememberedOrigin]) {
        let workspaceSaved = workspaceStore.upsertRememberedDisplayOrigins(origins)
        let synced = workspaceStore.rememberedDisplayOrigins
        lock.lock()
        config.rememberedDisplayOrigins = synced.isEmpty ? nil : synced
        let fallbackSnapshot = workspaceSaved ? nil : config
        lock.unlock()
        if let fallbackSnapshot {
            Self.writeConfig(fallbackSnapshot, to: storageURL)
        }
    }

    func setManualDiagonalInches(_ inches: Double?, forDisplayKey displayKey: String) {
        workspaceStore.setManualDiagonalInches(inches, forDisplayKey: displayKey)
    }

    func saveClockBiasMs(_ biasMs: Int64) {
        lock.lock()
        guard config.lastClockBiasMs != biasMs else {
            lock.unlock()
            return
        }
        config.lastClockBiasMs = biasMs
        let fullSnapshot = config
        lock.unlock()
        let snapshot = workspaceStore.isPersistedOnDisk
            ? Self.identityOnlySnapshot(fullSnapshot)
            : fullSnapshot
        Self.writeConfig(snapshot, to: storageURL)
    }

    private static func identityOnlySnapshot(_ cfg: PeerPersistedConfig) -> PeerPersistedConfig {
        PeerPersistedConfig(
            hostId: cfg.hostId,
            identityPrivateKeyRawHex: cfg.identityPrivateKeyRawHex,
            pairedPeer: cfg.pairedPeer,
            sharedLayout: cfg.sharedLayout,
            unifiedLayout: nil,
            lastClockBiasMs: cfg.lastClockBiasMs,
            rememberedDisplayOrigins: nil
        )
    }

    private static func writeConfig(_ cfg: PeerPersistedConfig, to url: URL) {
        let fm = FileManager.default
        let dir = url.deletingLastPathComponent()
        if !fm.fileExists(atPath: dir.path) {
            try? fm.createDirectory(at: dir, withIntermediateDirectories: true)
        }
        guard let data = try? JSONEncoder().encode(cfg) else { return }
        try? data.write(to: url, options: .atomic)
        try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
    }
}
