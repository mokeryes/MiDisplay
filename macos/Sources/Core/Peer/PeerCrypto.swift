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

struct PeerPersistedConfig: Codable, Equatable, Sendable {
    var hostId: String
    var identityPrivateKeyRawHex: String
    var pairedPeer: TrustedPeerRecord?
    /// 保留旧 v1 字段仅用于无损反序列化既有 `peer_identity.json`
    var sharedLayout: SharedPeerLayout?
    var unifiedLayout: UnifiedWorkspaceLayout?
    var lastClockBiasMs: Int64

    init(
        hostId: String,
        identityPrivateKeyRawHex: String = "",
        pairedPeer: TrustedPeerRecord? = nil,
        sharedLayout: SharedPeerLayout? = nil,
        unifiedLayout: UnifiedWorkspaceLayout? = nil,
        lastClockBiasMs: Int64 = 0
    ) {
        self.hostId = hostId
        self.identityPrivateKeyRawHex = identityPrivateKeyRawHex
        self.pairedPeer = pairedPeer
        self.sharedLayout = sharedLayout
        self.unifiedLayout = unifiedLayout
        self.lastClockBiasMs = lastClockBiasMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decodeIfPresent(String.self, forKey: .hostId) ?? UUID().uuidString.lowercased()
        self.identityPrivateKeyRawHex = try c.decodeIfPresent(String.self, forKey: .identityPrivateKeyRawHex) ?? ""
        self.pairedPeer = try c.decodeIfPresent(TrustedPeerRecord.self, forKey: .pairedPeer)
        self.sharedLayout = try? c.decodeIfPresent(SharedPeerLayout.self, forKey: .sharedLayout)
        self.unifiedLayout = try? c.decodeIfPresent(UnifiedWorkspaceLayout.self, forKey: .unifiedLayout)
        self.lastClockBiasMs = try c.decodeIfPresent(Int64.self, forKey: .lastClockBiasMs) ?? 0
    }
}

final class PeerIdentityStore {
    let storageURL: URL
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

    init(storageURL: URL = PeerIdentityStore.defaultStorageURL) {
        self.storageURL = storageURL
        if let data = try? Data(contentsOf: storageURL),
           let decoded = try? JSONDecoder().decode(PeerPersistedConfig.self, from: data),
           !decoded.hostId.isEmpty {
            self.config = decoded
        } else {
            let freshConfig = PeerPersistedConfig(
                hostId: UUID().uuidString.lowercased(),
                pairedPeer: nil,
                sharedLayout: nil,
                unifiedLayout: nil,
                lastClockBiasMs: 0
            )
            self.config = freshConfig
            Self.writeConfig(freshConfig, to: storageURL)
        }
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

    func savePairedPeer(_ peer: TrustedPeerRecord) {
        lock.lock()
        config.pairedPeer = peer
        let snapshot = config
        lock.unlock()
        Self.writeConfig(snapshot, to: storageURL)
    }

    func clearPairedPeer() {
        lock.lock()
        config.pairedPeer = nil
        config.sharedLayout = nil
        config.unifiedLayout = nil
        config.lastClockBiasMs = 0
        let snapshot = config
        lock.unlock()
        Self.writeConfig(snapshot, to: storageURL)
    }

    func saveUnifiedLayout(_ layout: UnifiedWorkspaceLayout?) {
        lock.lock()
        config.unifiedLayout = layout
        let snapshot = config
        lock.unlock()
        Self.writeConfig(snapshot, to: storageURL)
    }

    func saveClockBiasMs(_ biasMs: Int64) {
        lock.lock()
        guard config.lastClockBiasMs != biasMs else {
            lock.unlock()
            return
        }
        config.lastClockBiasMs = biasMs
        let snapshot = config
        lock.unlock()
        Self.writeConfig(snapshot, to: storageURL)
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
