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

    static func ipcUnavailable(_ message: String = "Control IPC is unavailable") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32001, machineCode: "IPC_UNAVAILABLE", message: message)
    }

    static func permissionDenied(_ message: String, code: String = "PERMISSION_DENIED") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32003, machineCode: code, message: message)
    }

    static func humanConfirmRequired(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32003, machineCode: "HUMAN_CONFIRM_REQUIRED", message: message)
    }

    static func hardwareFailed(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32004, machineCode: "HARDWARE_FAILED", message: message)
    }

    static func peerUnavailable(_ message: String) -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32004, machineCode: "PEER_UNAVAILABLE", message: message)
    }

    static func conflict(_ message: String, code: String = "CONFLICT") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32005, machineCode: code, message: message)
    }

    static func guiNotConnected(_ message: String = "MiDisplayUI is not connected") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32006, machineCode: "GUI_NOT_CONNECTED", message: message)
    }

    static func noGuiSession(_ message: String = "No active macOS graphical session") -> MacControlRpcError {
        MacControlRpcError(jsonRpcCode: -32007, machineCode: "NO_GUI_SESSION", message: message)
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

    // Phase 2: Canonical 16-domain snapshot + UI control
    func canonicalSnapshot(
        domains: Set<String>?,
        seq: UInt64,
        structuralRev: UInt64,
        redactSensitiveForAgent: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError>
    func uiStatus() -> MacUiStatusSnapshot
    func launchUi(action: String?, surface: String?, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError>
    func sendUiDirective(action: String, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Extended Display DDC / ADB / BLE / Handoff tools
    func identifyDisplaysBatch(targets: [(id: String, number: Int, name: String)]) -> Result<AnyCodableValue, MacControlRpcError>
    func setDisplayModeByString(targetId: String, modeId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func handoffCancel(cancelId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcPortAdd(targetId: String, opcode: UInt8, code: UInt16, label: String) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcPortEdit(targetId: String, port: String, opcode: UInt8?, code: UInt16?, label: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcPortRemove(targetId: String, port: String) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcPortReset(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcLearn(targetId: String, candidate: String, opcode: UInt8?) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcSavePort(targetId: String, candidate: String, opcode: UInt8?, label: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func ddcPull(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func smartScan(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func adbSetAddress(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError>
    func adbTest(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func adbBind(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError>
    func adbMove(fromTargetId: String, toTargetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func adbUnbind(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func adbSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func adbRestart(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func bleDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func bleStopDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func blePair(targetId: String, deviceId: String, tokenSecret: String?, hasToken: Bool, dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func bleDeploy(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func bleRepair(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func bleSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func smartForget(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Layout & Optical Calibration
    func layoutGet() -> MacLayoutSnapshot
    func layoutMove(moves: [(id: String, dxMm: Int?, dyMm: Int?, xMm: Int?, yMm: Int?)]) -> Result<AnyCodableValue, MacControlRpcError>
    func layoutCommit(moves: [(id: String, xMm: Int, yMm: Int)]) -> Result<AnyCodableValue, MacControlRpcError>
    func layoutUndo() -> Result<AnyCodableValue, MacControlRpcError>
    func layoutSetSeamWarp(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func layoutCalibrateStart() -> Result<AnyCodableValue, MacControlRpcError>
    func layoutCalibrateFinish() -> Result<AnyCodableValue, MacControlRpcError>
    func layoutCalibrateCancel() -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Physical Topology Graph
    func topologyGet() -> MacCanonicalTopologySnapshot
    func topologyMerge(ids: [String]?, suspectId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func topologySeparate(suspectId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func topologySplit(monitorId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func topologyWire(monitorId: String, portId: String, host: String) -> Result<AnyCodableValue, MacControlRpcError>
    func topologyActivate(monitorId: String, portId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError>
    func topologySetBrightness(monitorId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func topologyPortAdd(monitorId: String, kind: String, label: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func topologyPortLabel(monitorId: String, portId: String, label: String) -> Result<AnyCodableValue, MacControlRpcError>
    func topologyPortRemove(monitorId: String, portId: String) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Peer Collaboration
    func peerStatus() -> MacPeerSnapshot
    func peerScan() -> Result<MacPeerSnapshot, MacControlRpcError>
    func peerConnect(hostId: String?, address: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func peerApprove(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func peerReject(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func peerDisconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func peerReconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func peerResumeSlot(slot: String) -> Result<AnyCodableValue, MacControlRpcError>
    func peerForget(hostId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func peerDdcPull(displayId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func peerDdcPush(displayId: String, input: String?) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Software KVM
    func kvmStatus() -> MacKvmSnapshot
    func kvmSetCrossing(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func kvmSetLock(locked: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func kvmReclaim() -> Result<AnyCodableValue, MacControlRpcError>
    func kvmSetFocusFollow(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func kvmSetMouseSpeed(peerId: String?, percent: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func kvmFocusHost(hostId: String) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Clipboard (Engine-Owned 10-item history)
    func clipboardStatus(redactSensitiveForAgent: Bool) -> MacClipboardSnapshot
    func clipboardHistory(limit: Int?) -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardSetEnabled(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardSetPasteDir(path: String) -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardPasteArmed(destDir: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardDiscardArmed() -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardCopyItem(entryId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardClearHistory() -> Result<AnyCodableValue, MacControlRpcError>
    func clipboardOpenPasteDir(path: String?) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: File Transfers (Engine-Owned 20-item archive)
    func transferList(includeFinished: Bool) -> MacTransferSnapshot
    func transferPause(transferId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func transferResume(transferId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func transferCancel(transferId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func transferDismiss(transferId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func transferReveal(transferId: String) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Cross-Device Audio
    func audioStatus() -> MacAudioSnapshot
    func audioRescan() -> Result<AnyCodableValue, MacControlRpcError>
    func audioCalibrate(endpointId: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func audioDisconnectOutput(endpointId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func audioSetRoute(sourceId: String, targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func audioSetVolume(targetId: String, volume: Int) -> Result<AnyCodableValue, MacControlRpcError>
    func audioSetMute(targetId: String, muted: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func audioSetFocus(targetId: String) -> Result<AnyCodableValue, MacControlRpcError>
    func audioSetOptions(
        aec: Bool?,
        captureKeys: Bool?,
        routingMode: String?,
        viewMode: String?,
        showInPanel: Bool?,
        endpointId: String?,
        offsetMs: Double?
    ) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Global Hotkeys
    func hotkeyList() -> MacHotkeysSnapshot
    func hotkeySet(slot: String, combo: String, target: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func hotkeyClear(slot: String) -> Result<AnyCodableValue, MacControlRpcError>
    func hotkeyReset(slot: String?) -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Diagnostics & Logs
    func diagReport(includeDisplayCompat: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func diagExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func diagClearLogs() -> Result<AnyCodableValue, MacControlRpcError>
    func diagOpenLogs() -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: Software Updater
    func updateStatus() -> MacUpdaterSnapshot
    func updateCheck() -> Result<MacUpdaterSnapshot, MacControlRpcError>
    func updateInstall(allowCertChange: Bool) -> Result<AnyCodableValue, MacControlRpcError>
    func updateCancel() -> Result<AnyCodableValue, MacControlRpcError>

    // Phase 2: AI Agent Gate & Keyed-BLAKE3 Audit Chain (STRICT §4.2)
    func agentStatus() -> MacAgentSnapshot
    func agentSetOff(reason: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentPause(reason: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentRevoke(reason: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentRequestElevation(targetLevel: String, reason: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentRequestResume(reason: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentAuditExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError>
    func agentAuditVerify(path: String?) -> Result<MacAgentAuditVerifyReport, MacControlRpcError>
}

// Default Phase 2 implementations so lightweight Phase 1 test mocks stay concise while live
// `AppStateControlBackend` and Phase 2 test mocks override all 16 domains explicitly.
extension MacControlBackend {
    func canonicalSnapshot(
        domains: Set<String>?,
        seq: UInt64,
        structuralRev: UInt64,
        redactSensitiveForAgent: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        func want(_ d: String) -> Bool { domains == nil || domains!.contains(d) }
        var root: [String: AnyCodableValue] = [
            "schema_version": .int(Int64(macCanonicalSnapshotSchemaVersion)),
            "protocol_version": .int(Int64(MacControlRpcDispatcher.protocolVersion)),
            "host_id": .string(MacStableIds.hostId(hostId)),
            "platform": .string("macos"),
            "seq": .int(Int64(seq)),
            "structural_rev": .int(Int64(structuralRev)),
            "ts_utc_ms": .int(Int64((Date().timeIntervalSince1970 * 1000.0).rounded())),
        ]
        if want("daemon"), let v = try? AnyCodableValue.fromEncodable(daemonStatus()) { root["daemon"] = v }
        if want("ui"), let v = try? AnyCodableValue.fromEncodable(uiStatus()) { root["ui"] = v }
        if want("permissions"), let v = try? AnyCodableValue.fromEncodable(daemonPermissions(refresh: false)) { root["permissions"] = v }
        if want("displays"), let v = try? AnyCodableValue.fromEncodable(listDisplays()) {
            root["displays"] = v
            if let sel = selectedDisplayId() { root["selected_display_id"] = .string(sel) }
        }
        if want("layout"), let v = try? AnyCodableValue.fromEncodable(layoutGet()) { root["layout"] = v }
        if want("topology"), let v = try? AnyCodableValue.fromEncodable(topologyGet()) { root["topology"] = v }
        if want("peer"), let v = try? AnyCodableValue.fromEncodable(peerStatus()) { root["peer"] = v }
        if want("kvm"), let v = try? AnyCodableValue.fromEncodable(kvmStatus()) { root["kvm"] = v }
        if want("clipboard"), let v = try? AnyCodableValue.fromEncodable(clipboardStatus(redactSensitiveForAgent: redactSensitiveForAgent)) { root["clipboard"] = v }
        if want("transfer"), let v = try? AnyCodableValue.fromEncodable(transferList(includeFinished: true)) { root["transfer"] = v }
        if want("audio"), let v = try? AnyCodableValue.fromEncodable(audioStatus()) { root["audio"] = v }
        if want("hotkeys"), let v = try? AnyCodableValue.fromEncodable(hotkeyList()) { root["hotkeys"] = v }
        if want("updater"), let v = try? AnyCodableValue.fromEncodable(updateStatus()) { root["updater"] = v }
        if want("agent"), let v = try? AnyCodableValue.fromEncodable(agentStatus()) { root["agent"] = v }
        if want("config"), case .success(let v) = configGet(key: nil) { root["config"] = v }
        return .success(.object(root))
    }

    func uiStatus() -> MacUiStatusSnapshot { MacUiStatusSnapshot() }
    func launchUi(action: String?, surface: String?, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError> {
        .failure(.guiNotConnected("MiDisplayUI launch handler not configured"))
    }
    func sendUiDirective(action: String, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError> {
        .failure(.guiNotConnected("MiDisplayUI is not connected"))
    }
    func identifyDisplaysBatch(targets: [(id: String, number: Int, name: String)]) -> Result<AnyCodableValue, MacControlRpcError> {
        identifyDisplay(targetId: targets.first?.id)
    }
    func setDisplayModeByString(targetId: String, modeId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let trimmed = modeId.trimmingCharacters(in: .whitespacesAndNewlines)
        if let numeric = UInt32(trimmed) {
            return setDisplayMode(targetId: targetId, modeId: numeric, width: nil, height: nil, hidpi: nil)
        }
        let parts = trimmed.lowercased().split(separator: "@", maxSplits: 1)
        let dims = parts[0].split(separator: "x")
        if dims.count == 2, let w = Int(dims[0]), let h = Int(dims[1]), w > 0, h > 0 {
            let hidpi: Bool?
            if parts.count == 2 {
                hidpi = (parts[1] == "hidpi" || parts[1] == "2x")
            } else {
                hidpi = nil
            }
            return setDisplayMode(targetId: targetId, modeId: nil, width: w, height: h, hidpi: hidpi)
        }
        return .failure(.invalidParams("Unsupported mode_id format: \(modeId)"))
    }
    func handoffCancel(cancelId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.handoff_cancel")) }
    func ddcPortAdd(targetId: String, opcode: UInt8, code: UInt16, label: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_port_add")) }
    func ddcPortEdit(targetId: String, port: String, opcode: UInt8?, code: UInt16?, label: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_port_edit")) }
    func ddcPortRemove(targetId: String, port: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_port_remove")) }
    func ddcPortReset(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_port_reset")) }
    func ddcLearn(targetId: String, candidate: String, opcode: UInt8?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_learn")) }
    func ddcSavePort(targetId: String, candidate: String, opcode: UInt8?, label: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_save_port")) }
    func ddcPull(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ddc_pull")) }
    func smartScan(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.smart_scan")) }
    func adbSetAddress(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_set_address")) }
    func adbTest(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_test")) }
    func adbBind(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_bind")) }
    func adbMove(fromTargetId: String, toTargetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_move")) }
    func adbUnbind(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_unbind")) }
    func adbSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_set_enabled")) }
    func adbRestart(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.adb_restart")) }
    func bleDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_discover")) }
    func bleStopDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_stop_discover")) }
    func blePair(targetId: String, deviceId: String, tokenSecret: String?, hasToken: Bool, dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_pair")) }
    func bleDeploy(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_deploy")) }
    func bleRepair(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_repair")) }
    func bleSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.ble_set_enabled")) }
    func smartForget(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("display.smart_forget")) }

    func layoutGet() -> MacLayoutSnapshot { MacLayoutSnapshot() }
    func layoutMove(moves: [(id: String, dxMm: Int?, dyMm: Int?, xMm: Int?, yMm: Int?)]) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.move")) }
    func layoutCommit(moves: [(id: String, xMm: Int, yMm: Int)]) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.commit")) }
    func layoutUndo() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.undo")) }
    func layoutSetSeamWarp(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.set_seam_warp")) }
    func layoutCalibrateStart() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.calibrate_start")) }
    func layoutCalibrateFinish() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.calibrate_finish")) }
    func layoutCalibrateCancel() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("layout.calibrate_cancel")) }

    func topologyGet() -> MacCanonicalTopologySnapshot { MacCanonicalTopologySnapshot() }
    func topologyMerge(ids: [String]?, suspectId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.merge")) }
    func topologySeparate(suspectId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.separate")) }
    func topologySplit(monitorId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.split")) }
    func topologyWire(monitorId: String, portId: String, host: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.wire")) }
    func topologyActivate(monitorId: String, portId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.activate")) }
    func topologySetBrightness(monitorId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.set_brightness")) }
    func topologyPortAdd(monitorId: String, kind: String, label: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.port_add")) }
    func topologyPortLabel(monitorId: String, portId: String, label: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.port_label")) }
    func topologyPortRemove(monitorId: String, portId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("topology.port_remove")) }

    func peerStatus() -> MacPeerSnapshot { MacPeerSnapshot() }
    func peerScan() -> Result<MacPeerSnapshot, MacControlRpcError> { .success(peerStatus()) }
    func peerConnect(hostId: String?, address: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.connect")) }
    func peerApprove(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.approve")) }
    func peerReject(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.reject")) }
    func peerDisconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.disconnect")) }
    func peerReconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.reconnect")) }
    func peerResumeSlot(slot: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.resume_slot")) }
    func peerForget(hostId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.forget")) }
    func peerDdcPull(displayId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.ddc_pull")) }
    func peerDdcPush(displayId: String, input: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("peer.ddc_push")) }

    func kvmStatus() -> MacKvmSnapshot { MacKvmSnapshot() }
    func kvmSetCrossing(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.set_crossing")) }
    func kvmSetLock(locked: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.set_lock")) }
    func kvmReclaim() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.reclaim")) }
    func kvmSetFocusFollow(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.set_focus_follow")) }
    func kvmSetMouseSpeed(peerId: String?, percent: Int) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.set_mouse_speed")) }
    func kvmFocusHost(hostId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("kvm.focus_host")) }

    func clipboardStatus(redactSensitiveForAgent: Bool) -> MacClipboardSnapshot { MacClipboardSnapshot() }
    func clipboardHistory(limit: Int?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.history")) }
    func clipboardSetEnabled(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.set_enabled")) }
    func clipboardSetPasteDir(path: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.set_paste_dir")) }
    func clipboardPasteArmed(destDir: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.paste_armed")) }
    func clipboardDiscardArmed() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.discard_armed")) }
    func clipboardCopyItem(entryId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.copy_item")) }
    func clipboardClearHistory() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.clear_history")) }
    func clipboardOpenPasteDir(path: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("clipboard.open_paste_dir")) }

    func transferList(includeFinished: Bool) -> MacTransferSnapshot { MacTransferSnapshot() }
    func transferPause(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("transfer.pause")) }
    func transferResume(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("transfer.resume")) }
    func transferCancel(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("transfer.cancel")) }
    func transferDismiss(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("transfer.dismiss")) }
    func transferReveal(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("transfer.reveal")) }

    func audioStatus() -> MacAudioSnapshot { MacAudioSnapshot() }
    func audioRescan() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.rescan")) }
    func audioCalibrate(endpointId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.calibrate")) }
    func audioDisconnectOutput(endpointId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.disconnect_output")) }
    func audioSetRoute(sourceId: String, targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.set_route")) }
    func audioSetVolume(targetId: String, volume: Int) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.set_volume")) }
    func audioSetMute(targetId: String, muted: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.set_mute")) }
    func audioSetFocus(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.set_focus")) }
    func audioSetOptions(aec: Bool?, captureKeys: Bool?, routingMode: String?, viewMode: String?, showInPanel: Bool?, endpointId: String?, offsetMs: Double?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("audio.set_options")) }

    func hotkeyList() -> MacHotkeysSnapshot { MacHotkeysSnapshot() }
    func hotkeySet(slot: String, combo: String, target: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("hotkey.set")) }
    func hotkeyClear(slot: String) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("hotkey.clear")) }
    func hotkeyReset(slot: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("hotkey.reset")) }

    func diagReport(includeDisplayCompat: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("diag.report")) }
    func diagExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("diag.export")) }
    func diagClearLogs() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("diag.clear_logs")) }
    func diagOpenLogs() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("diag.open_logs")) }

    func updateStatus() -> MacUpdaterSnapshot { MacUpdaterSnapshot() }
    func updateCheck() -> Result<MacUpdaterSnapshot, MacControlRpcError> { .success(updateStatus()) }
    func updateInstall(allowCertChange: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("update.install")) }
    func updateCancel() -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("update.cancel")) }

    func agentStatus() -> MacAgentSnapshot { MacAgentSnapshot() }
    func agentSetOff(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("agent.set_off")) }
    func agentPause(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("agent.pause")) }
    func agentRevoke(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("agent.revoke")) }
    func agentRequestElevation(targetLevel: String, reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        .failure(.humanConfirmRequired("Agent elevation to '\(targetLevel)' requires out-of-band physical human verification"))
    }
    func agentRequestResume(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        .failure(.humanConfirmRequired("Resuming AI Agent session requires out-of-band physical human verification"))
    }
    func agentAuditExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError> { .failure(.methodNotFound("agent.audit_export")) }
    func agentAuditVerify(path: String?) -> Result<MacAgentAuditVerifyReport, MacControlRpcError> { .failure(.methodNotFound("agent.audit_verify")) }
}

// MARK: - JSON-RPC 2.0 请求分发器与事件总线

@MainActor
final class MacControlRpcDispatcher {
    static let protocolVersion: Int = 1
    static let maxFrameBytes: Int = 4 * 1024 * 1024
    static let validEventTopics: Set<String> = [
        "all", "display", "layout", "topology", "peer", "kvm", "clipboard",
        "transfer", "audio", "hotkey", "config", "daemon", "ui", "update", "agent",
    ]

    private let backend: MacControlBackend
    private var nextEventSeq: UInt64 = 1
    private(set) var lastEventSeq: UInt64 = 0
    private(set) var structuralRev: UInt64 = 0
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
        lastEventSeq = seq
        if structural {
            structuralRev &+= 1
        }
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

    // MARK: - AgentGate 零信任守卫（Spec §§3.2, 3.3, 4.2 — 1:1 with protocol.rs is_agent_readonly_method）

    static func isAgentReadOnlyMethod(_ method: String, params: [String: AnyCodableValue]) -> Bool {
        switch method {
        case "rpc.hello",
             "daemon.status",
             "daemon.permissions",
             "ui.status",
             "events.subscribe",
             "events.unsubscribe",
             "state.snapshot",
             "config.get",
             "config.validate",
             "config.export",
             "display.list",
             "display.get",
             "layout.get",
             "topology.get",
             "peer.status",
             "peer.scan",
             "kvm.status",
             "clipboard.status",
             "transfer.list",
             "audio.status",
             "hotkey.list",
             "diag.report",
             "update.check",
             "update.status",
             "agent.status",
             "agent.audit_verify":
            return true
        case "agent.audit_export":
            // Strictly read-only ONLY when returning in-band (output_path absent/null/empty).
            guard let rawPath = params["output_path"] else { return true }
            switch rawPath {
            case .null: return true
            case .string(let s): return s.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            default: return false
            }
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
        if enforcedActor == .agent && !Self.isAgentReadOnlyMethod(method, params: params) {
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

        // UI Control
        case "ui.status":
            return encodeAsValue(backend.uiStatus())
        case "ui.launch":
            let action = params["action"]?.stringValue
            let surface = params["surface"]?.stringValue
            let innerParams = params["params"]?.objectValue ?? [:]
            return backend.launchUi(action: action, surface: surface, params: innerParams)
        case "ui.open", "ui.close", "ui.toggle", "ui.quit", "ui.preview_hud", "ui.test_notice":
            if let rawSurface = params["surface"], rawSurface != .null {
                guard let s = rawSurface.stringValue?.lowercased(),
                      ["panel", "center", "synergy", "audio", "preferences"].contains(s) else {
                    return .failure(.invalidParams("Invalid ui surface (expected panel|center|synergy|audio|preferences)"))
                }
            }
            return backend.sendUiDirective(action: method, params: params)

        // State & Events
        case "state.snapshot":
            return handleStateSnapshot(params: params, redactSensitiveForAgent: enforcedActor == .agent)
        case "events.subscribe":
            return handleEventsSubscribe(params: params, subscriberId: subscriberId, redactSensitiveForAgent: enforcedActor == .agent)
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
            let modeIdInt = params["mode_id"]?.intValue.flatMap { UInt32(exactly: $0) }
            let modeIdStr = params["mode_id"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines)
            let width = params["width"]?.intValue
            let height = params["height"]?.intValue
            let hidpi = params["hidpi"]?.boolValue
            guard modeIdInt != nil || (modeIdStr != nil && !modeIdStr!.isEmpty) || (width != nil && height != nil) else {
                return .failure(.invalidParams("Provide 'mode_id' or both 'width' and 'height'"))
            }
            return resolveSingle(target).flatMap { disp in
                if let modeIdStr, !modeIdStr.isEmpty, modeIdInt == nil {
                    return backend.setDisplayModeByString(targetId: disp.id, modeId: modeIdStr)
                }
                return backend.setDisplayMode(targetId: disp.id, modeId: modeIdInt, width: width, height: height, hidpi: hidpi)
            }
        case "display.set_refresh_rate":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            let resolvedHz: Int?
            if let i = params["hz"]?.intValue, i > 0 {
                resolvedHz = i
            } else if let d = params["hz"]?.doubleValue, d.isFinite, d > 0 {
                resolvedHz = Int(d.rounded())
            } else {
                resolvedHz = nil
            }
            guard let hz = resolvedHz, hz > 0 else {
                return .failure(.invalidParams("Parameters 'target' and positive 'hz' are required"))
            }
            return resolveSingle(target).flatMap { backend.setDisplayRefreshRate(targetId: $0.id, hz: hz) }
        case "display.identify":
            if let rawTargets = params["targets"]?.arrayValue, !rawTargets.isEmpty {
                var parsed: [(id: String, number: Int, name: String)] = []
                for item in rawTargets {
                    guard let obj = item.objectValue,
                          let id = obj["id"]?.stringValue, !id.isEmpty,
                          let num = obj["number"]?.intValue, (1...32).contains(num),
                          let name = obj["name"]?.stringValue else {
                        return .failure(.invalidParams("Each identify target requires 'id', 'number' (1..32), and 'name'"))
                    }
                    parsed.append((id: id, number: num, name: name))
                }
                return backend.identifyDisplaysBatch(targets: parsed)
            }
            if let rawTarget = params["target"], rawTarget != .null {
                guard let target = rawTarget.stringValue, !target.isEmpty else {
                    return .failure(.invalidParams("Parameter 'target' must be a non-empty string or null"))
                }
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
            if target.lowercased().hasPrefix("topo:") {
                let res = backend.renameDisplay(targetId: target, name: trimmedName)
                if case .success = res {
                    emitEvent(topic: "display", kind: "display.renamed", structural: false, payload: .object([
                        "display_id": .string(target),
                        "name": .string(trimmedName),
                    ]))
                }
                return res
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
        case "display.handoff_cancel":
            let cancelId: String? = params["cancel_id"]?.stringValue
                ?? params["cancel_id"]?.intValue.map(String.init)
            return backend.handoffCancel(cancelId: cancelId)
        case "display.ddc_port_add":
            guard let target = params["target"]?.stringValue,
                  let codeInt = params["code"]?.intValue, let code = UInt16(exactly: codeInt), code > 0,
                  let label = params["label"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !label.isEmpty, label.count <= 48 else {
                return .failure(.invalidParams("Parameters 'target', positive 'code', and 'label' (1..48 chars) are required"))
            }
            let opcodeInt = params["opcode"]?.intValue ?? 0x60
            guard let opcode = UInt8(exactly: opcodeInt) else {
                return .failure(.invalidParams("Parameter 'opcode' must be a valid byte (0..255)"))
            }
            return resolveSingle(target).flatMap {
                backend.ddcPortAdd(targetId: $0.id, opcode: opcode, code: code, label: label)
            }
        case "display.ddc_port_edit":
            guard let target = params["target"]?.stringValue,
                  let port = params["port"]?.stringValue ?? params["port"]?.intValue.map(String.init),
                  !port.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'port' are required"))
            }
            let opcode = params["opcode"]?.intValue.flatMap { UInt8(exactly: $0) }
            let code = params["code"]?.intValue.flatMap { UInt16(exactly: $0) }
            let label = params["label"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines)
            if let label, label.count > 48 {
                return .failure(.invalidParams("Port label must be <= 48 characters"))
            }
            return resolveSingle(target).flatMap {
                backend.ddcPortEdit(targetId: $0.id, port: port, opcode: opcode, code: code, label: label)
            }
        case "display.ddc_port_remove":
            guard let target = params["target"]?.stringValue,
                  let port = params["port"]?.stringValue ?? params["port"]?.intValue.map(String.init),
                  !port.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'port' are required"))
            }
            return resolveSingle(target).flatMap { backend.ddcPortRemove(targetId: $0.id, port: port) }
        case "display.ddc_port_reset":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.ddcPortReset(targetId: $0.id) }
        case "display.ddc_learn":
            guard let target = params["target"]?.stringValue,
                  let candidate = params["candidate"]?.stringValue ?? params["candidate"]?.intValue.map(String.init),
                  !candidate.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'candidate' are required"))
            }
            let opcode = params["opcode"]?.intValue.flatMap { UInt8(exactly: $0) }
            return resolveSingle(target).flatMap { backend.ddcLearn(targetId: $0.id, candidate: candidate, opcode: opcode) }
        case "display.ddc_save_port":
            guard let target = params["target"]?.stringValue,
                  let candidate = params["candidate"]?.stringValue ?? params["candidate"]?.intValue.map(String.init),
                  !candidate.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'candidate' are required"))
            }
            let opcode = params["opcode"]?.intValue.flatMap { UInt8(exactly: $0) }
            let label = params["label"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines)
            return resolveSingle(target).flatMap {
                backend.ddcSavePort(targetId: $0.id, candidate: candidate, opcode: opcode, label: label)
            }
        case "display.ddc_pull":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.ddcPull(targetId: $0.id) }
        case "display.smart_scan":
            if let raw = params["target"], raw != .null, let target = raw.stringValue, !target.isEmpty {
                return resolveSingle(target).flatMap { backend.smartScan(targetId: $0.id) }
            }
            return backend.smartScan(targetId: nil)
        case "display.adb_set_address":
            guard let target = params["target"]?.stringValue,
                  let address = params["address"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !address.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'address' are required"))
            }
            return resolveSingle(target).flatMap { backend.adbSetAddress(targetId: $0.id, address: address) }
        case "display.adb_test":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.adbTest(targetId: $0.id) }
        case "display.adb_bind":
            guard let target = params["target"]?.stringValue,
                  let address = params["address"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !address.isEmpty else {
                return .failure(.invalidParams("Parameters 'target' and 'address' are required"))
            }
            return resolveSingle(target).flatMap { backend.adbBind(targetId: $0.id, address: address) }
        case "display.adb_move":
            guard let fromTarget = params["from_target"]?.stringValue,
                  let toTarget = params["to_target"]?.stringValue else {
                return .failure(.invalidParams("Parameters 'from_target' and 'to_target' are required"))
            }
            return resolveSingle(fromTarget).flatMap { src in
                resolveSingle(toTarget).flatMap { dst in
                    guard src.id != dst.id else {
                        return .failure(.invalidParams("'from_target' and 'to_target' must differ"))
                    }
                    let res = backend.adbMove(fromTargetId: src.id, toTargetId: dst.id)
                    if case .success = res {
                        emitEvent(topic: "display", kind: "display.adb_moved", structural: true, payload: .object([
                            "from": .string(src.id),
                            "to": .string(dst.id),
                        ]))
                    }
                    return res
                }
            }
        case "display.adb_unbind":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.adbUnbind(targetId: $0.id) }
        case "display.adb_set_enabled":
            guard let target = params["target"]?.stringValue,
                  let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameters 'target' and 'enabled' (bool) are required"))
            }
            return resolveSingle(target).flatMap { backend.adbSetEnabled(targetId: $0.id, enabled: enabled) }
        case "display.adb_restart":
            if let raw = params["target"], raw != .null, let target = raw.stringValue, !target.isEmpty {
                return resolveSingle(target).flatMap { backend.adbRestart(targetId: $0.id) }
            }
            return backend.adbRestart(targetId: nil)
        case "display.ble_discover":
            if let raw = params["target"], raw != .null, let target = raw.stringValue, !target.isEmpty {
                return resolveSingle(target).flatMap { backend.bleDiscover(targetId: $0.id) }
            }
            return backend.bleDiscover(targetId: nil)
        case "display.ble_stop_discover":
            if let raw = params["target"], raw != .null, let target = raw.stringValue, !target.isEmpty {
                return resolveSingle(target).flatMap { backend.bleStopDiscover(targetId: $0.id) }
            }
            return backend.bleStopDiscover(targetId: nil)
        case "display.ble_pair":
            guard let target = params["target"]?.stringValue,
                  let rawDeviceId = params["device_id"]?.stringValue,
                  let deviceId = Config.normalizeDeviceId(rawDeviceId) else {
                return .failure(.invalidParams("Parameters 'target' and valid 8-hex 'device_id' are required"))
            }
            let dryRun = params["dry_run"]?.boolValue ?? false
            let tokenSecret = params["token_secret"]?.stringValue
            let hasToken = params["has_token"]?.boolValue ?? (tokenSecret?.isEmpty == false)
            if !dryRun && (tokenSecret == nil || tokenSecret!.isEmpty) {
                return .failure(.invalidParams("Parameter 'token_secret' is required for display.ble_pair"))
            }
            return resolveSingle(target).flatMap { disp in
                backend.blePair(
                    targetId: disp.id,
                    deviceId: deviceId,
                    tokenSecret: tokenSecret,
                    hasToken: hasToken,
                    dryRun: dryRun
                )
            }
        case "display.ble_deploy":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.bleDeploy(targetId: $0.id) }
        case "display.ble_repair":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { backend.bleRepair(targetId: $0.id) }
        case "display.ble_set_enabled":
            guard let target = params["target"]?.stringValue,
                  let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameters 'target' and 'enabled' (bool) are required"))
            }
            return resolveSingle(target).flatMap { backend.bleSetEnabled(targetId: $0.id, enabled: enabled) }
        case "display.smart_forget":
            guard let target = params["target"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'target' is required"))
            }
            return resolveSingle(target).flatMap { disp in
                let res = backend.smartForget(targetId: disp.id)
                if case .success = res {
                    emitEvent(topic: "display", kind: "display.smart_forgotten", structural: true, payload: .object([
                        "display_id": .string(disp.id),
                    ]))
                }
                return res
            }

        // Spatial Layout & Optical Calibration
        case "layout.get":
            return encodeAsValue(backend.layoutGet())
        case "layout.move":
            let parsedMoves: [(id: String, dxMm: Int?, dyMm: Int?, xMm: Int?, yMm: Int?)]
            if let arr = params["moves"]?.arrayValue, !arr.isEmpty {
                var list: [(id: String, dxMm: Int?, dyMm: Int?, xMm: Int?, yMm: Int?)] = []
                for entry in arr {
                    guard let obj = entry.objectValue,
                          let id = obj["id"]?.stringValue, !id.isEmpty else {
                        return .failure(.invalidParams("Each move requires a non-empty 'id'"))
                    }
                    let dx = obj["dx_mm"]?.intValue
                    let dy = obj["dy_mm"]?.intValue
                    let x = obj["x_mm"]?.intValue
                    let y = obj["y_mm"]?.intValue
                    guard (dx != nil && dy != nil) || (x != nil && y != nil) else {
                        return .failure(.invalidParams("Each move requires either (dx_mm, dy_mm) or (x_mm, y_mm)"))
                    }
                    list.append((id: id, dxMm: dx, dyMm: dy, xMm: x, yMm: y))
                }
                parsedMoves = list
            } else if let id = params["id"]?.stringValue ?? params["target"]?.stringValue,
                      !id.isEmpty,
                      let dx = params["dx_mm"]?.intValue,
                      let dy = params["dy_mm"]?.intValue {
                parsedMoves = [(id: id, dxMm: dx, dyMm: dy, xMm: nil, yMm: nil)]
            } else {
                return .failure(.invalidParams("Parameter 'moves' array (or 'id', 'dx_mm', 'dy_mm') is required"))
            }
            let res = backend.layoutMove(moves: parsedMoves)
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.updated", structural: false, payload: .object([:]))
            }
            return res
        case "layout.commit":
            guard let arr = params["moves"]?.arrayValue, !arr.isEmpty else {
                return .failure(.invalidParams("Parameter 'moves' must be a non-empty array"))
            }
            var parsed: [(id: String, xMm: Int, yMm: Int)] = []
            for entry in arr {
                guard let obj = entry.objectValue,
                      let id = obj["id"]?.stringValue, !id.isEmpty,
                      let x = obj["x_mm"]?.intValue,
                      let y = obj["y_mm"]?.intValue,
                      (-1_000_000...1_000_000).contains(x),
                      (-1_000_000...1_000_000).contains(y) else {
                    return .failure(.invalidParams("Each commit entry requires 'id', 'x_mm', and 'y_mm' within ±1,000,000"))
                }
                parsed.append((id: id, xMm: x, yMm: y))
            }
            let res = backend.layoutCommit(moves: parsed)
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.committed", structural: false, payload: .object([:]))
            }
            return res
        case "layout.undo":
            let res = backend.layoutUndo()
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.undone", structural: false, payload: .object([:]))
            }
            return res
        case "layout.set_seam_warp":
            guard let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameter 'enabled' (bool) is required"))
            }
            let res = backend.layoutSetSeamWarp(enabled: enabled)
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.seam_warp_changed", structural: false, payload: .object([
                    "enabled": .bool(enabled),
                ]))
            }
            return res
        case "layout.calibrate_start":
            let res = backend.layoutCalibrateStart()
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.calibration_started", structural: false, payload: .object([:]))
            }
            return res
        case "layout.calibrate_finish":
            let res = backend.layoutCalibrateFinish()
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.calibration_finished", structural: false, payload: .object([:]))
            }
            return res
        case "layout.calibrate_cancel":
            let res = backend.layoutCalibrateCancel()
            if case .success = res {
                emitEvent(topic: "layout", kind: "layout.calibration_cancelled", structural: false, payload: .object([:]))
            }
            return res

        // Physical Topology Graph
        case "topology.get":
            return encodeAsValue(backend.topologyGet())
        case "topology.merge":
            let ids = params["ids"]?.arrayValue?.compactMap(\.stringValue).filter { !$0.isEmpty }
            let suspectId = params["suspect_id"]?.stringValue ?? params["suspect_id"]?.intValue.map(String.init)
            guard (ids?.count == 2) || (suspectId != nil && !suspectId!.isEmpty) else {
                return .failure(.invalidParams("Provide either 'ids' (2 monitor IDs) or 'suspect_id'"))
            }
            let res = backend.topologyMerge(ids: ids, suspectId: suspectId)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.merged", structural: true, payload: .object([:]))
            }
            return res
        case "topology.separate":
            guard let suspectId = params["suspect_id"]?.stringValue ?? params["suspect_id"]?.intValue.map(String.init),
                  !suspectId.isEmpty else {
                return .failure(.invalidParams("Parameter 'suspect_id' is required"))
            }
            let res = backend.topologySeparate(suspectId: suspectId)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.separated", structural: true, payload: .object([
                    "suspect_id": .string(suspectId),
                ]))
            }
            return res
        case "topology.split":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty else {
                return .failure(.invalidParams("Parameter 'monitor_id' is required"))
            }
            let res = backend.topologySplit(monitorId: monitorId)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.split", structural: true, payload: .object([
                    "monitor_id": .string(monitorId),
                ]))
            }
            return res
        case "topology.wire":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty,
                  let portId = params["port_id"]?.stringValue, !portId.isEmpty,
                  let host = params["host"]?.stringValue?.lowercased(),
                  ["mac", "win", "none"].contains(host) else {
                return .failure(.invalidParams("Parameters 'monitor_id', 'port_id', and 'host' (mac|win|none) are required"))
            }
            let res = backend.topologyWire(monitorId: monitorId, portId: portId, host: host)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.wired", structural: false, payload: .object([
                    "monitor_id": .string(monitorId),
                    "port_id": .string(portId),
                    "host": .string(host),
                ]))
            }
            return res
        case "topology.activate":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty,
                  let portId = params["port_id"]?.stringValue, !portId.isEmpty else {
                return .failure(.invalidParams("Parameters 'monitor_id' and 'port_id' are required"))
            }
            let mode = params["mode"]?.stringValue?.lowercased() ?? "auto"
            guard ["auto", "hardware", "mark_only"].contains(mode) else {
                return .failure(.invalidParams("Invalid mode '\(mode)' (expected auto|hardware|mark_only)"))
            }
            let res = backend.topologyActivate(monitorId: monitorId, portId: portId, mode: mode)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.port_activated", structural: false, payload: .object([
                    "monitor_id": .string(monitorId),
                    "port_id": .string(portId),
                ]))
            }
            return res
        case "topology.set_brightness":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty,
                  let value = params["value"]?.intValue, (0...100).contains(value) else {
                return .failure(.invalidParams("Parameters 'monitor_id' and 'value' (0..100) are required"))
            }
            let res = backend.topologySetBrightness(monitorId: monitorId, value: value)
            if case .success = res {
                emitEvent(topic: "display", kind: "topology.brightness_changed", structural: false, payload: .object([
                    "monitor_id": .string(monitorId),
                    "brightness": .int(Int64(value)),
                ]))
            }
            return res
        case "topology.port_add":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty else {
                return .failure(.invalidParams("Parameter 'monitor_id' is required"))
            }
            let kind = params["kind"]?.stringValue?.lowercased() ?? "hdmi"
            guard ["hdmi", "dp", "usbc", "other"].contains(kind) else {
                return .failure(.invalidParams("Invalid port kind '\(kind)' (expected hdmi|dp|usbc|other)"))
            }
            let label = params["label"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines)
            let res = backend.topologyPortAdd(monitorId: monitorId, kind: kind, label: label)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.port_added", structural: true, payload: .object([
                    "monitor_id": .string(monitorId),
                ]))
            }
            return res
        case "topology.port_label":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty,
                  let portId = params["port_id"]?.stringValue, !portId.isEmpty,
                  let label = params["label"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !label.isEmpty else {
                return .failure(.invalidParams("Parameters 'monitor_id', 'port_id', and non-empty 'label' are required"))
            }
            return backend.topologyPortLabel(monitorId: monitorId, portId: portId, label: label)
        case "topology.port_remove":
            guard let monitorId = params["monitor_id"]?.stringValue, !monitorId.isEmpty,
                  let portId = params["port_id"]?.stringValue, !portId.isEmpty else {
                return .failure(.invalidParams("Parameters 'monitor_id' and 'port_id' are required"))
            }
            let res = backend.topologyPortRemove(monitorId: monitorId, portId: portId)
            if case .success = res {
                emitEvent(topic: "layout", kind: "topology.port_removed", structural: true, payload: .object([
                    "monitor_id": .string(monitorId),
                    "port_id": .string(portId),
                ]))
            }
            return res

        // Peer Collaboration
        case "peer.status":
            return encodeAsValue(backend.peerStatus())
        case "peer.scan":
            return backend.peerScan().flatMap { encodeAsValue($0) }
        case "peer.connect":
            let hostId = params["host_id"]?.stringValue
            let address = params["address"]?.stringValue
            let fallbackTarget = params["target"]?.stringValue
            guard (hostId?.isEmpty == false) || (address?.isEmpty == false) || (fallbackTarget?.isEmpty == false) else {
                return .failure(.invalidParams("Provide 'host_id' or 'address'"))
            }
            let resolvedHostId = hostId ?? (fallbackTarget?.hasPrefix("host:") == true ? fallbackTarget : nil)
            let resolvedAddress = address ?? (resolvedHostId == nil ? fallbackTarget : nil)
            return backend.peerConnect(hostId: resolvedHostId, address: resolvedAddress)
        case "peer.approve":
            return backend.peerApprove(hostId: params["host_id"]?.stringValue)
        case "peer.reject":
            return backend.peerReject(hostId: params["host_id"]?.stringValue)
        case "peer.disconnect":
            return backend.peerDisconnect(hostId: params["host_id"]?.stringValue)
        case "peer.reconnect":
            return backend.peerReconnect(hostId: params["host_id"]?.stringValue)
        case "peer.resume_slot":
            guard let slot = params["slot"]?.stringValue ?? params["host_id"]?.stringValue, !slot.isEmpty else {
                return .failure(.invalidParams("Parameter 'slot' is required"))
            }
            return backend.peerResumeSlot(slot: slot)
        case "peer.forget":
            guard let hostId = params["host_id"]?.stringValue, !hostId.isEmpty else {
                return .failure(.invalidParams("Parameter 'host_id' is required"))
            }
            return backend.peerForget(hostId: hostId)
        case "peer.ddc_pull":
            guard let displayId = params["display_id"]?.stringValue ?? params["target"]?.stringValue, !displayId.isEmpty else {
                return .failure(.invalidParams("Parameter 'display_id' is required"))
            }
            let resolvedId = (try? resolveSingle(displayId).get().id) ?? displayId
            return backend.peerDdcPull(displayId: resolvedId)
        case "peer.ddc_push":
            guard let displayId = params["display_id"]?.stringValue ?? params["target"]?.stringValue, !displayId.isEmpty else {
                return .failure(.invalidParams("Parameter 'display_id' is required"))
            }
            let inputStr = params["input"]?.stringValue ?? params["input"]?.intValue.map(String.init)
            let resolvedId = (try? resolveSingle(displayId).get().id) ?? displayId
            return backend.peerDdcPush(displayId: resolvedId, input: inputStr)

        // Software KVM
        case "kvm.status":
            return encodeAsValue(backend.kvmStatus())
        case "kvm.set_crossing":
            guard let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameter 'enabled' (bool) is required"))
            }
            let res = backend.kvmSetCrossing(enabled: enabled)
            if case .success = res {
                emitEvent(topic: "kvm", kind: "kvm.crossing_changed", structural: false, payload: .object([
                    "enabled": .bool(enabled),
                ]))
            }
            return res
        case "kvm.set_lock":
            guard let locked = params["locked"]?.boolValue else {
                return .failure(.invalidParams("Parameter 'locked' (bool) is required"))
            }
            let res = backend.kvmSetLock(locked: locked)
            if case .success = res {
                emitEvent(topic: "kvm", kind: "kvm.lock_changed", structural: false, payload: .object([
                    "locked": .bool(locked),
                ]))
            }
            return res
        case "kvm.reclaim":
            return backend.kvmReclaim()
        case "kvm.set_focus_follow":
            guard let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameter 'enabled' (bool) is required"))
            }
            return backend.kvmSetFocusFollow(enabled: enabled)
        case "kvm.set_mouse_speed":
            guard let percent = params["percent"]?.intValue, (25...200).contains(percent) else {
                return .failure(.invalidParams("Parameter 'percent' (25..200) is required"))
            }
            return backend.kvmSetMouseSpeed(peerId: params["peer_id"]?.stringValue, percent: percent)
        case "kvm.focus_host":
            guard let hostId = params["host_id"]?.stringValue, !hostId.isEmpty else {
                return .failure(.invalidParams("Parameter 'host_id' is required"))
            }
            return backend.kvmFocusHost(hostId: hostId)

        // Clipboard (Engine-Owned 10-item history)
        case "clipboard.status":
            return encodeAsValue(backend.clipboardStatus(redactSensitiveForAgent: enforcedActor == .agent))
        case "clipboard.history":
            let limit = params["limit"]?.intValue
            if let limit, limit < 0 {
                return .failure(.invalidParams("Parameter 'limit' must be >= 0"))
            }
            return backend.clipboardHistory(limit: limit)
        case "clipboard.set_enabled":
            guard let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameter 'enabled' (bool) is required"))
            }
            let res = backend.clipboardSetEnabled(enabled: enabled)
            if case .success = res {
                emitEvent(topic: "clipboard", kind: "clipboard.enabled_changed", structural: false, payload: .object([
                    "enabled": .bool(enabled),
                ]))
            }
            return res
        case "clipboard.set_paste_dir":
            guard let path = params["path"]?.stringValue else {
                return .failure(.invalidParams("Parameter 'path' is required"))
            }
            return backend.clipboardSetPasteDir(path: path)
        case "clipboard.paste_armed":
            return backend.clipboardPasteArmed(destDir: params["dest_dir"]?.stringValue)
        case "clipboard.discard_armed":
            return backend.clipboardDiscardArmed()
        case "clipboard.copy_item":
            guard let entryId = params["entry_id"]?.stringValue, !entryId.isEmpty else {
                return .failure(.invalidParams("Parameter 'entry_id' is required"))
            }
            return backend.clipboardCopyItem(entryId: entryId)
        case "clipboard.clear_history":
            let res = backend.clipboardClearHistory()
            if case .success = res {
                emitEvent(topic: "clipboard", kind: "clipboard.history_cleared", structural: false, payload: .object([:]))
            }
            return res
        case "clipboard.open_paste_dir":
            return backend.clipboardOpenPasteDir(path: params["path"]?.stringValue)

        // File Transfers (Engine-Owned 20-item archive)
        case "transfer.list":
            let includeFinished = params["include_finished"]?.boolValue ?? true
            return encodeAsValue(backend.transferList(includeFinished: includeFinished))
        case "transfer.pause":
            guard let transferId = params["transfer_id"]?.stringValue, !transferId.isEmpty else {
                return .failure(.invalidParams("Parameter 'transfer_id' is required"))
            }
            return backend.transferPause(transferId: transferId)
        case "transfer.resume":
            guard let transferId = params["transfer_id"]?.stringValue, !transferId.isEmpty else {
                return .failure(.invalidParams("Parameter 'transfer_id' is required"))
            }
            return backend.transferResume(transferId: transferId)
        case "transfer.cancel":
            guard let transferId = params["transfer_id"]?.stringValue, !transferId.isEmpty else {
                return .failure(.invalidParams("Parameter 'transfer_id' is required"))
            }
            return backend.transferCancel(transferId: transferId)
        case "transfer.dismiss":
            guard let transferId = params["transfer_id"]?.stringValue, !transferId.isEmpty else {
                return .failure(.invalidParams("Parameter 'transfer_id' is required"))
            }
            return backend.transferDismiss(transferId: transferId)
        case "transfer.reveal":
            guard let transferId = params["transfer_id"]?.stringValue, !transferId.isEmpty else {
                return .failure(.invalidParams("Parameter 'transfer_id' is required"))
            }
            return backend.transferReveal(transferId: transferId)

        // Cross-Device Audio
        case "audio.status":
            return encodeAsValue(backend.audioStatus())
        case "audio.rescan":
            return backend.audioRescan()
        case "audio.calibrate":
            return backend.audioCalibrate(endpointId: params["endpoint_id"]?.stringValue)
        case "audio.disconnect_output":
            guard let endpointId = params["endpoint_id"]?.stringValue, !endpointId.isEmpty else {
                return .failure(.invalidParams("Parameter 'endpoint_id' is required"))
            }
            return backend.audioDisconnectOutput(endpointId: endpointId)
        case "audio.set_route":
            guard let sourceId = params["source_id"]?.stringValue, !sourceId.isEmpty,
                  let targetId = params["target_id"]?.stringValue, !targetId.isEmpty,
                  let enabled = params["enabled"]?.boolValue else {
                return .failure(.invalidParams("Parameters 'source_id', 'target_id', and 'enabled' (bool) are required"))
            }
            let res = backend.audioSetRoute(sourceId: sourceId, targetId: targetId, enabled: enabled)
            if case .success = res {
                emitEvent(topic: "audio", kind: "audio.route_changed", structural: false, payload: .object([
                    "source_id": .string(sourceId),
                    "target_id": .string(targetId),
                    "enabled": .bool(enabled),
                ]))
            }
            return res
        case "audio.set_volume":
            guard let targetId = params["target_id"]?.stringValue, !targetId.isEmpty,
                  let volume = params["volume"]?.intValue, (0...100).contains(volume) else {
                return .failure(.invalidParams("Parameters 'target_id' and 'volume' (0..100) are required"))
            }
            let res = backend.audioSetVolume(targetId: targetId, volume: volume)
            if case .success = res {
                emitEvent(topic: "audio", kind: "audio.volume_changed", structural: false, payload: .object([
                    "target_id": .string(targetId),
                    "volume": .int(Int64(volume)),
                ]))
            }
            return res
        case "audio.set_mute":
            guard let targetId = params["target_id"]?.stringValue, !targetId.isEmpty,
                  let muted = params["muted"]?.boolValue else {
                return .failure(.invalidParams("Parameters 'target_id' and 'muted' (bool) are required"))
            }
            let res = backend.audioSetMute(targetId: targetId, muted: muted)
            if case .success = res {
                emitEvent(topic: "audio", kind: "audio.mute_changed", structural: false, payload: .object([
                    "target_id": .string(targetId),
                    "muted": .bool(muted),
                ]))
            }
            return res
        case "audio.set_focus":
            guard let targetId = params["target_id"]?.stringValue ?? params["endpoint_id"]?.stringValue,
                  !targetId.isEmpty else {
                return .failure(.invalidParams("Parameter 'target_id' is required"))
            }
            return backend.audioSetFocus(targetId: targetId)
        case "audio.set_options":
            let aec = params["aec"]?.boolValue
            let captureKeys = params["capture_keys"]?.boolValue
            let routingMode = params["routing_mode"]?.stringValue?.lowercased()
            if let routingMode, !["follow_active_output", "always_cursor_monitor"].contains(routingMode) {
                return .failure(.invalidParams("Invalid routing_mode '\(routingMode)'"))
            }
            let viewMode = params["view_mode"]?.stringValue?.lowercased()
            if let viewMode, !["tape", "matrix", "dial"].contains(viewMode) {
                return .failure(.invalidParams("Invalid view_mode '\(viewMode)'"))
            }
            let showInPanel = params["show_in_panel"]?.boolValue
            let endpointId = params["endpoint_id"]?.stringValue
            let offsetMs = params["offset_ms"]?.doubleValue
            if let offsetMs, (!offsetMs.isFinite || !(-5000.0...5000.0).contains(offsetMs)) {
                return .failure(.invalidParams("Parameter 'offset_ms' must be finite and within -5000..5000"))
            }
            return backend.audioSetOptions(
                aec: aec,
                captureKeys: captureKeys,
                routingMode: routingMode,
                viewMode: viewMode,
                showInPanel: showInPanel,
                endpointId: endpointId,
                offsetMs: offsetMs
            )

        // Global Hotkeys
        case "hotkey.list":
            return encodeAsValue(backend.hotkeyList())
        case "hotkey.set":
            guard let slot = params["slot"]?.stringValue?.lowercased(), !slot.isEmpty,
                  let combo = params["combo"]?.stringValue, !combo.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                return .failure(.invalidParams("Parameters 'slot' and 'combo' are required"))
            }
            return backend.hotkeySet(slot: slot, combo: combo, target: params["target"]?.stringValue)
        case "hotkey.clear":
            guard let slot = params["slot"]?.stringValue?.lowercased(), !slot.isEmpty else {
                return .failure(.invalidParams("Parameter 'slot' is required"))
            }
            return backend.hotkeyClear(slot: slot)
        case "hotkey.reset":
            return backend.hotkeyReset(slot: params["slot"]?.stringValue?.lowercased())

        // Diagnostics & Logs
        case "diag.report":
            let includeCompat = params["include_display_compat"]?.boolValue ?? false
            return backend.diagReport(includeDisplayCompat: includeCompat)
        case "diag.export":
            return backend.diagExport(outputPath: params["output_path"]?.stringValue)
        case "diag.clear_logs":
            return backend.diagClearLogs()
        case "diag.open_logs":
            return backend.diagOpenLogs()

        // Software Updater
        case "update.status":
            return encodeAsValue(backend.updateStatus())
        case "update.check":
            return backend.updateCheck().flatMap { encodeAsValue($0) }
        case "update.install":
            let allowCertChange = params["allow_cert_change"]?.boolValue ?? false
            return backend.updateInstall(allowCertChange: allowCertChange)
        case "update.cancel":
            return backend.updateCancel()

        // AI Agent Gate & Keyed-BLAKE3 Audit Chain (STRICT §4.2)
        case "agent.status":
            return encodeAsValue(backend.agentStatus())
        case "agent.set_off":
            let res = backend.agentSetOff(reason: params["reason"]?.stringValue)
            if case .success = res {
                emitEvent(topic: "agent", kind: "agent.auth_changed", structural: false, payload: .object([
                    "auth_level": .string("off"),
                ]))
            }
            return res
        case "agent.pause":
            let res = backend.agentPause(reason: params["reason"]?.stringValue)
            if case .success = res {
                emitEvent(topic: "agent", kind: "agent.paused", structural: false, payload: .object([:]))
            }
            return res
        case "agent.revoke":
            let res = backend.agentRevoke(reason: params["reason"]?.stringValue)
            if case .success = res {
                emitEvent(topic: "agent", kind: "agent.revoked", structural: false, payload: .object([:]))
            }
            return res
        case "agent.request_elevation":
            guard let rawLevel = params["target_level"]?.stringValue?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
                  ["observe", "observe_only", "interactive"].contains(rawLevel) else {
                return .failure(.invalidParams("Parameter 'target_level' must be 'observe', 'observe_only', or 'interactive'"))
            }
            // STRICT §4.2: NEVER synthesize USER_CONFIRMED or elevate from RPC/CLI!
            return backend.agentRequestElevation(targetLevel: rawLevel, reason: params["reason"]?.stringValue)
        case "agent.request_resume":
            // STRICT §4.2: NEVER synthesize USER_CONFIRMED or resume from RPC/CLI!
            return backend.agentRequestResume(reason: params["reason"]?.stringValue)
        case "agent.audit_export":
            return backend.agentAuditExport(outputPath: params["output_path"]?.stringValue)
        case "agent.audit_verify":
            return backend.agentAuditVerify(path: params["path"]?.stringValue).flatMap { encodeAsValue($0) }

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
                .string("ui"),
                .string("ui_directives"),
                .string("display"),
                .string("layout"),
                .string("topology"),
                .string("peer"),
                .string("kvm"),
                .string("clipboard"),
                .string("transfer"),
                .string("audio"),
                .string("hotkey"),
                .string("diag"),
                .string("update"),
                .string("agent"),
                .string("state"),
                .string("events"),
                .string("snapshot_v1"),
            ]),
        ]))
    }

    private func handleStateSnapshot(
        params: [String: AnyCodableValue],
        redactSensitiveForAgent: Bool = false
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let requestedDomains: Set<String>?
        if let raw = params["domains"]?.arrayValue {
            requestedDomains = Set(raw.compactMap(\.stringValue).map { $0.lowercased() })
        } else {
            requestedDomains = nil
        }
        return backend.canonicalSnapshot(
            domains: requestedDomains,
            seq: lastEventSeq,
            structuralRev: structuralRev,
            redactSensitiveForAgent: redactSensitiveForAgent
        )
    }

    private func handleEventsSubscribe(
        params: [String: AnyCodableValue],
        subscriberId: String,
        redactSensitiveForAgent: Bool = false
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
           case .success(let snap) = handleStateSnapshot(params: [:], redactSensitiveForAgent: redactSensitiveForAgent) {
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
