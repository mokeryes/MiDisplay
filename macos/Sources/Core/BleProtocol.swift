import Foundation

/// 显示器某个物理输入口当前连接的主机操作系统（用于输入源磁贴上的 Apple / Windows 单色标识）
enum ConnectedHostOS: String, Codable, Equatable, CaseIterable, Sendable {
    case mac
    case win
}

enum BleProtocol {
    static let serviceUUID = "7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00"
    static let commandUUID = "7E3A0002-9B4C-4F12-A8D5-6C1E2B3A4D00"
    static let responseUUID = "7E3A0003-9B4C-4F12-A8D5-6C1E2B3A4D00"

    /// 显示器端 AUTH 防爆破锁定期间返回的错误码（与 BleControlService.java 保持一致）
    static let rateLimitedError = "rate_limited"
    /// 显示器端收到不合法参数时返回的错误码（旧版 APK 对扩展参数同样返回此错误）
    static let invalidArgumentError = "invalid_argument"
    /// 旧版显示器端 APK 收到未实现的新增指令时返回的错误码集合
    static let unknownCommandErrors: Set<String> = ["unknown_command", "unknown_cmd"]

    static func isUnknownCommandError(_ errorCode: String?) -> Bool {
        guard let errorCode else { return false }
        return unknownCommandErrors.contains(errorCode)
    }

    /// 解析 BLE Scan Response 中 4 字节设备短 ID（返回 8 位大写十六进制）
    static func decodeDeviceId(_ data: Data) -> String? {
        guard data.count == 4 else { return nil }
        return data.map { String(format: "%02X", $0) }.joined()
    }

    /// 校验 HPD 租约/脉冲指令允许的输入源 ID（0=当前活跃源，或 Redmi G Pro 27U 物理源 23/24/29/30）
    static func isValidHpdSource(_ source: Int) -> Bool {
        source == 0 || SourceItem.all.contains(where: { $0.id == source })
    }

    /// 端口租约允许的物理输入源（HDMI 1/2 = 23/24，DP / USB-C = 29/30）
    static let portHostSources: Set<Int> = [23, 24, 29, 30]

    static func isValidPortHostSource(_ source: Int) -> Bool {
        portHostSources.contains(source)
    }

    /// 主机 ID 令牌（`^[0-9A-Z_-]{4,16}$`），与 Android `PortHostRegistry` 严格对齐
    static let hostTokenLengthRange = 4...16

    static func isValidHostToken(_ token: String) -> Bool {
        hostTokenLengthRange.contains(token.utf8.count) && token.utf8.allSatisfy {
            ($0 >= 48 && $0 <= 57) || ($0 >= 65 && $0 <= 90) || $0 == 95 || $0 == 45
        }
    }

    enum CommandName: String, Decodable {
        case auth = "AUTH"
        case state = "STATE"
        case source = "SOURCE"
        case volume = "VOLUME"
        case mute = "MUTE"
        case backlight = "BACKLIGHT"
        case picmode = "PICMODE"
        case dimming = "DIMMING"
        case ping = "PING"
        case hpdHold = "HPD_HOLD"
        case hpdRelease = "HPD_RELEASE"
        case hpdPulse = "HPD_PULSE"
        case portHost = "PORT_HOST"
    }

    enum Command {
        case auth(String)
        case state, source(Int), volume(Int, showOsd: Bool = false), mute(showOsd: Bool = false), backlight(Int)
        case picmode(Int), dimming(Int)
        case ping
        case hpdHold(source: Int, leaseMs: Int)
        case hpdRelease(source: Int = 0)
        case hpdPulse(source: Int, holdMs: Int)
        case portHostClaim(source: Int, os: ConnectedHostOS, hostId: String)
        case portHostClear(source: Int = 0, hostId: String)

        /// 向后兼容无参 `.mute` 写法（等价于 `.mute(showOsd: false)`）
        static var mute: Self { .mute(showOsd: false) }
        /// 无参 `.hpdRelease` 便捷写法（等价于 `.hpdRelease(source: 0)`）
        static var hpdRelease: Self { .hpdRelease(source: 0) }

        static func pictureMode(_ mode: PictureMode, isHdr: Bool) -> Self {
            .picmode(mode.targetRawValue(isHdr: isHdr))
        }

        static func localDimming(_ level: LocalDimmingLevel) -> Self {
            .dimming(level.rawValue)
        }

        var name: CommandName {
            switch self {
            case .auth: return .auth
            case .state: return .state
            case .source: return .source
            case .volume: return .volume
            case .mute: return .mute
            case .backlight: return .backlight
            case .picmode: return .picmode
            case .dimming: return .dimming
            case .ping: return .ping
            case .hpdHold: return .hpdHold
            case .hpdRelease: return .hpdRelease
            case .hpdPulse: return .hpdPulse
            case .portHostClaim, .portHostClear: return .portHost
            }
        }

        func encode() throws -> Data {
            let argument: String?
            switch self {
            case .auth(let token):
                guard !token.isEmpty, !token.utf8.contains(where: { $0 < 32 || $0 == 127 })
                else { throw ProtocolError.invalidCommand }
                argument = token
            case .source(let id):
                guard SourceItem.all.contains(where: { $0.id == id })
                else { throw ProtocolError.invalidCommand }
                argument = String(id)
            case .volume(let value, let showOsd):
                guard (0...100).contains(value) else { throw ProtocolError.invalidCommand }
                argument = showOsd ? "\(value) 1" : String(value)
            case .mute(let showOsd):
                argument = showOsd ? "1" : nil
            case .backlight(let value):
                guard (0...100).contains(value) else { throw ProtocolError.invalidCommand }
                argument = String(value)
            case .picmode(let rawValue):
                guard PictureMode.isValidTargetRawValue(rawValue) else { throw ProtocolError.invalidCommand }
                argument = String(rawValue)
            case .dimming(let level):
                guard LocalDimmingLevel(rawValue: level) != nil else { throw ProtocolError.invalidCommand }
                argument = String(level)
            case .state, .ping:
                argument = nil
            case .hpdHold(let source, let leaseMs):
                guard BleProtocol.isValidHpdSource(source), (500...15_000).contains(leaseMs)
                else { throw ProtocolError.invalidCommand }
                argument = "\(source) \(leaseMs)"
            case .hpdRelease(let source):
                guard BleProtocol.isValidHpdSource(source)
                else { throw ProtocolError.invalidCommand }
                argument = String(source)
            case .hpdPulse(let source, let holdMs):
                guard BleProtocol.isValidHpdSource(source), (300...5_000).contains(holdMs)
                else { throw ProtocolError.invalidCommand }
                argument = "\(source) \(holdMs)"
            case .portHostClaim(let source, let os, let hostId):
                guard BleProtocol.isValidPortHostSource(source), BleProtocol.isValidHostToken(hostId)
                else { throw ProtocolError.invalidCommand }
                argument = "\(source) \(os.rawValue) \(hostId)"
            case .portHostClear(let source, let hostId):
                guard source == 0 || BleProtocol.isValidPortHostSource(source),
                      BleProtocol.isValidHostToken(hostId)
                else { throw ProtocolError.invalidCommand }
                argument = "\(source) clear \(hostId)"
            }
            let data = Data((name.rawValue + (argument.map { " " + $0 } ?? "") + "\n").utf8)
            guard data.count < 120 else { throw ProtocolError.invalidCommand }
            return data
        }
    }

    enum ProtocolError: Error, Equatable {
        case invalidCommand
        case lineTooLong
        case invalidResponse
    }

    struct Response: Decodable, Equatable {
        let ok: Bool
        let cmd: CommandName
        let err: String?
        let deviceId: String?
        let source: Int?
        let volume: Int?
        let volumeMax: Int?
        let muted: Bool?
        let backlight: Int?
        let pictureMode: Int?
        let localDimming: Int?
        /// 各物理输入口当前被哪类主机占用（`"ports": {"29":"win","30":"mac"}`，亦兼容 `"mac:0DDC4E64"` 格式）
        let ports: [Int: ConnectedHostOS]?
        /// 带 `hostId` 的端口主机租约列表（优先解析 `"portHosts": {"23":"mac:0DDC4E64"}`，兼容从 `"ports"` 提取 `:<hostId>`）
        let portHostLeases: [PortHostLease]?
        /// 显示器上报当前有视频线插入的端口（可选 `"plugged": [23,29]`）
        let pluggedPorts: Set<Int>?
        /// 显示器上报物理支持的输入源列表（可选 `"inputs": [23,24,29]`，已过滤为合法 source ID）
        let supportedInputs: [Int]?

        var resolvedPictureMode: PictureMode? {
            pictureMode.flatMap(PictureMode.from(rawValue:))
        }

        var isHdr: Bool? {
            pictureMode.map(PictureMode.isHdr(rawValue:))
        }

        var resolvedLocalDimming: LocalDimmingLevel? {
            localDimming.flatMap(LocalDimmingLevel.init(rawValue:))
        }

        private enum CodingKeys: String, CodingKey {
            case ok, cmd, err, deviceId, source, volume, volumeMax, muted, backlight
            case pictureMode, pic
            case localDimming, ld
            case ports, portHosts, plugged, inputs
        }

        /// 解析 `"mac"` 或 `"mac:0DDC4E64"` 形式的端口主机值；未知 OS 静默返回 nil
        private static func parsePortHostValue(_ rawValue: String) -> (os: ConnectedHostOS, hostId: String?)? {
            let parts = rawValue.split(separator: ":", maxSplits: 1, omittingEmptySubsequences: false)
            guard let first = parts.first,
                  let os = ConnectedHostOS(rawValue: String(first)) else {
                return nil
            }
            if parts.count == 2 {
                let candidateHostId = String(parts[1])
                let validHostId = BleProtocol.isValidHostToken(candidateHostId) ? candidateHostId : nil
                return (os, validHostId)
            }
            return (os, nil)
        }

        init(from decoder: Decoder) throws {
            let c = try decoder.container(keyedBy: CodingKeys.self)
            self.ok = try c.decode(Bool.self, forKey: .ok)
            self.cmd = try c.decode(CommandName.self, forKey: .cmd)
            self.err = try c.decodeIfPresent(String.self, forKey: .err)
            self.deviceId = try c.decodeIfPresent(String.self, forKey: .deviceId)
            self.source = try c.decodeIfPresent(Int.self, forKey: .source)
            self.volume = try c.decodeIfPresent(Int.self, forKey: .volume)
            self.volumeMax = try c.decodeIfPresent(Int.self, forKey: .volumeMax)
            self.muted = try c.decodeIfPresent(Bool.self, forKey: .muted)
            self.backlight = try c.decodeIfPresent(Int.self, forKey: .backlight)
            self.pictureMode = try c.decodeIfPresent(Int.self, forKey: .pictureMode)
                ?? (try c.decodeIfPresent(Int.self, forKey: .pic))
            self.localDimming = try c.decodeIfPresent(Int.self, forKey: .localDimming)
                ?? (try c.decodeIfPresent(Int.self, forKey: .ld))

            let rawPorts = try c.decodeIfPresent([String: String].self, forKey: .ports)
            let rawPortHosts = try c.decodeIfPresent([String: String].self, forKey: .portHosts)

            var parsedPorts: [Int: ConnectedHostOS] = [:]
            var parsedLeasesByPort: [Int: PortHostLease] = [:]

            if let rawPorts {
                for (rawKey, rawValue) in rawPorts {
                    guard let port = Int(rawKey), BleProtocol.isValidPortHostSource(port) else {
                        throw DecodingError.dataCorruptedError(
                            forKey: .ports, in: c, debugDescription: "invalid port key \(rawKey)"
                        )
                    }
                    // 未知 OS 字符串（未来扩展）静默忽略，不影响其余端口
                    if let entry = Self.parsePortHostValue(rawValue) {
                        parsedPorts[port] = entry.os
                        parsedLeasesByPort[port] = PortHostLease(port: port, os: entry.os, hostId: entry.hostId)
                    }
                }
            }

            if let rawPortHosts {
                for (rawKey, rawValue) in rawPortHosts {
                    guard let port = Int(rawKey), BleProtocol.isValidPortHostSource(port) else {
                        throw DecodingError.dataCorruptedError(
                            forKey: .portHosts, in: c, debugDescription: "invalid portHosts key \(rawKey)"
                        )
                    }
                    if let entry = Self.parsePortHostValue(rawValue) {
                        parsedPorts[port] = entry.os
                        parsedLeasesByPort[port] = PortHostLease(port: port, os: entry.os, hostId: entry.hostId)
                    }
                }
            }

            if rawPorts != nil || rawPortHosts != nil {
                self.ports = parsedPorts
                self.portHostLeases = parsedLeasesByPort.values.sorted { $0.port < $1.port }
            } else {
                self.ports = nil
                self.portHostLeases = nil
            }

            if let rawPlugged = try c.decodeIfPresent([Int].self, forKey: .plugged) {
                guard rawPlugged.allSatisfy({ BleProtocol.isValidPortHostSource($0) }) else {
                    throw DecodingError.dataCorruptedError(
                        forKey: .plugged, in: c, debugDescription: "invalid plugged port"
                    )
                }
                self.pluggedPorts = Set(rawPlugged)
            } else {
                self.pluggedPorts = nil
            }

            if let rawInputs = try c.decodeIfPresent([Int].self, forKey: .inputs) {
                var seen = Set<Int>()
                var valid: [Int] = []
                for id in rawInputs where BleProtocol.isValidPortHostSource(id) {
                    if seen.insert(id).inserted {
                        valid.append(id)
                    }
                }
                self.supportedInputs = valid
            } else {
                self.supportedInputs = nil
            }
        }

        static func decode(_ line: Data) throws -> Self {
            let response = try JSONDecoder().decode(Self.self, from: line)
            let isSourceValid: Bool = response.source.map { value in
                switch response.cmd {
                case .hpdHold, .hpdRelease, .hpdPulse:
                    return BleProtocol.isValidHpdSource(value)
                case .portHost:
                    return value == 0 || BleProtocol.isValidPortHostSource(value)
                default:
                    return SourceItem.all.contains { $0.id == value }
                }
            } ?? true
            guard (response.ok ? response.err == nil : response.err?.isEmpty == false),
                  response.deviceId.map({ Config.normalizeDeviceId($0) != nil }) ?? true,
                  isSourceValid,
                  response.volume.map({ (0...100).contains($0) }) ?? true,
                  response.volumeMax.map({ $0 == 100 }) ?? true,
                  response.backlight.map({ (0...100).contains($0) }) ?? true,
                  response.pictureMode.map({ (0...999).contains($0) }) ?? true,
                  response.localDimming.map({ LocalDimmingLevel(rawValue: $0) != nil }) ?? true
            else { throw ProtocolError.invalidResponse }
            return response
        }
    }

    struct LineBuffer {
        private var pending = Data()

        mutating func append(_ fragment: Data) throws -> [Data] {
            var lines: [Data] = []
            for byte in fragment {
                if byte == 10 {
                    lines.append(pending)
                    pending = Data()
                } else if pending.count < 512 {
                    pending.append(byte)
                } else {
                    pending.removeAll()
                    throw ProtocolError.lineTooLong
                }
            }
            return lines
        }
    }
}
