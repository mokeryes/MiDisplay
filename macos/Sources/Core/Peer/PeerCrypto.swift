import CryptoKit
import Foundation
import Security

// MARK: - Hex 编解码与随机字节工具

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

enum PeerCryptoError: Error, Equatable, CustomStringConvertible {
    case invalidKeyLength
    case invalidHexEncoding
    case invalidPairingCode
    case pairingClosedOrUnpaired
    case untrustedPeerIdentity
    case authenticationFailed
    case signatureVerificationFailed
    case replayOrOutOfOrderCounter(expected: UInt64, actualLow32: UInt32)
    case payloadTooLarge(Int)
    case handshakeRejected(String)
    case invalidHandshakeMessage(String)

    var description: String {
        switch self {
        case .invalidKeyLength: return "invalid cryptographic key length"
        case .invalidHexEncoding: return "invalid hex encoding"
        case .invalidPairingCode: return "invalid 6-digit pairing code"
        case .pairingClosedOrUnpaired: return "unpaired_or_closed"
        case .untrustedPeerIdentity: return "untrusted peer identity key"
        case .authenticationFailed: return "handshake HMAC authentication failed"
        case .signatureVerificationFailed: return "ECDSA P-256 identity signature verification failed"
        case .replayOrOutOfOrderCounter(let expected, let actual):
            return "replay/out-of-order frame counter: expected \(expected), got low32 \(actual)"
        case .payloadTooLarge(let size): return "frame payload too large: \(size)"
        case .handshakeRejected(let msg): return "handshake rejected: \(msg)"
        case .invalidHandshakeMessage(let msg): return "invalid handshake message: \(msg)"
        }
    }
}

// MARK: - 持久化本机身份、信任对端记录与共享布局（Keychain-free JSON 存储，无弹窗）

struct TrustedPeerRecord: Codable, Equatable, Sendable {
    var peerHostId: String
    var peerHostName: String
    var peerOs: String
    var peerIdPubHex: String
    var pairedAtMs: Int64

    var idFingerprint: String {
        guard let pubData = Data(peerHexString: peerIdPubHex) else { return "" }
        return PeerCrypto.idFingerprint(forPublicKeyX963: pubData)
    }
}

struct PeerPersistedConfig: Codable, Equatable, Sendable {
    var hostId: String
    var identityPrivateKeyRawHex: String
    var pairedPeer: TrustedPeerRecord?
    var sharedLayout: SharedPeerLayout?
}

final class PeerIdentityStore {
    let storageURL: URL
    private let lock = NSLock()
    private var config: PeerPersistedConfig
    private var cachedSigningKey: P256.Signing.PrivateKey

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
           let rawPriv = Data(peerHexString: decoded.identityPrivateKeyRawHex),
           let loadedKey = try? P256.Signing.PrivateKey(rawRepresentation: rawPriv),
           !decoded.hostId.isEmpty {
            self.config = decoded
            self.cachedSigningKey = loadedKey
        } else {
            let freshKey = P256.Signing.PrivateKey()
            let freshConfig = PeerPersistedConfig(
                hostId: UUID().uuidString.lowercased(),
                identityPrivateKeyRawHex: freshKey.rawRepresentation.peerHexLowercased,
                pairedPeer: nil,
                sharedLayout: nil
            )
            self.config = freshConfig
            self.cachedSigningKey = freshKey
            Self.writeConfig(freshConfig, to: storageURL)
        }
    }

    var hostId: String {
        lock.lock()
        defer { lock.unlock() }
        return config.hostId
    }

    var signingPrivateKey: P256.Signing.PrivateKey {
        lock.lock()
        defer { lock.unlock() }
        return cachedSigningKey
    }

    var idPubX963Data: Data {
        signingPrivateKey.publicKey.x963Representation
    }

    var idPubHex: String {
        idPubX963Data.peerHexLowercased
    }

    var idFingerprint: String {
        PeerCrypto.idFingerprint(forPublicKeyX963: idPubX963Data)
    }

    var pairedPeer: TrustedPeerRecord? {
        lock.lock()
        defer { lock.unlock() }
        return config.pairedPeer
    }

    var sharedLayout: SharedPeerLayout? {
        lock.lock()
        defer { lock.unlock() }
        return config.sharedLayout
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
        let snapshot = config
        lock.unlock()
        Self.writeConfig(snapshot, to: storageURL)
    }

    func saveSharedLayout(_ layout: SharedPeerLayout?) {
        lock.lock()
        config.sharedLayout = layout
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
        // 限制权限为当前用户读写（0600），保护身份私钥
        try? fm.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
    }
}

// MARK: - 6 位一次性配对码（000000..999999，5 分钟有效）

struct PeerPairingCodeState: Equatable, Sendable {
    let code: String
    let createdAt: Date
    let expiresAt: Date

    func isValid(at now: Date = Date()) -> Bool {
        code.count == 6 && code.allSatisfy(\.isNumber) && now < expiresAt
    }

    func remainingSeconds(at now: Date = Date()) -> Int {
        max(0, Int(ceil(expiresAt.timeIntervalSince(now))))
    }
}

final class PeerPairingCodeManager {
    static let defaultValiditySeconds: TimeInterval = 300 // 5 分钟

    private let lock = NSLock()
    private var current: PeerPairingCodeState?

    var activeState: PeerPairingCodeState? {
        lock.lock()
        defer { lock.unlock() }
        if let state = current, state.isValid() {
            return state
        }
        current = nil
        return nil
    }

    @discardableResult
    func generate(validitySeconds: TimeInterval = defaultValiditySeconds, now: Date = Date()) -> PeerPairingCodeState {
        let code = PeerCrypto.generateSixDigitPairingCode()
        let state = PeerPairingCodeState(
            code: code,
            createdAt: now,
            expiresAt: now.addingTimeInterval(validitySeconds)
        )
        lock.lock()
        current = state
        lock.unlock()
        return state
    }

    /// 供测试或人工指定配对码注入
    func setExplicitCode(_ code: String, validitySeconds: TimeInterval = defaultValiditySeconds, now: Date = Date()) {
        let state = PeerPairingCodeState(
            code: code,
            createdAt: now,
            expiresAt: now.addingTimeInterval(validitySeconds)
        )
        lock.lock()
        current = state
        lock.unlock()
    }

    func activeCodeIfValid(at now: Date = Date()) -> String? {
        lock.lock()
        defer { lock.unlock() }
        guard let state = current, state.isValid(at: now) else {
            current = nil
            return nil
        }
        return state.code
    }

    func invalidate() {
        lock.lock()
        current = nil
        lock.unlock()
    }
}

// MARK: - 核心密码学原语（严格对齐 Wire Contract Section 2 与 Test Vector 2.5）

struct PeerSessionKeys: Equatable, Sendable {
    let clientToServerKey: Data // 32B
    let serverToClientKey: Data // 32B
    let handshakeAuthKey: Data  // 32B
    let okm96: Data             // 96B
}

enum PeerCrypto {
    static let c2sNoncePrefix = Data([0x43, 0x32, 0x53, 0x00]) // "C2S\0"
    static let s2cNoncePrefix = Data([0x53, 0x32, 0x43, 0x00]) // "S2C\0"

    static func randomBytes(count: Int) -> Data {
        var bytes = [UInt8](repeating: 0, count: count)
        let rc = SecRandomCopyBytes(kSecRandomDefault, count, &bytes)
        if rc != errSecSuccess {
            var rng = SystemRandomNumberGenerator()
            for i in 0..<count {
                bytes[i] = UInt8.random(in: 0...255, using: &rng)
            }
        }
        return Data(bytes)
    }

    static func generateSixDigitPairingCode() -> String {
        var raw: UInt32 = 0
        let rc = SecRandomCopyBytes(kSecRandomDefault, MemoryLayout<UInt32>.size, &raw)
        let val: UInt32
        if rc == errSecSuccess {
            val = raw % 1_000_000
        } else {
            val = UInt32.random(in: 0..<1_000_000)
        }
        return String(format: "%06u", val)
    }

    /// 65B X9.63 公钥 SHA-256 前 8 字节（16 位小写十六进制）
    static func idFingerprint(forPublicKeyX963 pubX963: Data) -> String {
        let digest = SHA256.hash(data: pubX963)
        return Data(digest.prefix(8)).peerHexLowercased
    }

    static func pairingSalt(sixDigitCode: String) -> Data {
        Data(SHA256.hash(data: Data("MiDisplay-Pair-v1:\(sixDigitCode)".utf8)))
    }

    /// `SHA256(clientEphPub65 || serverEphPub65 || clientIdPub65 || serverIdPub65 || clientNonce16 || serverNonce16)`
    static func transcriptHash(
        clientEphPub65: Data,
        serverEphPub65: Data,
        clientIdPub65: Data,
        serverIdPub65: Data,
        clientNonce16: Data,
        serverNonce16: Data
    ) -> Data {
        var hasher = SHA256()
        hasher.update(data: clientEphPub65)
        hasher.update(data: serverEphPub65)
        hasher.update(data: clientIdPub65)
        hasher.update(data: serverIdPub65)
        hasher.update(data: clientNonce16)
        hasher.update(data: serverNonce16)
        return Data(hasher.finalize())
    }

    /// 计算 P-256 ECDH 原始 32 字节大端 X 坐标共享密钥
    static func ecdhSharedSecretX(
        privateKey: P256.KeyAgreement.PrivateKey,
        peerPublicKeyX963: Data
    ) throws -> Data {
        guard peerPublicKeyX963.count == 65, peerPublicKeyX963.first == 0x04 else {
            throw PeerCryptoError.invalidKeyLength
        }
        let peerPub = try P256.KeyAgreement.PublicKey(x963Representation: peerPublicKeyX963)
        let shared = try privateKey.sharedSecretFromKeyAgreement(with: peerPub)
        return shared.withUnsafeBytes { Data($0) }
    }

    /// HKDF-SHA256 派生 96 字节 OKM（32B C2S + 32B S2C + 32B HandshakeAuth）
    static func deriveSessionKeys(
        sharedSecretX: Data,
        salt: Data,
        channel: String
    ) -> PeerSessionKeys {
        let info = Data("MiDisplay-Session-v1:\(channel)".utf8)
        let derived = HKDF<SHA256>.deriveKey(
            inputKeyMaterial: SymmetricKey(data: sharedSecretX),
            salt: salt,
            info: info,
            outputByteCount: 96
        )
        let okm = derived.withUnsafeBytes { Data($0) }
        return PeerSessionKeys(
            clientToServerKey: Data(okm[0..<32]),
            serverToClientKey: Data(okm[32..<64]),
            handshakeAuthKey: Data(okm[64..<96]),
            okm96: okm
        )
    }

    /// `HMAC-SHA256(key = handshakeAuthKey, msg = UTF8(rolePrefix) || transcriptHash)`
    static func computeAuthTag(
        handshakeAuthKey: Data,
        rolePrefix: String,
        transcriptHash: Data
    ) -> Data {
        var msg = Data(rolePrefix.utf8)
        msg.append(transcriptHash)
        let mac = HMAC<SHA256>.authenticationCode(
            for: msg,
            using: SymmetricKey(data: handshakeAuthKey)
        )
        return Data(mac)
    }

    /// 恒定时间比对两个认证标签
    static func constantTimeEquals(_ lhs: Data, _ rhs: Data) -> Bool {
        guard lhs.count == rhs.count else { return false }
        var diff: UInt8 = 0
        for (a, b) in zip(lhs, rhs) {
            diff |= (a ^ b)
        }
        return diff == 0
    }

    /// ECDSA-P256-SHA256 签名，输出 64 字节原始 `r_be[32] || s_be[32]`
    static func signIdentity(
        privateKey: P256.Signing.PrivateKey,
        rolePrefix: String,
        transcriptHash: Data
    ) throws -> Data {
        var msg = Data(rolePrefix.utf8)
        msg.append(transcriptHash)
        let sig = try privateKey.signature(for: msg)
        return sig.rawRepresentation
    }

    static func verifyIdentitySignature(
        publicKeyX963: Data,
        signatureRaw64: Data,
        rolePrefix: String,
        transcriptHash: Data
    ) -> Bool {
        guard publicKeyX963.count == 65, signatureRaw64.count == 64 else {
            return false
        }
        guard let pub = try? P256.Signing.PublicKey(x963Representation: publicKeyX963),
              let sig = try? P256.Signing.ECDSASignature(rawRepresentation: signatureRaw64) else {
            return false
        }
        var msg = Data(rolePrefix.utf8)
        msg.append(transcriptHash)
        return pub.isValidSignature(sig, for: msg)
    }

    static func makeNonce(prefix4: Data, counter: UInt64) -> Data {
        var nonce = Data()
        nonce.reserveCapacity(12)
        nonce.append(prefix4)
        var counterBE = counter.bigEndian
        withUnsafeBytes(of: &counterBE) { nonce.append(contentsOf: $0) }
        return nonce
    }
}

// MARK: - 双向 AES-256-GCM 帧加解密器（严格防重放递增计数器）

enum PeerEndpointRole: Equatable, Sendable {
    case client
    case server
}

final class PeerFrameCipher {
    let role: PeerEndpointRole
    private let sendKey: SymmetricKey
    private let recvKey: SymmetricKey
    private let sendPrefix: Data
    private let recvPrefix: Data

    private let lock = NSLock()
    private var sendCounter: UInt64 = 1
    private var expectedRecvCounter: UInt64 = 1

    init(role: PeerEndpointRole, keys: PeerSessionKeys) {
        self.role = role
        switch role {
        case .client:
            self.sendKey = SymmetricKey(data: keys.clientToServerKey)
            self.recvKey = SymmetricKey(data: keys.serverToClientKey)
            self.sendPrefix = PeerCrypto.c2sNoncePrefix
            self.recvPrefix = PeerCrypto.s2cNoncePrefix
        case .server:
            self.sendKey = SymmetricKey(data: keys.serverToClientKey)
            self.recvKey = SymmetricKey(data: keys.clientToServerKey)
            self.sendPrefix = PeerCrypto.s2cNoncePrefix
            self.recvPrefix = PeerCrypto.c2sNoncePrefix
        }
    }

    /// 封装单帧并输出线缆字节 `[12B Header (AAD)][Ciphertext][16B GCM Tag]`
    func seal(
        msgType: UInt8,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) throws -> Data {
        guard payload.count <= PeerWireConstants.maxEncryptedPayloadBytes else {
            throw PeerCryptoError.payloadTooLarge(payload.count)
        }
        lock.lock()
        let counter = sendCounter
        sendCounter &+= 1
        lock.unlock()

        let header = PeerFrameHeader(
            payloadLen: UInt32(payload.count),
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            seqLow32: UInt32(truncatingIfNeeded: counter)
        )
        let headerBytes = header.encode()
        let nonceData = PeerCrypto.makeNonce(prefix4: sendPrefix, counter: counter)
        let nonce = try AES.GCM.Nonce(data: nonceData)
        let sealed = try AES.GCM.seal(payload, using: sendKey, nonce: nonce, authenticating: headerBytes)

        var wire = Data()
        wire.reserveCapacity(headerBytes.count + sealed.ciphertext.count + sealed.tag.count)
        wire.append(headerBytes)
        wire.append(sealed.ciphertext)
        wire.append(sealed.tag)
        return wire
    }

    func seal(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        payload: Data
    ) throws -> Data {
        try seal(msgType: msgType.rawValue, flags: flags, streamId: streamId, payload: payload)
    }

    /// 解密并校验帧计数器与 GCM AAD/Tag；任何篡改或重放帧均直接拒绝且不推进 `expectedRecvCounter`。
    func open(_ wireFrame: PeerEncryptedWireFrame) throws -> Data {
        lock.lock()
        let expected = expectedRecvCounter
        lock.unlock()

        let expectedLow32 = UInt32(truncatingIfNeeded: expected)
        guard wireFrame.header.seqLow32 == expectedLow32 else {
            throw PeerCryptoError.replayOrOutOfOrderCounter(
                expected: expected,
                actualLow32: wireFrame.header.seqLow32
            )
        }
        let nonceData = PeerCrypto.makeNonce(prefix4: recvPrefix, counter: expected)
        let nonce = try AES.GCM.Nonce(data: nonceData)
        let box = try AES.GCM.SealedBox(
            nonce: nonce,
            ciphertext: wireFrame.ciphertext,
            tag: wireFrame.tag
        )
        let plaintext = try AES.GCM.open(box, using: recvKey, authenticating: wireFrame.headerBytes)

        lock.lock()
        expectedRecvCounter &+= 1
        lock.unlock()
        return plaintext
    }
}

// MARK: - 传输无关的双向握手状态机（Client Initiator & Server Responder）

struct PeerHandshakeResult {
    let channel: PeerChannelKind
    let mode: PeerHandshakeMode
    let peerRecord: TrustedPeerRecord
    let sessionKeys: PeerSessionKeys
    let cipher: PeerFrameCipher
}

final class PeerHandshakeInitiator {
    let mode: PeerHandshakeMode
    let channel: PeerChannelKind
    private let localHostId: String
    private let localHostName: String
    private let localSigningKey: P256.Signing.PrivateKey
    private let pairingCode: String?
    private let expectedPeerIdPubHex: String?

    private let clientEphPriv: P256.KeyAgreement.PrivateKey
    private let clientNonce16: Data

    private var pendingPeerRecord: TrustedPeerRecord?
    private var pendingKeys: PeerSessionKeys?

    init(
        mode: PeerHandshakeMode,
        channel: PeerChannelKind,
        localHostId: String,
        localHostName: String,
        localSigningKey: P256.Signing.PrivateKey,
        pairingCode: String? = nil,
        expectedPeerIdPubHex: String? = nil
    ) {
        self.mode = mode
        self.channel = channel
        self.localHostId = localHostId
        self.localHostName = localHostName
        self.localSigningKey = localSigningKey
        self.pairingCode = pairingCode
        self.expectedPeerIdPubHex = expectedPeerIdPubHex?.lowercased()
        self.clientEphPriv = P256.KeyAgreement.PrivateKey()
        self.clientNonce16 = PeerCrypto.randomBytes(count: 16)
    }

    func makeClientHello() -> PeerClientHello {
        PeerClientHello(
            mode: mode,
            channel: channel,
            hostId: localHostId,
            hostName: localHostName,
            os: "macos",
            ephPubHex: clientEphPriv.publicKey.x963Representation.peerHexLowercased,
            idPubHex: localSigningKey.publicKey.x963Representation.peerHexLowercased,
            nonceHex: clientNonce16.peerHexLowercased
        )
    }

    func processServerHello(_ hello: PeerServerHello) throws -> PeerClientAuth {
        guard hello.type == "server_hello" else {
            throw PeerCryptoError.invalidHandshakeMessage("expected server_hello")
        }
        guard hello.ok else {
            throw PeerCryptoError.handshakeRejected(hello.error ?? "rejected")
        }
        guard let serverHostId = hello.hostId, !serverHostId.isEmpty,
              let serverHostName = hello.hostName,
              let serverOs = hello.os,
              let serverEphHex = hello.ephPubHex,
              let serverIdHex = hello.idPubHex,
              let serverNonceHex = hello.nonceHex,
              let serverAuthTagHex = hello.authTagHex,
              let serverIdSigHex = hello.idSigHex else {
            throw PeerCryptoError.invalidHandshakeMessage("missing fields in server_hello")
        }

        if mode == .resume {
            guard let expected = expectedPeerIdPubHex, serverIdHex.lowercased() == expected else {
                throw PeerCryptoError.untrustedPeerIdentity
            }
        }

        guard let serverEphPub = Data(peerHexString: serverEphHex),
              let serverIdPub = Data(peerHexString: serverIdHex),
              let serverNonce = Data(peerHexString: serverNonceHex),
              let serverAuthTag = Data(peerHexString: serverAuthTagHex),
              let serverIdSig = Data(peerHexString: serverIdSigHex),
              serverEphPub.count == 65,
              serverIdPub.count == 65,
              serverNonce.count == 16,
              serverAuthTag.count == 32,
              serverIdSig.count == 64 else {
            throw PeerCryptoError.invalidHexEncoding
        }

        let clientEphPub = clientEphPriv.publicKey.x963Representation
        let clientIdPub = localSigningKey.publicKey.x963Representation
        let transcript = PeerCrypto.transcriptHash(
            clientEphPub65: clientEphPub,
            serverEphPub65: serverEphPub,
            clientIdPub65: clientIdPub,
            serverIdPub65: serverIdPub,
            clientNonce16: clientNonce16,
            serverNonce16: serverNonce
        )

        let salt: Data
        switch mode {
        case .pair:
            guard let code = pairingCode, code.count == 6 else {
                throw PeerCryptoError.invalidPairingCode
            }
            salt = PeerCrypto.pairingSalt(sixDigitCode: code)
        case .resume:
            salt = transcript
        }

        let sharedX = try PeerCrypto.ecdhSharedSecretX(
            privateKey: clientEphPriv,
            peerPublicKeyX963: serverEphPub
        )
        let keys = PeerCrypto.deriveSessionKeys(
            sharedSecretX: sharedX,
            salt: salt,
            channel: channel.rawValue
        )

        let expectedServerTag = PeerCrypto.computeAuthTag(
            handshakeAuthKey: keys.handshakeAuthKey,
            rolePrefix: "server:",
            transcriptHash: transcript
        )
        guard PeerCrypto.constantTimeEquals(serverAuthTag, expectedServerTag) else {
            throw PeerCryptoError.authenticationFailed
        }
        guard PeerCrypto.verifyIdentitySignature(
            publicKeyX963: serverIdPub,
            signatureRaw64: serverIdSig,
            rolePrefix: "server-id:",
            transcriptHash: transcript
        ) else {
            throw PeerCryptoError.signatureVerificationFailed
        }

        let clientTag = PeerCrypto.computeAuthTag(
            handshakeAuthKey: keys.handshakeAuthKey,
            rolePrefix: "client:",
            transcriptHash: transcript
        )
        let clientSig = try PeerCrypto.signIdentity(
            privateKey: localSigningKey,
            rolePrefix: "client-id:",
            transcriptHash: transcript
        )

        pendingKeys = keys
        pendingPeerRecord = TrustedPeerRecord(
            peerHostId: serverHostId,
            peerHostName: serverHostName,
            peerOs: serverOs,
            peerIdPubHex: serverIdPub.peerHexLowercased,
            pairedAtMs: PeerLayoutEngine.currentEpochMs()
        )

        return PeerClientAuth(
            authTagHex: clientTag.peerHexLowercased,
            idSigHex: clientSig.peerHexLowercased
        )
    }

    func processServerAck(_ ack: PeerServerAck) throws -> PeerHandshakeResult {
        guard ack.type == "server_ack" else {
            throw PeerCryptoError.invalidHandshakeMessage("expected server_ack")
        }
        guard ack.ok else {
            throw PeerCryptoError.handshakeRejected(ack.error ?? "server_ack_failed")
        }
        guard let keys = pendingKeys, let record = pendingPeerRecord else {
            throw PeerCryptoError.invalidHandshakeMessage("missing pending session state")
        }
        return PeerHandshakeResult(
            channel: channel,
            mode: mode,
            peerRecord: record,
            sessionKeys: keys,
            cipher: PeerFrameCipher(role: .client, keys: keys)
        )
    }
}

final class PeerHandshakeResponder {
    private let localHostId: String
    private let localHostName: String
    private let localSigningKey: P256.Signing.PrivateKey
    private let expectedChannel: PeerChannelKind
    private let activePairingCodeProvider: () -> String?
    private let trustedPeerProvider: () -> TrustedPeerRecord?

    private var negotiatedMode: PeerHandshakeMode?
    private var negotiatedTranscript: Data?
    private var negotiatedKeys: PeerSessionKeys?
    private var clientIdPubData: Data?
    private var pendingPeerRecord: TrustedPeerRecord?

    init(
        expectedChannel: PeerChannelKind,
        localHostId: String,
        localHostName: String,
        localSigningKey: P256.Signing.PrivateKey,
        activePairingCodeProvider: @escaping () -> String?,
        trustedPeerProvider: @escaping () -> TrustedPeerRecord?
    ) {
        self.expectedChannel = expectedChannel
        self.localHostId = localHostId
        self.localHostName = localHostName
        self.localSigningKey = localSigningKey
        self.activePairingCodeProvider = activePairingCodeProvider
        self.trustedPeerProvider = trustedPeerProvider
    }

    func processClientHello(_ hello: PeerClientHello) -> PeerServerHello {
        guard hello.type == "client_hello",
              hello.v == PeerWireConstants.protocolVersion,
              let mode = PeerHandshakeMode(rawValue: hello.mode),
              let channel = PeerChannelKind(rawValue: hello.channel),
              channel == expectedChannel else {
            return .rejected(error: "invalid_hello")
        }

        let salt: Data
        let clientEphPub: Data
        let clientIdPub: Data
        let clientNonce: Data

        guard let eph = Data(peerHexString: hello.ephPubHex), eph.count == 65,
              let idPub = Data(peerHexString: hello.idPubHex), idPub.count == 65,
              let nonce = Data(peerHexString: hello.nonceHex), nonce.count == 16 else {
            return .rejected(error: "invalid_key_format")
        }
        clientEphPub = eph
        clientIdPub = idPub
        clientNonce = nonce

        switch mode {
        case .pair:
            guard channel == .control,
                  let code = activePairingCodeProvider(),
                  code.count == 6 else {
                return .rejected(error: "unpaired_or_closed")
            }
            salt = PeerCrypto.pairingSalt(sixDigitCode: code)

        case .resume:
            guard let trusted = trustedPeerProvider(),
                  trusted.peerIdPubHex.lowercased() == hello.idPubHex.lowercased() else {
                return .rejected(error: "unpaired_or_closed")
            }
            salt = Data() // replaced below with transcriptHash
        }

        let serverEphPriv = P256.KeyAgreement.PrivateKey()
        let serverEphPub = serverEphPriv.publicKey.x963Representation
        let serverIdPub = localSigningKey.publicKey.x963Representation
        let serverNonce = PeerCrypto.randomBytes(count: 16)

        let transcript = PeerCrypto.transcriptHash(
            clientEphPub65: clientEphPub,
            serverEphPub65: serverEphPub,
            clientIdPub65: clientIdPub,
            serverIdPub65: serverIdPub,
            clientNonce16: clientNonce,
            serverNonce16: serverNonce
        )
        let effectiveSalt = (mode == .resume) ? transcript : salt

        guard let sharedX = try? PeerCrypto.ecdhSharedSecretX(
            privateKey: serverEphPriv,
            peerPublicKeyX963: clientEphPub
        ) else {
            return .rejected(error: "ecdh_failed")
        }

        let keys = PeerCrypto.deriveSessionKeys(
            sharedSecretX: sharedX,
            salt: effectiveSalt,
            channel: channel.rawValue
        )
        let serverAuthTag = PeerCrypto.computeAuthTag(
            handshakeAuthKey: keys.handshakeAuthKey,
            rolePrefix: "server:",
            transcriptHash: transcript
        )
        guard let serverIdSig = try? PeerCrypto.signIdentity(
            privateKey: localSigningKey,
            rolePrefix: "server-id:",
            transcriptHash: transcript
        ) else {
            return .rejected(error: "sign_failed")
        }

        self.negotiatedMode = mode
        self.negotiatedTranscript = transcript
        self.negotiatedKeys = keys
        self.clientIdPubData = clientIdPub
        self.pendingPeerRecord = TrustedPeerRecord(
            peerHostId: hello.hostId,
            peerHostName: hello.hostName,
            peerOs: hello.os,
            peerIdPubHex: clientIdPub.peerHexLowercased,
            pairedAtMs: PeerLayoutEngine.currentEpochMs()
        )

        return .accepted(
            hostId: localHostId,
            hostName: localHostName,
            os: "macos",
            ephPubHex: serverEphPub.peerHexLowercased,
            idPubHex: serverIdPub.peerHexLowercased,
            nonceHex: serverNonce.peerHexLowercased,
            authTagHex: serverAuthTag.peerHexLowercased,
            idSigHex: serverIdSig.peerHexLowercased
        )
    }

    func processClientAuth(_ auth: PeerClientAuth) -> Result<(PeerServerAck, PeerHandshakeResult), PeerCryptoError> {
        guard auth.type == "client_auth",
              let mode = negotiatedMode,
              let transcript = negotiatedTranscript,
              let keys = negotiatedKeys,
              let clientIdPub = clientIdPubData,
              let record = pendingPeerRecord else {
            return .failure(.invalidHandshakeMessage("unexpected client_auth"))
        }

        guard let clientTag = Data(peerHexString: auth.authTagHex), clientTag.count == 32,
              let clientSig = Data(peerHexString: auth.idSigHex), clientSig.count == 64 else {
            return .failure(.invalidHexEncoding)
        }

        let expectedClientTag = PeerCrypto.computeAuthTag(
            handshakeAuthKey: keys.handshakeAuthKey,
            rolePrefix: "client:",
            transcriptHash: transcript
        )
        guard PeerCrypto.constantTimeEquals(clientTag, expectedClientTag) else {
            return .failure(.authenticationFailed)
        }
        guard PeerCrypto.verifyIdentitySignature(
            publicKeyX963: clientIdPub,
            signatureRaw64: clientSig,
            rolePrefix: "client-id:",
            transcriptHash: transcript
        ) else {
            return .failure(.signatureVerificationFailed)
        }

        let result = PeerHandshakeResult(
            channel: expectedChannel,
            mode: mode,
            peerRecord: record,
            sessionKeys: keys,
            cipher: PeerFrameCipher(role: .server, keys: keys)
        )
        return .success((PeerServerAck(ok: true), result))
    }
}
