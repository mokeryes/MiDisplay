import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - M5 / M3 / M4 / Phase 5 Rollout Backend Toggle

/// 跨屏键鼠协同与显示拓扑引擎后端选择：
/// - `.rustCoreV3`: Phase 3 默认后端，由 `core-rs` (`MiDisplayCoreFFI`) 提供 M5 对称 KVM 状态机、M3/M4 DisplaySync 与 Phase 5 AI 安全门禁；
/// - `.legacy`: 保留纯 Swift 旧版实现，用于一键回退与 A/B 对比。
///
/// 支持环境变量 `MIDISPLAY_KVM_BACKEND` 覆盖（`legacy`/`v2`/`0`/`false` → `.legacy`；`rust`/`rust_core_v3`/`v3`/`1`/`true` → `.rustCoreV3`）。
public enum KvmEngineBackend: String, Equatable, Hashable, Sendable {
    case legacy
    case rustCoreV3

    public static let environmentVariableName = "MIDISPLAY_KVM_BACKEND"

    public static func resolve(
        defaults: UserDefaults = .standard,
        env: [String: String] = ProcessInfo.processInfo.environment
    ) -> KvmEngineBackend {
        KvmEngineV3Config.resolveBackend(defaults: defaults, env: env)
    }
}

/// `KvmEngineV3` 灰度开关配置：
/// - 持久化 `UserDefaults` 主键：`"MiDisplay.synergy.kvmEngineV3Enabled"`（默认 `true` → `.rustCoreV3`）；
/// - 环境变量 `MIDISPLAY_KVM_BACKEND` 优先级高于 `UserDefaults`。
public struct KvmEngineV3Config: Sendable {
    public static let userDefaultsKey = "MiDisplay.synergy.kvmEngineV3Enabled"
    public static let environmentVariableName = KvmEngineBackend.environmentVariableName

    public static func resolveBackend(
        defaults: UserDefaults = .standard,
        env: [String: String] = ProcessInfo.processInfo.environment
    ) -> KvmEngineBackend {
        if let raw = env[environmentVariableName]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
           !raw.isEmpty {
            switch raw {
            case "legacy", "v2", "swift", "0", "false", "off":
                return .legacy
            case "rust", "rust_core_v3", "rustcorev3", "v3", "1", "true", "on":
                return .rustCoreV3
            default:
                break
            }
        }
        if let stored = defaults.object(forKey: userDefaultsKey) as? Bool {
            return stored ? .rustCoreV3 : .legacy
        }
        return .rustCoreV3
    }

    public static func resolve(
        defaults: UserDefaults = .standard,
        env: [String: String] = ProcessInfo.processInfo.environment
    ) -> Bool {
        resolveBackend(defaults: defaults, env: env) == .rustCoreV3
    }

    public static func isEnabled(in defaults: UserDefaults = .standard) -> Bool {
        resolve(defaults: defaults)
    }

    public static func setEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: userDefaultsKey)
    }
}

// MARK: - Frozen Phase 3 FFI Constants (matching core-rs)

public enum KvmPoolModeCode {
    public static let locked: UInt8 = 0
    public static let pooledOpen: UInt8 = 1
    public static let pooledCursorLocked: UInt8 = 2
}

public enum KvmHostOsKind {
    public static let macOs: UInt8 = 0
    public static let windows: UInt8 = 1
    public static let linux: UInt8 = 2
    public static let ohos: UInt8 = 3

    public static func from(osTag: String) -> UInt8 {
        switch osTag.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "mac", "macos", "darwin", "osx":
            return macOs
        case "win", "windows", "win32":
            return windows
        case "linux":
            return linux
        case "ohos", "harmony", "harmonyos":
            return ohos
        default:
            return windows
        }
    }
}

public enum MdLocalHidKind {
    public static let mouseMoveAbs: UInt8 = 1
    public static let mouseMoveRel: UInt8 = 2
    public static let mouseButton: UInt8 = 3
    public static let wheel: UInt8 = 4
    public static let keyDown: UInt8 = 5
    public static let keyUp: UInt8 = 6
}

public enum MdLocalHidFlag {
    public static let selfInjectedMagic: UInt32 = 0x4D49_4453
    public static let selfInjected: UInt32 = 1 << 0
    public static let touchpadSmooth: UInt32 = 1 << 1
    public static let elevatedDesktop: UInt32 = 1 << 2
    public static let keyRepeat: UInt32 = 1 << 3
}

public enum MdInjectKind {
    public static let moveRel: UInt8 = 1
    public static let moveAbsWarp: UInt8 = 2
    public static let mouseButton: UInt8 = 3
    public static let wheel: UInt8 = 4
    public static let keyHid: UInt8 = 5
    public static let keyUpSweep: UInt8 = 6
    public static let cursorVis: UInt8 = 7
}

public enum MdSensitiveBoundaryKind {
    public static let cleared: UInt8 = 0
    public static let winlogon: UInt8 = 1
    public static let screenSaver: UInt8 = 2
    public static let sessionLocked: UInt8 = 3
    public static let passwordField: UInt8 = 4
    public static let secureEventInput: UInt8 = 5
    public static let axSecureTextField: UInt8 = 6
}

// MARK: - Strongly-Typed JSON DTOs (mirroring display_sync_ctl.rs & kvm_ctl.rs)

public enum RustDisplayEdge: String, Codable, Equatable, Sendable {
    case left
    case right
    case top
    case bottom
}

public enum RustSeamAxis: String, Codable, Equatable, Sendable {
    case vertical
    case horizontal
}

public struct RustRectF64: Codable, Equatable, Sendable {
    public var x: Double
    public var y: Double
    public var width: Double
    public var height: Double

    public init(x: Double, y: Double, width: Double, height: Double) {
        self.x = x
        self.y = y
        self.width = width
        self.height = height
    }
}

public struct RustScreenPoint: Codable, Equatable, Sendable {
    public var x: Double
    public var y: Double

    public init(x: Double, y: Double) {
        self.x = x
        self.y = y
    }
}

public struct RustUnifiedDisplayNode: Codable, Equatable, Sendable {
    public var hostId: String
    public var displayKey: String
    public var edidPnpId: [UInt8]
    public var edidSerial: UInt32
    public var widthMm: Double
    public var heightMm: Double
    public var xMm: Double
    public var yMm: Double
    public var boundsOs: RustRectF64
    public var pixelWidth: UInt32
    public var pixelHeight: UInt32
    public var rotationDeg: UInt16
    public var anchoredVcp60: UInt16?
    public var isActive: Bool

    enum CodingKeys: String, CodingKey {
        case hostId = "host_id"
        case displayKey = "display_key"
        case edidPnpId = "edid_pnp_id"
        case edidSerial = "edid_serial"
        case widthMm = "width_mm"
        case heightMm = "height_mm"
        case xMm = "x_mm"
        case yMm = "y_mm"
        case boundsOs = "bounds_os"
        case pixelSize = "pixel_size"
        case rotationDeg = "rotation_deg"
        case anchoredVcp60 = "anchored_vcp60"
        case isActive = "is_active"
    }

    public init(
        hostId: String,
        displayKey: String,
        edidPnpId: [UInt8] = [0x44, 0x45, 0x4C],
        edidSerial: UInt32 = 0,
        widthMm: Double,
        heightMm: Double,
        xMm: Double,
        yMm: Double,
        boundsOs: RustRectF64,
        pixelWidth: UInt32,
        pixelHeight: UInt32,
        rotationDeg: UInt16 = 0,
        anchoredVcp60: UInt16? = nil,
        isActive: Bool = true
    ) {
        self.hostId = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        self.displayKey = displayKey
        self.edidPnpId = edidPnpId.count == 3 ? edidPnpId : [0x55, 0x4E, 0x4B]
        self.edidSerial = edidSerial
        self.widthMm = widthMm
        self.heightMm = heightMm
        self.xMm = xMm
        self.yMm = yMm
        self.boundsOs = boundsOs
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.rotationDeg = rotationDeg
        self.anchoredVcp60 = anchoredVcp60
        self.isActive = isActive
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.displayKey = try c.decode(String.self, forKey: .displayKey)
        self.edidPnpId = try c.decode([UInt8].self, forKey: .edidPnpId)
        self.edidSerial = try c.decode(UInt32.self, forKey: .edidSerial)
        self.widthMm = try c.decode(Double.self, forKey: .widthMm)
        self.heightMm = try c.decode(Double.self, forKey: .heightMm)
        self.xMm = try c.decode(Double.self, forKey: .xMm)
        self.yMm = try c.decode(Double.self, forKey: .yMm)
        self.boundsOs = try c.decode(RustRectF64.self, forKey: .boundsOs)
        let pair = try c.decode([UInt32].self, forKey: .pixelSize)
        self.pixelWidth = pair.count > 0 ? pair[0] : 0
        self.pixelHeight = pair.count > 1 ? pair[1] : 0
        self.rotationDeg = try c.decode(UInt16.self, forKey: .rotationDeg)
        self.anchoredVcp60 = try c.decodeIfPresent(UInt16.self, forKey: .anchoredVcp60)
        self.isActive = try c.decode(Bool.self, forKey: .isActive)
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(hostId, forKey: .hostId)
        try c.encode(displayKey, forKey: .displayKey)
        let pnp: [UInt8] = edidPnpId.count == 3 ? edidPnpId : [0x55, 0x4E, 0x4B]
        try c.encode(pnp, forKey: .edidPnpId)
        try c.encode(edidSerial, forKey: .edidSerial)
        try c.encode(widthMm, forKey: .widthMm)
        try c.encode(heightMm, forKey: .heightMm)
        try c.encode(xMm, forKey: .xMm)
        try c.encode(yMm, forKey: .yMm)
        try c.encode(boundsOs, forKey: .boundsOs)
        try c.encode([pixelWidth, pixelHeight], forKey: .pixelSize)
        try c.encode(rotationDeg, forKey: .rotationDeg)
        try c.encodeIfPresent(anchoredVcp60, forKey: .anchoredVcp60)
        try c.encode(isActive, forKey: .isActive)
    }
}

public struct RustUnifiedWorkspaceLayout: Codable, Equatable, Sendable {
    public var layoutRevision: UInt64
    public var originHostId: String
    public var updatedAtMs: Int64
    public var nodes: [RustUnifiedDisplayNode]

    enum CodingKeys: String, CodingKey {
        case layoutRevision = "layout_revision"
        case originHostId = "origin_host_id"
        case updatedAtMs = "updated_at_ms"
        case nodes
    }

    public init(
        layoutRevision: UInt64,
        originHostId: String,
        updatedAtMs: Int64,
        nodes: [RustUnifiedDisplayNode]
    ) {
        self.layoutRevision = layoutRevision
        self.originHostId = RustAudioSyncRuntime.canonicalizeHostId(originHostId)
        self.updatedAtMs = updatedAtMs
        self.nodes = nodes
    }
}

public struct RustSmartMonitorPortBinding: Codable, Equatable, Sendable {
    public var smartMonitorId: String
    public var hostId: String
    public var displayKey: String
    public var port: UInt16

    enum CodingKeys: String, CodingKey {
        case smartMonitorId = "smart_monitor_id"
        case hostId = "host_id"
        case displayKey = "display_key"
        case port
    }

    public init(smartMonitorId: String, hostId: String, displayKey: String, port: UInt16) {
        self.smartMonitorId = smartMonitorId
        self.hostId = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        self.displayKey = displayKey
        self.port = port
    }
}

public struct RustSoftKvmSuppressionGate: Codable, Equatable, Sendable {
    public var crossedToPeer: Bool
    public var controlledByPeer: Bool
    public var hittingCrossDeviceSeam: Bool

    enum CodingKeys: String, CodingKey {
        case crossedToPeer = "crossed_to_peer"
        case controlledByPeer = "controlled_by_peer"
        case hittingCrossDeviceSeam = "hitting_cross_device_seam"
    }

    public init(
        crossedToPeer: Bool = false,
        controlledByPeer: Bool = false,
        hittingCrossDeviceSeam: Bool = false
    ) {
        self.crossedToPeer = crossedToPeer
        self.controlledByPeer = controlledByPeer
        self.hittingCrossDeviceSeam = hittingCrossDeviceSeam
    }
}

public struct RustLocalSeamWarpResult: Codable, Equatable, Sendable {
    public let sourceDisplayKey: String
    public let targetDisplayKey: String
    public let seamId: String
    public let axis: RustSeamAxis
    public let sourceEdge: RustDisplayEdge
    public let targetEdge: RustDisplayEdge
    public let mappedPhysicalMm: Double
    public let warpedPoint: RustScreenPoint
    public let originalPoint: RustScreenPoint
    public let deltaAlongSeamPx: Double

    enum CodingKeys: String, CodingKey {
        case sourceDisplayKey = "source_display_key"
        case targetDisplayKey = "target_display_key"
        case seamId = "seam_id"
        case axis
        case sourceEdge = "source_edge"
        case targetEdge = "target_edge"
        case mappedPhysicalMm = "mapped_physical_mm"
        case warpedPoint = "warped_point"
        case originalPoint = "original_point"
        case deltaAlongSeamPx = "delta_along_seam_px"
    }
}

public struct RustLocalSeamWarpResponse: Codable, Equatable, Sendable {
    public let warp: RustLocalSeamWarpResult?
    public let recommendedLocalWarp: Bool

    enum CodingKeys: String, CodingKey {
        case warp
        case recommendedLocalWarp = "recommended_local_warp"
    }
}

public struct RustEdgePortalGlowState: Codable, Equatable, Sendable {
    public let isVisible: Bool
    public let seamId: String?
    public let edge: RustDisplayEdge?
    public let alpha: Double
    public let perpendicularDistancePt: Double

    enum CodingKeys: String, CodingKey {
        case isVisible = "is_visible"
        case seamId = "seam_id"
        case edge
        case alpha
        case perpendicularDistancePt = "perpendicular_distance_pt"
    }
}

public struct RustDisplaySyncSnapshotSummary: Codable, Equatable, Sendable {
    public let layoutRevision: UInt64
    public let activeNodeCount: Int
    public let seamCount: Int
    public let calibrationActive: Bool
    public let pendingDdcRelays: Int
    public let autoDisconnectedCount: Int
    public let recommendedLocalWarp: Bool

    enum CodingKeys: String, CodingKey {
        case layoutRevision = "layout_revision"
        case activeNodeCount = "active_node_count"
        case seamCount = "seam_count"
        case calibrationActive = "calibration_active"
        case pendingDdcRelays = "pending_ddc_relays"
        case autoDisconnectedCount = "auto_disconnected_count"
        case recommendedLocalWarp = "recommended_local_warp"
    }
}

public enum RustCalibrationReason: String, Codable, Equatable, Sendable {
    case userStart = "user_start"
    case userCommit = "user_commit"
    case userCancel = "user_cancel"
    case abortSafety = "abort_safety"
}

public enum RustCalibrationAction: Equatable, Sendable, Encodable {
    case start(calibrationId: UInt32, activeDriverHostId: String, seamId: String, nowMs: Int64)
    case updateCursor(calibrationId: UInt32, visible: Bool, dragging: Bool, cursorXMm: Float, cursorYMm: Float)
    case adjustOffset(deltaMm: Double)
    case confirm(nowMs: Int64)
    case cancel(reason: RustCalibrationReason, nowMs: Int64)
    case status

    enum CodingKeys: String, CodingKey {
        case cmd
        case action
        case calibrationId = "calibration_id"
        case activeDriverHostId = "active_driver_host_id"
        case seamId = "seam_id"
        case nowMs = "now_ms"
        case visible
        case dragging
        case cursorXMm = "cursor_x_mm"
        case cursorYMm = "cursor_y_mm"
        case deltaMm = "delta_mm"
        case reason
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode("calibration", forKey: .cmd)
        switch self {
        case .start(let calibrationId, let activeDriverHostId, let seamId, let nowMs):
            try c.encode("start", forKey: .action)
            try c.encode(calibrationId, forKey: .calibrationId)
            try c.encode(RustAudioSyncRuntime.canonicalizeHostId(activeDriverHostId), forKey: .activeDriverHostId)
            try c.encode(seamId, forKey: .seamId)
            try c.encode(nowMs, forKey: .nowMs)
        case .updateCursor(let calibrationId, let visible, let dragging, let cursorXMm, let cursorYMm):
            try c.encode("update_cursor", forKey: .action)
            try c.encode(calibrationId, forKey: .calibrationId)
            try c.encode(visible, forKey: .visible)
            try c.encode(dragging, forKey: .dragging)
            try c.encode(cursorXMm, forKey: .cursorXMm)
            try c.encode(cursorYMm, forKey: .cursorYMm)
        case .adjustOffset(let deltaMm):
            try c.encode("adjust_offset", forKey: .action)
            try c.encode(deltaMm, forKey: .deltaMm)
        case .confirm(let nowMs):
            try c.encode("confirm", forKey: .action)
            try c.encode(nowMs, forKey: .nowMs)
        case .cancel(let reason, let nowMs):
            try c.encode("cancel", forKey: .action)
            try c.encode(reason, forKey: .reason)
            try c.encode(nowMs, forKey: .nowMs)
        case .status:
            try c.encode("status", forKey: .action)
        }
    }
}

public enum RustConnectedHostOs: String, Codable, Equatable, Sendable {
    case mac
    case win
    case linux
    case ohos
}

public enum RustDisplayTransportFamily: String, Codable, Equatable, Sendable {
    case hdmi
    case dp
}

public enum RustLinkedTransport: Equatable, Sendable, Encodable {
    case disconnected
    case connected(RustDisplayTransportFamily?)

    public func encode(to encoder: Encoder) throws {
        switch self {
        case .disconnected:
            var c = encoder.singleValueContainer()
            try c.encode("Disconnected")
        case .connected(let family):
            var c = encoder.container(keyedBy: CodingKeys.self)
            if let family {
                try c.encode(family.rawValue, forKey: .connected)
            } else {
                try c.encodeNil(forKey: .connected)
            }
        }
    }

    enum CodingKeys: String, CodingKey {
        case connected = "Connected"
    }
}

public struct RustPortHostLease: Codable, Equatable, Sendable {
    public var port: UInt16
    public var os: RustConnectedHostOs
    public var hostId: String?
    public var uptimeSec: UInt64?

    enum CodingKeys: String, CodingKey {
        case port
        case os
        case hostId = "host_id"
        case uptimeSec = "uptime_sec"
    }

    public init(port: UInt16, os: RustConnectedHostOs, hostId: String?, uptimeSec: UInt64? = nil) {
        self.port = port
        self.os = os
        self.hostId = hostId
        self.uptimeSec = uptimeSec
    }
}

public enum RustPortHostAttributionAction: Equatable, Sendable, Decodable {
    case none
    case claim(source: UInt16)
    case clear

    enum CodingKeys: String, CodingKey {
        case kind
        case source
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let kind = try c.decode(String.self, forKey: .kind)
        switch kind {
        case "none":
            self = .none
        case "claim":
            self = .claim(source: try c.decode(UInt16.self, forKey: .source))
        case "clear":
            self = .clear
        default:
            throw DecodingError.dataCorruptedError(
                forKey: .kind,
                in: c,
                debugDescription: "Unknown port host attribution action kind: \(kind)"
            )
        }
    }
}

public struct RustPortHostEvalResponse: Equatable, Sendable, Decodable {
    public let lockedLocalPort: UInt16?
    public let action: RustPortHostAttributionAction
    public let lockChanged: Bool
    public let portHosts: [UInt16: RustConnectedHostOs]

    enum CodingKeys: String, CodingKey {
        case lockedLocalPort = "locked_local_port"
        case action
        case lockChanged = "lock_changed"
        case portHosts = "port_hosts"
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.lockedLocalPort = try c.decodeIfPresent(UInt16.self, forKey: .lockedLocalPort)
        self.action = try c.decode(RustPortHostAttributionAction.self, forKey: .action)
        self.lockChanged = try c.decode(Bool.self, forKey: .lockChanged)
        let rawMap = try c.decode([String: RustConnectedHostOs].self, forKey: .portHosts)
        var parsed: [UInt16: RustConnectedHostOs] = [:]
        parsed.reserveCapacity(rawMap.count)
        for (k, v) in rawMap {
            if let port = UInt16(k) {
                parsed[port] = v
            }
        }
        self.portHosts = parsed
    }
}

public struct RustSystemDisplayDescriptor: Codable, Equatable, Sendable {
    public var displayId: UInt32
    public var isActive: Bool
    public var isPhysical: Bool
    public var isBuiltin: Bool

    enum CodingKeys: String, CodingKey {
        case displayId = "display_id"
        case isActive = "is_active"
        case isPhysical = "is_physical"
        case isBuiltin = "is_builtin"
    }

    public init(displayId: UInt32, isActive: Bool, isPhysical: Bool, isBuiltin: Bool) {
        self.displayId = displayId
        self.isActive = isActive
        self.isPhysical = isPhysical
        self.isBuiltin = isBuiltin
    }
}

public struct RustOffHostMonitorSnapshot: Codable, Equatable, Sendable {
    public var monitorId: String
    public var linkedDisplayId: UInt32?
    public var isOnline: Bool
    public var currentSource: UInt16?
    public var pendingLocalSwitchTarget: UInt16?
    public var lockedLocalPort: UInt16?
    public var pinnedLocalPort: UInt16?
    public var peerConfirmedActiveOnPeer: Bool

    enum CodingKeys: String, CodingKey {
        case monitorId = "monitor_id"
        case linkedDisplayId = "linked_display_id"
        case isOnline = "is_online"
        case currentSource = "current_source"
        case pendingLocalSwitchTarget = "pending_local_switch_target"
        case lockedLocalPort = "locked_local_port"
        case pinnedLocalPort = "pinned_local_port"
        case peerConfirmedActiveOnPeer = "peer_confirmed_active_on_peer"
    }

    public init(
        monitorId: String,
        linkedDisplayId: UInt32?,
        isOnline: Bool,
        currentSource: UInt16?,
        pendingLocalSwitchTarget: UInt16? = nil,
        lockedLocalPort: UInt16?,
        pinnedLocalPort: UInt16? = nil,
        peerConfirmedActiveOnPeer: Bool = false
    ) {
        self.monitorId = monitorId
        self.linkedDisplayId = linkedDisplayId
        self.isOnline = isOnline
        self.currentSource = currentSource
        self.pendingLocalSwitchTarget = pendingLocalSwitchTarget
        self.lockedLocalPort = lockedLocalPort
        self.pinnedLocalPort = pinnedLocalPort
        self.peerConfirmedActiveOnPeer = peerConfirmedActiveOnPeer
    }
}

public enum RustOffHostReconnectReason: String, Codable, Equatable, Sendable {
    case returnedToLocalHost = "returned_to_local_host"
    case featureDisabled = "feature_disabled"
    case offlineSafetyTimeout = "offline_safety_timeout"
    case monitorRemovedOrUnbound = "monitor_removed_or_unbound"
    case lostLocalPortAttribution = "lost_local_port_attribution"
    case topologyRebuildRequested = "topology_rebuild_requested"
}

public enum RustOffHostDisconnectAction: Equatable, Sendable, Decodable {
    case reconnect(monitorId: String, displayId: UInt32, reason: RustOffHostReconnectReason)
    case disconnect(monitorId: String, displayId: UInt32, localPort: UInt16, remoteSource: UInt16)

    enum CodingKeys: String, CodingKey {
        case reconnect = "Reconnect"
        case disconnect = "Disconnect"
    }

    private struct ReconnectBody: Decodable {
        let monitorId: String
        let displayId: UInt32
        let reason: RustOffHostReconnectReason

        enum CodingKeys: String, CodingKey {
            case monitorId = "monitor_id"
            case displayId = "display_id"
            case reason
        }
    }

    private struct DisconnectBody: Decodable {
        let monitorId: String
        let displayId: UInt32
        let localPort: UInt16
        let remoteSource: UInt16

        enum CodingKeys: String, CodingKey {
            case monitorId = "monitor_id"
            case displayId = "display_id"
            case localPort = "local_port"
            case remoteSource = "remote_source"
        }
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        if c.contains(.reconnect) {
            let body = try c.decode(ReconnectBody.self, forKey: .reconnect)
            self = .reconnect(monitorId: body.monitorId, displayId: body.displayId, reason: body.reason)
        } else if c.contains(.disconnect) {
            let body = try c.decode(DisconnectBody.self, forKey: .disconnect)
            self = .disconnect(
                monitorId: body.monitorId,
                displayId: body.displayId,
                localPort: body.localPort,
                remoteSource: body.remoteSource
            )
        } else {
            throw DecodingError.dataCorrupted(
                DecodingError.Context(codingPath: decoder.codingPath, debugDescription: "Unknown OffHostDisconnectAction")
            )
        }
    }
}

public struct RustOffHostAckResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let autoDisconnectedCount: Int

    enum CodingKeys: String, CodingKey {
        case ok
        case autoDisconnectedCount = "auto_disconnected_count"
    }
}

public struct RustOffHostEvalResponse: Equatable, Sendable, Decodable {
    public let actions: [RustOffHostDisconnectAction]
    public let nextWakeupDelayMs: Int64?
    public let autoDisconnectedCount: Int

    enum CodingKeys: String, CodingKey {
        case actions
        case nextWakeupDelayMs = "next_wakeup_delay_ms"
        case autoDisconnectedCount = "auto_disconnected_count"
    }
}

public struct RustDdcRelayRequest: Codable, Equatable, Sendable {
    public var requestId: UInt64
    public var pnpId: String
    public var serialNumber: UInt32
    public var targetDisplayKey: String
    public var vcpCode: UInt8
    public var targetValue: UInt16
    public var timeoutMs: UInt32

    enum CodingKeys: String, CodingKey {
        case requestId = "request_id"
        case pnpId = "pnp_id"
        case serialNumber = "serial_number"
        case targetDisplayKey = "target_display_key"
        case vcpCode = "vcp_code"
        case targetValue = "target_value"
        case timeoutMs = "timeout_ms"
    }

    public init(
        requestId: UInt64,
        pnpId: String,
        serialNumber: UInt32,
        targetDisplayKey: String,
        vcpCode: UInt8,
        targetValue: UInt16,
        timeoutMs: UInt32 = 2_500
    ) {
        self.requestId = requestId
        self.pnpId = pnpId
        self.serialNumber = serialNumber
        self.targetDisplayKey = targetDisplayKey
        self.vcpCode = vcpCode
        self.targetValue = targetValue
        self.timeoutMs = timeoutMs
    }
}

public struct RustDdcRelayAck: Codable, Equatable, Sendable {
    public let requestId: UInt64
    public let ok: Bool
    public let errorCode: String?
    public let errorMessage: String?
    public let matchedDisplayKey: String?
    public let appliedValue: UInt16?
    public let elapsedMs: UInt32

    enum CodingKeys: String, CodingKey {
        case requestId = "request_id"
        case ok
        case errorCode = "error_code"
        case errorMessage = "error_message"
        case matchedDisplayKey = "matched_display_key"
        case appliedValue = "applied_value"
        case elapsedMs = "elapsed_ms"
    }
}

public struct RustDdcMonitorDescriptor: Codable, Equatable, Sendable {
    public var hostId: String
    public var displayKey: String
    public var displayName: String
    public var pnpId: String
    public var serialNumber: UInt32
    public var isActive: Bool
    public var supportsDdcInput: Bool
    public var isSmartMonitor: Bool
    public var anchoredVcp60: UInt16?

    enum CodingKeys: String, CodingKey {
        case hostId = "host_id"
        case displayKey = "display_key"
        case displayName = "display_name"
        case pnpId = "pnp_id"
        case serialNumber = "serial_number"
        case isActive = "is_active"
        case supportsDdcInput = "supports_ddc_input"
        case isSmartMonitor = "is_smart_monitor"
        case anchoredVcp60 = "anchored_vcp60"
    }

    public init(
        hostId: String,
        displayKey: String,
        displayName: String,
        pnpId: String,
        serialNumber: UInt32,
        isActive: Bool,
        supportsDdcInput: Bool,
        isSmartMonitor: Bool,
        anchoredVcp60: UInt16?
    ) {
        self.hostId = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        self.displayKey = displayKey
        self.displayName = displayName
        self.pnpId = pnpId
        self.serialNumber = serialNumber
        self.isActive = isActive
        self.supportsDdcInput = supportsDdcInput
        self.isSmartMonitor = isSmartMonitor
        self.anchoredVcp60 = anchoredVcp60
    }
}

public enum RustDdcRelayOp: Equatable, Sendable, Encodable {
    case createRequest(targetHostId: String, request: RustDdcRelayRequest, nowMs: Int64)
    case handleIncoming(request: RustDdcRelayRequest, localMonitors: [RustDdcMonitorDescriptor], elapsedMs: UInt32 = 0)
    case processAck(ack: RustDdcRelayAck)
    case expireTimeouts(nowMs: Int64)
    case executeLocal(displayKey: String, vcpCode: UInt8, value: UInt16)

    enum CodingKeys: String, CodingKey {
        case cmd
        case op
        case targetHostId = "target_host_id"
        case request
        case nowMs = "now_ms"
        case localMonitors = "local_monitors"
        case elapsedMs = "elapsed_ms"
        case ack
        case displayKey = "display_key"
        case vcpCode = "vcp_code"
        case value
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode("ddc_relay", forKey: .cmd)
        switch self {
        case .createRequest(let targetHostId, let request, let nowMs):
            try c.encode("create_request", forKey: .op)
            try c.encode(RustAudioSyncRuntime.canonicalizeHostId(targetHostId), forKey: .targetHostId)
            try c.encode(request, forKey: .request)
            try c.encode(nowMs, forKey: .nowMs)
        case .handleIncoming(let request, let localMonitors, let elapsedMs):
            try c.encode("handle_incoming", forKey: .op)
            try c.encode(request, forKey: .request)
            try c.encode(localMonitors, forKey: .localMonitors)
            try c.encode(elapsedMs, forKey: .elapsedMs)
        case .processAck(let ack):
            try c.encode("process_ack", forKey: .op)
            try c.encode(ack, forKey: .ack)
        case .expireTimeouts(let nowMs):
            try c.encode("expire_timeouts", forKey: .op)
            try c.encode(nowMs, forKey: .nowMs)
        case .executeLocal(let displayKey, let vcpCode, let value):
            try c.encode("execute_local", forKey: .op)
            try c.encode(displayKey, forKey: .displayKey)
            try c.encode(vcpCode, forKey: .vcpCode)
            try c.encode(value, forKey: .value)
        }
    }
}

public struct RustDdcExecuteLocalResponse: Codable, Equatable, Sendable {
    public let ok: Bool
    public let error: String?
}

public struct RustWindowsKeySpec: Codable, Equatable, Sendable {
    public let scancode: UInt16
    public let extended: Bool
    public let vk: UInt16
}

public struct RustHidMapLookupResponse: Codable, Equatable, Sendable {
    public let found: Bool
    public let hidUsage: UInt16?
    public let name: String?
    public let macosKeycode: UInt16?
    public let windows: RustWindowsKeySpec?
    public let linuxEvdev: UInt16?
    public let ohosKeycode: Int32?

    enum CodingKeys: String, CodingKey {
        case found
        case hidUsage = "hid_usage"
        case name
        case macosKeycode = "macos_keycode"
        case windows
        case linuxEvdev = "linux_evdev"
        case ohosKeycode = "ohos_keycode"
    }
}

// MARK: - C Callback Context & Thunks

private final class SynergyCallbackContext {
    private let lock = NSLock()
    private var _onInjectReady: (() -> Void)?
    private var _ddcExecute: ((String, UInt8, UInt16) -> Int32)?

    init(
        onInjectReady: (() -> Void)?,
        ddcExecute: ((String, UInt8, UInt16) -> Int32)?
    ) {
        self._onInjectReady = onInjectReady
        self._ddcExecute = ddcExecute
    }

    var onInjectReady: (() -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onInjectReady
        }
        set {
            lock.lock()
            _onInjectReady = newValue
            lock.unlock()
        }
    }

    var ddcExecute: ((String, UInt8, UInt16) -> Int32)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _ddcExecute
        }
        set {
            lock.lock()
            _ddcExecute = newValue
            lock.unlock()
        }
    }

    func clear() {
        lock.lock()
        _onInjectReady = nil
        _ddcExecute = nil
        lock.unlock()
    }

    func fireInjectReady() {
        let handler = onInjectReady
        handler?()
    }

    func fireDdcExecute(displayKey: String, vcpCode: UInt8, value: UInt16) -> Int32 {
        guard let handler = ddcExecute else {
            return -1
        }
        return handler(displayKey, vcpCode, value)
    }
}

private func synergyInjectReadyThunk(_ userData: UnsafeMutableRawPointer?) {
    guard let userData else { return }
    let ctx = Unmanaged<SynergyCallbackContext>.fromOpaque(userData).takeUnretainedValue()
    ctx.fireInjectReady()
}

private func synergyDdcExecuteThunk(
    _ userData: UnsafeMutableRawPointer?,
    _ displayKeyUtf8: UnsafePointer<CChar>?,
    _ vcpCode: UInt8,
    _ value: UInt16
) -> Int32 {
    guard let userData, let displayKeyUtf8 else { return -1 }
    let ctx = Unmanaged<SynergyCallbackContext>.fromOpaque(userData).takeUnretainedValue()
    let displayKey = String(cString: displayKeyUtf8)
    return ctx.fireDdcExecute(displayKey: displayKey, vcpCode: vcpCode, value: value)
}

// MARK: - Internal JSON Request Wrappers

private struct ApplyTopologyCommand: Encodable {
    let cmd = "apply_topology"
    let layout: RustUnifiedWorkspaceLayout
    let mergeLww: Bool
    let smartBindings: [RustSmartMonitorPortBinding]?

    enum CodingKeys: String, CodingKey {
        case cmd
        case layout
        case mergeLww = "merge_lww"
        case smartBindings = "smart_bindings"
    }
}

private struct LocalSeamWarpCommand: Encodable {
    let cmd = "local_seam_warp"
    let point: RustScreenPoint
    let nowMs: Int64
    let gate: RustSoftKvmSuppressionGate
    let ppiThreshold: Double?

    enum CodingKeys: String, CodingKey {
        case cmd
        case point
        case nowMs = "now_ms"
        case gate
        case ppiThreshold = "ppi_threshold"
    }
}

private struct EdgeGlowCommand: Encodable {
    let cmd = "edge_glow"
    let cursor: RustScreenPoint
    let localDisplayKey: String
    let isGlowAllowed: Bool

    enum CodingKeys: String, CodingKey {
        case cmd
        case cursor
        case localDisplayKey = "local_display_key"
        case isGlowAllowed = "is_glow_allowed"
    }
}

private struct PortHostEvalCommand: Encodable {
    let cmd = "port_host_eval"
    let monitorId: String
    let localHostId: String
    let localOs: RustConnectedHostOs
    let linkedTransport: RustLinkedTransport
    let currentSource: UInt16?
    let lockedLocalPort: UInt16?
    let rawLeases: [RustPortHostLease]
    let pluggedPorts: [UInt16]?
    let supportedPorts: [UInt16]?
    let allowDpToHdmiFallback: Bool

    enum CodingKeys: String, CodingKey {
        case cmd
        case monitorId = "monitor_id"
        case localHostId = "local_host_id"
        case localOs = "local_os"
        case linkedTransport = "linked_transport"
        case currentSource = "current_source"
        case lockedLocalPort = "locked_local_port"
        case rawLeases = "raw_leases"
        case pluggedPorts = "plugged_ports"
        case supportedPorts = "supported_ports"
        case allowDpToHdmiFallback = "allow_dp_to_hdmi_fallback"
    }
}

private struct OffHostEvalCommand: Encodable {
    let cmd = "off_host_eval"
    let featureEnabled: Bool
    let isTopologyRebuildActive: Bool
    let currentDisplays: [RustSystemDisplayDescriptor]
    let monitors: [RustOffHostMonitorSnapshot]
    let nowMs: Int64

    enum CodingKeys: String, CodingKey {
        case cmd
        case featureEnabled = "feature_enabled"
        case isTopologyRebuildActive = "is_topology_rebuild_active"
        case currentDisplays = "current_displays"
        case monitors
        case nowMs = "now_ms"
    }
}

private struct OffHostNoteManualOverrideCommand: Encodable {
    let cmd = "off_host_note_manual_override"
    let monitorId: String?
    let displayId: UInt32?
    let enabled: Bool
    let effectiveSource: UInt16?
    let effectiveLocalPort: UInt16?

    enum CodingKeys: String, CodingKey {
        case cmd
        case monitorId = "monitor_id"
        case displayId = "display_id"
        case enabled
        case effectiveSource = "effective_source"
        case effectiveLocalPort = "effective_local_port"
    }
}

private struct OffHostActionOutcomeCommand: Encodable {
    let cmd = "off_host_action_outcome"
    let monitorId: String
    let wasReconnect: Bool
    let succeeded: Bool
    let displayId: UInt32?
    let localPort: UInt16?
    let disconnectedAtMs: Int64?
    let nowMs: Int64

    enum CodingKeys: String, CodingKey {
        case cmd
        case monitorId = "monitor_id"
        case wasReconnect = "was_reconnect"
        case succeeded
        case displayId = "display_id"
        case localPort = "local_port"
        case disconnectedAtMs = "disconnected_at_ms"
        case nowMs = "now_ms"
    }
}

private struct SummaryCommand: Encodable {
    let cmd = "summary"
}

// MARK: - Thread-Safe RAII Bridge Wrapper over MiDisplayCoreFFI (Phase 3)

/// 线程安全的 `MdCoreRuntime` Phase 3 薄壳桥接（M5 Symmetric KVM + M3/M4 DisplaySync + Phase 5 AI Agent Safety Gate）。
/// - 使用 `NSRecursiveLock` 保护句柄，支持 `onInjectReady` / `ddcExecute` 同步重入（如回调内调用 `popInjectBatch()`）零死锁；
/// - `shutdown()` / `deinit` 严格按顺序执行 `md_core_shutdown` → `md_core_destroy` → 清空闭包并释放托管回调上下文，零悬空指针、零泄漏。
public final class RustSynergyBridge: @unchecked Sendable {
    public let hostId: String

    private let lock = NSRecursiveLock()
    private var handle: OpaquePointer?
    private let callbackContext: SynergyCallbackContext
    private var callbackContextPtr: UnsafeMutableRawPointer?

    public var onInjectReady: (() -> Void)? {
        get { callbackContext.onInjectReady }
        set { callbackContext.onInjectReady = newValue }
    }

    /// 硬件 DDC 执行器回调。注意：严禁在回调内调用 `DispatchQueue.main.sync`
    /// （否则当后台线程持有 `lock` 时会与主线程形成 AB-BA 死锁）。
    public var ddcExecute: ((_ displayKey: String, _ vcpCode: UInt8, _ value: UInt16) -> Int32)? {
        get { callbackContext.ddcExecute }
        set { callbackContext.ddcExecute = newValue }
    }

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
        engineV3Enabled: Bool = true,
        onInjectReady: (() -> Void)? = nil,
        ddcExecute: ((_ displayKey: String, _ vcpCode: UInt8, _ value: UInt16) -> Int32)? = nil
    ) {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        self.hostId = canonical

        let ctx = SynergyCallbackContext(onInjectReady: onInjectReady, ddcExecute: ddcExecute)
        self.callbackContext = ctx
        let retainedPtr = Unmanaged.passRetained(ctx).toOpaque()
        self.callbackContextPtr = retainedPtr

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
                    var vtable = MdShellVTable(
                        struct_size: MemoryLayout<MdShellVTable>.size,
                        seal_secret: nil,
                        unseal_secret: nil,
                        ddc_execute: synergyDdcExecuteThunk,
                        clipboard_write: nil
                    )
                    let createWithDir: (UnsafePointer<CChar>?) -> Int32 = { dataDirPtr in
                        withUnsafePointer(to: &vtable) { vtablePtr in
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
                                user_data: retainedPtr,
                                on_snapshot_changed: nil,
                                on_inject_ready: synergyInjectReadyThunk,
                                on_log: nil,
                                apply_socket_qos: nil,
                                now_mono_us_override: nil,
                                shell_vtable: vtablePtr
                            )
                            return md_core_create(&cfg, cbs, &outHandle)
                        }
                    }
                    if let dataDir, !dataDir.isEmpty {
                        return dataDir.withCString { createWithDir($0) }
                    }
                    return createWithDir(nil)
                }
            }
        }

        guard status == Int32(MD_OK.rawValue), let validHandle = outHandle else {
            ctx.clear()
            self.callbackContextPtr = nil
            Unmanaged<SynergyCallbackContext>.fromOpaque(retainedPtr).release()
            return nil
        }

        self.handle = validHandle

        if !engineV3Enabled {
            let toggleStatus = md_kvm_set_engine_v3_enabled(validHandle, 0)
            if toggleStatus != Int32(MD_OK.rawValue) {
                _ = md_core_shutdown(validHandle)
                md_core_destroy(validHandle)
                self.handle = nil
                ctx.clear()
                self.callbackContextPtr = nil
                Unmanaged<SynergyCallbackContext>.fromOpaque(retainedPtr).release()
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
        if let live {
            _ = md_core_shutdown(live)
            md_core_destroy(live)
        }
        let ctxPtr = callbackContextPtr
        callbackContextPtr = nil
        lock.unlock()

        callbackContext.clear()
        if let ctxPtr {
            Unmanaged<SynergyCallbackContext>.fromOpaque(ctxPtr).release()
        }
    }

    // MARK: - M5 Symmetric KVM APIs

    @discardableResult
    public func setEngineV3Enabled(_ enabled: Bool) -> Bool {
        withLiveHandle { live in
            md_kvm_set_engine_v3_enabled(live, enabled ? 1 : 0) == Int32(MD_OK.rawValue)
        } ?? false
    }

    @discardableResult
    public func setPoolMode(_ mode: UInt8) -> Bool {
        dispatchIntent(
            kind: UInt32(MD_INTENT_KVM_SET_POOL_MODE.rawValue),
            flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
            intArg0: Int64(mode)
        ) == Int32(MD_OK.rawValue)
    }

    @discardableResult
    public func focusHost(_ hostId: String) -> Bool {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        return dispatchIntent(
            kind: UInt32(MD_INTENT_KVM_FOCUS_HOST.rawValue),
            flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
            payload: Data(canonical.utf8)
        ) == Int32(MD_OK.rawValue)
    }

    @discardableResult
    public func setPollingRateHz(_ hz: UInt16) -> Bool {
        dispatchIntent(
            kind: UInt32(MD_INTENT_KVM_SET_POLLING_RATE.rawValue),
            flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
            intArg0: Int64(hz)
        ) == Int32(MD_OK.rawValue)
    }

    @discardableResult
    public func setCalibrationActive(_ active: Bool) -> Bool {
        dispatchIntent(
            kind: UInt32(MD_INTENT_DISPLAY_SET_CALIBRATION_ACTIVE.rawValue),
            flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue),
            intArg0: active ? 1 : 0
        ) == Int32(MD_OK.rawValue)
    }

    @discardableResult
    public func registerPeer(hostId: String, osKind: UInt8) -> Bool {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        return withLiveHandle { live in
            canonical.withCString { ptr in
                md_kvm_register_peer(live, ptr, osKind) == Int32(MD_OK.rawValue)
            }
        } ?? false
    }

    @discardableResult
    public func unregisterPeer(hostId: String) -> Bool {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        return withLiveHandle { live in
            canonical.withCString { ptr in
                md_kvm_unregister_peer(live, ptr) == Int32(MD_OK.rawValue)
            }
        } ?? false
    }

    @discardableResult
    public func updatePeerRtt(
        hostId: String,
        rttUs: UInt32,
        wired: Bool,
        lossPermille: UInt16
    ) -> Bool {
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(hostId)
        return withLiveHandle { live in
            canonical.withCString { ptr in
                md_kvm_update_peer_rtt(live, ptr, rttUs, wired ? 1 : 0, lossPermille)
                    == Int32(MD_OK.rawValue)
            }
        } ?? false
    }

    public func onLocalHidEvent(_ event: MdLocalHidEvent) -> Int32 {
        withLiveHandle { live in
            var copy = event
            return md_kvm_on_local_hid_event(live, &copy)
        } ?? Int32(MD_HOOK_PASS_THROUGH.rawValue)
    }

    public func popInjectBatch(maxCount: Int = 128) -> [MdInjectEvent] {
        guard maxCount > 0 else { return [] }
        let safeCap = min(maxCount, 1024)
        return withLiveHandle { live in
            var buffer = [MdInjectEvent](repeating: MdInjectEvent(), count: safeCap)
            var count: UInt32 = 0
            let status: Int32 = buffer.withUnsafeMutableBufferPointer { raw in
                md_kvm_pop_inject_batch(live, raw.baseAddress, UInt32(safeCap), &count)
            }
            guard status == Int32(MD_OK.rawValue), count > 0 else {
                return []
            }
            let clamped = min(Int(count), safeCap)
            return Array(buffer.prefix(clamped))
        } ?? []
    }

    @discardableResult
    public func ingestRemoteBatch(
        sourceHostId: String,
        bytes: Data,
        nowMonoUs: Int64 = RustSynergyBridge.currentMonotonicUs()
    ) -> Bool {
        guard !bytes.isEmpty else { return false }
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(sourceHostId)
        return withLiveHandle { live in
            canonical.withCString { hostPtr in
                bytes.withUnsafeBytes { rawBuf in
                    let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                    return md_kvm_ingest_remote_batch(live, hostPtr, ptr, rawBuf.count, nowMonoUs)
                        == Int32(MD_OK.rawValue)
                }
            }
        } ?? false
    }

    @discardableResult
    public func ingestMdk1(
        sourceHostId: String,
        bytes: Data,
        nowMonoUs: Int64 = RustSynergyBridge.currentMonotonicUs()
    ) -> Bool {
        guard !bytes.isEmpty else { return false }
        let canonical = RustAudioSyncRuntime.canonicalizeHostId(sourceHostId)
        return withLiveHandle { live in
            canonical.withCString { hostPtr in
                bytes.withUnsafeBytes { rawBuf in
                    let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                    return md_kvm_ingest_mdk1(live, hostPtr, ptr, rawBuf.count, nowMonoUs)
                        == Int32(MD_OK.rawValue)
                }
            }
        } ?? false
    }

    @discardableResult
    public func tick(
        nowMonoUs: Int64 = RustSynergyBridge.currentMonotonicUs(),
        nowUnifiedUs: Int64 = RustSynergyBridge.currentMonotonicUs()
    ) -> Bool {
        withLiveHandle { live in
            md_kvm_tick(live, nowMonoUs, nowUnifiedUs) == Int32(MD_OK.rawValue)
        } ?? false
    }

    public func hidMapLookup(requestJSON: Data) -> Data? {
        guard !requestJSON.isEmpty else { return nil }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status: Int32 = requestJSON.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                return md_kvm_hid_map_lookup_json(live, ptr, rawBuf.count, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue) else {
                return nil
            }
            return Self.copySliceData(slice)
        } ?? nil
    }

    public func hidMapLookupDecoded(requestJSON: Data) -> RustHidMapLookupResponse? {
        guard let data = hidMapLookup(requestJSON: requestJSON) else { return nil }
        return try? JSONDecoder().decode(RustHidMapLookupResponse.self, from: data)
    }

    // MARK: - M3/M4 DisplaySync APIs (md_display_command_json)

    public func displayCommand(requestJSON: Data) -> Data? {
        guard !requestJSON.isEmpty else { return nil }
        return withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status: Int32 = requestJSON.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                return md_display_command_json(live, ptr, rawBuf.count, &slice)
            }
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue) else {
                return nil
            }
            return Self.copySliceData(slice)
        } ?? nil
    }

    public func applyTopology(
        layout: RustUnifiedWorkspaceLayout,
        mergeLww: Bool = false,
        smartBindings: [RustSmartMonitorPortBinding]? = nil
    ) -> Data? {
        let cmd = ApplyTopologyCommand(
            layout: layout,
            mergeLww: mergeLww,
            smartBindings: smartBindings
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func localSeamWarp(
        point: RustScreenPoint,
        nowMs: Int64,
        gate: RustSoftKvmSuppressionGate = RustSoftKvmSuppressionGate(),
        ppiThreshold: Double? = nil
    ) -> Data? {
        let cmd = LocalSeamWarpCommand(
            point: point,
            nowMs: nowMs,
            gate: gate,
            ppiThreshold: ppiThreshold
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func localSeamWarpDecoded(
        point: RustScreenPoint,
        nowMs: Int64,
        gate: RustSoftKvmSuppressionGate = RustSoftKvmSuppressionGate(),
        ppiThreshold: Double? = nil
    ) -> RustLocalSeamWarpResponse? {
        guard let data = localSeamWarp(
            point: point,
            nowMs: nowMs,
            gate: gate,
            ppiThreshold: ppiThreshold
        ) else { return nil }
        return try? JSONDecoder().decode(RustLocalSeamWarpResponse.self, from: data)
    }

    public func edgeGlow(
        cursor: RustScreenPoint,
        localDisplayKey: String,
        isGlowAllowed: Bool = true
    ) -> Data? {
        let cmd = EdgeGlowCommand(
            cursor: cursor,
            localDisplayKey: localDisplayKey,
            isGlowAllowed: isGlowAllowed
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func edgeGlowDecoded(
        cursor: RustScreenPoint,
        localDisplayKey: String,
        isGlowAllowed: Bool = true
    ) -> RustEdgePortalGlowState? {
        guard let data = edgeGlow(
            cursor: cursor,
            localDisplayKey: localDisplayKey,
            isGlowAllowed: isGlowAllowed
        ) else { return nil }
        return try? JSONDecoder().decode(RustEdgePortalGlowState.self, from: data)
    }

    public func calibration(_ action: RustCalibrationAction) -> Data? {
        guard let req = try? JSONEncoder().encode(action) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func portHostEval(
        monitorId: String,
        localHostId: String,
        localOs: RustConnectedHostOs = .mac,
        linkedTransport: RustLinkedTransport,
        currentSource: UInt16?,
        lockedLocalPort: UInt16?,
        rawLeases: [RustPortHostLease],
        pluggedPorts: [UInt16]? = nil,
        supportedPorts: [UInt16]? = nil,
        allowDpToHdmiFallback: Bool = true
    ) -> Data? {
        let cmd = PortHostEvalCommand(
            monitorId: monitorId,
            localHostId: localHostId,
            localOs: localOs,
            linkedTransport: linkedTransport,
            currentSource: currentSource,
            lockedLocalPort: lockedLocalPort,
            rawLeases: rawLeases,
            pluggedPorts: pluggedPorts,
            supportedPorts: supportedPorts,
            allowDpToHdmiFallback: allowDpToHdmiFallback
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func portHostEvalDecoded(
        monitorId: String,
        localHostId: String,
        localOs: RustConnectedHostOs = .mac,
        linkedTransport: RustLinkedTransport,
        currentSource: UInt16?,
        lockedLocalPort: UInt16?,
        rawLeases: [RustPortHostLease],
        pluggedPorts: [UInt16]? = nil,
        supportedPorts: [UInt16]? = nil,
        allowDpToHdmiFallback: Bool = true
    ) -> RustPortHostEvalResponse? {
        guard let data = portHostEval(
            monitorId: monitorId,
            localHostId: localHostId,
            localOs: localOs,
            linkedTransport: linkedTransport,
            currentSource: currentSource,
            lockedLocalPort: lockedLocalPort,
            rawLeases: rawLeases,
            pluggedPorts: pluggedPorts,
            supportedPorts: supportedPorts,
            allowDpToHdmiFallback: allowDpToHdmiFallback
        ) else { return nil }
        return try? JSONDecoder().decode(RustPortHostEvalResponse.self, from: data)
    }

    public func offHostEval(
        featureEnabled: Bool,
        isTopologyRebuildActive: Bool = false,
        currentDisplays: [RustSystemDisplayDescriptor],
        monitors: [RustOffHostMonitorSnapshot],
        nowMs: Int64
    ) -> Data? {
        let cmd = OffHostEvalCommand(
            featureEnabled: featureEnabled,
            isTopologyRebuildActive: isTopologyRebuildActive,
            currentDisplays: currentDisplays,
            monitors: monitors,
            nowMs: nowMs
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func offHostEvalDecoded(
        featureEnabled: Bool,
        isTopologyRebuildActive: Bool = false,
        currentDisplays: [RustSystemDisplayDescriptor],
        monitors: [RustOffHostMonitorSnapshot],
        nowMs: Int64
    ) -> RustOffHostEvalResponse? {
        guard let data = offHostEval(
            featureEnabled: featureEnabled,
            isTopologyRebuildActive: isTopologyRebuildActive,
            currentDisplays: currentDisplays,
            monitors: monitors,
            nowMs: nowMs
        ) else { return nil }
        return try? JSONDecoder().decode(RustOffHostEvalResponse.self, from: data)
    }

    @discardableResult
    public func offHostNoteManualOverride(
        monitorId: String? = nil,
        displayId: UInt32? = nil,
        enabled: Bool,
        effectiveSource: UInt16? = nil,
        effectiveLocalPort: UInt16? = nil
    ) -> Data? {
        let cmd = OffHostNoteManualOverrideCommand(
            monitorId: monitorId,
            displayId: displayId,
            enabled: enabled,
            effectiveSource: effectiveSource,
            effectiveLocalPort: effectiveLocalPort
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    @discardableResult
    public func offHostNoteManualOverrideDecoded(
        monitorId: String? = nil,
        displayId: UInt32? = nil,
        enabled: Bool,
        effectiveSource: UInt16? = nil,
        effectiveLocalPort: UInt16? = nil
    ) -> RustOffHostAckResponse? {
        guard let data = offHostNoteManualOverride(
            monitorId: monitorId,
            displayId: displayId,
            enabled: enabled,
            effectiveSource: effectiveSource,
            effectiveLocalPort: effectiveLocalPort
        ) else { return nil }
        return try? JSONDecoder().decode(RustOffHostAckResponse.self, from: data)
    }

    @discardableResult
    public func offHostActionOutcome(
        monitorId: String,
        wasReconnect: Bool,
        succeeded: Bool,
        displayId: UInt32? = nil,
        localPort: UInt16? = nil,
        disconnectedAtMs: Int64? = nil,
        nowMs: Int64
    ) -> Data? {
        let cmd = OffHostActionOutcomeCommand(
            monitorId: monitorId,
            wasReconnect: wasReconnect,
            succeeded: succeeded,
            displayId: displayId,
            localPort: localPort,
            disconnectedAtMs: disconnectedAtMs,
            nowMs: nowMs
        )
        guard let req = try? JSONEncoder().encode(cmd) else { return nil }
        return displayCommand(requestJSON: req)
    }

    @discardableResult
    public func offHostActionOutcomeDecoded(
        monitorId: String,
        wasReconnect: Bool,
        succeeded: Bool,
        displayId: UInt32? = nil,
        localPort: UInt16? = nil,
        disconnectedAtMs: Int64? = nil,
        nowMs: Int64
    ) -> RustOffHostAckResponse? {
        guard let data = offHostActionOutcome(
            monitorId: monitorId,
            wasReconnect: wasReconnect,
            succeeded: succeeded,
            displayId: displayId,
            localPort: localPort,
            disconnectedAtMs: disconnectedAtMs,
            nowMs: nowMs
        ) else { return nil }
        return try? JSONDecoder().decode(RustOffHostAckResponse.self, from: data)
    }

    public func ddcRelay(_ op: RustDdcRelayOp) -> Data? {
        guard let req = try? JSONEncoder().encode(op) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func summary() -> Data? {
        guard let req = try? JSONEncoder().encode(SummaryCommand()) else { return nil }
        return displayCommand(requestJSON: req)
    }

    public func summaryDecoded() -> RustDisplaySyncSnapshotSummary? {
        guard let data = summary() else { return nil }
        return try? JSONDecoder().decode(RustDisplaySyncSnapshotSummary.self, from: data)
    }

    // MARK: - Phase 5 AI Agent Safety Gate & Snapshot POD APIs

    public func readSnapshotPod() -> MdCoreSnapshotPod? {
        withLiveHandle { live in
            var pod = MdCoreSnapshotPod()
            guard md_core_read_snapshot_pod(live, &pod) == Int32(MD_OK.rawValue) else {
                return nil
            }
            return pod
        } ?? nil
    }

    @discardableResult
    public func notifySensitiveBoundary(
        kind: UInt8,
        detail: String = "",
        nowMonoUs: Int64 = RustSynergyBridge.currentMonotonicUs()
    ) -> Bool {
        withLiveHandle { live in
            var detailCopy = detail
            return detailCopy.withUTF8 { buf in
                let ptr = buf.count == 0 ? nil : buf.baseAddress
                return md_agent_notify_sensitive_boundary(live, kind, ptr, buf.count, nowMonoUs)
                    == Int32(MD_OK.rawValue)
            }
        } ?? false
    }

    public func exportAuditJsonl() -> String? {
        withLiveHandle { live in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status = md_agent_export_audit_jsonl(live, &slice)
            defer { md_core_free_slice(slice) }
            guard status == Int32(MD_OK.rawValue) else {
                return nil
            }
            guard let data = Self.copySliceData(slice) else {
                return ""
            }
            return String(data: data, encoding: .utf8)
        } ?? nil
    }

    public func verifyAuditJsonl(_ jsonl: String) -> UInt32? {
        withLiveHandle { live in
            var copy = jsonl
            var validCount: UInt32 = 0
            let status: Int32 = copy.withUTF8 { buf in
                let ptr = buf.count == 0 ? nil : buf.baseAddress
                return md_agent_verify_audit_jsonl(live, ptr, buf.count, &validCount)
            }
            guard status == Int32(MD_OK.rawValue) else {
                return nil
            }
            return validCount
        } ?? nil
    }

    @discardableResult
    public func dispatchIntent(
        kind: UInt32,
        flags: UInt32,
        intArg0: Int64 = 0,
        intArg1: Int64 = 0,
        payload: Data = Data()
    ) -> Int32 {
        withLiveHandle { live in
            if payload.isEmpty {
                var intent = MdIntent(
                    kind: kind,
                    flags: flags,
                    int_arg0: intArg0,
                    int_arg1: intArg1,
                    payload_ptr: nil,
                    payload_len: 0
                )
                return md_core_dispatch_intent(live, &intent)
            }
            return payload.withUnsafeBytes { rawBuf in
                let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress
                var intent = MdIntent(
                    kind: kind,
                    flags: flags,
                    int_arg0: intArg0,
                    int_arg1: intArg1,
                    payload_ptr: ptr,
                    payload_len: rawBuf.count
                )
                return md_core_dispatch_intent(live, &intent)
            }
        } ?? Int32(MD_ERR_NOT_INITIALIZED.rawValue)
    }

    // MARK: - Monotonic Clock Helper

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

// Deployed v2 packets use a different event/flag namespace from the v3 agent channel.
enum RustNativeKvmBatch {
    static func decode(_ data: Data) -> KvmInputBatch? {
        withUnsafeTemporaryAllocation(of: MdV2Record.self, capacity: SoftKvmWireConstants.maxBatchEvents) { records in
            var header = MdV2Batch()
            let status = data.withUnsafeBytes { bytes in
                md_kvm_decode_v2(bytes.bindMemory(to: UInt8.self).baseAddress, bytes.count,
                                 &header, records.baseAddress, records.count)
            }
            guard status == 0, Int(header.count) <= records.count else { return nil }
            let flags = KvmBatchFlags(rawValue: header.flags)
            let timed = flags.contains(.hasTimingTrailer)
            var events: [KvmInputEvent] = []
            var offsets: [UInt32] = []
            events.reserveCapacity(Int(header.count))
            if timed { offsets.reserveCapacity(Int(header.count)) }
            for i in 0..<Int(header.count) {
                let r = records[i]
                guard let kind = KvmInputEventKind(rawValue: r.kind) else { return nil }
                events.append(.init(kind: kind, argU8: r.arg, code: r.code, valX: r.x, valY: r.y))
                if timed { offsets.append(r.offset_us) }
            }
            let trailer = timed ? KvmInputTimingTrailer(baseUnifiedTsUs: header.base_us,
                leaseStartUnifiedTsUs: header.lease_us, firstSourceSeq: header.first_seq, relOffsetUs: offsets) : nil
            return KvmInputBatch(sessionId: header.session_id, flags: flags, events: events, timingTrailer: trailer)
        }
    }
}
