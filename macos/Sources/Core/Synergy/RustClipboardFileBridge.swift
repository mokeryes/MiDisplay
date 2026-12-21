import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - M6 Capability Flag Constants (matching core-rs/crates/midisplay-proto)

public let CAP_CLIPBOARD_TEXT_IMAGE: UInt64 = UInt64(1) << 9
public let CAP_FILE_PULL_STREAM: UInt64 = UInt64(1) << 10
public let CAP_CROSS_SCREEN_DRAG: UInt64 = UInt64(1) << 11

// MARK: - Grayscale Toggle & Negotiated Protocol Mode

/// 文件传输与剪贴板协同引擎后端选择：
/// - `.rustCoreV3`: Phase 2 默认后端，由 `core-rs` (`MiDisplayCoreFFI`) 提供 BLAKE3 + 自适应 LZ4 + 4 层防回环状态机 + 4 象限拖拽隔离 + TCP 49529 DRR 调度；
/// - `.legacy`: 纯 Swift 旧版管线，用于灰度回退与 A/B 对比。
///
/// 支持通过环境变量 `MIDISPLAY_TRANSFER_ENGINE` 覆盖（`legacy`/`v2`/`swift` 或 `rust`/`v3`/`rustcorev3`/`rust_core_v3`）。
public enum TransferEngineBackend: String, Equatable, Hashable, Sendable {
    case legacy
    case rustCoreV3

    public static let environmentVariableName = "MIDISPLAY_TRANSFER_ENGINE"

    public static func resolve(
        defaults: UserDefaults = .standard,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> TransferEngineBackend {
        if let raw = environment[environmentVariableName]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
           !raw.isEmpty {
            switch raw {
            case "legacy", "v2", "swift":
                return .legacy
            case "rust", "v3", "rustcorev3", "rust_core_v3":
                return .rustCoreV3
            default:
                break
            }
        }
        return TransferEngineV3Config.resolve(defaults: defaults, environment: environment)
            ? .rustCoreV3
            : .legacy
    }
}

/// `TransferEngineV3` 灰度开关配置：
/// - 持久化 `UserDefaults` 主键：`"MiDisplay.synergy.transferEngineV3Enabled"`（兼容读取 `"TransferEngineV3"`，默认 `true`）；
/// - 支持环境变量 `MIDISPLAY_TRANSFER_ENGINE` 覆盖（`legacy`/`v2`/`swift`/`0`/`false`/`off` → `false`，`rust`/`v3`/`rustcorev3`/`rust_core_v3`/`1`/`true`/`on` → `true`）。
public enum TransferEngineV3Config {
    public static let userDefaultsKey = "MiDisplay.synergy.transferEngineV3Enabled"
    public static let legacyUserDefaultsKey = "TransferEngineV3"
    public static let environmentVariableName = TransferEngineBackend.environmentVariableName

    public static func resolve(
        defaults: UserDefaults = .standard,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> Bool {
        if let raw = environment[environmentVariableName]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
           !raw.isEmpty {
            switch raw {
            case "legacy", "v2", "swift", "0", "false", "off":
                return false
            case "rust", "v3", "rustcorev3", "rust_core_v3", "1", "true", "on":
                return true
            default:
                break
            }
        }
        if let stored = defaults.object(forKey: userDefaultsKey) as? Bool {
            return stored
        }
        if let legacyStored = defaults.object(forKey: legacyUserDefaultsKey) as? Bool {
            return legacyStored
        }
        return true
    }

    public static func isEnabled(in defaults: UserDefaults = .standard) -> Bool {
        resolve(defaults: defaults)
    }

    public static func setEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: userDefaultsKey)
    }
}

/// 协商后的文件传输协议模式（与 `md_transfer_negotiate_protocol` 返回值 1:1 对齐）。
public enum NegotiatedTransferProtocol: UInt8, Equatable, Sendable {
    case unknown = 0
    case v2Legacy = 2
    case v3RustBlake3Lz4 = 3
}

// MARK: - Strongly-Typed JSON Schemas (mirroring core-rs/crates/midisplay-runtime/src/synergy_ctl.rs)

public struct RustFileIndexItem: Codable, Equatable, Sendable {
    public let name: String
    public let sizeBytes: UInt64?
    public let isDir: Bool

    enum CodingKeys: String, CodingKey {
        case name
        case sizeBytes = "size_bytes"
        case isDir = "is_dir"
    }

    public init(name: String, sizeBytes: UInt64?, isDir: Bool) {
        self.name = name
        self.sizeBytes = sizeBytes
        self.isDir = isDir
    }
}

public struct RustRemoteFileIndexPayload: Codable, Equatable, Sendable {
    public let originHostId: String
    public let logicalClock: UInt64
    public let tokenHex: String
    public let itemCount: UInt32
    public let totalKnownBytes: UInt64
    public let items: [RustFileIndexItem]
    public let issuedMonoUs: Int64
    public let expiresMonoUs: Int64

    enum CodingKeys: String, CodingKey {
        case originHostId = "origin_host_id"
        case logicalClock = "logical_clock"
        case tokenHex = "token_hex"
        case itemCount = "item_count"
        case totalKnownBytes = "total_known_bytes"
        case items
        case issuedMonoUs = "issued_mono_us"
        case expiresMonoUs = "expires_mono_us"
    }

    public init(
        originHostId: String,
        logicalClock: UInt64,
        tokenHex: String,
        itemCount: UInt32,
        totalKnownBytes: UInt64,
        items: [RustFileIndexItem],
        issuedMonoUs: Int64,
        expiresMonoUs: Int64
    ) {
        self.originHostId = originHostId
        self.logicalClock = logicalClock
        self.tokenHex = tokenHex
        self.itemCount = itemCount
        self.totalKnownBytes = totalKnownBytes
        self.items = items
        self.issuedMonoUs = issuedMonoUs
        self.expiresMonoUs = expiresMonoUs
    }
}

public enum RustLocalClipboardPayload: Equatable, Sendable, Encodable {
    case text(String)
    case imagePng(Data)
    case blob(mime: String, data: Data)
    case files(items: [RustFileIndexItem], sourcePaths: [String])

    enum CodingKeys: String, CodingKey {
        case kind
        case text
        case dataBase64 = "data_base64"
        case mime
        case items
        case sourcePaths = "source_paths"
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        switch self {
        case .text(let text):
            try container.encode("text", forKey: .kind)
            try container.encode(text, forKey: .text)
        case .imagePng(let data):
            try container.encode("image_png", forKey: .kind)
            try container.encode(data.base64EncodedString(), forKey: .dataBase64)
        case .blob(let mime, let data):
            try container.encode("blob", forKey: .kind)
            try container.encode(mime, forKey: .mime)
            try container.encode(data.base64EncodedString(), forKey: .dataBase64)
        case .files(let items, let sourcePaths):
            try container.encode("files", forKey: .kind)
            try container.encode(items, forKey: .items)
            try container.encode(sourcePaths, forKey: .sourcePaths)
        }
    }
}

struct RustClipboardObserveLocalRequest: Encodable {
    let formats: [String]
    let historyAllowed: Bool?
    let changeCount: UInt64?
    let payload: RustLocalClipboardPayload

    enum CodingKeys: String, CodingKey {
        case formats
        case historyAllowed = "history_allowed"
        case changeCount = "change_count"
        case payload
    }
}

public enum RustClipboardRouteDecision: Equatable, Sendable, Decodable {
    case ignorePrivacy
    case ignoreEcho
    case ignoreDisabled
    case sendControlText(logicalClock: UInt64, digestHex: String, text: String)
    case sendBulkBlob(logicalClock: UInt64, digestHex: String, mime: String, totalBytes: Int)
    case sendFileIndex(
        logicalClock: UInt64,
        tokenHex: String,
        itemCount: UInt32,
        totalKnownBytes: UInt64,
        items: [RustFileIndexItem]
    )

    enum CodingKeys: String, CodingKey {
        case decision
        case logicalClock = "logical_clock"
        case digestHex = "digest_hex"
        case text
        case mime
        case totalBytes = "total_bytes"
        case tokenHex = "token_hex"
        case itemCount = "item_count"
        case totalKnownBytes = "total_known_bytes"
        case items
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let decision = try container.decode(String.self, forKey: .decision)
        switch decision {
        case "ignore_privacy":
            self = .ignorePrivacy
        case "ignore_echo":
            self = .ignoreEcho
        case "ignore_disabled":
            self = .ignoreDisabled
        case "send_control_text":
            self = .sendControlText(
                logicalClock: try container.decode(UInt64.self, forKey: .logicalClock),
                digestHex: try container.decode(String.self, forKey: .digestHex),
                text: try container.decode(String.self, forKey: .text)
            )
        case "send_bulk_blob":
            self = .sendBulkBlob(
                logicalClock: try container.decode(UInt64.self, forKey: .logicalClock),
                digestHex: try container.decode(String.self, forKey: .digestHex),
                mime: try container.decode(String.self, forKey: .mime),
                totalBytes: try container.decode(Int.self, forKey: .totalBytes)
            )
        case "send_file_index":
            self = .sendFileIndex(
                logicalClock: try container.decode(UInt64.self, forKey: .logicalClock),
                tokenHex: try container.decode(String.self, forKey: .tokenHex),
                itemCount: try container.decode(UInt32.self, forKey: .itemCount),
                totalKnownBytes: try container.decode(UInt64.self, forKey: .totalKnownBytes),
                items: try container.decode([RustFileIndexItem].self, forKey: .items)
            )
        default:
            throw DecodingError.dataCorruptedError(
                forKey: .decision,
                in: container,
                debugDescription: "Unknown clipboard route decision: \(decision)"
            )
        }
    }
}

public enum RustClipboardIngestRemoteRequest: Equatable, Sendable, Encodable {
    case text(
        originHostId: String,
        logicalClock: UInt64,
        text: String,
        expectedChangeCount: UInt64? = nil
    )
    case blob(
        originHostId: String,
        logicalClock: UInt64,
        mime: String,
        data: Data,
        expectedChangeCount: UInt64? = nil
    )
    case fileIndex(
        originHostId: String,
        logicalClock: UInt64,
        tokenHex: String,
        itemCount: UInt32,
        totalKnownBytes: UInt64,
        items: [RustFileIndexItem],
        issuedMonoUs: Int64,
        expiresMonoUs: Int64
    )
    case clearFileIndex

    enum CodingKeys: String, CodingKey {
        case kind
        case originHostId = "origin_host_id"
        case logicalClock = "logical_clock"
        case text
        case expectedChangeCount = "expected_change_count"
        case mime
        case dataBase64 = "data_base64"
        case tokenHex = "token_hex"
        case itemCount = "item_count"
        case totalKnownBytes = "total_known_bytes"
        case items
        case issuedMonoUs = "issued_mono_us"
        case expiresMonoUs = "expires_mono_us"
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        switch self {
        case .text(let originHostId, let logicalClock, let text, let expectedChangeCount):
            try container.encode("text", forKey: .kind)
            try container.encode(originHostId, forKey: .originHostId)
            try container.encode(logicalClock, forKey: .logicalClock)
            try container.encode(text, forKey: .text)
            try container.encodeIfPresent(expectedChangeCount, forKey: .expectedChangeCount)
        case .blob(let originHostId, let logicalClock, let mime, let data, let expectedChangeCount):
            try container.encode("blob", forKey: .kind)
            try container.encode(originHostId, forKey: .originHostId)
            try container.encode(logicalClock, forKey: .logicalClock)
            try container.encode(mime, forKey: .mime)
            try container.encode(data.base64EncodedString(), forKey: .dataBase64)
            try container.encodeIfPresent(expectedChangeCount, forKey: .expectedChangeCount)
        case .fileIndex(
            let originHostId,
            let logicalClock,
            let tokenHex,
            let itemCount,
            let totalKnownBytes,
            let items,
            let issuedMonoUs,
            let expiresMonoUs
        ):
            try container.encode("file_index", forKey: .kind)
            try container.encode(originHostId, forKey: .originHostId)
            try container.encode(logicalClock, forKey: .logicalClock)
            try container.encode(tokenHex, forKey: .tokenHex)
            try container.encode(itemCount, forKey: .itemCount)
            try container.encode(totalKnownBytes, forKey: .totalKnownBytes)
            try container.encode(items, forKey: .items)
            try container.encode(issuedMonoUs, forKey: .issuedMonoUs)
            try container.encode(expiresMonoUs, forKey: .expiresMonoUs)
        case .clearFileIndex:
            try container.encode("clear_file_index", forKey: .kind)
        }
    }
}

public enum RustClipboardRemoteAction: Equatable, Sendable {
    case ignoredDisabled
    case ignoredStale
    case applyText(
        logicalClock: UInt64,
        originHostId: String,
        digestHex: String,
        text: String,
        echoTtlUs: Int64
    )
    case applyBlob(
        logicalClock: UInt64,
        originHostId: String,
        digestHex: String,
        mime: String,
        data: Data,
        totalBytes: Int,
        echoTtlUs: Int64
    )
    case armedRemoteFileIndex(payload: RustRemoteFileIndexPayload)
    case clearedRemoteFileIndex
}

public struct RustClipboardRemoteActionResponse: Equatable, Sendable, Decodable {
    public let action: RustClipboardRemoteAction
    public let triggersFileReceive: Bool
    public let echoGuardArmed: Bool

    enum CodingKeys: String, CodingKey {
        case action
        case triggersFileReceive = "triggers_file_receive"
        case echoGuardArmed = "echo_guard_armed"
        case logicalClock = "logical_clock"
        case originHostId = "origin_host_id"
        case digestHex = "digest_hex"
        case text
        case mime
        case dataBase64 = "data_base64"
        case totalBytes = "total_bytes"
        case echoTtlUs = "echo_ttl_us"
        case payload
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let actionTag = try container.decode(String.self, forKey: .action)
        self.triggersFileReceive = try container.decode(Bool.self, forKey: .triggersFileReceive)
        self.echoGuardArmed = try container.decode(Bool.self, forKey: .echoGuardArmed)

        switch actionTag {
        case "ignored_disabled":
            self.action = .ignoredDisabled
        case "ignored_stale":
            self.action = .ignoredStale
        case "apply_text":
            self.action = .applyText(
                logicalClock: try container.decode(UInt64.self, forKey: .logicalClock),
                originHostId: try container.decode(String.self, forKey: .originHostId),
                digestHex: try container.decode(String.self, forKey: .digestHex),
                text: try container.decode(String.self, forKey: .text),
                echoTtlUs: try container.decode(Int64.self, forKey: .echoTtlUs)
            )
        case "apply_blob":
            let b64 = try container.decode(String.self, forKey: .dataBase64)
            guard let decoded = Data(base64Encoded: b64) else {
                throw DecodingError.dataCorruptedError(
                    forKey: .dataBase64,
                    in: container,
                    debugDescription: "Invalid base64 payload in apply_blob"
                )
            }
            self.action = .applyBlob(
                logicalClock: try container.decode(UInt64.self, forKey: .logicalClock),
                originHostId: try container.decode(String.self, forKey: .originHostId),
                digestHex: try container.decode(String.self, forKey: .digestHex),
                mime: try container.decode(String.self, forKey: .mime),
                data: decoded,
                totalBytes: try container.decode(Int.self, forKey: .totalBytes),
                echoTtlUs: try container.decode(Int64.self, forKey: .echoTtlUs)
            )
        case "armed_remote_file_index":
            self.action = .armedRemoteFileIndex(
                payload: try container.decode(RustRemoteFileIndexPayload.self, forKey: .payload)
            )
        case "cleared_remote_file_index":
            self.action = .clearedRemoteFileIndex
        default:
            throw DecodingError.dataCorruptedError(
                forKey: .action,
                in: container,
                debugDescription: "Unknown remote clipboard action: \(actionTag)"
            )
        }
    }
}

public struct RustAuthorizedFileToken: Codable, Equatable, Sendable {
    public let tokenHex: String
    public let logicalClock: UInt64
    public let items: [RustFileIndexItem]
    public let sourcePaths: [String]
    public let issuedMonoUs: Int64
    public let expiresMonoUs: Int64

    enum CodingKeys: String, CodingKey {
        case tokenHex = "token_hex"
        case logicalClock = "logical_clock"
        case items
        case sourcePaths = "source_paths"
        case issuedMonoUs = "issued_mono_us"
        case expiresMonoUs = "expires_mono_us"
    }
}

public enum RustDragDirection: String, Codable, Equatable, Sendable {
    case macToWin = "MacToWin"
    case winToMac = "WinToMac"
    case macToMac = "MacToMac"
    case winToWin = "WinToWin"
    case outbound = "Outbound"
    case inbound = "Inbound"
}

public enum RustDragSyncSubType: String, Codable, Equatable, Sendable {
    case enter = "Enter"
    case cancel = "Cancel"
    case resumeSource = "ResumeSource"
    case commitSourceCancel = "CommitSourceCancel"
}

public struct RustDragAuthorizeOutboundRequest: Codable, Equatable, Sendable {
    public let sessionId: UInt64
    public let sourceHostId: String?
    public let targetHostId: String
    public let sourceOs: String?
    public let targetOs: String
    public let items: [RustFileIndexItem]
    public let sourcePaths: [String]

    enum CodingKeys: String, CodingKey {
        case sessionId = "session_id"
        case sourceHostId = "source_host_id"
        case targetHostId = "target_host_id"
        case sourceOs = "source_os"
        case targetOs = "target_os"
        case items
        case sourcePaths = "source_paths"
    }

    public init(
        sessionId: UInt64,
        sourceHostId: String? = nil,
        targetHostId: String,
        sourceOs: String? = nil,
        targetOs: String,
        items: [RustFileIndexItem],
        sourcePaths: [String] = []
    ) {
        self.sessionId = sessionId
        self.sourceHostId = sourceHostId
        self.targetHostId = targetHostId
        self.sourceOs = sourceOs
        self.targetOs = targetOs
        self.items = items
        self.sourcePaths = sourcePaths
    }
}

public struct RustDragAuthorizeOutboundResponse: Codable, Equatable, Sendable {
    public let sessionId: UInt64
    public let subType: RustDragSyncSubType
    public let sourceHostId: String
    public let targetHostId: String
    public let direction: RustDragDirection
    public let dragTokenHex: String?
    public let items: [RustFileIndexItem]
    public let issuedMonoUs: Int64
    public let expiresMonoUs: Int64

    enum CodingKeys: String, CodingKey {
        case sessionId = "session_id"
        case subType = "sub_type"
        case sourceHostId = "source_host_id"
        case targetHostId = "target_host_id"
        case direction
        case dragTokenHex = "drag_token_hex"
        case items
        case issuedMonoUs = "issued_mono_us"
        case expiresMonoUs = "expires_mono_us"
    }
}

public struct RustOutboundDragGrant: Codable, Equatable, Sendable {
    public let sessionId: UInt64
    public let sourceHostId: String
    public let targetHostId: String
    public let direction: RustDragDirection
    public let dragTokenHex: String
    public let items: [RustFileIndexItem]
    public let sourcePaths: [String]
    public let issuedMonoUs: Int64
    public let expiresMonoUs: Int64

    enum CodingKeys: String, CodingKey {
        case sessionId = "session_id"
        case sourceHostId = "source_host_id"
        case targetHostId = "target_host_id"
        case direction
        case dragTokenHex = "drag_token_hex"
        case items
        case sourcePaths = "source_paths"
        case issuedMonoUs = "issued_mono_us"
        case expiresMonoUs = "expires_mono_us"
    }
}

// MARK: - Thread-Safe RAII Bridge Wrapper over MiDisplayCoreFFI

/// 线程安全的 `MdCoreRuntime` Phase 2 剪贴板/跨屏拖拽/文件传输薄壳桥接。
/// 持有独立 `OpaquePointer` 并在 `deinit` 中安全执行 `md_core_shutdown` + `md_core_destroy`。
public final class RustClipboardFileBridge: @unchecked Sendable {
    public let hostId: String

    private let lock = NSLock()
    private var handle: OpaquePointer?
    private let encoder = JSONEncoder()
    private let decoder = JSONDecoder()

    public init?(
        hostId: String,
        hostName: String = Host.current().localizedName ?? "MiDisplay-Mac",
        osTag: String = "macos",
        dataDir: String? = nil,
        capabilityFlags: UInt64 = 0,
        discoveryUdpPort: UInt16 = 49527,
        controlTcpPort: UInt16 = 49528,
        bulkTcpPort: UInt16 = 49529,
        mediaUdpPort: UInt16 = 49530,
        agentAuthLevel: UInt8 = 0,
        transferEngineV3Enabled: Bool = true
    ) {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        self.hostId = canonical

        let safeHostName = hostName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            ? "MiDisplay-Mac"
            : hostName
        let safeOsTag = osTag.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            ? "macos"
            : osTag

        var outHandle: OpaquePointer? = nil
        let status: Int32 = canonical.withCString { hostIdPtr in
            safeHostName.withCString { hostNamePtr in
                safeOsTag.withCString { osTagPtr in
                    let createWithDir: (UnsafePointer<CChar>?) -> Int32 = { dataDirPtr in
                        var cfg = MdCoreConfig(
                            abi_version: UInt32(MD_CORE_ABI_VERSION),
                            host_id_utf8: hostIdPtr,
                            host_name_utf8: hostNamePtr,
                            os_tag_utf8: osTagPtr,
                            data_dir_utf8: dataDirPtr,
                            capability_flags: capabilityFlags,
                            discovery_udp_port: discoveryUdpPort,
                            control_tcp_port: controlTcpPort,
                            bulk_tcp_port: bulkTcpPort,
                            media_udp_port: mediaUdpPort,
                            agent_auth_level: agentAuthLevel,
                            _reserved: (0, 0, 0, 0, 0)
                        )
                        let cbs = MdCoreCallbacks(
                            user_data: nil,
                            on_snapshot_changed: nil,
                            on_inject_ready: nil,
                            on_log: nil,
                            apply_socket_qos: nil,
                            now_mono_us_override: nil,
                            shell_vtable: nil
                        )
                        return md_core_create(&cfg, cbs, &outHandle)
                    }
                    if let dataDir, !dataDir.isEmpty {
                        return dataDir.withCString { createWithDir($0) }
                    }
                    return createWithDir(nil)
                }
            }
        }

        guard status == Int32(MD_OK.rawValue), let validHandle = outHandle else {
            return nil
        }
        self.handle = validHandle

        if !transferEngineV3Enabled {
            let toggleStatus = md_transfer_set_v3_enabled(validHandle, 0)
            if toggleStatus != Int32(MD_OK.rawValue) {
                _ = md_core_shutdown(validHandle)
                md_core_destroy(validHandle)
                self.handle = nil
                return nil
            }
        }
    }

    deinit {
        shutdown()
    }

    public func shutdown() {
        lock.lock()
        let live = handle
        handle = nil
        lock.unlock()

        if let live {
            _ = md_core_shutdown(live)
            md_core_destroy(live)
        }
    }

    // MARK: - Grayscale Toggle & Protocol Negotiation

    @discardableResult
    public func setTransferEngineV3Enabled(_ enabled: Bool) -> Bool {
        withLiveHandle { live in
            md_transfer_set_v3_enabled(live, enabled ? 1 : 0) == Int32(MD_OK.rawValue)
        } ?? false
    }

    public func isTransferEngineV3Enabled() -> Bool {
        withLiveHandle { live in
            md_transfer_is_v3_enabled(live) != 0
        } ?? false
    }

    public func negotiateProtocol(peerCapabilityFlags: UInt64) -> NegotiatedTransferProtocol {
        withLiveHandle { live in
            let raw = md_transfer_negotiate_protocol(live, peerCapabilityFlags)
            return NegotiatedTransferProtocol(rawValue: raw) ?? .unknown
        } ?? .unknown
    }

    // MARK: - Control-Plane Intents

    @discardableResult
    public func setClipboardSyncEnabled(_ enabled: Bool) -> Bool {
        withLiveHandle { live in
            var intent = MdIntent(
                kind: UInt32(MD_INTENT_CLIPBOARD_SET_ENABLED.rawValue),
                flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
                int_arg0: enabled ? 1 : 0,
                int_arg1: 0,
                payload_ptr: nil,
                payload_len: 0
            )
            return md_core_dispatch_intent(live, &intent) == Int32(MD_OK.rawValue)
        } ?? false
    }

    @discardableResult
    public func cancelTransfer(transferId: UInt64) -> Bool {
        withLiveHandle { live in
            var intent = MdIntent(
                kind: UInt32(MD_INTENT_FILE_TRANSFER_CANCEL.rawValue),
                flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
                int_arg0: Int64(bitPattern: transferId),
                int_arg1: 0,
                payload_ptr: nil,
                payload_len: 0
            )
            return md_core_dispatch_intent(live, &intent) == Int32(MD_OK.rawValue)
        } ?? false
    }

    // MARK: - 4-Layer Loop-Free Clipboard FSM

    public func observeLocalClipboard(
        formats: [String],
        historyAllowed: Bool? = nil,
        changeCount: UInt64? = nil,
        payload: RustLocalClipboardPayload,
        nowMonoUs: Int64 = RustClipboardFileBridge.currentMonotonicUs()
    ) -> RustClipboardRouteDecision? {
        let req = RustClipboardObserveLocalRequest(
            formats: formats,
            historyAllowed: historyAllowed,
            changeCount: changeCount,
            payload: payload
        )
        guard let reqData = try? encoder.encode(req), !reqData.isEmpty else {
            return nil
        }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status: Int32 = reqData.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                return md_clipboard_observe_local_json(live, ptr, rawBuf.count, nowMonoUs, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), let jsonData = Self.copySliceData(slice) else {
                return nil
            }
            return try? decoder.decode(RustClipboardRouteDecision.self, from: jsonData)
        } ?? nil
    }

    public func ingestRemoteClipboard(
        _ request: RustClipboardIngestRemoteRequest,
        nowMonoUs: Int64 = RustClipboardFileBridge.currentMonotonicUs()
    ) -> RustClipboardRemoteActionResponse? {
        guard let reqData = try? encoder.encode(request), !reqData.isEmpty else {
            return nil
        }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status: Int32 = reqData.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                return md_clipboard_ingest_remote_json(live, ptr, rawBuf.count, nowMonoUs, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), let jsonData = Self.copySliceData(slice) else {
                return nil
            }
            return try? decoder.decode(RustClipboardRemoteActionResponse.self, from: jsonData)
        } ?? nil
    }

    @discardableResult
    public func clearRemoteFileIndex() -> Bool {
        withLiveHandle { live in
            md_clipboard_clear_remote_file_index(live) == Int32(MD_OK.rawValue)
        } ?? false
    }

    public func validateFileToken(
        _ tokenHex: String,
        nowMonoUs: Int64 = RustClipboardFileBridge.currentMonotonicUs()
    ) -> RustAuthorizedFileToken? {
        guard !tokenHex.isEmpty else { return nil }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            var tokenCopy = tokenHex
            let status: Int32 = tokenCopy.withUTF8 { buf in
                let ptr = buf.count == 0 ? nil : buf.baseAddress
                return md_clipboard_validate_file_token(live, ptr, buf.count, nowMonoUs, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), let jsonData = Self.copySliceData(slice) else {
                return nil
            }
            return try? decoder.decode(RustAuthorizedFileToken.self, from: jsonData)
        } ?? nil
    }

    // MARK: - 4-Quadrant Isolated Cross-Screen Drag Coordinator

    public func authorizeOutboundDrag(
        _ request: RustDragAuthorizeOutboundRequest,
        nowMonoUs: Int64 = RustClipboardFileBridge.currentMonotonicUs()
    ) -> RustDragAuthorizeOutboundResponse? {
        guard let reqData = try? encoder.encode(request), !reqData.isEmpty else {
            return nil
        }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status: Int32 = reqData.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                return md_drag_authorize_outbound_json(live, ptr, rawBuf.count, nowMonoUs, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), let jsonData = Self.copySliceData(slice) else {
                return nil
            }
            return try? decoder.decode(RustDragAuthorizeOutboundResponse.self, from: jsonData)
        } ?? nil
    }

    public func validateAndConsumeDragToken(
        _ tokenHex: String,
        nowMonoUs: Int64 = RustClipboardFileBridge.currentMonotonicUs()
    ) -> RustOutboundDragGrant? {
        guard !tokenHex.isEmpty else { return nil }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            var tokenCopy = tokenHex
            let status: Int32 = tokenCopy.withUTF8 { buf in
                let ptr = buf.count == 0 ? nil : buf.baseAddress
                return md_drag_validate_and_consume_token(live, ptr, buf.count, nowMonoUs, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), let jsonData = Self.copySliceData(slice) else {
                return nil
            }
            return try? decoder.decode(RustOutboundDragGrant.self, from: jsonData)
        } ?? nil
    }

    @discardableResult
    public func revokeDrag(dragId: String? = nil) -> Bool {
        withLiveHandle { live in
            guard let dragId, !dragId.isEmpty else {
                return md_drag_revoke(live, nil, 0) == Int32(MD_OK.rawValue)
            }
            var dragIdCopy = dragId
            return dragIdCopy.withUTF8 { buf in
                let ptr = buf.count == 0 ? nil : buf.baseAddress
                return md_drag_revoke(live, ptr, buf.count) == Int32(MD_OK.rawValue)
            }
        } ?? false
    }

    // MARK: - Transfer Summaries & TCP 49529 DRR Scheduler

    @discardableResult
    public func upsertTransferSummary(
        transferId: UInt64,
        itemCount: UInt32,
        transferredBytes: UInt64,
        totalBytes: UInt64
    ) -> Bool {
        withLiveHandle { live in
            md_transfer_upsert_summary(live, transferId, itemCount, transferredBytes, totalBytes)
                == Int32(MD_OK.rawValue)
        } ?? false
    }

    @discardableResult
    public func removeTransferSummary(transferId: UInt64) -> Bool {
        withLiveHandle { live in
            md_transfer_remove_summary(live, transferId) == Int32(MD_OK.rawValue)
        } ?? false
    }

    @discardableResult
    public func enqueueDrrBulk(priority: UInt8, flowId: UInt32, data: Data) -> Bool {
        withLiveHandle { live in
            let status: Int32
            if data.isEmpty {
                status = md_transfer_drr_enqueue(live, priority, flowId, nil, 0)
            } else {
                status = data.withUnsafeBytes { rawBuf in
                    let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                    return md_transfer_drr_enqueue(live, priority, flowId, ptr, rawBuf.count)
                }
            }
            return status == Int32(MD_OK.rawValue)
        } ?? false
    }

    public func dequeueDrrBulk() -> (priority: UInt8, flowId: UInt32, data: Data)? {
        withLiveHandle { live in
            var priority: UInt8 = 0
            var flowId: UInt32 = 0
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status = md_transfer_drr_dequeue(live, &priority, &flowId, &slice)
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue), slice.ptr != nil else {
                return nil
            }
            let data = Self.copySliceData(slice) ?? Data()
            return (priority: priority, flowId: flowId, data: data)
        } ?? nil
    }

    @discardableResult
    public func cancelDrrFlow(flowId: UInt32) -> Bool {
        withLiveHandle { live in
            md_transfer_drr_cancel_flow(live, flowId) == Int32(MD_OK.rawValue)
        } ?? false
    }

    // MARK: - Snapshot POD

    public func readSnapshotPod() -> MdCoreSnapshotPod? {
        withLiveHandle { live in
            var pod = MdCoreSnapshotPod()
            guard md_core_read_snapshot_pod(live, &pod) == Int32(MD_OK.rawValue) else {
                return nil
            }
            return pod
        } ?? nil
    }

    // MARK: - Static Pure Path & Monotonic Clock Helpers

    public static func sanitizeRelativePath(_ raw: String) -> String? {
        guard !raw.isEmpty else { return nil }
        var rawCopy = raw
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let status: Int32 = rawCopy.withUTF8 { buf in
            let ptr = buf.count == 0 ? nil : buf.baseAddress
            return md_path_sanitize_relative(ptr, buf.count, &slice)
        }
        defer { md_core_free_slice(slice) }
        guard status == Int32(MD_OK.rawValue), let data = copySliceData(slice) else {
            return nil
        }
        return String(data: data, encoding: .utf8)
    }

    public static func commitStagingNoOverwrite(
        stagingPath: String,
        destDir: String,
        desiredName: String
    ) -> String? {
        guard !stagingPath.isEmpty, !destDir.isEmpty, !desiredName.isEmpty else {
            return nil
        }
        var stagingCopy = stagingPath
        var destCopy = destDir
        var nameCopy = desiredName
        var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
        let status: Int32 = stagingCopy.withUTF8 { stagingBuf in
            destCopy.withUTF8 { destBuf in
                nameCopy.withUTF8 { nameBuf in
                    md_path_commit_staging_no_overwrite(
                        stagingBuf.baseAddress,
                        stagingBuf.count,
                        destBuf.baseAddress,
                        destBuf.count,
                        nameBuf.baseAddress,
                        nameBuf.count,
                        &slice
                    )
                }
            }
        }
        defer { md_core_free_slice(slice) }
        guard status == Int32(MD_OK.rawValue), let data = copySliceData(slice) else {
            return nil
        }
        return String(data: data, encoding: .utf8)
    }

    private static let cachedTimebase: (numer: UInt32, denom: UInt32) = {
        var info = mach_timebase_info_data_t()
        let rc = mach_timebase_info(&info)
        if rc == KERN_SUCCESS && info.denom > 0 {
            return (info.numer, info.denom)
        }
        return (1, 1)
    }()

    public static func currentMonotonicUs() -> Int64 {
        let ticks = mach_continuous_time()
        let tb = cachedTimebase
        let n = UInt64(tb.numer == 0 ? 1 : tb.numer)
        let d = UInt64(tb.denom == 0 ? 1 : tb.denom)
        let nanos = (ticks / d) &* n &+ ((ticks % d) &* n) / d
        let us = nanos / 1_000
        return us > UInt64(Int64.max) ? Int64.max : Int64(us)
    }

    // MARK: - Internal Helpers

    private func withLiveHandle<R>(_ body: (OpaquePointer) -> R) -> R? {
        lock.lock()
        defer { lock.unlock() }
        guard let live = handle else { return nil }
        return body(live)
    }

    private static func copySliceData(_ slice: MdByteSlice) -> Data? {
        guard let ptr = slice.ptr, slice.len > 0 else {
            return nil
        }
        return Data(bytes: ptr, count: slice.len)
    }
}
