import Foundation

// MARK: - Phase 1 macOS JSON-RPC 2.0 统一控制面分发器（Spec §3）

enum MacControlChannel: String, Codable, Equatable, Sendable {
    case control
    case agent
}

enum MacControlActor: UInt8, Codable, Equatable, Sendable {
    case human = 0
    case agent = 1
}

/// 严格对齐 Spec §3.5 的 JSON-RPC 错误码与机器可读 `error.data.code`
struct MacControlRpcError: Error, Equatable, Sendable {
    let jsonRpcCode: Int
    let machineCode: String
    let message: String
    let details: [String: AnyCodableValue]?

    init(
        jsonRpcCode: Int,
        machineCode: String,
        message: String,
        details: [String: AnyCodableValue]? = nil
    ) {
        self.jsonRpcCode = jsonRpcCode
        self.machineCode = machineCode
        self.message = message
        self.details = details
    }

    static func invalidRequest(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32600, machineCode: "INVALID_PARAMS", message: message)
    }

    static func methodNotFound(_ method: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32601, machineCode: "METHOD_NOT_FOUND", message: "Unknown method: \(method)")
    }

    static func invalidParams(_ message: String, details: [String: AnyCodableValue]? = nil) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32602, machineCode: "INVALID_PARAMS", message: message, details: details)
    }

    static func invalidConfig(_ message: String, details: [String: AnyCodableValue]? = nil) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32602, machineCode: "INVALID_CONFIG", message: message, details: details)
    }

    static func internalError(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32603, machineCode: "INTERNAL_ERROR", message: message)
    }

    static func notFound(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32002, machineCode: "NOT_FOUND", message: message)
    }

    static func cursorUnavailable() -> MacControlRpcError {
        MacControlRpcError(
            jsonRpcCode: -32002,
            machineCode: "CURSOR_UNAVAILABLE",
            message: "Cursor display is unavailable (screen locked or cursor outside active displays)"
        )
    }

    static func selectorEmpty(_ selector: String) -> MacControlRpcError {
        MacControlRpcError(
            jsonRpcCode: -32002,
            machineCode: "SELECTOR_EMPTY",
            message: "Selector \(selector) resolved to no display"
        )
    }

    static func ambiguousTarget(
        selector: String,
        candidates: [MacCanonicalDisplaySummary]
    ) -> MacControlRpcError {
        let list: [AnyCodableValue] = candidates.map { item in
            .object([
                "id": .string(item.id),
                "name": .string(item.name),
                "channel": .string(item.channel),
            ])
        }
        return MacControlRpcError(
            jsonRpcCode: -32002,
            machineCode: "AMBIGUOUS_TARGET",
            message: "Selector '\(selector)' matched \(candidates.count) displays",
            details: ["candidates": .array(list)]
        )
    }

    static func permissionDenied(_ message: String, code: String = "PERMISSION_DENIED") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32003, machineCode: code, message: message)
    }

    static func hardwareFailed(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32004, machineCode: "HARDWARE_FAILED", message: message)
    }

    static func conflict(_ message: String, code: String = "CONFLICT") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32005, machineCode: code, message: message)
    }

    static func guiNotConnected(_ message: String = "MiDisplayUI is not connected") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32006, machineCode: "GUI_NOT_CONNECTED", message: message)
    }

    static func unsupportedPlatform(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32007, machineCode: "UNSUPPORTED_PLATFORM", message: message)
    }

    static func cancelled(_ message: String = "Operation cancelled") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32008, machineCode: "CANCELLED", message: message)
    }
}

// MARK: - 轻量级 Sendable 动态 JSON 值模型（兼容 macOS 13 纯 swiftc）

enum AnyCodableValue: Equatable, Sendable, Codable {
    case null
    case bool(Bool)
    case int(Int64)
    case double(Double)
    case string(String)
    case array([AnyCodableValue])
    case object([String: AnyCodableValue])

    init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        if container.decodeNil() {
            self = .null
        } else if let b = try? container.decode(Bool.self) {
            self = .bool(b)
        } else if let i = try? container.decode(Int64.self) {
            self = .int(i)
        } else if let d = try? container.decode(Double.self) {
            self = .double(d)
        } else if let s = try? container.decode(String.self) {
            self = .string(s)
        } else if let a = try? container.decode([AnyCodableValue].self) {
            self = .array(a)
        } else if let o = try? container.decode([String: AnyCodableValue].self) {
            self = .object(o)
        } else {
            throw DecodingError.dataCorruptedError(in: container, debugDescription: "Unsupported JSON value")
        }
    }

    func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        switch self {
        case .null: try container.encodeNil()
        case .bool(let b): try container.encode(b)
        case .int(let i): try container.encode(i)
        case .double(let d): try container.encode(d)
        case .string(let s): try container.encode(s)
        case .array(let a): try container.encode(a)
        case .object(let o): try container.encode(o)
        }
    }

    var stringValue: String? {
        if case .string(let s) = self { return s }
        return nil
    }

    var boolValue: Bool? {
        if case .bool(let b) = self { return b }
        return nil
    }

    var intValue: Int? {
        switch self {
        case .int(let i): return Int(exactly: i)
        case .double(let d) where d.isFinite && d.rounded() == d: return Int(exactly: d)
        default: return nil
        }
    }

    var doubleValue: Double? {
        switch self {
        case .double(let d): return d
        case .int(let i): return Double(i)
        default: return nil
        }
    }

    var objectValue: [String: AnyCodableValue]? {
        if case .object(let o) = self { return o }
        return nil
    }

    var arrayValue: [AnyCodableValue]? {
        if case .array(let a) = self { return a }
        return nil
    }

    var foundationValue: Any {
        switch self {
        case .null: return NSNull()
        case .bool(let b): return b
        case .int(let i): return Int(i)
        case .double(let d): return d
        case .string(let s): return s
        case .array(let a): return a.map(\.foundationValue)
        case .object(let o): return o.mapValues(\.foundationValue)
        }
    }

    static func fromEncodable<T: Encodable>(_ value: T) throws -> AnyCodableValue {
        let data = try JSONEncoder().encode(value)
        return try JSONDecoder().decode(AnyCodableValue.self, from: data)
    }
}

// MARK: - 规范稳定 ID 构造与显示器快照模型（Spec §3.1）

enum MacStableIds {
    static func displayId(displayUUID: String?, stableSettingsKey: String) -> String {
        if let uuid = displayUUID?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased(), !uuid.isEmpty {
            return "disp:uuid:\(uuid)"
        }
        return "disp:edid:\(stableSettingsKey)"
    }

    static func smartMonitorId(_ uuid: UUID) -> String {
        "smart:\(uuid.uuidString)"
    }

    static func hostId(_ raw: String) -> String {
        let clean = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if clean.hasPrefix("host:") { return clean }
        return "host:\(clean)"
    }
}

struct MacCanonicalDisplayPort: Codable, Equatable, Sendable {
    let code: Int
    let opcode: Int
    let label: String
    let host: String
}

struct MacCanonicalDisplaySummary: Codable, Equatable, Sendable {
    let id: String
    let smartId: String?
    let legacyToken: String
    let name: String
    let alias: String?
    let isBuiltin: Bool
    let isPhysical: Bool
    let isSmart: Bool
    let isOnline: Bool
    let isActive: Bool
    let isMain: Bool
    let isOff: Bool
    let canTurnOff: Bool
    let width: Int
    let height: Int
    let refreshRateHz: Int
    let rotationDegrees: Int
    let canRotate: Bool
    let channel: String
    let brightness: Int?
    let contrast: Int?
    let activeInputCode: Int?
    let supportsInputSwitch: Bool
    let ports: [MacCanonicalDisplayPort]

    enum CodingKeys: String, CodingKey {
        case id
        case smartId = "smart_id"
        case legacyToken = "legacy_token"
        case name
        case alias
        case isBuiltin = "is_builtin"
        case isPhysical = "is_physical"
        case isSmart = "is_smart"
        case isOnline = "is_online"
        case isActive = "is_active"
        case isMain = "is_main"
        case isOff = "is_off"
        case canTurnOff = "can_turn_off"
        case width
        case height
        case refreshRateHz = "refresh_rate_hz"
        case rotationDegrees = "rotation_degrees"
        case canRotate = "can_rotate"
        case channel
        case brightness
        case contrast
        case activeInputCode = "active_input_code"
        case supportsInputSwitch = "supports_input_switch"
        case ports
    }
}

struct MacDaemonStatusPayload: Codable, Equatable, Sendable {
    let pid: Int32
    let version: String
    let commit: String
    let uptimeSeconds: Int64
    let mode: String
    let uiConnected: Bool
    let configPath: String
    let ipcPath: String
    let memoryRssBytes: UInt64
    let rustCoreAbi: String

    enum CodingKeys: String, CodingKey {
        case pid
        case version
        case commit
        case uptimeSeconds = "uptime_s"
        case mode
        case uiConnected = "ui_connected"
        case configPath = "config_path"
        case ipcPath = "ipc_path"
        case memoryRssBytes = "memory_rss_bytes"
        case rustCoreAbi = "rust_core"
    }
}

struct MacPermissionsPayload: Codable, Equatable, Sendable {
    let accessibility: Bool
    let mediaKeyTapActive: Bool
    let bluetooth: String
    let localNetwork: String
    let launchAtLogin: Bool
    let launchAtLoginRequiresApproval: Bool

    enum CodingKeys: String, CodingKey {
        case accessibility
        case mediaKeyTapActive = "media_key_tap_active"
        case bluetooth
        case localNetwork = "local_network"
        case launchAtLogin = "launch_at_login"
        case launchAtLoginRequiresApproval = "launch_at_login_requires_approval"
    }
}

struct MacControlEventEnvelope: Codable, Equatable, Sendable {
    let seq: UInt64
    let tsUtcMs: Int64
    let topic: String
    let kind: String
    let structural: Bool
    let payload: AnyCodableValue

    enum CodingKeys: String, CodingKey {
        case seq
        case tsUtcMs = "ts_utc_ms"
        case topic
        case kind
        case structural
        case payload
    }
}

// MARK: - 服务端统一选择器解析器（Spec §3.1 严格 5 级优先级）

enum MacDisplaySelectorResolver {
    static func resolve(
        selector: String,
        displays: [MacCanonicalDisplaySummary],
        cursorDisplayId: String?,
        selectedDisplayId: String?,
        allowBatch: Bool
    ) -> Result<[MacCanonicalDisplaySummary], MacControlRpcError> {
        let trimmed = selector.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else {
            return .failure(.invalidParams("Target selector must not be empty"))
        }

        // Step 1: 上下文快捷选择器（以 @ 开头）
        if trimmed.hasPrefix("@") {
            switch trimmed.lowercased() {
            case "@cursor":
                guard let cursorDisplayId, !cursorDisplayId.isEmpty,
                      let hit = displays.first(where: { $0.id == cursorDisplayId || $0.smartId == cursorDisplayId }) else {
                    return .failure(.cursorUnavailable())
                }
                return .success([hit])
            case "@selected":
                guard let selectedDisplayId, !selectedDisplayId.isEmpty,
                      let hit = displays.first(where: {
                          $0.id == selectedDisplayId
                              || $0.smartId == selectedDisplayId
                              || stripCanonicalPrefix($0.id).caseInsensitiveCompare(selectedDisplayId) == .orderedSame
                              || ($0.smartId.map { stripCanonicalPrefix($0).caseInsensitiveCompare(selectedDisplayId) == .orderedSame } ?? false)
                      }) else {
                    return .failure(.selectorEmpty("@selected"))
                }
                return .success([hit])
            case "@builtin":
                guard let hit = displays.first(where: \.isBuiltin) else {
                    return .failure(.notFound("No built-in display found"))
                }
                return .success([hit])
            case "@all":
                guard allowBatch else {
                    return .failure(.invalidParams("Selector '@all' is not allowed for this method"))
                }
                guard !displays.isEmpty else {
                    return .failure(.notFound("No displays available"))
                }
                return .success(displays)
            default:
                return .failure(.invalidParams("Unknown context selector: \(trimmed)"))
            }
        }

        // Step 2: 精确规范 ID 匹配（完整 ID 或去掉前缀后的规范值）
        let exactIdMatches = displays.filter { item in
            matchesExactId(candidate: item.id, query: trimmed)
                || (item.smartId.map { matchesExactId(candidate: $0, query: trimmed) } ?? false)
                || item.legacyToken.caseInsensitiveCompare(trimmed) == .orderedSame
        }
        if exactIdMatches.count == 1 {
            return .success(exactIdMatches)
        }
        if exactIdMatches.count > 1 {
            return .failure(.ambiguousTarget(selector: trimmed, candidates: exactIdMatches))
        }

        // Step 3: 唯一别名 / 系统名称精确匹配（大小写不敏感）
        let exactNameMatches = displays.filter { item in
            if let alias = item.alias, !alias.isEmpty,
               alias.caseInsensitiveCompare(trimmed) == .orderedSame {
                return true
            }
            return item.name.caseInsensitiveCompare(trimmed) == .orderedSame
        }
        if exactNameMatches.count == 1 {
            return .success(exactNameMatches)
        }
        if exactNameMatches.count > 1 {
            return .failure(.ambiguousTarget(selector: trimmed, candidates: exactNameMatches))
        }

        // Step 4: 唯一规范 ID 短前缀匹配（长度 >= 4）
        if trimmed.count >= 4 {
            let lowerQuery = trimmed.lowercased()
            let prefixMatches = displays.filter { item in
                matchesPrefix(candidate: item.id, lowerQuery: lowerQuery)
                    || (item.smartId.map { matchesPrefix(candidate: $0, lowerQuery: lowerQuery) } ?? false)
            }
            if prefixMatches.count == 1 {
                return .success(prefixMatches)
            }
            if prefixMatches.count > 1 {
                return .failure(.ambiguousTarget(selector: trimmed, candidates: prefixMatches))
            }
        }

        return .failure(.notFound("Display target '\(trimmed)' not found"))
    }

    static func stripCanonicalPrefix(_ id: String) -> String {
        for prefix in ["disp:uuid:", "disp:edid:", "disp:", "smart:", "host:", "topo:grp:", "topo:ep:"] {
            if id.lowercased().hasPrefix(prefix) {
                return String(id.dropFirst(prefix.count))
            }
        }
        return id
    }

    private static func matchesExactId(candidate: String, query: String) -> Bool {
        if candidate.caseInsensitiveCompare(query) == .orderedSame { return true }
        let stripped = stripCanonicalPrefix(candidate)
        if stripped.caseInsensitiveCompare(query) == .orderedSame { return true }
        if stripCanonicalPrefix(query).caseInsensitiveCompare(stripped) == .orderedSame
            && query.contains(":") {
            return true
        }
        return false
    }

    private static func matchesPrefix(candidate: String, lowerQuery: String) -> Bool {
        if candidate.lowercased().hasPrefix(lowerQuery) { return true }
        let stripped = stripCanonicalPrefix(candidate).lowercased()
        return stripped.hasPrefix(lowerQuery)
    }
}

// MARK: - 后端执行协议（供 live AppState 与单元测试分别实现）

@MainActor
protocol MacControlBackend: AnyObject {
    var hostId: String { get }
    var engineVersion: String { get }
    var engineCommit: String { get }

    func daemonStatus() -> MacDaemonStatusPayload
    func requestDaemonStop(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func requestDaemonRestart(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func daemonPermissions(refresh: Bool) -> MacPermissionsPayload
    func openPermissionSettings(kind: String) -> Result<AnyCodableValue, MacControlRpcError>

    // Config
    func configGet(key: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func configSet(entries: [String: AnyCodableValue], dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func configUnset(keys: [String]) -> Result<AnyCodableValue, MacControlRpcError>
    func configValidate(tomlText: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func configReload() -> Result<AnyCodableValue, MacControlRpcError>
    func configExport(format: String) -> Result<AnyCodableValue, MacControlRpcError>
    func configMigrate(checkOnly: Bool, force: Bool) -> Result<AnyCodableValue, MacControlRpcError>

    // Display query & selection
    func listDisplays() -> [MacCanonicalDisplaySummary]
    func cursorDisplayId() -> String?
    func selectedDisplayId() -> String?

    // Display control
    func refreshDisplays(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func selectDisplay(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayBrightness(targetId: String, value: Int) -> Result<Int, MacControlRpcError>
    func setDisplayPower(targetId: String, on: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func wakeAllDisplays() -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayInput(targetId: String, input: String, sync: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayPicture(targetId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayDimming(targetId: String, level: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayContrast(targetId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayRotation(targetId: String, degrees: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayMode(targetId: String, modeId: UInt32?, width: Int?, height: Int?, hidpi: Bool?) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayRefreshRate(targetId: String, hz: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func identifyDisplay(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func renameDisplay(targetId: String, name: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayPortHost(targetId: String, port: String, host: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayBackend(targetId: String, backend: String) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayInches(targetId: String, inches: Double?) -> Result<AnyCodableValue, MacControlRpcError>
    func probeDisplayDdc(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func swapDisplayBindings(targetAId: String, targetBId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func rebuildDisplayTopology(targetId: String?, proxyViaPeer: Bool) -> Result<AnyCodableValue, MacControlRpcError>
}

// MARK: - JSON-RPC 2.0 请求分发器与事件总线

@MainActor
final class MacControlRpcDispatcher {
    static let protocolVersion: Int = 1
    static let maxFrameBytes: Int = 4 * 1024 * 1024
    static let validEventTopics: Set<String> = [
        "all", "display", "layout", "peer", "kvm", "clipboard",
        "transfer", "audio", "config", "daemon", "ui", "update", "agent",
    ]

    private let backend: MacControlBackend
    private var nextEventSeq: UInt64 = 1
    private var subscriptionsByClient: [String: Set<String>] = [:]
    var onEventNotification: ((String, Data) -> Void)?
    /// 供 Step B 接驳 `md_control_broadcast_event(topic, kind, structural, payloadJson)` 的结构化事件汇。
    var onStructuredEvent: ((String, String, Bool, Data) -> Void)?

    private let encoder: JSONEncoder = {
        let e = JSONEncoder()
        e.outputFormatting = [.sortedKeys]
        return e
    }()

    init(backend: MacControlBackend) {
        self.backend = backend
    }

    func activeTopics(forClient subscriberId: String) -> Set<String> {
        subscriptionsByClient[subscriberId] ?? []
    }

    func removeSubscriber(_ subscriberId: String) {
        subscriptionsByClient.removeValue(forKey: subscriberId)
    }

    /// 推送服务端 JSON-RPC 2.0 Notification 给所有匹配 topic 的已订阅客户端，并返回本次生成的事件信封。
    @discardableResult
    func emitEvent(
        topic: String,
        kind: String,
        structural: Bool,
        payload: AnyCodableValue
    ) -> MacControlEventEnvelope {
        let seq = nextEventSeq
        nextEventSeq &+= 1
        let nowMs = Int64((Date().timeIntervalSince1970 * 1000.0).rounded())
        let envelope = MacControlEventEnvelope(
            seq: seq,
            tsUtcMs: nowMs,
            topic: topic,
            kind: kind,
            structural: structural,
            payload: payload
        )
        if let payloadData = try? encoder.encode(payload) {
            onStructuredEvent?(topic, kind, structural, payloadData)
        }
        let notification: [String: AnyCodableValue] = [
            "jsonrpc": .string("2.0"),
            "method": .string("event"),
            "params": (try? AnyCodableValue.fromEncodable(envelope)) ?? .object([:]),
        ]
        if let data = try? encoder.encode(notification) {
            for (clientId, topics) in subscriptionsByClient where topics.contains("all") || topics.contains(topic) {
                onEventNotification?(clientId, data)
            }
        }
        return envelope
    }

    /// 处理一条完整 UTF-8 JSON-RPC 2.0 请求，返回单行 JSON 响应字节（不含尾随 `\n`）。
    func dispatch(
        jsonData: Data,
        channel: MacControlChannel = .control,
        effectiveActor: MacControlActor? = nil,
        subscriberId: String = "default"
    ) -> Data {
        if jsonData.count > Self.maxFrameBytes {
            return encodeErrorResponse(
                id: .null,
                error: .invalidRequest("Frame exceeds 4 MiB limit (\(jsonData.count) bytes)")
            )
        }

        guard let root = try? JSONDecoder().decode([String: AnyCodableValue].self, from: jsonData) else {
            return encodeErrorResponse(id: .null, error: .invalidRequest("Malformed JSON-RPC request"))
        }

        let requestId = root["id"] ?? .null
        guard root["jsonrpc"]?.stringValue == "2.0" else {
            return encodeErrorResponse(id: requestId, error: .invalidRequest("Missing or unsupported jsonrpc version"))
        }
        guard let method = root["method"]?.stringValue, !method.isEmpty else {
            return encodeErrorResponse(id: requestId, error: .invalidRequest("Missing RPC method"))
        }

        let params: [String: AnyCodableValue]
        if let rawParams = root["params"] {
            if case .null = rawParams {
                params = [:]
            } else if let obj = rawParams.objectValue {
                params = obj
            } else {
                return encodeErrorResponse(id: requestId, error: .invalidParams("RPC params must be a JSON object"))
            }
        } else {
            params = [:]
        }

        let resolvedActor: MacControlActor = (channel == .agent) ? .agent : (effectiveActor ?? .human)
        let outcome = execute(
            method: method,
            params: params,
            channel: channel,
            effectiveActor: resolvedActor,
            subscriberId: subscriberId
        )
        switch outcome {
        case .success(let result):
            return encodeSuccessResponse(id: requestId, result: result)
        case .failure(let error):
            return encodeErrorResponse(id: requestId, error: error)
        }
    }

    /// 供 Rust `MdControlRpcDispatchFn` 回调直接调用：接收已拆封的 `method` 与 `params` JSON，
    /// 返回 `.result(Data)`（`rc = 0`）或 `.rpcError(Data)`（`rc = 1`，完整 `RpcError` JSON）。
    func dispatchMethod(
        method: String,
        paramsData: Data,
        channel: MacControlChannel = .control,
        effectiveActor: MacControlActor? = nil,
        subscriberId: String = "ipc"
    ) -> MacControlRpcCallResult {
        if paramsData.count > Self.maxFrameBytes {
            return .rpcError(encodeErrorObject(.invalidRequest("Params exceed 4 MiB limit")))
        }
        let params: [String: AnyCodableValue]
        if paramsData.isEmpty {
            params = [:]
        } else if let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: paramsData) {
            switch decoded {
            case .null:
                params = [:]
            case .object(let obj):
                params = obj
            default:
                return .rpcError(encodeErrorObject(.invalidParams("RPC params must be a JSON object")))
            }
        } else {
            return .rpcError(encodeErrorObject(.invalidParams("Malformed JSON params")))
        }

        let resolvedActor: MacControlActor = (channel == .agent) ? .agent : (effectiveActor ?? .human)
        switch execute(
            method: method,
            params: params,
            channel: channel,
            effectiveActor: resolvedActor,
            subscriberId: subscriberId
        ) {
        case .success(let result):
            let bytes = (try? encoder.encode(result)) ?? Data("null".utf8)
            return .result(bytes)
        case .failure(let error):
            return .rpcError(encodeErrorObject(error))
        }
    }

    // MARK: - AgentGate 零信任守卫（Spec §§3.2, 4.2）

    private static func isReadOnlyMethod(_ method: String, params: [String: AnyCodableValue]) -> Bool {
        switch method {
        case "rpc.hello",
             "daemon.status",
             "daemon.permissions",
             "display.list",
             "display.get",
             "state.snapshot",
             "config.get",
             "config.validate",
             "config.export",
             "events.subscribe",
             "events.unsubscribe":
            return true
        case "config.migrate":
            return params["check_only"]?.boolValue == true
        default:
            return false
        }
    }

    // MARK: - 领域路由

    private func execute(
        method: String,
        params: [String: AnyCodableValue],
        channel: MacControlChannel,
        effectiveActor: MacControlActor,
        subscriberId: String
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let enforcedActor: MacControlActor = (channel == .agent || effectiveActor == .agent) ? .agent : .human
        if enforcedActor == .agent && !Self.isReadOnlyMethod(method, params: params) {
            return .failure(.permissionDenied(
                "Method '\(method)' is denied for AI Agent without an active AgentGate authorization lease",
                code: "AGENT_GATE_DENIED"
            ))
        }

        switch method {
        case "rpc.hello":
            return handleRpcHello(params: params, channel: channel)

        // Daemon
        case "daemon.status":
            return encodeAsValue(backend.daemonStatus())
        case "daemon.stop":
            let graceful = params["graceful"]?.boolValue ?? true
            let restore = params["restore_displays"]?.boolValue ?? true
            let res = backend.requestDaemonStop(graceful: graceful, restoreDisplays: restore)
            if case .success = res {
                emitEvent(topic: "daemon", kind: "daemon.stopping", structural: false, payload: .object([
                    "graceful": .bool(graceful),
                    "restore_displays": .bool(restore),
                ]))
            }
            return res
        case "daemon.restart":
            let graceful = params["graceful"]?.boolValue ?? true
            let restore = params["restore_displays"]?.boolValue ?? true
            return backend.requestDaemonRestart(graceful: graceful, restoreDisplays: restore)
        case "daemon.permissions":
            let refresh = params["refresh"]?.boolValue ?? false
            return encodeAsValue(backend.daemonPermissions(refresh: refresh))
        case "daemon.open_permission_settings":
            guard let kind = params["kind"]?.stringValue, !kind.isEmpty else {
                return .failure(.invalidParams("Missing required parameter 'kind'"))
            }
            return backend.openPermissionSettings(kind: kind)

        // Config
        case "config.get":
            return backend.configGet(key: params["key"]?.stringValue)
        case "config.set":
            guard let entries = params["entries"]?.objectValue, !entries.isEmpty else {
                return .failure(.invalidParams("Parameter 'entries' must be a non-empty object"))
            }
            let dryRun = params["dry_run"]?.boolValue ?? false
            let res = backend.configSet(entries: entries, dryRun: dryRun)
            if case .success = res, !dryRun {
                emitEvent(topic: "config", kind: "config.changed", structural: false, payload: .object([
                    "keys": .array(entries.keys.sorted().map { .string($0) }),
                ]))
            }
            return res
        case "config.unset":
            guard let rawKeys = params["keys"]?.arrayValue else {
                return .failure(.invalidParams("Parameter 'keys' must be an array of strings"))
            }
            let keys = rawKeys.compactMap(\.stringValue).filter { !$0.isEmpty }
            guard !keys.isEmpty else {
                return .failure(.invalidParams("Parameter 'keys' must contain at least one key"))
            }
            let res = backend.configUnset(keys: keys)
            if case .success = res {
                emitEvent(topic: "config", kind: "config.changed", structural: false, payload: .object([
                    "unset_keys": .array(keys.map { .string($0) }),
                ]))
            }
            return res
        case "config.validate":
            return backend.configValidate(tomlText: params["toml_text"]?.stringValue)
        case "config.reload":
            let res = backend.configReload()
            if case .success = res {
                emitEvent(topic: "config", kind: "config.reloaded", structural: false, payload: .object([
                    "source": .string("rpc"),
                ]))
            }
            return res
        case "config.export":
            let format = params["format"]?.stringValue ?? "json"
            guard format == "json" || format == "toml" else {
                return .failure(.invalidParams("Unsupported config export format: \(format)"))
            }
            return backend.configExport(format: format)
        case "config.migrate":
            let checkOnly = params["check_only"]?.boolValue ?? false
            let force = params["force"]?.boolValue ?? false
            return backend.configMigrate(checkOnly: checkOnly, force: force)

        // State & Events
        case "state.snapshot":
            return handleStateSnapshot(params: params)
        case "events.subscribe":
            return handleEventsSubscribe(params: params, subscriberId: subscriberId)
        case "events.unsubscribe":
            return handleEventsUnsubscribe(params: params, subscriberId: subscriberId)

        // Displays
        case "display.list":
            let displays = backend.listDisplays()
            return encodeAsValue(displays).map { .object(["displays": $0]) }
        case "display.get":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Missing required parameter 'target'"))
            }
            return resolveSingle(target).flatMap { encodeAsValue($0) }
        case "display.refresh":
            if let target = params["target"]?.stringValue {
                return resolveTargets(target, allowBatch: true).flatMap { resolved in
                    if target.lowercased() == "@all" {
                        return backend.refreshDisplays(targetId: nil)
                    }
                    return backend.refreshDisplays(targetId: resolved[0].id)
                }
            }
            return backend.refreshDisplays(targetId: nil)
        case "display.select":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Missing required parameter 'target'"))
            }
            return resolveSingle(target).flatMap { backend.selectDisplay(targetId: $0.id) }
        case "display.set_brightness":
            return handleDisplaySetBrightness(params: params)
        case "display.set_power":
            return handleDisplaySetPower(params: params)
        case "display.wake_all":
            let res = backend.wakeAllDisplays()
            if case .success = res {
                emitEvent(topic: "display", kind: "display.wake_all", structural: false, payload: .object([:]))
            }
            return res
        case "display.set_input":
            return handleDisplaySetInput(params: params)
        case "display.set_picture":
            guard let target = params["target"]?.stringValue,
                  let mode = params["mode"]?.stringValue else {
                return .failure(.invalidParams("Parameters 'target' and 'mode' are required"))
            }
            guard ["standard", "game", "movie"].contains(mode.lowercased()) else {
                return .failure(.invalidParams("Invalid picture mode '\(mode)' (expected standard|game|movie)"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayPicture(targetId: $0.id, mode: mode.lowercased()) }
        case "display.set_dimming":
            guard let target = params["target"]?.stringValue,
                  let level = params["level"]?.stringValue else {
                return .failure(.invalidParams("Parameters 'target' and 'level' are required"))
            }
            guard ["off", "low", "medium", "high"].contains(level.lowercased()) else {
                return .failure(.invalidParams("Invalid dimming level '\(level)' (expected off|low|medium|high)"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayDimming(targetId: $0.id, level: level.lowercased()) }
        case "display.set_contrast":
            guard let target = params["target"]?.stringValue,
                  let value = params["value"]?.intValue, (0...100).contains(value) else {
                return .failure(.invalidParams("Parameters 'target' and 'value' (0..100) are required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayContrast(targetId: $0.id, value: value) }
        case "display.set_rotation":
            guard let target = params["target"]?.stringValue,
                  let degrees = params["degrees"]?.intValue,
                  [0, 90, 180, 270].contains(degrees) else {
                return .failure(.invalidParams("Parameters 'target' and 'degrees' (0|90|180|270) are required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayRotation(targetId: $0.id, degrees: degrees) }
        case "display.set_mode":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            let modeId = params["mode_id"]?.intValue.flatMap { UInt32(exactly: $0) }
            let width = params["width"]?.intValue
            let height = params["height"]?.intValue
            let hidpi = params["hidpi"]?.boolValue
            guard modeId != nil || (width != nil && height != nil) else {
                return .failure(.invalidParams("Provide either 'mode_id' or both 'width' and 'height'"))
            }
            return resolveSingle(target).flatMap {
                backend.setDisplayMode(targetId: $0.id, modeId: modeId, width: width, height: height, hidpi: hidpi)
            }
        case "display.set_refresh_rate":
            guard let target = params["target"]?.stringValue,
                  let hz = params["hz"]?.intValue, hz > 0 else {
                return .failure(.invalidParams("Parameters 'target' and positive 'hz' are required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayRefreshRate(targetId: $0.id, hz: hz) }
        case "display.identify":
            if let target = params["target"]?.stringValue {
                return resolveSingle(target).flatMap { backend.identifyDisplay(targetId: $0.id) }
            }
            return backend.identifyDisplay(targetId: nil)
        case "display.rename":
            guard let target = params["target"]?.stringValue,
                  let rawName = params["name"]?.stringValue else {
                return .failure(.invalidParams("Parameters 'target' and 'name' are required"))
            }
            let trimmedName = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmedName.isEmpty, trimmedName.count <= 16 else {
                return .failure(.invalidParams("Display name must be 1..16 characters"))
            }
            return resolveSingle(target).flatMap { disp in
                let res = backend.renameDisplay(targetId: disp.id, name: trimmedName)
                if case .success = res {
                    emitEvent(topic: "display", kind: "display.renamed", structural: false, payload: .object([
                        "display_id": .string(disp.id),
                        "name": .string(trimmedName),
                    ]))
                }
                return res
            }
        case "display.set_port_host":
            guard let target = params["target"]?.stringValue,
                  let host = params["host"]?.stringValue?.lowercased(),
                  ["mac", "win", "auto"].contains(host) else {
                return .failure(.invalidParams("Parameters 'target', 'port', and 'host' (mac|win|auto) are required"))
            }
            let port: String
            if let s = params["port"]?.stringValue, !s.isEmpty {
                port = s
            } else if let i = params["port"]?.intValue {
                port = String(i)
            } else {
                return .failure(.invalidParams("Parameter 'port' is required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayPortHost(targetId: $0.id, port: port, host: host) }
        case "display.set_backend":
            guard let target = params["target"]?.stringValue,
                  let mode = params["backend"]?.stringValue?.lowercased(),
                  ["auto", "gamma", "alpha"].contains(mode) else {
                return .failure(.invalidParams("Parameters 'target' and 'backend' (auto|gamma|alpha) are required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayBackend(targetId: $0.id, backend: mode) }
        case "display.set_inches":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            let inches: Double?
            if let raw = params["inches"] {
                if case .null = raw {
                    inches = nil
                } else if let val = raw.doubleValue, val.isFinite, (5.0...200.0).contains(val) {
                    inches = val
                } else {
                    return .failure(.invalidParams("Parameter 'inches' must be null or within 5.0..200.0"))
                }
            } else {
                inches = nil
            }
            return resolveSingle(target).flatMap { backend.setDisplayInches(targetId: $0.id, inches: inches) }
        case "display.probe_ddc":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.probeDisplayDdc(targetId: $0.id) }
        case "display.swap_binding":
            guard let targetA = params["target_a"]?.stringValue,
                  let targetB = params["target_b"]?.stringValue else {
                return .failure(.invalidParams("Parameters 'target_a' and 'target_b' are required"))
            }
            return resolveSingle(targetA).flatMap { dispA in
                resolveSingle(targetB).flatMap { dispB in
                    guard dispA.id != dispB.id else {
                        return .failure(.invalidParams("Parameters 'target_a' and 'target_b' must refer to different displays"))
                    }
                    let res = backend.swapDisplayBindings(targetAId: dispA.id, targetBId: dispB.id)
                    if case .success = res {
                        emitEvent(topic: "display", kind: "display.binding_swapped", structural: true, payload: .object([
                            "target_a": .string(dispA.id),
                            "target_b": .string(dispB.id),
                        ]))
                    }
                    return res
                }
            }
        case "display.rebuild_topology":
            let proxyViaPeer = params["proxy_via_peer"]?.boolValue ?? false
            if let rawTarget = params["target"], rawTarget != .null {
                guard let targetStr = rawTarget.stringValue, !targetStr.isEmpty else {
                    return .failure(.invalidParams("Parameter 'target' must be a non-empty string or null"))
                }
                return resolveSingle(targetStr).flatMap { disp in
                    let res = backend.rebuildDisplayTopology(targetId: disp.id, proxyViaPeer: proxyViaPeer)
                    if case .success = res {
                        emitEvent(topic: "display", kind: "display.topology_rebuilt", structural: true, payload: .object([
                            "target": .string(disp.id),
                            "proxy_via_peer": .bool(proxyViaPeer),
                        ]))
                    }
                    return res
                }
            }
            let res = backend.rebuildDisplayTopology(targetId: nil, proxyViaPeer: proxyViaPeer)
            if case .success = res {
                emitEvent(topic: "display", kind: "display.topology_rebuilt", structural: true, payload: .object([
                    "proxy_via_peer": .bool(proxyViaPeer),
                ]))
            }
            return res
        default:
            return .failure(.methodNotFound(method))
        }
    }

    // MARK: - 细分方法实现

    private func handleRpcHello(
        params: [String: AnyCodableValue],
        channel: MacControlChannel
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        if let requestedVersion = params["protocol_version"]?.intValue,
           requestedVersion != Self.protocolVersion {
            return .failure(.invalidParams("Unsupported protocol_version \(requestedVersion); expected \(Self.protocolVersion)"))
        }
        return .success(.object([
            "protocol_version": .int(Int64(Self.protocolVersion)),
            "engine_version": .string(backend.engineVersion),
            "commit": .string(backend.engineCommit),
            "host_id": .string(MacStableIds.hostId(backend.hostId)),
            "platform": .string("macos"),
            "channel": .string(channel.rawValue),
            "capabilities": .array([
                .string("daemon"),
                .string("config"),
                .string("display"),
                .string("state"),
                .string("events"),
            ]),
        ]))
    }

    private func handleStateSnapshot(
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let requestedDomains: Set<String>?
        if let raw = params["domains"]?.arrayValue {
            requestedDomains = Set(raw.compactMap(\.stringValue).map { $0.lowercased() })
        } else {
            requestedDomains = nil
        }
        func want(_ domain: String) -> Bool {
            requestedDomains == nil || requestedDomains!.contains(domain)
        }

        var root: [String: AnyCodableValue] = [
            "protocol_version": .int(Int64(Self.protocolVersion)),
            "host_id": .string(MacStableIds.hostId(backend.hostId)),
        ]
        if want("daemon") {
            if case .success(let val) = encodeAsValue(backend.daemonStatus()) {
                root["daemon"] = val
            }
        }
        if want("permissions") {
            if case .success(let val) = encodeAsValue(backend.daemonPermissions(refresh: false)) {
                root["permissions"] = val
            }
        }
        if want("displays") {
            if case .success(let val) = encodeAsValue(backend.listDisplays()) {
                root["displays"] = val
            }
            if let sel = backend.selectedDisplayId() {
                root["selected_display_id"] = .string(sel)
            }
        }
        if want("config") {
            if case .success(let val) = backend.configGet(key: nil) {
                root["config"] = val
            }
        }
        return .success(.object(root))
    }

    private func handleEventsSubscribe(
        params: [String: AnyCodableValue],
        subscriberId: String
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawTopics = params["topics"]?.arrayValue?.compactMap(\.stringValue).map { $0.lowercased() } ?? ["all"]
        guard !rawTopics.isEmpty else {
            return .failure(.invalidParams("Parameter 'topics' must not be empty"))
        }
        for topic in rawTopics where !Self.validEventTopics.contains(topic) {
            return .failure(.invalidParams("Unknown event topic: \(topic)"))
        }
        var current = subscriptionsByClient[subscriberId] ?? []
        current.formUnion(rawTopics)
        subscriptionsByClient[subscriberId] = current

        var payload: [String: AnyCodableValue] = [
            "subscribed": .array(current.sorted().map { .string($0) }),
        ]
        if params["include_snapshot"]?.boolValue == true,
           case .success(let snap) = handleStateSnapshot(params: [:]) {
            payload["snapshot"] = snap
        }
        return .success(.object(payload))
    }

    private func handleEventsUnsubscribe(
        params: [String: AnyCodableValue],
        subscriberId: String
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        if let rawTopics = params["topics"]?.arrayValue?.compactMap(\.stringValue).map({ $0.lowercased() }),
           !rawTopics.isEmpty {
            var current = subscriptionsByClient[subscriberId] ?? []
            current.subtract(rawTopics)
            if current.isEmpty {
                subscriptionsByClient.removeValue(forKey: subscriberId)
            } else {
                subscriptionsByClient[subscriberId] = current
            }
            return .success(.object([
                "subscribed": .array(current.sorted().map { .string($0) }),
            ]))
        }
        subscriptionsByClient.removeValue(forKey: subscriberId)
        return .success(.object(["subscribed": .array([])]))
    }

    private func handleDisplaySetBrightness(
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let target = params["target"]?.stringValue else {
            return .failure(.invalidParams("Parameter 'target' is required"))
        }
        let absValue = params["value"]?.intValue
        let deltaValue = params["delta"]?.intValue
        guard absValue != nil || deltaValue != nil else {
            return .failure(.invalidParams("Either 'value' (0..100) or 'delta' is required"))
        }
        if let absValue, !(0...100).contains(absValue) {
            return .failure(.invalidParams("Brightness 'value' must be in 0..100"))
        }

        return resolveTargets(target, allowBatch: true).flatMap { resolved in
            var applied: [AnyCodableValue] = []
            for disp in resolved {
                let nextValue: Int
                if let absValue {
                    nextValue = absValue
                } else {
                    let base = disp.brightness ?? 50
                    nextValue = min(100, max(0, base + (deltaValue ?? 0)))
                }
                switch backend.setDisplayBrightness(targetId: disp.id, value: nextValue) {
                case .success(let finalVal):
                    applied.append(.object([
                        "display_id": .string(disp.id),
                        "brightness": .int(Int64(finalVal)),
                    ]))
                    emitEvent(topic: "display", kind: "display.brightness_changed", structural: false, payload: .object([
                        "display_id": .string(disp.id),
                        "brightness": .int(Int64(finalVal)),
                        "source": .string("rpc"),
                    ]))
                case .failure(let err):
                    if resolved.count == 1 {
                        return .failure(err)
                    }
                }
            }
            return .success(.object(["updated": .array(applied)]))
        }
    }

    private func handleDisplaySetPower(
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let target = params["target"]?.stringValue,
              let on = params["on"]?.boolValue else {
            return .failure(.invalidParams("Parameters 'target' and 'on' (bool) are required"))
        }
        return resolveSingle(target).flatMap { disp in
            let res = backend.setDisplayPower(targetId: disp.id, on: on)
            if case .success = res {
                emitEvent(topic: "display", kind: "display.power_changed", structural: false, payload: .object([
                    "display_id": .string(disp.id),
                    "on": .bool(on),
                ]))
            }
            return res
        }
    }

    private func handleDisplaySetInput(
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let target = params["target"]?.stringValue else {
            return .failure(.invalidParams("Parameter 'target' is required"))
        }
        let inputStr: String
        if let s = params["input"]?.stringValue, !s.isEmpty {
            inputStr = s
        } else if let i = params["input"]?.intValue {
            inputStr = String(i)
        } else {
            return .failure(.invalidParams("Parameter 'input' is required"))
        }
        let sync = params["sync"]?.boolValue ?? false

        return resolveTargets(target, allowBatch: true).flatMap { resolved in
            var switched: [AnyCodableValue] = []
            for disp in resolved {
                switch backend.setDisplayInput(targetId: disp.id, input: inputStr, sync: sync) {
                case .success(let val):
                    switched.append(.object([
                        "display_id": .string(disp.id),
                        "result": val,
                    ]))
                    emitEvent(topic: "display", kind: "display.input_changed", structural: false, payload: .object([
                        "display_id": .string(disp.id),
                        "input": .string(inputStr),
                    ]))
                case .failure(let err):
                    if resolved.count == 1 {
                        return .failure(err)
                    }
                }
            }
            return .success(.object(["switched": .array(switched)]))
        }
    }

    private func resolveSingle(_ selector: String) -> Result<MacCanonicalDisplaySummary, MacControlRpcError> {
        resolveTargets(selector, allowBatch: false).map { $0[0] }
    }

    private func resolveTargets(
        _ selector: String,
        allowBatch: Bool
    ) -> Result<[MacCanonicalDisplaySummary], MacControlRpcError> {
        MacDisplaySelectorResolver.resolve(
            selector: selector,
            displays: backend.listDisplays(),
            cursorDisplayId: backend.cursorDisplayId(),
            selectedDisplayId: backend.selectedDisplayId(),
            allowBatch: allowBatch
        )
    }

    private func encodeAsValue<T: Encodable>(_ value: T) -> Result<AnyCodableValue, MacControlRpcError> {
        do {
            return .success(try AnyCodableValue.fromEncodable(value))
        } catch {
            return .failure(.internalError("Failed to encode RPC payload: \(error.localizedDescription)"))
        }
    }

    private func encodeSuccessResponse(id: AnyCodableValue, result: AnyCodableValue) -> Data {
        let obj: [String: AnyCodableValue] = [
            "jsonrpc": .string("2.0"),
            "id": id,
            "result": result,
        ]
        return (try? encoder.encode(obj)) ?? Data("{\"jsonrpc\":\"2.0\",\"id\":null,\"result\":null}".utf8)
    }

    private func buildErrorObjectValue(_ error: MacControlRpcError) -> AnyCodableValue {
        var dataObj: [String: AnyCodableValue] = [
            "code": .string(error.machineCode),
        ]
        if let details = error.details, !details.isEmpty {
            dataObj["details"] = .object(details)
        }
        return .object([
            "code": .int(Int64(error.jsonRpcCode)),
            "message": .string(error.message),
            "data": .object(dataObj),
        ])
    }

    private func encodeErrorObject(_ error: MacControlRpcError) -> Data {
        (try? encoder.encode(buildErrorObjectValue(error)))
            ?? Data("{\"code\":-32603,\"message\":\"Internal error\"}".utf8)
    }

    private func encodeErrorResponse(id: AnyCodableValue, error: MacControlRpcError) -> Data {
        let response: [String: AnyCodableValue] = [
            "jsonrpc": .string("2.0"),
            "id": id,
            "error": buildErrorObjectValue(error),
        ]
        return (try? encoder.encode(response))
            ?? Data("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}".utf8)
    }
}
