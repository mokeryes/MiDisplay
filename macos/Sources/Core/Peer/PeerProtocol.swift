import CoreFoundation
import CoreGraphics
import Foundation

// MARK: - MiDisplay Peer Synergy v2 Wire Contract 常量与消息注册表

enum PeerWireConstants {
    static let protocolVersion: Int = 2
    static let udpDiscoveryPort: UInt16 = 49527
    static let controlPort: UInt16 = 49528
    static let bulkPort: UInt16 = 49529
    static let udpAudioMediaPort: UInt16 = 49530

    static let udpMagic = Data([0x4D, 0x44, 0x50, 0x31])       // "MDP1"
    static let handshakeMagic = Data([0x4D, 0x44, 0x48, 0x32]) // "MDH2"
    static let audioMediaMagic = Data([0x4D, 0x44, 0x41, 0x31]) // "MDA1"

    static let maxUdpPacketBytes: Int = 512
    static let maxHandshakeJsonBytes: Int = 16384
    static let maxPayloadBytes: Int = 1_048_576
    static let frameHeaderSize: Int = 12

    /// 将任意对端或本机 OS 标识归一化为 `"macos"` / `"windows"`（无法识别时返回去空白小写字符串，空串返回 `nil`）。
    static func normalizeOsTag(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !trimmed.isEmpty else { return nil }
        switch trimmed {
        case "macos", "mac", "darwin", "osx", "os x":
            return "macos"
        case "windows", "win", "win32", "win64":
            return "windows"
        default:
            return trimmed
        }
    }
}

enum PeerChannelKind: String, Codable, Equatable, Sendable {
    case control
    case bulk
}

enum PeerMessageType: UInt8, Codable, CaseIterable, Equatable, Hashable, Sendable {
    // Phase 2: Heartbeat, Unpair, Topology, Unified Multi-Screen Layout & Bidirectional DDC Relay
    case heartbeatPing = 0x01
    case heartbeatPong = 0x02
    case peerUnpairNotify = 0x03
    case topologyHello = 0x10
    case sharedLayoutSync = 0x11
    case ddcRelayRequest = 0x12
    case ddcRelayAck = 0x13
    case calibrationStateSync = 0x14
    case calibrationCursorSync = 0x15
    case displayBrightnessStep = 0x16
    case displayBrightnessHud = 0x17
    case displayIdentify = 0x18
    case displayHandoff = 0x19

    // Phase 3: Unified Clipboard, Index-Based File/Folder Streaming & Cross-Device Drag (0x20..0x2C)
    case clipboardText = 0x20
    case clipboardBlobStart = 0x21
    case clipboardBlobChunk = 0x22
    case clipboardBlobEnd = 0x23
    case remoteFileIndex = 0x24
    case filePullRequest = 0x25
    case fileStreamManifest = 0x26
    case fileTreeEntry = 0x27
    case fileChunkData = 0x28
    case fileStreamEnd = 0x29
    case fileTransferControl = 0x2A
    case dragSessionSync = 0x2B
    case dragDropCommit = 0x2C

    // Phase 4: Symmetric Soft KVM & USB HID Input Transport (0x30..0x36)
    case kvmCrossEnter = 0x30
    case kvmCrossLeave = 0x31
    case kvmInputBatch = 0x32
    case kvmKeyUpSweep = 0x33
    case kvmControlSync = 0x34
    case kvmClockSync = 0x35
    case kvmEdgeGlow = 0x36

    // Phase 5: Cross-Device Audio Mixer Control Plane (0x40..0x46)
    case audioSessionHello = 0x40
    case audioCatalogSync = 0x41
    case audioMixerStateSync = 0x42
    case audioTileMutation = 0x43
    case audioGlobalVolumeStep = 0x44
    case audioStreamSubscription = 0x45
    case audioDiagnosticStats = 0x46
}

enum PeerWireError: Error, Equatable, CustomStringConvertible {
    case invalidMagic
    case invalidLength(Int)
    case payloadTooLarge(Int)
    case malformedHeader
    case invalidJson(String)

    var description: String {
        switch self {
        case .invalidMagic:
            return "invalid wire magic header"
        case .invalidLength(let len):
            return "invalid frame length: \(len)"
        case .payloadTooLarge(let len):
            return "payload too large: \(len)"
        case .malformedHeader:
            return "malformed binary frame header"
        case .invalidJson(let detail):
            return "invalid JSON payload: \(detail)"
        }
    }
}

// MARK: - 1. UDP Discovery & RTT Probe 数据包（"MDP1" + UTF-8 JSON <= 512B, v: 2）

struct PeerBeaconPacket: Codable, Equatable, Sendable {
    let v: Int
    let kind: String // "beacon" | "discover"
    let hostId: String
    let hostName: String
    let os: String   // "macos" | "windows"
    let ctrlPort: UInt16
    let bulkPort: UInt16
    let isLinkLocal: Bool
    let isWiredHint: Bool
    let tsMs: Int64

    init(
        v: Int = PeerWireConstants.protocolVersion,
        kind: String = "beacon",
        hostId: String,
        hostName: String,
        os: String = "macos",
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        isLinkLocal: Bool = false,
        isWiredHint: Bool = false,
        tsMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.v = v
        self.kind = kind
        self.hostId = hostId
        self.hostName = hostName
        self.os = os.lowercased()
        self.ctrlPort = ctrlPort
        self.bulkPort = bulkPort
        self.isLinkLocal = isLinkLocal
        self.isWiredHint = isWiredHint
        self.tsMs = tsMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.v = try c.decode(Int.self, forKey: .v)
        self.kind = try c.decode(String.self, forKey: .kind)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.hostName = try c.decode(String.self, forKey: .hostName)
        self.os = (try c.decodeIfPresent(String.self, forKey: .os) ?? "windows").lowercased()
        self.ctrlPort = try c.decodeIfPresent(UInt16.self, forKey: .ctrlPort) ?? PeerWireConstants.controlPort
        self.bulkPort = try c.decodeIfPresent(UInt16.self, forKey: .bulkPort) ?? PeerWireConstants.bulkPort
        self.isLinkLocal = try c.decodeIfPresent(Bool.self, forKey: .isLinkLocal) ?? false
        self.isWiredHint = try c.decodeIfPresent(Bool.self, forKey: .isWiredHint) ?? false
        self.tsMs = try c.decodeIfPresent(Int64.self, forKey: .tsMs) ?? 0
    }
}

struct PeerRttProbePacket: Codable, Equatable, Sendable {
    let v: Int
    let kind: String // "ping" | "pong"
    let hostId: String
    let seq: UInt32
    let sentUs: Int64

    init(
        v: Int = PeerWireConstants.protocolVersion,
        kind: String,
        hostId: String,
        seq: UInt32,
        sentUs: Int64
    ) {
        self.v = v
        self.kind = kind
        self.hostId = hostId
        self.seq = seq
        self.sentUs = sentUs
    }
}

enum PeerUdpPacket: Equatable, Sendable {
    case beacon(PeerBeaconPacket)
    case discover(PeerBeaconPacket)
    case rttProbe(PeerRttProbePacket)
}

enum PeerUdpCodec {
    private struct KindProbe: Decodable {
        let v: Int
        let kind: String
    }

    static func encode(_ beacon: PeerBeaconPacket) throws -> Data {
        try encodeJSON(beacon)
    }

    static func encode(_ probe: PeerRttProbePacket) throws -> Data {
        try encodeJSON(probe)
    }

    private static func encodeJSON<T: Encodable>(_ value: T) throws -> Data {
        let json = try JSONEncoder().encode(value)
        guard json.count <= PeerWireConstants.maxUdpPacketBytes else {
            throw PeerWireError.payloadTooLarge(json.count)
        }
        var out = Data()
        out.reserveCapacity(PeerWireConstants.udpMagic.count + json.count)
        out.append(PeerWireConstants.udpMagic)
        out.append(json)
        return out
    }

    static func decode(_ datagram: Data) throws -> PeerUdpPacket {
        guard datagram.count > PeerWireConstants.udpMagic.count else {
            throw PeerWireError.invalidLength(datagram.count)
        }
        let prefix = datagram.prefix(PeerWireConstants.udpMagic.count)
        guard prefix == PeerWireConstants.udpMagic else {
            throw PeerWireError.invalidMagic
        }
        let body = Data(datagram.dropFirst(PeerWireConstants.udpMagic.count))
        guard body.count <= PeerWireConstants.maxUdpPacketBytes else {
            throw PeerWireError.payloadTooLarge(body.count)
        }
        let decoder = JSONDecoder()
        let probe: KindProbe
        do {
            probe = try decoder.decode(KindProbe.self, from: body)
        } catch {
            throw PeerWireError.invalidJson(error.localizedDescription)
        }
        guard probe.v == PeerWireConstants.protocolVersion else {
            throw PeerWireError.invalidJson("unsupported version \(probe.v)")
        }
        switch probe.kind {
        case "beacon":
            let pkt = try decoder.decode(PeerBeaconPacket.self, from: body)
            return .beacon(pkt)
        case "discover":
            let pkt = try decoder.decode(PeerBeaconPacket.self, from: body)
            return .discover(pkt)
        case "ping", "pong":
            let pkt = try decoder.decode(PeerRttProbePacket.self, from: body)
            return .rttProbe(pkt)
        default:
            throw PeerWireError.invalidJson("unknown udp kind \(probe.kind)")
        }
    }
}

// MARK: - 2. 握手前明文帧（[4B "MDH2"][4B uint32_be jsonLen][UTF-8 JSON]）

enum PeerHandshakeFraming {
    static let headerSize = 8

    static func encode(jsonData: Data) throws -> Data {
        guard !jsonData.isEmpty && jsonData.count <= PeerWireConstants.maxHandshakeJsonBytes else {
            throw PeerWireError.invalidLength(jsonData.count)
        }
        var frame = Data()
        frame.reserveCapacity(headerSize + jsonData.count)
        frame.append(PeerWireConstants.handshakeMagic)
        var lenBE = UInt32(jsonData.count).bigEndian
        withUnsafeBytes(of: &lenBE) { frame.append(contentsOf: $0) }
        frame.append(jsonData)
        return frame
    }

    static func encode<T: Encodable>(_ value: T) throws -> Data {
        let jsonData = try JSONEncoder().encode(value)
        return try encode(jsonData: jsonData)
    }
}

struct PeerHandshakeFrameDecoder {
    private var buffer = Data()

    var bufferedByteCount: Int { buffer.count }

    /// 解码至多 maxFrames 个握手帧，保留其余原始字节，供后续协议解码。
    mutating func append(_ chunk: Data, maxFrames: Int = .max) throws -> [Data] {
        if !chunk.isEmpty {
            buffer.append(chunk)
        }
        var frames: [Data] = []
        while frames.count < maxFrames, buffer.count >= PeerHandshakeFraming.headerSize {
            let magic = buffer.prefix(4)
            guard magic == PeerWireConstants.handshakeMagic else {
                buffer.removeAll(keepingCapacity: false)
                throw PeerWireError.invalidMagic
            }
            let len = readBE32(buffer, offset: 4)
            guard len >= 1 && len <= UInt32(PeerWireConstants.maxHandshakeJsonBytes) else {
                buffer.removeAll(keepingCapacity: false)
                throw PeerWireError.invalidLength(Int(len))
            }
            let total = PeerHandshakeFraming.headerSize + Int(len)
            guard buffer.count >= total else {
                break
            }
            let startIdx = buffer.index(buffer.startIndex, offsetBy: PeerHandshakeFraming.headerSize)
            let endIdx = buffer.index(buffer.startIndex, offsetBy: total)
            frames.append(Data(buffer[startIdx..<endIdx]))
            buffer.removeSubrange(buffer.startIndex..<endIdx)
        }
        return frames
    }

    /// 将当前剩余未消费字节原样移交（用于 `server_hello` 完成后，同包黏连的后续二进制帧无缝交接给流解码器）。
    mutating func drainRemainingBytes() -> Data {
        let remaining = buffer
        buffer.removeAll(keepingCapacity: false)
        return remaining
    }
}

// MARK: - 3. v2 探测与无码握手 JSON 报文（"MDH2"，严格匹配 Contract Section 1.2 & 2.2）

struct PeerHandshakeTypeProbe: Decodable {
    let type: String
    let v: Int?
}

struct PeerProbeHello: Codable, Equatable, Sendable {
    let type: String
    let v: Int
    let hostId: String
    let hostName: String
    let os: String
    let ctrlPort: UInt16
    let bulkPort: UInt16
    let tsMs: Int64

    init(
        hostId: String,
        hostName: String,
        os: String = "macos",
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        tsMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.type = "probe_hello"
        self.v = PeerWireConstants.protocolVersion
        self.hostId = hostId
        self.hostName = hostName
        self.os = os.lowercased()
        self.ctrlPort = ctrlPort
        self.bulkPort = bulkPort
        self.tsMs = tsMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.type = try c.decode(String.self, forKey: .type)
        self.v = try c.decode(Int.self, forKey: .v)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.hostName = try c.decode(String.self, forKey: .hostName)
        self.os = (try c.decodeIfPresent(String.self, forKey: .os) ?? "windows").lowercased()
        self.ctrlPort = try c.decodeIfPresent(UInt16.self, forKey: .ctrlPort) ?? PeerWireConstants.controlPort
        self.bulkPort = try c.decodeIfPresent(UInt16.self, forKey: .bulkPort) ?? PeerWireConstants.bulkPort
        self.tsMs = try c.decodeIfPresent(Int64.self, forKey: .tsMs) ?? 0
    }
}

struct PeerProbeAck: Codable, Equatable, Sendable {
    let type: String
    let v: Int
    let ok: Bool
    let hostId: String
    let hostName: String
    let os: String
    let ctrlPort: UInt16
    let bulkPort: UInt16
    let tsMs: Int64

    init(
        ok: Bool = true,
        hostId: String,
        hostName: String,
        os: String = "macos",
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        tsMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.type = "probe_ack"
        self.v = PeerWireConstants.protocolVersion
        self.ok = ok
        self.hostId = hostId
        self.hostName = hostName
        self.os = os.lowercased()
        self.ctrlPort = ctrlPort
        self.bulkPort = bulkPort
        self.tsMs = tsMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.type = try c.decode(String.self, forKey: .type)
        self.v = try c.decode(Int.self, forKey: .v)
        self.ok = try c.decodeIfPresent(Bool.self, forKey: .ok) ?? false
        self.hostId = try c.decodeIfPresent(String.self, forKey: .hostId) ?? ""
        self.hostName = try c.decodeIfPresent(String.self, forKey: .hostName) ?? ""
        self.os = (try c.decodeIfPresent(String.self, forKey: .os) ?? "windows").lowercased()
        self.ctrlPort = try c.decodeIfPresent(UInt16.self, forKey: .ctrlPort) ?? PeerWireConstants.controlPort
        self.bulkPort = try c.decodeIfPresent(UInt16.self, forKey: .bulkPort) ?? PeerWireConstants.bulkPort
        self.tsMs = try c.decodeIfPresent(Int64.self, forKey: .tsMs) ?? 0
    }
}

struct PeerClientHello: Codable, Equatable, Sendable {
    let type: String
    let v: Int
    let channel: String
    let hostId: String
    let hostName: String
    let os: String
    let clientTsMs: Int64

    init(
        channel: PeerChannelKind,
        hostId: String,
        hostName: String,
        os: String = "macos",
        clientTsMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) {
        self.type = "client_hello"
        self.v = PeerWireConstants.protocolVersion
        self.channel = channel.rawValue
        self.hostId = hostId
        self.hostName = hostName
        self.os = os.lowercased()
        self.clientTsMs = clientTsMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.type = try c.decode(String.self, forKey: .type)
        self.v = try c.decode(Int.self, forKey: .v)
        self.channel = try c.decode(String.self, forKey: .channel)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.hostName = try c.decode(String.self, forKey: .hostName)
        self.os = (try c.decodeIfPresent(String.self, forKey: .os) ?? "windows").lowercased()
        self.clientTsMs = try c.decodeIfPresent(Int64.self, forKey: .clientTsMs) ?? 0
    }
}

struct PeerServerHello: Codable, Equatable, Sendable {
    enum CodingKeys: String, CodingKey {
        case type, v, ok, error, hostId, hostName, os, clientTsEchoMs, serverTsMs
    }

    let type: String
    let v: Int
    let ok: Bool
    let error: String?
    let hostId: String?
    let hostName: String?
    let os: String?
    let clientTsEchoMs: Int64?
    let serverTsMs: Int64?

    static func accepted(
        hostId: String,
        hostName: String,
        os: String = "macos",
        clientTsEchoMs: Int64,
        serverTsMs: Int64 = PeerLayoutEngine.currentEpochMs()
    ) -> PeerServerHello {
        PeerServerHello(
            type: "server_hello",
            v: PeerWireConstants.protocolVersion,
            ok: true,
            error: nil,
            hostId: hostId,
            hostName: hostName,
            os: os.lowercased(),
            clientTsEchoMs: clientTsEchoMs,
            serverTsMs: serverTsMs
        )
    }

    static func rejected(error: String) -> PeerServerHello {
        PeerServerHello(
            type: "server_hello",
            v: PeerWireConstants.protocolVersion,
            ok: false,
            error: error,
            hostId: nil,
            hostName: nil,
            os: nil,
            clientTsEchoMs: nil,
            serverTsMs: nil
        )
    }

    init(
        type: String,
        v: Int = PeerWireConstants.protocolVersion,
        ok: Bool,
        error: String?,
        hostId: String?,
        hostName: String?,
        os: String?,
        clientTsEchoMs: Int64?,
        serverTsMs: Int64?
    ) {
        self.type = type
        self.v = v
        self.ok = ok
        self.error = error
        self.hostId = hostId
        self.hostName = hostName
        self.os = os?.lowercased()
        self.clientTsEchoMs = clientTsEchoMs
        self.serverTsMs = serverTsMs
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.type = try c.decode(String.self, forKey: .type)
        self.v = try c.decodeIfPresent(Int.self, forKey: .v) ?? PeerWireConstants.protocolVersion
        self.ok = try c.decode(Bool.self, forKey: .ok)
        self.error = try c.decodeIfPresent(String.self, forKey: .error)
        self.hostId = try c.decodeIfPresent(String.self, forKey: .hostId)
        self.hostName = try c.decodeIfPresent(String.self, forKey: .hostName)
        self.os = (try c.decodeIfPresent(String.self, forKey: .os))?.lowercased()
        self.clientTsEchoMs = try c.decodeIfPresent(Int64.self, forKey: .clientTsEchoMs)
        self.serverTsMs = try c.decodeIfPresent(Int64.self, forKey: .serverTsMs)
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(type, forKey: .type)
        try c.encode(v, forKey: .v)
        try c.encode(ok, forKey: .ok)
        if let error {
            try c.encode(error, forKey: .error)
        } else {
            try c.encodeNil(forKey: .error)
        }
        try c.encodeIfPresent(hostId, forKey: .hostId)
        try c.encodeIfPresent(hostName, forKey: .hostName)
        try c.encodeIfPresent(os, forKey: .os)
        try c.encodeIfPresent(clientTsEchoMs, forKey: .clientTsEchoMs)
        try c.encodeIfPresent(serverTsMs, forKey: .serverTsMs)
    }
}

// MARK: - 4. 握手后 12 字节 Big-Endian 明文二进制帧头与流重组器（Contract Section 2.3）

struct PeerFrameHeader: Equatable, Sendable {
    let payloadLen: UInt32
    let msgType: UInt8
    let flags: UInt8
    let streamId: UInt16
    let seqLow32: UInt32

    var messageType: PeerMessageType? {
        PeerMessageType(rawValue: msgType)
    }

    func encode() -> Data {
        var out = Data()
        out.reserveCapacity(PeerWireConstants.frameHeaderSize)
        appendBE32(payloadLen, to: &out)
        out.append(msgType)
        out.append(flags)
        appendBE16(streamId, to: &out)
        appendBE32(seqLow32, to: &out)
        return out
    }

    static func decode(_ data: Data) throws -> PeerFrameHeader {
        guard data.count >= PeerWireConstants.frameHeaderSize else {
            throw PeerWireError.malformedHeader
        }
        let payloadLen = readBE32(data, offset: 0)
        guard payloadLen <= UInt32(PeerWireConstants.maxPayloadBytes) else {
            throw PeerWireError.payloadTooLarge(Int(payloadLen))
        }
        let msgType = data[data.index(data.startIndex, offsetBy: 4)]
        let flags = data[data.index(data.startIndex, offsetBy: 5)]
        let streamId = readBE16(data, offset: 6)
        let seqLow32 = readBE32(data, offset: 8)
        return PeerFrameHeader(
            payloadLen: payloadLen,
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            seqLow32: seqLow32
        )
    }
}

struct PeerPlaintextWireFrame: Equatable, Sendable {
    let header: PeerFrameHeader
    let payload: Data
}

enum PeerPlaintextFrameCodec {
    static func encode(
        msgType: UInt8,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        seqLow32: UInt32,
        payload: Data
    ) throws -> Data {
        guard payload.count <= PeerWireConstants.maxPayloadBytes else {
            throw PeerWireError.payloadTooLarge(payload.count)
        }
        let header = PeerFrameHeader(
            payloadLen: UInt32(payload.count),
            msgType: msgType,
            flags: flags,
            streamId: streamId,
            seqLow32: seqLow32
        )
        var out = Data()
        out.reserveCapacity(PeerWireConstants.frameHeaderSize + payload.count)
        out.append(header.encode())
        out.append(payload)
        return out
    }

    static func encode(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16 = 0,
        seqLow32: UInt32,
        payload: Data
    ) throws -> Data {
        try encode(msgType: msgType.rawValue, flags: flags, streamId: streamId, seqLow32: seqLow32, payload: payload)
    }
}

struct PeerPlaintextFrameStreamDecoder {
    private var buffer = Data()

    var bufferedByteCount: Int { buffer.count }

    mutating func append(_ chunk: Data) throws -> [PeerPlaintextWireFrame] {
        if !chunk.isEmpty {
            buffer.append(chunk)
        }
        var frames: [PeerPlaintextWireFrame] = []
        while buffer.count >= PeerWireConstants.frameHeaderSize {
            let headerEnd = buffer.index(buffer.startIndex, offsetBy: PeerWireConstants.frameHeaderSize)
            let headerSlice = Data(buffer[buffer.startIndex..<headerEnd])
            let header = try PeerFrameHeader.decode(headerSlice)
            let totalLen = PeerWireConstants.frameHeaderSize + Int(header.payloadLen)
            guard buffer.count >= totalLen else {
                break
            }
            let payloadEnd = buffer.index(headerEnd, offsetBy: Int(header.payloadLen))
            let payload = Data(buffer[headerEnd..<payloadEnd])
            frames.append(PeerPlaintextWireFrame(header: header, payload: payload))
            buffer.removeSubrange(buffer.startIndex..<payloadEnd)
        }
        return frames
    }
}

// MARK: - 5. 控制信道 JSON 载荷模型（心跳、解绑、拓扑、统一多屏布局、DDC 接力）

struct PeerHeartbeatPacket: Codable, Equatable, Sendable {
    let tsMs: Int64
    let echoTsMs: Int64?
    let kvmSymVer: Int?
    let t1MonoUs: Int64?
    let t2MonoUs: Int64?
    let t3MonoUs: Int64?

    init(
        tsMs: Int64,
        echoTsMs: Int64? = nil,
        kvmSymVer: Int? = nil,
        t1MonoUs: Int64? = nil,
        t2MonoUs: Int64? = nil,
        t3MonoUs: Int64? = nil
    ) {
        self.tsMs = tsMs
        self.echoTsMs = echoTsMs
        self.kvmSymVer = kvmSymVer
        self.t1MonoUs = t1MonoUs
        self.t2MonoUs = t2MonoUs
        self.t3MonoUs = t3MonoUs
    }
}

// 0x36 is visual feedback only. Progress is measured along the shared
// overlap, never in either computer's absolute desktop coordinates.
struct KvmEdgeGlowPacket: Equatable, Sendable {
    let source: String
    let target: String
    let edge: PeerScreenEdge
    let alpha: UInt8
    let progress: UInt16

    static let hidden = KvmEdgeGlowPacket(source: "", target: "", edge: .right, alpha: 0, progress: 0)
    static let clearFrame = Data([1, 0, 0, 0, 0, 0, 0, 0])

    func encode() -> Data? {
        if alpha == 0 { return self == Self.hidden ? Self.clearFrame : nil }
        guard let a = UInt8(exactly: source.utf8.count), a > 0,
              let b = UInt8(exactly: target.utf8.count), b > 0,
              !source.utf8.contains(0), !target.utf8.contains(0) else { return nil }
        let edgeTag: UInt8
        switch edge {
        case .right: edgeTag = 0
        case .left: edgeTag = 1
        case .top: edgeTag = 2
        case .bottom: edgeTag = 3
        }
        var data = Data([1, alpha, edgeTag, 0])
        appendBE16(progress, to: &data)
        data.append(a)
        data.append(b)
        data.append(contentsOf: source.utf8)
        data.append(contentsOf: target.utf8)
        return data
    }

    static func decode(_ data: Data) -> Self? {
        guard (8...518).contains(data.count) else { return nil }
        let i = data.startIndex
        guard data[i] == 1, data[i + 3] == 0 else { return nil }
        let alpha = data[i + 1]
        if alpha == 0 { return data == clearFrame ? .hidden : nil }
        let edge: PeerScreenEdge
        switch data[i + 2] {
        case 0: edge = .right
        case 1: edge = .left
        case 2: edge = .top
        case 3: edge = .bottom
        default: return nil
        }
        let a = Int(data[i + 6]), b = Int(data[i + 7])
        guard a > 0, b > 0, data.count == 8 + a + b,
              !data.dropFirst(8).contains(0),
              let source = String(data: data[(i + 8)..<(i + 8 + a)], encoding: .utf8),
              let target = String(data: data[(i + 8 + a)...], encoding: .utf8) else { return nil }
        return Self(source: source, target: target, edge: edge, alpha: alpha, progress: readBE16(data, offset: 4))
    }
}

// MARK: - 0x35 KvmClockSync（定长 25 字节大端二进制四时间戳乒乓报文，SYMMETRIC_KVM_SPEC §5.2.1）

struct PeerKvmClockSyncPacket: Equatable, Sendable {
    static let payloadSize: Int = 25
    static let kindPing: UInt8 = 0x00
    static let kindPong: UInt8 = 0x01

    let kind: UInt8
    let t1MonoUs: Int64
    let t2MonoUs: Int64
    let t3MonoUs: Int64

    init(kind: UInt8, t1MonoUs: Int64, t2MonoUs: Int64 = 0, t3MonoUs: Int64 = 0) {
        self.kind = kind
        self.t1MonoUs = t1MonoUs
        self.t2MonoUs = t2MonoUs
        self.t3MonoUs = t3MonoUs
    }

    static func ping(t1MonoUs: Int64) -> PeerKvmClockSyncPacket {
        PeerKvmClockSyncPacket(kind: kindPing, t1MonoUs: t1MonoUs, t2MonoUs: 0, t3MonoUs: 0)
    }

    static func pong(t1MonoUs: Int64, t2MonoUs: Int64, t3MonoUs: Int64) -> PeerKvmClockSyncPacket {
        PeerKvmClockSyncPacket(kind: kindPong, t1MonoUs: t1MonoUs, t2MonoUs: t2MonoUs, t3MonoUs: t3MonoUs)
    }

    func encode() -> Data {
        var out = Data()
        out.reserveCapacity(Self.payloadSize)
        out.append(kind)
        appendBE64(UInt64(bitPattern: t1MonoUs), to: &out)
        appendBE64(UInt64(bitPattern: t2MonoUs), to: &out)
        appendBE64(UInt64(bitPattern: t3MonoUs), to: &out)
        return out
    }

    static func decode(_ data: Data) throws -> PeerKvmClockSyncPacket {
        guard data.count == Self.payloadSize else {
            throw PeerWireError.invalidLength(data.count)
        }
        let kind = data[data.startIndex]
        guard kind == kindPing || kind == kindPong else {
            throw PeerWireError.malformedHeader
        }
        let t1 = Int64(bitPattern: readBE64(data, offset: 1))
        let t2 = Int64(bitPattern: readBE64(data, offset: 9))
        let t3 = Int64(bitPattern: readBE64(data, offset: 17))
        return PeerKvmClockSyncPacket(kind: kind, t1MonoUs: t1, t2MonoUs: t2, t3MonoUs: t3)
    }
}

struct PeerUnpairNotifyPacket: Codable, Equatable, Sendable {
    let hostId: String
}

struct PeerSmartMonitorBinding: Equatable, Sendable {
    let displayId: CGDirectDisplayID
    let smartMonitorId: String?
    let isVisiblyOnOtherHost: Bool
    let displayName: String?
    let isOnline: Bool
    let brightnessPercent: Int?

    init(
        displayId: CGDirectDisplayID,
        smartMonitorId: String? = nil,
        isVisiblyOnOtherHost: Bool = false,
        displayName: String? = nil,
        isOnline: Bool = false,
        brightnessPercent: Int? = nil
    ) {
        self.displayId = displayId
        self.smartMonitorId = Config.normalizeDeviceId(smartMonitorId)
        self.isVisiblyOnOtherHost = isVisiblyOnOtherHost
        let trimmed = displayName?.trimmingCharacters(in: .whitespacesAndNewlines)
        self.displayName = (trimmed?.isEmpty == false) ? trimmed : nil
        self.isOnline = isOnline
        self.brightnessPercent = PeerDisplayDescriptor.normalizeBrightnessPercent(brightnessPercent)
    }
}

struct PeerDisplayDescriptor: Codable, Equatable, Identifiable, Sendable {
    let displayKey: String
    let name: String
    let pnpId: String
    let serialNumber: UInt32
    let boundsX: Double
    let boundsY: Double
    let boundsW: Double
    let boundsH: Double
    let pixelWidth: Int
    let pixelHeight: Int
    let scaleFactor: Double
    let rotationDegrees: Int
    let orientedWidthMm: Double
    let orientedHeightMm: Double
    let isActive: Bool
    let isBuiltin: Bool
    let isPrimary: Bool
    let isSmartMonitor: Bool
    let supportsDdcInput: Bool
    let anchoredVcp60: UInt16
    let smartMonitorId: String?
    var manufactureWeek: Int?
    var manufactureYear: Int?
    var transportFamily: String?
    let refreshRateHz: Int?
    let brightnessPercent: Int?

    var id: String { displayKey }

    static func normalizeBrightnessPercent(_ raw: Int?) -> Int? {
        guard let raw, raw >= 0 else { return nil }
        return min(100, raw)
    }

    static func normalizeRefreshRateHz(_ raw: Int?) -> Int? {
        guard let raw, raw > 0 else { return nil }
        return raw
    }

    static func normalizeManufactureWeek(_ raw: Int?) -> Int? {
        guard let raw, (1...54).contains(raw) else { return nil }
        return raw
    }

    static func normalizeManufactureYear(_ raw: Int?) -> Int? {
        guard let raw, (1990...2245).contains(raw) else { return nil }
        return raw
    }

    static func normalizeTransportFamily(_ raw: String?) -> String? {
        guard let raw else { return nil }
        switch raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
        case "hdmi":
            return "hdmi"
        case "dp", "displayport":
            return "dp"
        default:
            return nil
        }
    }

    enum CodingKeys: String, CodingKey {
        case displayKey
        case name
        case pnpId
        case serialNumber
        case boundsX
        case boundsY
        case boundsW
        case boundsH
        case pixelWidth
        case pixelHeight
        case scaleFactor
        case rotationDegrees
        case orientedWidthMm
        case orientedHeightMm
        case isActive
        case isBuiltin
        case isPrimary
        case isSmartMonitor
        case supportsDdcInput
        case anchoredVcp60
        case smartMonitorId
        case manufactureWeek
        case manufactureYear
        case transportFamily
        case refreshRateHz
        case brightnessPercent
    }

    init(
        displayKey: String,
        name: String,
        pnpId: String,
        serialNumber: UInt32,
        boundsX: Double,
        boundsY: Double,
        boundsW: Double,
        boundsH: Double,
        pixelWidth: Int,
        pixelHeight: Int,
        scaleFactor: Double,
        rotationDegrees: Int,
        orientedWidthMm: Double,
        orientedHeightMm: Double,
        isActive: Bool,
        isBuiltin: Bool = false,
        isPrimary: Bool = false,
        isSmartMonitor: Bool,
        supportsDdcInput: Bool,
        anchoredVcp60: UInt16,
        smartMonitorId: String? = nil,
        manufactureWeek: Int? = nil,
        manufactureYear: Int? = nil,
        transportFamily: String? = nil,
        refreshRateHz: Int? = nil,
        brightnessPercent: Int? = nil
    ) {
        self.displayKey = displayKey
        self.name = name
        self.pnpId = pnpId
        self.serialNumber = serialNumber
        self.boundsX = boundsX
        self.boundsY = boundsY
        self.boundsW = boundsW
        self.boundsH = boundsH
        self.pixelWidth = pixelWidth
        self.pixelHeight = pixelHeight
        self.scaleFactor = scaleFactor
        self.rotationDegrees = rotationDegrees
        self.orientedWidthMm = orientedWidthMm
        self.orientedHeightMm = orientedHeightMm
        self.isActive = isActive
        self.isBuiltin = isBuiltin
        self.isPrimary = isPrimary
        self.isSmartMonitor = isSmartMonitor
        self.supportsDdcInput = supportsDdcInput
        self.anchoredVcp60 = anchoredVcp60
        self.smartMonitorId = Config.normalizeDeviceId(smartMonitorId)
        self.manufactureWeek = Self.normalizeManufactureWeek(manufactureWeek)
        self.manufactureYear = Self.normalizeManufactureYear(manufactureYear)
        self.transportFamily = Self.normalizeTransportFamily(transportFamily)
        self.refreshRateHz = Self.normalizeRefreshRateHz(refreshRateHz)
        self.brightnessPercent = Self.normalizeBrightnessPercent(brightnessPercent)
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.displayKey = try c.decode(String.self, forKey: .displayKey)
        self.name = try c.decode(String.self, forKey: .name)
        self.pnpId = try c.decodeIfPresent(String.self, forKey: .pnpId) ?? ""
        self.serialNumber = try c.decodeIfPresent(UInt32.self, forKey: .serialNumber) ?? 0
        self.boundsX = try c.decodeIfPresent(Double.self, forKey: .boundsX) ?? 0
        self.boundsY = try c.decodeIfPresent(Double.self, forKey: .boundsY) ?? 0
        self.boundsW = try c.decodeIfPresent(Double.self, forKey: .boundsW) ?? 1920
        self.boundsH = try c.decodeIfPresent(Double.self, forKey: .boundsH) ?? 1080
        self.pixelWidth = try c.decodeIfPresent(Int.self, forKey: .pixelWidth) ?? Int(boundsW.rounded())
        self.pixelHeight = try c.decodeIfPresent(Int.self, forKey: .pixelHeight) ?? Int(boundsH.rounded())
        self.scaleFactor = try c.decodeIfPresent(Double.self, forKey: .scaleFactor) ?? 1.0
        self.rotationDegrees = try c.decodeIfPresent(Int.self, forKey: .rotationDegrees) ?? 0
        self.orientedWidthMm = try c.decodeIfPresent(Double.self, forKey: .orientedWidthMm) ?? 508.0
        self.orientedHeightMm = try c.decodeIfPresent(Double.self, forKey: .orientedHeightMm) ?? 285.75
        self.isActive = try c.decodeIfPresent(Bool.self, forKey: .isActive) ?? true
        self.isBuiltin = try c.decodeIfPresent(Bool.self, forKey: .isBuiltin) ?? false
        self.isPrimary = try c.decodeIfPresent(Bool.self, forKey: .isPrimary) ?? false
        self.isSmartMonitor = try c.decodeIfPresent(Bool.self, forKey: .isSmartMonitor) ?? false
        self.supportsDdcInput = try c.decodeIfPresent(Bool.self, forKey: .supportsDdcInput) ?? false
        self.anchoredVcp60 = try c.decodeIfPresent(UInt16.self, forKey: .anchoredVcp60) ?? 0
        self.smartMonitorId = Config.normalizeDeviceId(try c.decodeIfPresent(String.self, forKey: .smartMonitorId))
        self.manufactureWeek = Self.normalizeManufactureWeek(try c.decodeIfPresent(Int.self, forKey: .manufactureWeek))
        self.manufactureYear = Self.normalizeManufactureYear(try c.decodeIfPresent(Int.self, forKey: .manufactureYear))
        self.transportFamily = Self.normalizeTransportFamily(try c.decodeIfPresent(String.self, forKey: .transportFamily))
        self.refreshRateHz = Self.normalizeRefreshRateHz(try c.decodeIfPresent(Int.self, forKey: .refreshRateHz))
        self.brightnessPercent = Self.normalizeBrightnessPercent(try c.decodeIfPresent(Int.self, forKey: .brightnessPercent))
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(displayKey, forKey: .displayKey)
        try c.encode(name, forKey: .name)
        try c.encode(pnpId, forKey: .pnpId)
        try c.encode(serialNumber, forKey: .serialNumber)
        try c.encode(boundsX, forKey: .boundsX)
        try c.encode(boundsY, forKey: .boundsY)
        try c.encode(boundsW, forKey: .boundsW)
        try c.encode(boundsH, forKey: .boundsH)
        try c.encode(pixelWidth, forKey: .pixelWidth)
        try c.encode(pixelHeight, forKey: .pixelHeight)
        try c.encode(scaleFactor, forKey: .scaleFactor)
        try c.encode(rotationDegrees, forKey: .rotationDegrees)
        try c.encode(orientedWidthMm, forKey: .orientedWidthMm)
        try c.encode(orientedHeightMm, forKey: .orientedHeightMm)
        try c.encode(isActive, forKey: .isActive)
        try c.encode(isBuiltin, forKey: .isBuiltin)
        try c.encode(isPrimary, forKey: .isPrimary)
        try c.encode(isSmartMonitor, forKey: .isSmartMonitor)
        try c.encode(supportsDdcInput, forKey: .supportsDdcInput)
        try c.encode(anchoredVcp60, forKey: .anchoredVcp60)
        if let normalizedSmartId = Config.normalizeDeviceId(smartMonitorId) {
            try c.encode(normalizedSmartId, forKey: .smartMonitorId)
        }
        if let week = Self.normalizeManufactureWeek(manufactureWeek) {
            try c.encode(week, forKey: .manufactureWeek)
        }
        if let year = Self.normalizeManufactureYear(manufactureYear) {
            try c.encode(year, forKey: .manufactureYear)
        }
        if let tf = Self.normalizeTransportFamily(transportFamily) {
            try c.encode(tf, forKey: .transportFamily)
        }
        if let hz = Self.normalizeRefreshRateHz(refreshRateHz) {
            try c.encode(hz, forKey: .refreshRateHz)
        }
        if let pct = Self.normalizeBrightnessPercent(brightnessPercent) {
            try c.encode(pct, forKey: .brightnessPercent)
        }
    }
}

struct PeerAdvertisedEndpoint: Codable, Equatable, Hashable, Sendable {
    let ip: String          // 裸 IP，不含 "%scope"，例如 "fe80::cd7:3884:9aec:e673"、"169.254.1.2"、"192.168.3.64"
    let family: String      // "ipv4" | "ipv6"
    let transport: String   // "wired" | "wifi" | "unknown"
    let isLinkLocal: Bool   // fe80::/10 或 169.254.0.0/16 为 true
    let ctrlPort: Int       // 默认 49528
    let bulkPort: Int       // 默认 49529

    init(
        ip: String,
        family: String,
        transport: String,
        isLinkLocal: Bool,
        ctrlPort: Int = Int(PeerWireConstants.controlPort),
        bulkPort: Int = Int(PeerWireConstants.bulkPort)
    ) {
        self.ip = ip
        self.family = family.lowercased()
        self.transport = transport.lowercased()
        self.isLinkLocal = isLinkLocal
        self.ctrlPort = ctrlPort
        self.bulkPort = bulkPort
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.ip = try c.decode(String.self, forKey: .ip)
        self.family = (try c.decodeIfPresent(String.self, forKey: .family) ?? "ipv4").lowercased()
        self.transport = (try c.decodeIfPresent(String.self, forKey: .transport) ?? "unknown").lowercased()
        self.isLinkLocal = try c.decodeIfPresent(Bool.self, forKey: .isLinkLocal) ?? false
        self.ctrlPort = try c.decodeIfPresent(Int.self, forKey: .ctrlPort) ?? Int(PeerWireConstants.controlPort)
        self.bulkPort = try c.decodeIfPresent(Int.self, forKey: .bulkPort) ?? Int(PeerWireConstants.bulkPort)
    }
}

struct PeerSmartPortClaim: Codable, Equatable, Sendable {
    let smartMonitorId: String   // 归一化 8 位大写 hex（Config.normalizeDeviceId）
    let port: Int                // 合法物理源：23 / 24 / 29 / 30
    let hostOs: String           // 归一化为 "mac" | "win"（解码兼容 "macos" -> "mac", "windows" -> "win"）
    let softDisconnected: Bool

    enum CodingKeys: String, CodingKey {
        case smartMonitorId
        case port
        case hostOs
        case softDisconnected
    }

    static func normalizeHostOs(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        switch trimmed {
        case "mac", "macos":
            return "mac"
        case "win", "windows":
            return "win"
        default:
            return nil
        }
    }

    /// 提取 `peerHostId` 中至多前 11 位 ASCII 大写字母数字拼接 `"PEER_"`（无字母数字则 `"PEER_LINK"`，
    /// 不足 4 位末尾补 `'0'` 至 4 位，总长 `[9, 16]`），
    /// 保证通过 `BleProtocol.isValidHostToken` 且永不与本机 8 位 Hex `Config.hostId` 冲突。
    static func makePeerSyntheticPortHostId(peerHostId: String) -> String {
        var alnum = ""
        alnum.reserveCapacity(11)
        for scalar in peerHostId.unicodeScalars {
            guard alnum.count < 11 else { break }
            let v = scalar.value
            if (97...122).contains(v) {
                alnum.unicodeScalars.append(UnicodeScalar(v - 32)!)
            } else if (48...57).contains(v) || (65...90).contains(v) {
                alnum.unicodeScalars.append(scalar)
            }
        }
        if alnum.isEmpty {
            return "PEER_LINK"
        }
        while alnum.count < 4 {
            alnum.append("0")
        }
        return "PEER_\(alnum)"
    }

    var connectedHostOS: ConnectedHostOS? {
        ConnectedHostOS(rawValue: hostOs)
    }

    init(
        smartMonitorId: String,
        port: Int,
        hostOs: String,
        softDisconnected: Bool = false
    ) {
        self.smartMonitorId = Config.normalizeDeviceId(smartMonitorId)
            ?? smartMonitorId.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        self.port = port
        self.hostOs = Self.normalizeHostOs(hostOs)
            ?? hostOs.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.softDisconnected = softDisconnected
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let rawSmartId = try c.decode(String.self, forKey: .smartMonitorId)
        let rawPort = try c.decode(Int.self, forKey: .port)
        let rawHostOs = try c.decode(String.self, forKey: .hostOs)
        let softDisc = try c.decodeIfPresent(Bool.self, forKey: .softDisconnected) ?? false
        self.init(
            smartMonitorId: rawSmartId,
            port: rawPort,
            hostOs: rawHostOs,
            softDisconnected: softDisc
        )
    }

    static func sanitizedAndSorted(_ claims: [PeerSmartPortClaim]?) -> [PeerSmartPortClaim]? {
        PeerHostTopology.canonicalizeSmartPortClaims(claims)
    }
}

/// 配对共享跨屏鼠标速度倍率（带 LWW 版本，严格对齐 `SYMMETRIC_KVM_SPEC.md` §5.2.1）
public struct CrossMouseSpeed: Equatable, Sendable {
    public static let minPercent: Int = 25
    public static let maxPercent: Int = 200
    public static let maxUpdatedAtMs: Int64 = 9_007_199_254_740_991
    public static let unedited = CrossMouseSpeed()

    public var percent: Int
    public var updatedAtMs: Int64
    public var updatedBy: String

    public init(percent: Int = 100, updatedAtMs: Int64 = 0, updatedBy: String = "") {
        self.percent = percent
        self.updatedAtMs = updatedAtMs
        self.updatedBy = updatedBy
    }

    public var scale: Double {
        Double(percent) / 100.0
    }

    public var isValid: Bool {
        (Self.minPercent...Self.maxPercent).contains(percent)
            && updatedAtMs > 0
            && updatedAtMs < Self.maxUpdatedAtMs
            && !updatedBy.isEmpty
            && updatedBy.utf8.count <= 128
    }

    public func shouldReplace(_ current: CrossMouseSpeed, localHostId: String, peerHostId: String) -> Bool {
        guard isValid, !localHostId.isEmpty, !peerHostId.isEmpty else { return false }
        guard updatedBy == localHostId || updatedBy == peerHostId else { return false }
        return updatedAtMs > current.updatedAtMs
            || (updatedAtMs == current.updatedAtMs && updatedBy > current.updatedBy)
    }

    public static func fromWire(scale: Double?, updatedAtMs: Int64?, updatedBy: String?) -> CrossMouseSpeed? {
        guard let scale, scale.isFinite, scale >= 0.25, scale <= 2.0,
              let updatedAtMs, let updatedBy else {
            return nil
        }
        let speed = CrossMouseSpeed(
            percent: Int((scale * 100.0).rounded()),
            updatedAtMs: updatedAtMs,
            updatedBy: updatedBy
        )
        return speed.isValid ? speed : nil
    }

    /// 将正有限系统鼠标倍率换算为 GPUI 标记节点百分整数（`25...200`），对齐 `PeerProtocol::MouseSpeedMarker`。
    public static func mouseSpeedMarker(_ scale: Double?) -> Int? {
        guard let scale, scale.isFinite, scale > 0.0 else { return nil }
        let clamped = min(2.0, max(0.25, scale))
        return Int((clamped * 100.0).rounded())
    }
}

struct PeerHostTopology: Codable, Equatable, Sendable {
    let hostId: String
    let hostName: String
    let os: String
    let activeDisplayCount: Int
    let displays: [PeerDisplayDescriptor]
    let localTransport: String?
    let localLinkLocal: Bool?
    let advertisedEndpoints: [PeerAdvertisedEndpoint]?
    let smartPortClaims: [PeerSmartPortClaim]?
    static let maxClipboardClock: UInt64 = (1 << 53) - 1
    var clipboardClock: UInt64? = nil
    var clipboardClockRequest: UInt64? = nil
    var clipboardClockReply: UInt64? = nil
    var supportsDisplayIdentify: Bool? = nil
    var supportsDisplayHandoff: Bool? = nil
    var supportsRebuildProxy: Bool? = nil
    var rawUnscaledMouseDeltaSupported: Bool = false
    var systemMouseSpeedScale: Double? = nil
    var crossMouseSpeed: CrossMouseSpeed? = nil

    /// 过滤非法项、按 `(smartMonitorId, port)` 去重（保留最后一条）并按 `(smartMonitorId, port)` 升序排序。
    static func canonicalizeSmartPortClaims(_ claims: [PeerSmartPortClaim]?) -> [PeerSmartPortClaim]? {
        guard let claims, !claims.isEmpty else { return nil }
        struct ClaimKey: Hashable {
            let smartMonitorId: String
            let port: Int
        }
        var deduped: [ClaimKey: PeerSmartPortClaim] = [:]
        deduped.reserveCapacity(claims.count)
        for claim in claims {
            guard let normalizedId = Config.normalizeDeviceId(claim.smartMonitorId),
                  BleProtocol.isValidPortHostSource(claim.port),
                  let normalizedOs = PeerSmartPortClaim.normalizeHostOs(claim.hostOs) else {
                continue
            }
            let normalized = PeerSmartPortClaim(
                smartMonitorId: normalizedId,
                port: claim.port,
                hostOs: normalizedOs,
                softDisconnected: claim.softDisconnected
            )
            deduped[ClaimKey(smartMonitorId: normalizedId, port: claim.port)] = normalized
        }
        guard !deduped.isEmpty else { return nil }
        return deduped.values.sorted { lhs, rhs in
            if lhs.smartMonitorId != rhs.smartMonitorId {
                return lhs.smartMonitorId < rhs.smartMonitorId
            }
            return lhs.port < rhs.port
        }
    }

    enum CodingKeys: String, CodingKey {
        case hostId
        case hostName
        case os
        case activeDisplayCount
        case displays
        case localTransport
        case localLinkLocal
        case advertisedEndpoints
        case smartPortClaims
        case clipboardClock, clipboardClockRequest, clipboardClockReply
        case supportsDisplayIdentify
        case supportsDisplayHandoff
        case supportsRebuildProxy
        case rawUnscaledMouseDeltaSupported
        case systemMouseSpeedScale
        case crossMouseSpeedScale
        case crossMouseSpeedUpdatedAtMs
        case crossMouseSpeedUpdatedBy
    }

    init(
        hostId: String,
        hostName: String,
        os: String,
        activeDisplayCount: Int,
        displays: [PeerDisplayDescriptor],
        localTransport: String? = nil,
        localLinkLocal: Bool? = nil,
        advertisedEndpoints: [PeerAdvertisedEndpoint]? = nil,
        smartPortClaims: [PeerSmartPortClaim]? = nil,
        rawUnscaledMouseDeltaSupported: Bool = false,
        systemMouseSpeedScale: Double? = nil,
        crossMouseSpeed: CrossMouseSpeed? = nil
    ) {
        self.hostId = hostId
        self.hostName = hostName
        self.os = os
        self.activeDisplayCount = activeDisplayCount
        self.displays = displays
        self.localTransport = localTransport
        self.localLinkLocal = localLinkLocal
        self.advertisedEndpoints = advertisedEndpoints
        self.smartPortClaims = Self.canonicalizeSmartPortClaims(smartPortClaims)
        self.rawUnscaledMouseDeltaSupported = rawUnscaledMouseDeltaSupported
        if let systemMouseSpeedScale, systemMouseSpeedScale.isFinite, systemMouseSpeedScale > 0.0 {
            self.systemMouseSpeedScale = systemMouseSpeedScale
        } else {
            self.systemMouseSpeedScale = nil
        }
        if let crossMouseSpeed, crossMouseSpeed.isValid {
            self.crossMouseSpeed = crossMouseSpeed
        } else {
            self.crossMouseSpeed = nil
        }
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.hostName = try c.decode(String.self, forKey: .hostName)
        self.os = try c.decode(String.self, forKey: .os)
        self.activeDisplayCount = try c.decode(Int.self, forKey: .activeDisplayCount)
        self.displays = try c.decode([PeerDisplayDescriptor].self, forKey: .displays)
        self.localTransport = try c.decodeIfPresent(String.self, forKey: .localTransport)
        self.localLinkLocal = try c.decodeIfPresent(Bool.self, forKey: .localLinkLocal)
        func clockField(_ key: CodingKeys, min: UInt64) -> UInt64? {
            guard let n = try? c.decode(ClipboardWireClock.self, forKey: key).wrappedValue,
                  n >= min else { return nil }
            return n
        }
        clipboardClock = clockField(.clipboardClock, min: 0)
        clipboardClockRequest = clockField(.clipboardClockRequest, min: 1)
        clipboardClockReply = clockField(.clipboardClockReply, min: 1)
        supportsDisplayIdentify = try? c.decode(Bool.self, forKey: .supportsDisplayIdentify)
        supportsDisplayHandoff = try? c.decode(Bool.self, forKey: .supportsDisplayHandoff)
        supportsRebuildProxy = try? c.decode(Bool.self, forKey: .supportsRebuildProxy)
        rawUnscaledMouseDeltaSupported = (try? c.decode(Bool.self, forKey: .rawUnscaledMouseDeltaSupported)) ?? false
        if let rawScale = try? c.decodeIfPresent(Double.self, forKey: .systemMouseSpeedScale),
           rawScale.isFinite, rawScale > 0.0 {
            self.systemMouseSpeedScale = rawScale
        } else {
            self.systemMouseSpeedScale = nil
        }
        let wireSpeedScale = try? c.decodeIfPresent(Double.self, forKey: .crossMouseSpeedScale)
        let wireSpeedUpdatedAtMs = try? c.decodeIfPresent(Int64.self, forKey: .crossMouseSpeedUpdatedAtMs)
        let wireSpeedUpdatedBy = try? c.decodeIfPresent(String.self, forKey: .crossMouseSpeedUpdatedBy)
        self.crossMouseSpeed = CrossMouseSpeed.fromWire(
            scale: wireSpeedScale,
            updatedAtMs: wireSpeedUpdatedAtMs,
            updatedBy: wireSpeedUpdatedBy
        )
        self.advertisedEndpoints = try c.decodeIfPresent([PeerAdvertisedEndpoint].self, forKey: .advertisedEndpoints)
        let rawClaims = try c.decodeIfPresent([PeerSmartPortClaim].self, forKey: .smartPortClaims)
        self.smartPortClaims = Self.canonicalizeSmartPortClaims(rawClaims)
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(hostId, forKey: .hostId)
        try c.encode(hostName, forKey: .hostName)
        try c.encode(os, forKey: .os)
        try c.encode(activeDisplayCount, forKey: .activeDisplayCount)
        try c.encode(displays, forKey: .displays)
        try c.encodeIfPresent(localTransport, forKey: .localTransport)
        try c.encodeIfPresent(localLinkLocal, forKey: .localLinkLocal)
        try c.encodeIfPresent(supportsDisplayIdentify, forKey: .supportsDisplayIdentify)
        try c.encodeIfPresent(supportsDisplayHandoff, forKey: .supportsDisplayHandoff)
        try c.encodeIfPresent(supportsRebuildProxy, forKey: .supportsRebuildProxy)
        if rawUnscaledMouseDeltaSupported {
            try c.encode(true, forKey: .rawUnscaledMouseDeltaSupported)
        }
        if let systemMouseSpeedScale, systemMouseSpeedScale.isFinite, systemMouseSpeedScale > 0.0 {
            try c.encode(systemMouseSpeedScale, forKey: .systemMouseSpeedScale)
        }
        if let crossMouseSpeed, crossMouseSpeed.isValid {
            try c.encode(crossMouseSpeed.scale, forKey: .crossMouseSpeedScale)
            try c.encode(crossMouseSpeed.updatedAtMs, forKey: .crossMouseSpeedUpdatedAtMs)
            try c.encode(crossMouseSpeed.updatedBy, forKey: .crossMouseSpeedUpdatedBy)
        }
        if let clipboardClock, clipboardClock <= Self.maxClipboardClock {
            try c.encode(clipboardClock, forKey: .clipboardClock)
        }
        if let clipboardClockRequest, (1...Self.maxClipboardClock).contains(clipboardClockRequest) {
            try c.encode(clipboardClockRequest, forKey: .clipboardClockRequest)
        }
        if let clipboardClockReply, (1...Self.maxClipboardClock).contains(clipboardClockReply) {
            try c.encode(clipboardClockReply, forKey: .clipboardClockReply)
        }
        try c.encodeIfPresent(advertisedEndpoints, forKey: .advertisedEndpoints)
        if let validClaims = Self.canonicalizeSmartPortClaims(smartPortClaims) {
            try c.encode(validClaims, forKey: .smartPortClaims)
        }
    }
}

enum PeerScreenEdge: String, Codable, CaseIterable, Equatable, Sendable {
    case left
    case right
    case top
    case bottom

    var opposite: PeerScreenEdge {
        switch self {
        case .left: return .right
        case .right: return .left
        case .top: return .bottom
        case .bottom: return .top
        }
    }

    var isVerticalBoundary: Bool {
        self == .left || self == .right
    }

    var localizedTitle: String {
        switch self {
        case .left: return "左侧"
        case .right: return "右侧"
        case .top: return "上方"
        case .bottom: return "下方"
        }
    }
}

// 保留 v1 结构用于兼容旧 `peer_identity.json` 无损反序列化
struct PeerScreenAdjacency: Codable, Equatable, Sendable {
    let anchorHostId: String
    let anchorDisplayKey: String
    let peerHostId: String
    let peerDisplayKey: String
    let edgeOnAnchor: PeerScreenEdge
    let offsetMm: Double
}

struct SharedPeerLayout: Codable, Equatable, Sendable {
    let revision: Int64
    let updatedByHostId: String
    let updatedAtMs: Int64
    let adjacency: PeerScreenAdjacency
}

// MARK: - 5.1 Unified Multi-Screen Workspace Layout (0x11 SharedLayoutSync v2)

struct UnifiedDisplayPlacement: Codable, Equatable, Identifiable, Sendable {
    var hostId: String
    var hostOs: String
    var hostName: String
    var displayKey: String
    var pnpId: String
    var serialNumber: UInt32
    var name: String
    var isBuiltin: Bool
    var isPrimary: Bool
    var rotationDegrees: Int
    var widthMm: Double
    var heightMm: Double
    var logicalW: Double
    var logicalH: Double
    var xMm: Double
    var yMm: Double
    var smartMonitorId: String?

    var id: String { "\(hostId)#\(displayKey)" }

    enum CodingKeys: String, CodingKey {
        case hostId
        case hostOs
        case hostName
        case displayKey
        case pnpId
        case serialNumber
        case name
        case isBuiltin
        case isPrimary
        case rotationDegrees
        case widthMm
        case heightMm
        case logicalW
        case logicalH
        case xMm
        case yMm
        case smartMonitorId
    }
    var maxXMm: Double { xMm + widthMm }
    var maxYMm: Double { yMm + heightMm }
    var midXMm: Double { xMm + widthMm * 0.5 }
    var midYMm: Double { yMm + heightMm * 0.5 }

    init(
        hostId: String,
        hostOs: String,
        hostName: String,
        displayKey: String,
        pnpId: String = "",
        serialNumber: UInt32 = 0,
        name: String,
        isBuiltin: Bool = false,
        isPrimary: Bool = false,
        rotationDegrees: Int = 0,
        widthMm: Double,
        heightMm: Double,
        logicalW: Double,
        logicalH: Double,
        xMm: Double,
        yMm: Double,
        smartMonitorId: String? = nil
    ) {
        self.hostId = hostId
        self.hostOs = hostOs.lowercased()
        self.hostName = hostName
        self.displayKey = displayKey
        self.pnpId = pnpId
        self.serialNumber = serialNumber
        self.name = name
        self.isBuiltin = isBuiltin
        self.isPrimary = isPrimary
        self.rotationDegrees = rotationDegrees
        self.widthMm = widthMm
        self.heightMm = heightMm
        self.logicalW = logicalW
        self.logicalH = logicalH
        self.xMm = xMm
        self.yMm = yMm
        self.smartMonitorId = Config.normalizeDeviceId(smartMonitorId)
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decode(String.self, forKey: .hostId)
        self.hostOs = (try c.decodeIfPresent(String.self, forKey: .hostOs) ?? "windows").lowercased()
        self.hostName = try c.decodeIfPresent(String.self, forKey: .hostName) ?? ""
        self.displayKey = try c.decode(String.self, forKey: .displayKey)
        self.pnpId = try c.decodeIfPresent(String.self, forKey: .pnpId) ?? ""
        self.serialNumber = try c.decodeIfPresent(UInt32.self, forKey: .serialNumber) ?? 0
        self.name = try c.decodeIfPresent(String.self, forKey: .name) ?? ""
        self.isBuiltin = try c.decodeIfPresent(Bool.self, forKey: .isBuiltin) ?? false
        self.isPrimary = try c.decodeIfPresent(Bool.self, forKey: .isPrimary) ?? false
        self.rotationDegrees = try c.decodeIfPresent(Int.self, forKey: .rotationDegrees) ?? 0
        self.widthMm = try c.decode(Double.self, forKey: .widthMm)
        self.heightMm = try c.decode(Double.self, forKey: .heightMm)
        self.logicalW = try c.decodeIfPresent(Double.self, forKey: .logicalW) ?? 1920
        self.logicalH = try c.decodeIfPresent(Double.self, forKey: .logicalH) ?? 1080
        self.xMm = try c.decode(Double.self, forKey: .xMm)
        self.yMm = try c.decode(Double.self, forKey: .yMm)
        self.smartMonitorId = Config.normalizeDeviceId(try c.decodeIfPresent(String.self, forKey: .smartMonitorId))
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(hostId, forKey: .hostId)
        try c.encode(hostOs, forKey: .hostOs)
        try c.encode(hostName, forKey: .hostName)
        try c.encode(displayKey, forKey: .displayKey)
        try c.encode(pnpId, forKey: .pnpId)
        try c.encode(serialNumber, forKey: .serialNumber)
        try c.encode(name, forKey: .name)
        try c.encode(isBuiltin, forKey: .isBuiltin)
        try c.encode(isPrimary, forKey: .isPrimary)
        try c.encode(rotationDegrees, forKey: .rotationDegrees)
        try c.encode(widthMm, forKey: .widthMm)
        try c.encode(heightMm, forKey: .heightMm)
        try c.encode(logicalW, forKey: .logicalW)
        try c.encode(logicalH, forKey: .logicalH)
        try c.encode(xMm, forKey: .xMm)
        try c.encode(yMm, forKey: .yMm)
        if let normalizedSmartId = Config.normalizeDeviceId(smartMonitorId) {
            try c.encode(normalizedSmartId, forKey: .smartMonitorId)
        }
    }
}

struct UnifiedWorkspaceLayout: Codable, Equatable, Sendable {
    var v: Int
    var updatedAtMs: Int64
    var updatedByHostId: String
    var applyToSystem: Bool
    var displays: [UnifiedDisplayPlacement]
    var physicalTopology: PhysicalTopologyConfig?
    var sharedNamesOnly: Bool?
    var canonicalOrigins: [String: PeerRememberedOrigin]?

    enum CodingKeys: String, CodingKey {
        case v
        case updatedAtMs
        case updatedByHostId
        case applyToSystem
        case displays
        case physicalTopology
        case sharedNamesOnly
        case canonicalOrigins
    }

    init(
        v: Int = PeerWireConstants.protocolVersion,
        updatedAtMs: Int64,
        updatedByHostId: String,
        applyToSystem: Bool = false,
        displays: [UnifiedDisplayPlacement],
        physicalTopology: PhysicalTopologyConfig? = nil,
        sharedNamesOnly: Bool? = nil,
        canonicalOrigins: [String: PeerRememberedOrigin]? = nil
    ) {
        self.v = v
        self.updatedAtMs = updatedAtMs
        self.updatedByHostId = updatedByHostId
        self.applyToSystem = applyToSystem
        self.displays = displays
        self.physicalTopology = (physicalTopology?.isDefaultEmpty ?? true) ? nil : physicalTopology
        self.sharedNamesOnly = sharedNamesOnly
        self.canonicalOrigins = (canonicalOrigins?.isEmpty ?? true) ? nil : canonicalOrigins
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.v = try c.decodeIfPresent(Int.self, forKey: .v) ?? PeerWireConstants.protocolVersion
        self.updatedAtMs = try c.decode(Int64.self, forKey: .updatedAtMs)
        self.updatedByHostId = try c.decode(String.self, forKey: .updatedByHostId)
        self.applyToSystem = try c.decodeIfPresent(Bool.self, forKey: .applyToSystem) ?? false
        self.displays = try c.decode([UnifiedDisplayPlacement].self, forKey: .displays)
        let decodedTopo = try? c.decodeIfPresent(PhysicalTopologyConfig.self, forKey: .physicalTopology)
        self.physicalTopology = (decodedTopo?.isDefaultEmpty ?? true) ? nil : decodedTopo
        self.sharedNamesOnly = try c.decodeIfPresent(Bool.self, forKey: .sharedNamesOnly)
        let decodedOrigins = PeerRememberedOrigin.decodeLossyDictionary(
            from: c,
            forKey: .canonicalOrigins
        )
        self.canonicalOrigins = decodedOrigins.isEmpty ? nil : decodedOrigins
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(v, forKey: .v)
        try c.encode(updatedAtMs, forKey: .updatedAtMs)
        try c.encode(updatedByHostId, forKey: .updatedByHostId)
        try c.encode(applyToSystem, forKey: .applyToSystem)
        try c.encode(displays, forKey: .displays)
        try c.encodeIfPresent(sharedNamesOnly, forKey: .sharedNamesOnly)
        if let physicalTopology, !physicalTopology.isDefaultEmpty {
            try c.encode(physicalTopology, forKey: .physicalTopology)
        }
        if let canonicalOrigins, !canonicalOrigins.isEmpty {
            try c.encode(canonicalOrigins, forKey: .canonicalOrigins)
        }
    }
}

struct ProjectedOsDisplayOrigin: Equatable, Sendable {
    let displayKey: String
    let osX: Int
    let osY: Int
    let osW: Int
    let osH: Int
}

// MARK: - 5.2 Canonical Network Clock Calibrator (Contract Section 2.4)

struct PeerClockCalibrator: Equatable, Sendable {
    private(set) var peerMinusLocalOffsetMs: Int64 = 0
    private(set) var lastClockBiasMs: Int64 = 0
    private(set) var hasSample: Bool = false

    init(initialBiasMs: Int64 = 0) {
        self.lastClockBiasMs = initialBiasMs
    }

    /// 根据 `client_hello`/`server_hello` 或 `HeartbeatPing`/`HeartbeatPong` 校准 `peerMinusLocalOffsetMs = t2 - (t1 + t3) / 2`
    @discardableResult
    mutating func recordSample(
        localSendTsMs t1: Int64,
        peerTsMs t2: Int64,
        localRecvTsMs t3: Int64,
        localHostId: String,
        peerHostId: String
    ) -> Int64 {
        let midpoint = t1 + (t3 - t1) / 2
        let sample = t2 - midpoint
        if !hasSample || abs(sample - peerMinusLocalOffsetMs) > 250 {
            peerMinusLocalOffsetMs = sample
            hasSample = true
        } else {
            peerMinusLocalOffsetMs = Int64((Double(peerMinusLocalOffsetMs) * 0.5 + Double(sample) * 0.5).rounded())
        }
        updateBias(localHostId: localHostId, peerHostId: peerHostId)
        return lastClockBiasMs
    }

    mutating func updateBias(localHostId: String, peerHostId: String?) {
        guard let peerHostId, !peerHostId.isEmpty else {
            return // 离线保留上次校准值
        }
        if localHostId.lowercased() < peerHostId.lowercased() {
            lastClockBiasMs = 0
        } else if localHostId.lowercased() > peerHostId.lowercased() {
            lastClockBiasMs = peerMinusLocalOffsetMs
        } else {
            lastClockBiasMs = 0
        }
    }

    func canonicalNowMs(
        localEpochMs: Int64 = PeerLayoutEngine.currentEpochMs(),
        currentLayoutUpdatedAtMs: Int64? = nil
    ) -> Int64 {
        let adjusted = localEpochMs + lastClockBiasMs
        let floor = (currentLayoutUpdatedAtMs ?? 0) + 1
        return max(adjusted, floor)
    }
}

struct DdcRelayRequest: Codable, Equatable, Sendable {
    let requestId: String
    let pnpId: String
    let serialNumber: UInt32
    let targetDisplayKey: String
    let vcpCode: UInt8
    let targetInputCode: UInt16

    init(
        requestId: String = UUID().uuidString,
        pnpId: String,
        serialNumber: UInt32,
        targetDisplayKey: String = "",
        vcpCode: UInt8 = DdcVcpCode.inputSource,
        targetInputCode: UInt16
    ) {
        self.requestId = requestId
        self.pnpId = pnpId
        self.serialNumber = serialNumber
        self.targetDisplayKey = targetDisplayKey
        self.vcpCode = vcpCode
        self.targetInputCode = targetInputCode
    }
}

struct DdcRelayAck: Codable, Equatable, Sendable {
    let requestId: String
    let ok: Bool
    let error: String?
    let matchedDisplayKey: String?
    let appliedInputCode: UInt16?

    init(
        requestId: String,
        ok: Bool,
        error: String? = nil,
        matchedDisplayKey: String? = nil,
        appliedInputCode: UInt16? = nil
    ) {
        self.requestId = requestId
        self.ok = ok
        self.error = error
        self.matchedDisplayKey = matchedDisplayKey
        self.appliedInputCode = appliedInputCode
    }
}

// MARK: - 识别共享物理屏（0x18，仅配对控制通道，不执行切源或电源操作）

struct PeerDisplayIdentifyTarget: Encodable, Equatable, Sendable {
    let displayKey: String  // 收件端真实的 displayKey
    let number: Int        // 沿用发起端的工作台编号及显示名
    let name: String

    static func validText(_ text: String, maxBytes: Int) -> Bool {
        (1...maxBytes).contains(text.utf8.count) && !text.unicodeScalars.contains {
            $0.value < 0x20 || (0x7f...0x9f).contains($0.value) || $0.value == 0x2028 || $0.value == 0x2029
        }
    }

    var isValid: Bool {
        (1...32).contains(number) && Self.validText(displayKey, maxBytes: 512) && Self.validText(name, maxBytes: 256)
    }
}

struct PeerDisplayIdentifyRequest: Encodable, Equatable, Sendable {
    let targets: [PeerDisplayIdentifyTarget]

    init?(targets: [PeerDisplayIdentifyTarget]) {
        guard (1...32).contains(targets.count), targets.allSatisfy(\.isValid),
              Set(targets.map(\.displayKey)).count == targets.count,
              Set(targets.map(\.number)).count == targets.count else { return nil }
        self.targets = targets
    }

    // Foundation 容许重复键、尾逗号和自动识别 UTF-16。固定格式只有一个根字段、
    // 每个目标三个字段，所以字符串外的冒号与逗号数量必须精确匹配。
    private static func hasExactStructure(_ payload: Data, count: Int) -> Bool {
        var quoted = false, escaped = false
        var colons = 0, commas = 0
        for byte in payload {
            if byte == 0 { return false }
            if escaped { escaped = false; continue }
            if byte == 0x5c && quoted { escaped = true; continue }
            if byte == 0x22 { quoted.toggle(); continue }
            guard !quoted else { continue }
            if byte == 0x3a { colons += 1 }
            if byte == 0x2c { commas += 1 }
        }
        return colons == 3 * count + 1 && commas == 3 * count - 1
    }


    static func decode(_ payload: Data) -> Self? {
        // 先限定原始帧，再严格校验字段和整数类型，避免 Bool / 浮点数被桥接为 Int。
        guard payload.count <= 64 * 1024, String(data: payload, encoding: .utf8) != nil,
              let object = try? JSONSerialization.jsonObject(with: payload) as? [String: Any],
              object.count == 1, let rows = object["targets"] as? [[String: Any]],
              (1...32).contains(rows.count), hasExactStructure(payload, count: rows.count) else { return nil }
        var targets: [PeerDisplayIdentifyTarget] = []
        for row in rows {
            guard row.count == 3, let key = row["displayKey"] as? String, let name = row["name"] as? String,
                  let number = row["number"] as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID(),
                  !CFNumberIsFloatType(number), let value = number as? Int else { return nil }
            targets.append(PeerDisplayIdentifyTarget(displayKey: key, number: value, name: name))
        }
        return Self(targets: targets)
    }
}

// MARK: - 5.2b 跨机亮度协同与目标屏 HUD（0x16 DisplayBrightnessStep & 0x17 DisplayBrightnessHud）

struct PeerDisplayBrightnessStep: Codable, Equatable, Sendable {
    let senderHostId: String
    let direction: Int
    let isRepeat: Bool
    let released: Bool
    let targetDisplayKey: String?
    let physicalGroupId: String?
    let targetPercent: Int?
    let relayExecutionOnly: Bool?

    enum CodingKeys: String, CodingKey {
        case senderHostId
        case direction
        case isRepeat
        case released
        case targetDisplayKey
        case physicalGroupId
        case targetPercent
        case relayExecutionOnly
    }

    init(
        senderHostId: String,
        direction: Int,
        isRepeat: Bool = false,
        released: Bool = false,
        targetDisplayKey: String? = nil,
        physicalGroupId: String? = nil,
        targetPercent: Int? = nil,
        relayExecutionOnly: Bool? = nil
    ) {
        self.senderHostId = senderHostId
        self.direction = direction
        self.isRepeat = isRepeat
        self.released = released
        let trimmedKey = targetDisplayKey?.trimmingCharacters(in: .whitespacesAndNewlines)
        self.targetDisplayKey = (trimmedKey?.isEmpty == false) ? trimmedKey : nil
        let trimmedGroup = physicalGroupId?.trimmingCharacters(in: .whitespacesAndNewlines)
        self.physicalGroupId = (trimmedGroup?.isEmpty == false) ? trimmedGroup : nil
        if let targetPercent, targetPercent >= 0 {
            self.targetPercent = min(100, targetPercent)
        } else {
            self.targetPercent = nil
        }
        self.relayExecutionOnly = relayExecutionOnly
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let senderHostId = try c.decodeIfPresent(String.self, forKey: .senderHostId) ?? ""
        let direction = try c.decodeIfPresent(Int.self, forKey: .direction) ?? 0
        let isRepeat = try c.decodeIfPresent(Bool.self, forKey: .isRepeat) ?? false
        let released = try c.decodeIfPresent(Bool.self, forKey: .released) ?? false
        let targetDisplayKey = try c.decodeIfPresent(String.self, forKey: .targetDisplayKey)
        let physicalGroupId = try c.decodeIfPresent(String.self, forKey: .physicalGroupId)
        let targetPercent = try c.decodeIfPresent(Int.self, forKey: .targetPercent)
        let relayExecutionOnly = try c.decodeIfPresent(Bool.self, forKey: .relayExecutionOnly)
        self.init(
            senderHostId: senderHostId,
            direction: direction,
            isRepeat: isRepeat,
            released: released,
            targetDisplayKey: targetDisplayKey,
            physicalGroupId: physicalGroupId,
            targetPercent: targetPercent,
            relayExecutionOnly: relayExecutionOnly
        )
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(senderHostId, forKey: .senderHostId)
        try c.encode(direction, forKey: .direction)
        try c.encode(isRepeat, forKey: .isRepeat)
        try c.encode(released, forKey: .released)
        try c.encodeIfPresent(targetDisplayKey, forKey: .targetDisplayKey)
        try c.encodeIfPresent(physicalGroupId, forKey: .physicalGroupId)
        try c.encodeIfPresent(targetPercent, forKey: .targetPercent)
        try c.encodeIfPresent(relayExecutionOnly, forKey: .relayExecutionOnly)
    }
}

struct PeerDisplayBrightnessHud: Codable, Equatable, Sendable {
    let senderHostId: String
    let targetDisplayKey: String
    let physicalGroupId: String?
    let monitorName: String
    let percent: Int
    let holdRemainingSec: Int?
    let holdProgress: Double?

    enum CodingKeys: String, CodingKey {
        case senderHostId
        case targetDisplayKey
        case physicalGroupId
        case monitorName
        case percent
        case holdRemainingSec
        case holdProgress
    }

    init(
        senderHostId: String,
        targetDisplayKey: String,
        physicalGroupId: String? = nil,
        monitorName: String,
        percent: Int,
        holdRemainingSec: Int? = nil,
        holdProgress: Double? = nil
    ) {
        self.senderHostId = senderHostId
        self.targetDisplayKey = targetDisplayKey.trimmingCharacters(in: .whitespacesAndNewlines)
        let trimmedGroup = physicalGroupId?.trimmingCharacters(in: .whitespacesAndNewlines)
        self.physicalGroupId = (trimmedGroup?.isEmpty == false) ? trimmedGroup : nil
        self.monitorName = monitorName
        self.percent = min(max(percent, 0), 100)
        self.holdRemainingSec = holdRemainingSec
        if let holdProgress, holdProgress.isFinite {
            self.holdProgress = min(max(holdProgress, 0.0), 1.0)
        } else {
            self.holdProgress = nil
        }
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let senderHostId = try c.decodeIfPresent(String.self, forKey: .senderHostId) ?? ""
        let targetDisplayKey = try c.decodeIfPresent(String.self, forKey: .targetDisplayKey) ?? ""
        let physicalGroupId = try c.decodeIfPresent(String.self, forKey: .physicalGroupId)
        let monitorName = try c.decodeIfPresent(String.self, forKey: .monitorName) ?? ""
        let percent = try c.decodeIfPresent(Int.self, forKey: .percent) ?? 0
        let holdRemainingSec = try c.decodeIfPresent(Int.self, forKey: .holdRemainingSec)
        let holdProgress = try c.decodeIfPresent(Double.self, forKey: .holdProgress)
        self.init(
            senderHostId: senderHostId,
            targetDisplayKey: targetDisplayKey,
            physicalGroupId: physicalGroupId,
            monitorName: monitorName,
            percent: percent,
            holdRemainingSec: holdRemainingSec,
            holdProgress: holdProgress
        )
    }

    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(senderHostId, forKey: .senderHostId)
        try c.encode(targetDisplayKey, forKey: .targetDisplayKey)
        try c.encodeIfPresent(physicalGroupId, forKey: .physicalGroupId)
        try c.encode(monitorName, forKey: .monitorName)
        try c.encode(percent, forKey: .percent)
        try c.encodeIfPresent(holdRemainingSec, forKey: .holdRemainingSec)
        try c.encodeIfPresent(holdProgress, forKey: .holdProgress)
    }
}

// MARK: - 5.3 实屏物理校准协议帧（0x14 CalibrationStateSync JSON & 0x15 CalibrationCursorSync 16B BE）

struct CalibrationStateSyncPayload: Codable, Equatable, Sendable {
    let v: Int
    let calibrationId: UInt32
    let active: Bool
    let initiatorHostId: String
    let activeDriverHostId: String
    let tsMs: Int64
    let reason: String // "user_start" | "user_commit" | "user_cancel" | "abort_safety"

    init(
        v: Int = PeerWireConstants.protocolVersion,
        calibrationId: UInt32,
        active: Bool,
        initiatorHostId: String,
        activeDriverHostId: String,
        tsMs: Int64 = PeerLayoutEngine.currentEpochMs(),
        reason: String
    ) {
        self.v = v
        self.calibrationId = calibrationId
        self.active = active
        self.initiatorHostId = initiatorHostId
        self.activeDriverHostId = activeDriverHostId
        self.tsMs = tsMs
        self.reason = reason
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.v = try c.decodeIfPresent(Int.self, forKey: .v) ?? PeerWireConstants.protocolVersion
        self.calibrationId = try c.decode(UInt32.self, forKey: .calibrationId)
        self.active = try c.decode(Bool.self, forKey: .active)
        self.initiatorHostId = try c.decodeIfPresent(String.self, forKey: .initiatorHostId) ?? ""
        self.activeDriverHostId = try c.decodeIfPresent(String.self, forKey: .activeDriverHostId) ?? ""
        self.tsMs = try c.decodeIfPresent(Int64.self, forKey: .tsMs) ?? 0
        self.reason = try c.decodeIfPresent(String.self, forKey: .reason) ?? ""
    }
}

/// 0x15 CalibrationCursorSync（固定 16 字节大端二进制）：
/// `[0..3: uint32_be calibrationId][4: uint8 flags (bit0=visible, bit1=dragging)][5..7: 0]`
/// `[8..11: float32_be cursorXMm][12..15: float32_be cursorYMm]`
struct CalibrationCursorSyncPayload: Equatable, Sendable {
    static let encodedByteCount: Int = 16
    static let flagVisible: UInt8 = 0x01
    static let flagDragging: UInt8 = 0x02

    let calibrationId: UInt32
    let visible: Bool
    let dragging: Bool
    let cursorXMm: Float
    let cursorYMm: Float

    var flags: UInt8 {
        (visible ? Self.flagVisible : 0) | (dragging ? Self.flagDragging : 0)
    }

    init(
        calibrationId: UInt32,
        visible: Bool,
        dragging: Bool,
        cursorXMm: Float,
        cursorYMm: Float
    ) {
        self.calibrationId = calibrationId
        self.visible = visible
        self.dragging = dragging
        self.cursorXMm = cursorXMm
        self.cursorYMm = cursorYMm
    }

    func encode() -> Data {
        var out = Data()
        out.reserveCapacity(Self.encodedByteCount)
        appendBE32(calibrationId, to: &out)
        out.append(flags)
        out.append(0)
        out.append(0)
        out.append(0)
        appendBE32(cursorXMm.bitPattern, to: &out)
        appendBE32(cursorYMm.bitPattern, to: &out)
        return out
    }

    static func decode(_ data: Data) throws -> CalibrationCursorSyncPayload {
        guard data.count == encodedByteCount else {
            throw PeerWireError.invalidLength(data.count)
        }
        let calibrationId = readBE32(data, offset: 0)
        let flags = data[data.index(data.startIndex, offsetBy: 4)]
        let xBits = readBE32(data, offset: 8)
        let yBits = readBE32(data, offset: 12)
        let cursorXMm = Float(bitPattern: xBits)
        let cursorYMm = Float(bitPattern: yBits)
        guard cursorXMm.isFinite, cursorYMm.isFinite else {
            throw PeerWireError.malformedHeader
        }
        return CalibrationCursorSyncPayload(
            calibrationId: calibrationId,
            visible: (flags & flagVisible) != 0,
            dragging: (flags & flagDragging) != 0,
            cursorXMm: cursorXMm,
            cursorYMm: cursorYMm
        )
    }
}

// MARK: - 6. 物理毫米坐标映射、统一多屏布局引擎与每系统投影算法（纯函数，100% 可单测）

struct PeerOverlapSeam: Equatable, Sendable {
    let edgeOnAnchor: PeerScreenEdge
    /// 重叠段物理长度（毫米）
    let overlapLengthMm: Double
    /// Anchor 屏幕边缘坐标轴上的重叠起止点（逻辑点；左右边为 Y 轴，上下边为 X 轴）
    let anchorStartPt: Double
    let anchorEndPt: Double
    /// Peer 屏幕相对边缘坐标轴上的重叠起止点（逻辑点；左右边为 Y 轴，上下边为 X 轴）
    let peerStartPt: Double
    let peerEndPt: Double
}

enum WorkspaceSeamKind: String, Codable, Equatable, Sendable {
    case intraHost
    case crossHost
}

enum WorkspaceSeamAxis: String, Codable, Equatable, Sendable {
    case vertical
    case horizontal
}

struct WorkspaceSeamDescriptor: Equatable, Identifiable, Sendable {
    let seamId: String
    let kind: WorkspaceSeamKind
    let axis: WorkspaceSeamAxis
    let anchorHostId: String
    let anchorDisplayKey: String
    let targetHostId: String
    let targetDisplayKey: String
    let anchorEdge: PeerScreenEdge
    let targetEdge: PeerScreenEdge
    let anchorStartLogical: Double
    let anchorEndLogical: Double
    let targetStartLogical: Double
    let targetEndLogical: Double
    let overlapStartMm: Double
    let overlapEndMm: Double
    let offsetMm: Double

    var id: String { seamId }
    var overlapLengthMm: Double { max(0.0, overlapEndMm - overlapStartMm) }
}

// Precompute the two physical edges once per layout. A bezel gap must
// not make one side of the same calibration mark dimmer than the other.
struct CalibrationFocusBand {
    let seam: WorkspaceSeamDescriptor
    let anchorMm: Double
    let targetMm: Double

    init?(seam: WorkspaceSeamDescriptor, layout: UnifiedWorkspaceLayout) {
        guard let a = layout.displays.first(where: {
            $0.hostId == seam.anchorHostId && $0.displayKey == seam.anchorDisplayKey
        }), let b = layout.displays.first(where: {
            $0.hostId == seam.targetHostId && $0.displayKey == seam.targetDisplayKey
        }) else { return nil }
        func coordinate(_ p: UnifiedDisplayPlacement, _ edge: PeerScreenEdge) -> Double {
            switch edge {
            case .left: return p.xMm
            case .right: return p.maxXMm
            case .top: return p.yMm
            case .bottom: return p.maxYMm
            }
        }
        self.seam = seam
        anchorMm = coordinate(a, seam.anchorEdge)
        targetMm = coordinate(b, seam.targetEdge)
    }

    static func nearest(in bands: [Self], cursorMm: CGPoint, dragging: Bool,
                        selected: String?) -> (id: String, alpha: Double)? {
        guard cursorMm.x.isFinite, cursorMm.y.isFinite else { return nil }
        var best: (id: String, alpha: Double)?
        var limit = 28.0
        for band in bands {
            let seam = band.seam
            let vertical = seam.axis == .vertical
            let tangent = Double(vertical ? cursorMm.y : cursorMm.x)
            guard tangent >= seam.overlapStartMm - 0.5, tangent <= seam.overlapEndMm + 0.5 else { continue }
            if seam.seamId == selected { return (seam.seamId, 1) }
            let normal = Double(vertical ? cursorMm.x : cursorMm.y)
            let distance = min(abs(normal - band.anchorMm), abs(normal - band.targetMm))
            if distance >= limit { continue }
            limit = distance
            let t = min(1, (28 - distance) / 20)
            best = (seam.seamId, dragging ? 1 : t * t * (3 - 2 * t))
        }
        return best
    }
}

struct DisplayEdgeSegment: Equatable, Sendable {
    let startLogical: Double
    let endLogical: Double
    let isBlueSeam: Bool
    let seamId: String?
}

struct DisplayBorderLayout: Equatable, Identifiable, Sendable {
    let hostId: String
    let displayKey: String
    let left: [DisplayEdgeSegment]
    let right: [DisplayEdgeSegment]
    let top: [DisplayEdgeSegment]
    let bottom: [DisplayEdgeSegment]

    var id: String { "\(hostId)#\(displayKey)" }

    func segments(for edge: PeerScreenEdge) -> [DisplayEdgeSegment] {
        switch edge {
        case .left: return left
        case .right: return right
        case .top: return top
        case .bottom: return bottom
        }
    }
}

struct WorkspaceSeamResolution: Equatable, Sendable {
    let seams: [WorkspaceSeamDescriptor]
    let borders: [DisplayBorderLayout]

    func border(hostId: String, displayKey: String) -> DisplayBorderLayout? {
        borders.first { $0.hostId == hostId && $0.displayKey == displayKey }
    }
}

struct SeamFixedMovingResolution: Equatable, Sendable {
    let rootIdx: Int
    let fixedIdx: Int
    let movingIdx: Int
    let fixedIsA: Bool
    let movingSubtree: Set<Int>
}

enum PeerLayoutEngine {
    static let seamTouchGapMaxMm: Double = 15.0
    static let seamMinOverlapMm: Double = 20.0

    /// 统一非法幽灵 `displayKey` 判定（空串、全零 UUID、全零 EDID）。
    static func isInvalidDisplayKey(_ raw: String) -> Bool {
        DisplayIdentityMapper.isInvalidDisplayKey(raw)
    }

    /// 判定复合原点键 `hostId#displayKey` 是否非法（缺少 `#`、`hostId` 为空或 `displayKey` 为非法幽灵键）。
    static func isInvalidCompositeOriginKey(_ compositeKey: String) -> Bool {
        guard let hashIdx = compositeKey.firstIndex(of: "#") else { return true }
        let hostId = compositeKey[..<hashIdx].trimmingCharacters(in: .whitespacesAndNewlines)
        let displayKey = String(compositeKey[compositeKey.index(after: hashIdx)...])
        return hostId.isEmpty || isInvalidDisplayKey(displayKey)
    }

    /// 判定端点键 `hostId|displayKey` 是否非法（缺少 `|`、`hostId` 为空或 `displayKey` 为非法幽灵键）。
    static func isInvalidEndpointKey(_ endpointKey: String) -> Bool {
        guard let pipeIdx = endpointKey.firstIndex(of: "|") else { return true }
        let hostId = endpointKey[..<pipeIdx].trimmingCharacters(in: .whitespacesAndNewlines)
        let displayKey = String(endpointKey[endpointKey.index(after: pipeIdx)...])
        return hostId.isEmpty || isInvalidDisplayKey(displayKey)
    }
    /// 首次默认布局（用于单屏对回退）：对端主屏放在本机主屏右侧，并在物理毫米上垂直居中对齐。
    static func defaultAdjacency(
        anchorHostId: String,
        anchorDisplay: PeerDisplayDescriptor,
        peerHostId: String,
        peerDisplay: PeerDisplayDescriptor
    ) -> PeerScreenAdjacency {
        let centeredOffsetMm = (anchorDisplay.orientedHeightMm - peerDisplay.orientedHeightMm) / 2.0
        return PeerScreenAdjacency(
            anchorHostId: anchorHostId,
            anchorDisplayKey: anchorDisplay.displayKey,
            peerHostId: peerHostId,
            peerDisplayKey: peerDisplay.displayKey,
            edgeOnAnchor: .right,
            offsetMm: centeredOffsetMm
        )
    }

    static func defaultLayout(
        anchorHostId: String,
        anchorDisplay: PeerDisplayDescriptor,
        peerHostId: String,
        peerDisplay: PeerDisplayDescriptor,
        updatedAtMs: Int64 = currentEpochMs()
    ) -> SharedPeerLayout {
        SharedPeerLayout(
            revision: 1,
            updatedByHostId: anchorHostId,
            updatedAtMs: updatedAtMs,
            adjacency: defaultAdjacency(
                anchorHostId: anchorHostId,
                anchorDisplay: anchorDisplay,
                peerHostId: peerHostId,
                peerDisplay: peerDisplay
            )
        )
    }

    /// 严格 Latest-`updatedAtMs`-Wins 冲突仲裁（Contract Section 3.2）
    static func resolveConflict(
        local: UnifiedWorkspaceLayout?,
        remote: UnifiedWorkspaceLayout
    ) -> UnifiedWorkspaceLayout {
        guard let local else { return remote }
        if remote.updatedAtMs != local.updatedAtMs {
            return remote.updatedAtMs > local.updatedAtMs ? remote : local
        }
        return remote.updatedByHostId >= local.updatedByHostId ? remote : local
    }

    /// 兼容 v1 测试/回退的冲突仲裁（同样以最新 `updatedAtMs` 优先）
    static func resolveConflict(local: SharedPeerLayout?, remote: SharedPeerLayout) -> SharedPeerLayout {
        guard let local else { return remote }
        if remote.updatedAtMs != local.updatedAtMs {
            return remote.updatedAtMs > local.updatedAtMs ? remote : local
        }
        return remote.updatedByHostId >= local.updatedByHostId ? remote : local
    }

    // MARK: - 6.1 OS 活跃显示拓扑 -> 物理毫米集群（Edge-Preserving BFS，Contract Section 3.3）

    static func convertHostTopologyToMmPlacements(
        topology: PeerHostTopology,
        anchorOriginMm: CGPoint = .zero
    ) -> [UnifiedDisplayPlacement] {
        let active = topology.displays.filter { $0.isActive && !PeerLayoutEngine.isInvalidDisplayKey($0.displayKey) }
        guard !active.isEmpty else { return [] }

        let primary = active.first(where: \.isPrimary)
            ?? active.first(where: { abs($0.boundsX) < 0.5 && abs($0.boundsY) < 0.5 })
            ?? active[0]

        func makePlacement(_ desc: PeerDisplayDescriptor, xMm: Double, yMm: Double) -> UnifiedDisplayPlacement {
            UnifiedDisplayPlacement(
                hostId: topology.hostId,
                hostOs: topology.os,
                hostName: topology.hostName,
                displayKey: desc.displayKey,
                pnpId: desc.pnpId,
                serialNumber: desc.serialNumber,
                name: desc.name,
                isBuiltin: desc.isBuiltin,
                isPrimary: desc.isPrimary || desc.displayKey == primary.displayKey,
                rotationDegrees: desc.rotationDegrees,
                widthMm: round1(max(desc.orientedWidthMm, 10.0)),
                heightMm: round1(max(desc.orientedHeightMm, 10.0)),
                logicalW: max(desc.boundsW, 1.0),
                logicalH: max(desc.boundsH, 1.0),
                xMm: round1(xMm),
                yMm: round1(yMm),
                smartMonitorId: desc.smartMonitorId
            )
        }

        let primaryPlaced = makePlacement(primary, xMm: Double(anchorOriginMm.x), yMm: Double(anchorOriginMm.y))
        var placed: [(desc: PeerDisplayDescriptor, placement: UnifiedDisplayPlacement)] = [(primary, primaryPlaced)]
        var remaining = active.filter { $0.displayKey != primary.displayKey }

        while !remaining.isEmpty {
            var matchedIndex: Int?
            var matchedPlacement: UnifiedDisplayPlacement?

            outer: for (idx, d) in remaining.enumerated() {
                for (aDesc, aPl) in placed {
                    if let pos = adjacentMmPosition(candidate: d, anchorDesc: aDesc, anchorPlacement: aPl) {
                        matchedIndex = idx
                        matchedPlacement = makePlacement(d, xMm: pos.xMm, yMm: pos.yMm)
                        break outer
                    }
                }
            }

            if let idx = matchedIndex, let placement = matchedPlacement {
                let desc = remaining.remove(at: idx)
                placed.append((desc, placement))
            } else {
                // Fallback: non-touching display scaled by primary mm/pt ratio
                let desc = remaining.removeFirst()
                let scale = primaryPlaced.widthMm / max(primary.boundsW, 1.0)
                let xMm = primaryPlaced.xMm + (desc.boundsX - primary.boundsX) * scale
                let yMm = primaryPlaced.yMm + (desc.boundsY - primary.boundsY) * scale
                placed.append((desc, makePlacement(desc, xMm: xMm, yMm: yMm)))
            }
        }

        return placed.map(\.placement)
    }

    private static func adjacentMmPosition(
        candidate d: PeerDisplayDescriptor,
        anchorDesc a: PeerDisplayDescriptor,
        anchorPlacement aPl: UnifiedDisplayPlacement
    ) -> (xMm: Double, yMm: Double)? {
        let gapTol = 8.0
        let vOverlap = min(a.boundsY + a.boundsH, d.boundsY + d.boundsH) - max(a.boundsY, d.boundsY)
        let hOverlap = min(a.boundsX + a.boundsW, d.boundsX + d.boundsW) - max(a.boundsX, d.boundsX)
        let dWidthMm = max(d.orientedWidthMm, 10.0)
        let dHeightMm = max(d.orientedHeightMm, 10.0)

        // Right of A
        if abs(d.boundsX - (a.boundsX + a.boundsW)) <= gapTol && vOverlap >= -gapTol {
            let xMm = aPl.xMm + aPl.widthMm
            let ovStartOs = max(a.boundsY, d.boundsY)
            let ovEndOs = min(a.boundsY + a.boundsH, d.boundsY + d.boundsH)
            let dMidY = d.boundsY + d.boundsH * 0.5
            let yRefOs = (ovEndOs >= ovStartOs)
                ? 0.5 * (ovStartOs + ovEndOs)
                : clamp(dMidY, min: a.boundsY, max: a.boundsY + a.boundsH)
            let yRefMm = aPl.yMm + ((yRefOs - a.boundsY) / max(a.boundsH, 1.0)) * aPl.heightMm
            let yMm = yRefMm - ((yRefOs - d.boundsY) / max(d.boundsH, 1.0)) * dHeightMm
            return (xMm, yMm)
        }
        // Left of A
        if abs((d.boundsX + d.boundsW) - a.boundsX) <= gapTol && vOverlap >= -gapTol {
            let xMm = aPl.xMm - dWidthMm
            let ovStartOs = max(a.boundsY, d.boundsY)
            let ovEndOs = min(a.boundsY + a.boundsH, d.boundsY + d.boundsH)
            let dMidY = d.boundsY + d.boundsH * 0.5
            let yRefOs = (ovEndOs >= ovStartOs)
                ? 0.5 * (ovStartOs + ovEndOs)
                : clamp(dMidY, min: a.boundsY, max: a.boundsY + a.boundsH)
            let yRefMm = aPl.yMm + ((yRefOs - a.boundsY) / max(a.boundsH, 1.0)) * aPl.heightMm
            let yMm = yRefMm - ((yRefOs - d.boundsY) / max(d.boundsH, 1.0)) * dHeightMm
            return (xMm, yMm)
        }
        // Bottom of A
        if abs(d.boundsY - (a.boundsY + a.boundsH)) <= gapTol && hOverlap >= -gapTol {
            let yMm = aPl.yMm + aPl.heightMm
            let ovStartOs = max(a.boundsX, d.boundsX)
            let ovEndOs = min(a.boundsX + a.boundsW, d.boundsX + d.boundsW)
            let dMidX = d.boundsX + d.boundsW * 0.5
            let xRefOs = (ovEndOs >= ovStartOs)
                ? 0.5 * (ovStartOs + ovEndOs)
                : clamp(dMidX, min: a.boundsX, max: a.boundsX + a.boundsW)
            let xRefMm = aPl.xMm + ((xRefOs - a.boundsX) / max(a.boundsW, 1.0)) * aPl.widthMm
            let xMm = xRefMm - ((xRefOs - d.boundsX) / max(d.boundsW, 1.0)) * dWidthMm
            return (xMm, yMm)
        }
        // Top of A
        if abs((d.boundsY + d.boundsH) - a.boundsY) <= gapTol && hOverlap >= -gapTol {
            let yMm = aPl.yMm - dHeightMm
            let ovStartOs = max(a.boundsX, d.boundsX)
            let ovEndOs = min(a.boundsX + a.boundsW, d.boundsX + d.boundsW)
            let dMidX = d.boundsX + d.boundsW * 0.5
            let xRefOs = (ovEndOs >= ovStartOs)
                ? 0.5 * (ovStartOs + ovEndOs)
                : clamp(dMidX, min: a.boundsX, max: a.boundsX + a.boundsW)
            let xRefMm = aPl.xMm + ((xRefOs - a.boundsX) / max(a.boundsW, 1.0)) * aPl.widthMm
            let xMm = xRefMm - ((xRefOs - d.boundsX) / max(d.boundsW, 1.0)) * dWidthMm
            return (xMm, yMm)
        }
        return nil
    }

    // MARK: - 6.2 合成 / 增量合并统一多屏布局 + OS 变更实时同步（Contract Section 3.1–3.3）

    /// 将单主机活跃拓扑按物理毫米 BFS 转换后，通过「已有布局中仍存活的参考屏」平移对齐，
    /// 避免盒盖/开盖或主屏下线回归时锚点错配导致的整组布局漂移与碰撞打散：
    /// - 优先选用 `isPrimary == true` 且在 `existingByKey` 中存在的屏作为参考屏；
    /// - 否则选用 `raw` 中第一个在 `existingByKey` 中存在的存活屏；
    /// - 若整组屏均不在 `existingByKey` 中，回退至 `fallbackAnchor`（默认 `.zero`）。
    /// 判定两块显示器是否对应同一物理显示器：
    /// 1. 双方 `smartMonitorId` 均非空且大小写不敏感相等；或
    /// 2. 双方归一化 `pnpId` 均非空、`serialNumber != 0` 且 `pnpId` 与 `serialNumber` 均相等。
    static func isSamePhysicalDisplay(
        smartMonitorIdA: String?,
        pnpIdA: String,
        serialNumberA: UInt32,
        smartMonitorIdB: String?,
        pnpIdB: String,
        serialNumberB: UInt32
    ) -> Bool {
        if let idA = Config.normalizeDeviceId(smartMonitorIdA),
           let idB = Config.normalizeDeviceId(smartMonitorIdB),
           idA.caseInsensitiveCompare(idB) == .orderedSame {
            return true
        }
        let pnpA = pnpIdA.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        let pnpB = pnpIdB.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        if !pnpA.isEmpty, !pnpB.isEmpty,
           serialNumberA != 0, serialNumberB != 0,
           pnpA == pnpB, serialNumberA == serialNumberB {
            return true
        }
        return false
    }

    static func isSamePhysicalDisplay(_ a: UnifiedDisplayPlacement, _ b: UnifiedDisplayPlacement) -> Bool {
        isSamePhysicalDisplay(
            smartMonitorIdA: a.smartMonitorId,
            pnpIdA: a.pnpId,
            serialNumberA: a.serialNumber,
            smartMonitorIdB: b.smartMonitorId,
            pnpIdB: b.pnpId,
            serialNumberB: b.serialNumber
        )
    }

    static func isSamePhysicalDisplay(_ a: PeerDisplayDescriptor, _ b: PeerDisplayDescriptor) -> Bool {
        isSamePhysicalDisplay(
            smartMonitorIdA: a.smartMonitorId,
            pnpIdA: a.pnpId,
            serialNumberA: a.serialNumber,
            smartMonitorIdB: b.smartMonitorId,
            pnpIdB: b.pnpId,
            serialNumberB: b.serialNumber
        )
    }

    private static let crossOsEdidOverlapToleranceMm: Double = 8.0
    static let siblingRelocationThresholdMm: Double = 15.0

    private static func originRecords(from points: [String: CGPoint]) -> [String: PeerRememberedOrigin] {
        var out: [String: PeerRememberedOrigin] = [:]
        out.reserveCapacity(points.count)
        for (key, pt) in points {
            out[key] = PeerRememberedOrigin(xMm: Double(pt.x), yMm: Double(pt.y))
        }
        return out
    }

    private static func findLiveSiblingOrigin(
        hostId: String,
        displayKey: String,
        widthMm: Double,
        heightMm: Double,
        existingDisplays: [UnifiedDisplayPlacement],
        physicalTopology: PhysicalTopologyConfig?
    ) -> (origin: CGPoint, sameOrientation: Bool, center: CGPoint)? {
        guard let physicalTopology, !existingDisplays.isEmpty else { return nil }
        let ep = PhysicalTopologyConfig.endpointKey(hostId: hostId, displayKey: displayKey)
        guard let group = physicalTopology.mergedGroup(containingEndpoint: ep) else { return nil }
        let wantLandscape = widthMm >= heightMm
        var crossOrientationFallback: (origin: CGPoint, sameOrientation: Bool, center: CGPoint)?
        for candidateEp in group.endpointKeys {
            guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
            if parsed.hostId == hostId && parsed.displayKey == displayKey { continue }
            if let sib = existingDisplays.first(where: { $0.hostId == parsed.hostId && $0.displayKey == parsed.displayKey }) {
                let sibLandscape = sib.widthMm >= sib.heightMm
                let x = round1(sib.xMm + (sib.widthMm - widthMm) * 0.5)
                let y = round1(sib.yMm + (sib.heightMm - heightMm) * 0.5)
                let center = CGPoint(x: sib.xMm + sib.widthMm * 0.5, y: sib.yMm + sib.heightMm * 0.5)
                if sibLandscape == wantLandscape {
                    return (origin: CGPoint(x: x, y: y), sameOrientation: true, center: center)
                }
                if crossOrientationFallback == nil {
                    crossOrientationFallback = (origin: CGPoint(x: x, y: y), sameOrientation: false, center: center)
                }
            }
        }
        return crossOrientationFallback
    }

    private static func findRememberedSiblingOrigin(
        hostId: String,
        displayKey: String,
        itemWidthMm: Double,
        itemHeightMm: Double,
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig?
    ) -> (origin: CGPoint, updatedAtMs: Int64, sameOrientation: Bool, center: CGPoint?)? {
        guard let physicalTopology, !rememberedOriginRecords.isEmpty else { return nil }
        let ep = PhysicalTopologyConfig.endpointKey(hostId: hostId, displayKey: displayKey)
        guard let group = physicalTopology.mergedGroup(containingEndpoint: ep) else { return nil }
        let wantLandscape = itemWidthMm >= itemHeightMm
        var bestSame: (origin: CGPoint, updatedAtMs: Int64, sameOrientation: Bool, center: CGPoint?)?
        var bestCrossWithSize: (origin: CGPoint, updatedAtMs: Int64, sameOrientation: Bool, center: CGPoint?)?
        var bestSizeless: (origin: CGPoint, updatedAtMs: Int64, sameOrientation: Bool, center: CGPoint?)?

        for candidateEp in group.endpointKeys {
            guard let parsed = PhysicalTopologyConfig.parseEndpointKey(candidateEp) else { continue }
            if parsed.hostId == hostId && parsed.displayKey == displayKey { continue }
            guard let rem = rememberedOriginRecords["\(parsed.hostId)#\(parsed.displayKey)"],
                  rem.xMm.isFinite, rem.yMm.isFinite else { continue }
            let hasSize: Bool
            let isSameOrientation: Bool
            let center: CGPoint?
            if let w = rem.widthMm, let h = rem.heightMm, w.isFinite, h.isFinite, w > 0, h > 0 {
                let sibLandscape = w >= h
                isSameOrientation = (sibLandscape == wantLandscape)
                hasSize = true
                center = CGPoint(x: rem.xMm + w * 0.5, y: rem.yMm + h * 0.5)
            } else {
                isSameOrientation = false
                hasSize = false
                center = nil
            }
            let stamp = rem.updatedAtMs ?? 0
            let resolvedOrigin: CGPoint
            if hasSize,
               let w = rem.widthMm, let h = rem.heightMm,
               itemWidthMm.isFinite, itemHeightMm.isFinite, itemWidthMm > 0, itemHeightMm > 0 {
                resolvedOrigin = CGPoint(
                    x: round1(rem.xMm + (w - itemWidthMm) * 0.5),
                    y: round1(rem.yMm + (h - itemHeightMm) * 0.5)
                )
            } else {
                resolvedOrigin = CGPoint(x: rem.xMm, y: rem.yMm)
            }
            if isSameOrientation {
                if bestSame == nil || stamp > bestSame!.updatedAtMs {
                    bestSame = (origin: resolvedOrigin, updatedAtMs: stamp, sameOrientation: true, center: center)
                }
            } else if hasSize {
                if bestCrossWithSize == nil || stamp > bestCrossWithSize!.updatedAtMs {
                    bestCrossWithSize = (origin: resolvedOrigin, updatedAtMs: stamp, sameOrientation: false, center: center)
                }
            } else {
                if bestSizeless == nil || stamp > bestSizeless!.updatedAtMs {
                    bestSizeless = (origin: resolvedOrigin, updatedAtMs: stamp, sameOrientation: false, center: nil)
                }
            }
        }
        return bestSame ?? bestCrossWithSize ?? bestSizeless
    }

    private static func hasAuthoritativeRememberedRecord(
        for item: UnifiedDisplayPlacement,
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig?
    ) -> Bool {
        if let own = rememberedOriginRecords["\(item.hostId)#\(item.displayKey)"],
           own.xMm.isFinite, own.yMm.isFinite {
            return true
        }
        return findRememberedSiblingOrigin(
            hostId: item.hostId,
            displayKey: item.displayKey,
            itemWidthMm: item.widthMm,
            itemHeightMm: item.heightMm,
            rememberedOriginRecords: rememberedOriginRecords,
            physicalTopology: physicalTopology
        ) != nil
    }

    static func resolveReturningOrigin(
        for item: UnifiedDisplayPlacement,
        existingDisplays: [UnifiedDisplayPlacement],
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig?
    ) -> CGPoint? {
        let ownRem = rememberedOriginRecords["\(item.hostId)#\(item.displayKey)"].flatMap {
            ($0.xMm.isFinite && $0.yMm.isFinite) ? $0 : nil
        }
        let liveSib = findLiveSiblingOrigin(
            hostId: item.hostId,
            displayKey: item.displayKey,
            widthMm: item.widthMm,
            heightMm: item.heightMm,
            existingDisplays: existingDisplays,
            physicalTopology: physicalTopology
        )
        let remSib = findRememberedSiblingOrigin(
            hostId: item.hostId,
            displayKey: item.displayKey,
            itemWidthMm: item.widthMm,
            itemHeightMm: item.heightMm,
            rememberedOriginRecords: rememberedOriginRecords,
            physicalTopology: physicalTopology
        )
        let wantLandscape = item.widthMm >= item.heightMm
        let ownCenter: CGPoint? = {
            guard let ownRem,
                  let w = ownRem.widthMm, let h = ownRem.heightMm,
                  w.isFinite, h.isFinite, w > 0, h > 0 else { return nil }
            return CGPoint(x: ownRem.xMm + w * 0.5, y: ownRem.yMm + h * 0.5)
        }()
        let ownOrientationMismatched: Bool = {
            guard let ownRem else { return false }
            if let rot = ownRem.rotationDegrees {
                let normItemRot = PeerRememberedOrigin.normalizeRotationDegrees(item.rotationDegrees)
                let canonPortrait = (rot == 90 || rot == 270)
                let itemPortrait = (normItemRot == 90 || normItemRot == 270) || (item.heightMm > item.widthMm)
                if canonPortrait != itemPortrait { return true }
            }
            if let w = ownRem.widthMm, let h = ownRem.heightMm,
               w.isFinite, h.isFinite, w > 0, h > 0 {
                return (w >= h) != wantLandscape
            }
            return false
        }()

        if let ownRem {
            // 若返回显示器的瞬时 OS 方向/旋转角与自身权威记录冲突（例如唤醒/插拔瞬间短暂上报 0° 横屏），
            // 仅在同组同方向或更新兄弟证明物理槽位已迁移 > 15mm 时采用兄弟；否则无状态单步中心对齐自身权威记录。
            if let liveSib {
                let displacedFromOwn: Bool
                if liveSib.sameOrientation {
                    displacedFromOwn = abs(Double(liveSib.origin.x) - ownRem.xMm) > siblingRelocationThresholdMm
                        || abs(Double(liveSib.origin.y) - ownRem.yMm) > siblingRelocationThresholdMm
                } else if let oc = ownCenter {
                    displacedFromOwn = abs(Double(liveSib.center.x) - Double(oc.x)) > siblingRelocationThresholdMm
                        || abs(Double(liveSib.center.y) - Double(oc.y)) > siblingRelocationThresholdMm
                } else {
                    displacedFromOwn = false
                }
                if (liveSib.sameOrientation && (ownOrientationMismatched || displacedFromOwn)) || displacedFromOwn {
                    return liveSib.origin
                }
            }
            if let remSib,
               remSib.updatedAtMs > (ownRem.updatedAtMs ?? 0),
               remSib.updatedAtMs > 0 {
                let displacedFromOwn: Bool
                if remSib.sameOrientation {
                    displacedFromOwn = abs(Double(remSib.origin.x) - ownRem.xMm) > siblingRelocationThresholdMm
                        || abs(Double(remSib.origin.y) - ownRem.yMm) > siblingRelocationThresholdMm
                } else if let oc = ownCenter, let sc = remSib.center {
                    displacedFromOwn = abs(Double(sc.x) - Double(oc.x)) > siblingRelocationThresholdMm
                        || abs(Double(sc.y) - Double(oc.y)) > siblingRelocationThresholdMm
                } else {
                    displacedFromOwn = false
                }
                if (remSib.sameOrientation && (ownOrientationMismatched || displacedFromOwn)) || displacedFromOwn {
                    return remSib.origin
                }
            }
            if ownOrientationMismatched {
                if let ownW = ownRem.widthMm, let ownH = ownRem.heightMm,
                   ownW.isFinite, ownH.isFinite, ownW > 0, ownH > 0,
                   item.widthMm.isFinite, item.heightMm.isFinite,
                   item.widthMm > 0, item.heightMm > 0 {
                    return CGPoint(
                        x: round1(ownRem.xMm + (ownW - item.widthMm) * 0.5),
                        y: round1(ownRem.yMm + (ownH - item.heightMm) * 0.5)
                    )
                }
            }
            return CGPoint(x: round1(ownRem.xMm), y: round1(ownRem.yMm))
        }
        if let liveSib { return liveSib.origin }
        return remSib?.origin
    }

    static func alignClusterToExistingReference(
        topology: PeerHostTopology,
        existingByKey: [String: UnifiedDisplayPlacement],
        fallbackAnchor: CGPoint? = nil,
        preserveExistingCoordinates: Bool,
        rememberedOrigins: [String: CGPoint] = [:],
        existingDisplays: [UnifiedDisplayPlacement] = [],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> [UnifiedDisplayPlacement] {
        alignClusterToExistingReference(
            topology: topology,
            existingByKey: existingByKey,
            fallbackAnchor: fallbackAnchor,
            preserveExistingCoordinates: preserveExistingCoordinates,
            rememberedOriginRecords: originRecords(from: rememberedOrigins),
            existingDisplays: existingDisplays,
            physicalTopology: physicalTopology
        )
    }

    static func alignClusterToExistingReference(
        topology: PeerHostTopology,
        existingByKey: [String: UnifiedDisplayPlacement],
        fallbackAnchor: CGPoint? = nil,
        preserveExistingCoordinates: Bool,
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        existingDisplays: [UnifiedDisplayPlacement] = [],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> [UnifiedDisplayPlacement] {
        let raw = convertHostTopologyToMmPlacements(topology: topology, anchorOriginMm: .zero)
        guard !raw.isEmpty else { return [] }

        func returningOrigin(for item: UnifiedDisplayPlacement) -> CGPoint? {
            resolveReturningOrigin(
                for: item,
                existingDisplays: existingDisplays,
                rememberedOriginRecords: rememberedOriginRecords,
                physicalTopology: physicalTopology
            )
        }

        let existingRef = raw.first(where: { $0.isPrimary && existingByKey[$0.displayKey] != nil })
            ?? raw.first(where: { existingByKey[$0.displayKey] != nil })
        let rememberedRef = existingRef == nil
            ? (raw.first(where: { $0.isPrimary && returningOrigin(for: $0) != nil })
                ?? raw.first(where: { returningOrigin(for: $0) != nil }))
            : nil

        let dx: Double
        let dy: Double
        if let ref = existingRef, let prevRef = existingByKey[ref.displayKey] {
            dx = prevRef.xMm - ref.xMm
            dy = prevRef.yMm - ref.yMm
        } else if let ref = rememberedRef, let remOrigin = returningOrigin(for: ref) {
            dx = Double(remOrigin.x) - ref.xMm
            dy = Double(remOrigin.y) - ref.yMm
        } else if let fallbackAnchor {
            dx = Double(fallbackAnchor.x)
            dy = Double(fallbackAnchor.y)
        } else {
            dx = 0.0
            dy = 0.0
        }

        enum AnchorTier {
            case existing
            case calibrated
            case osInferred
        }

        var tiers: [AnchorTier] = []
        tiers.reserveCapacity(raw.count)

        let aligned = raw.map { item -> UnifiedDisplayPlacement in
            let prev = existingByKey[item.displayKey]
            let resolvedSmartId = item.smartMonitorId ?? prev?.smartMonitorId
            if preserveExistingCoordinates,
               hasAuthoritativeRememberedRecord(
                   for: item,
                   rememberedOriginRecords: rememberedOriginRecords,
                   physicalTopology: physicalTopology
               ),
               let remOrigin = returningOrigin(for: item) {
                tiers.append(.calibrated)
                return UnifiedDisplayPlacement(
                    hostId: item.hostId, hostOs: item.hostOs, hostName: item.hostName,
                    displayKey: item.displayKey, pnpId: item.pnpId, serialNumber: item.serialNumber,
                    name: item.name, isBuiltin: item.isBuiltin, isPrimary: item.isPrimary,
                    rotationDegrees: item.rotationDegrees, widthMm: item.widthMm, heightMm: item.heightMm,
                    logicalW: item.logicalW, logicalH: item.logicalH,
                    xMm: round1(Double(remOrigin.x)), yMm: round1(Double(remOrigin.y)),
                    smartMonitorId: resolvedSmartId
                )
            }
            if preserveExistingCoordinates, let prev {
                tiers.append(.existing)
                return UnifiedDisplayPlacement(
                    hostId: item.hostId, hostOs: item.hostOs, hostName: item.hostName,
                    displayKey: item.displayKey, pnpId: item.pnpId, serialNumber: item.serialNumber,
                    name: item.name, isBuiltin: item.isBuiltin, isPrimary: item.isPrimary,
                    rotationDegrees: item.rotationDegrees, widthMm: item.widthMm, heightMm: item.heightMm,
                    logicalW: item.logicalW, logicalH: item.logicalH,
                    xMm: prev.xMm, yMm: prev.yMm,
                    smartMonitorId: resolvedSmartId
                )
            }
            if preserveExistingCoordinates, let remOrigin = returningOrigin(for: item) {
                tiers.append(.calibrated)
                return UnifiedDisplayPlacement(
                    hostId: item.hostId, hostOs: item.hostOs, hostName: item.hostName,
                    displayKey: item.displayKey, pnpId: item.pnpId, serialNumber: item.serialNumber,
                    name: item.name, isBuiltin: item.isBuiltin, isPrimary: item.isPrimary,
                    rotationDegrees: item.rotationDegrees, widthMm: item.widthMm, heightMm: item.heightMm,
                    logicalW: item.logicalW, logicalH: item.logicalH,
                    xMm: round1(Double(remOrigin.x)), yMm: round1(Double(remOrigin.y)),
                    smartMonitorId: resolvedSmartId
                )
            }
            tiers.append(.osInferred)
            return UnifiedDisplayPlacement(
                hostId: item.hostId, hostOs: item.hostOs, hostName: item.hostName,
                displayKey: item.displayKey, pnpId: item.pnpId, serialNumber: item.serialNumber,
                name: item.name, isBuiltin: item.isBuiltin, isPrimary: item.isPrimary,
                rotationDegrees: item.rotationDegrees, widthMm: item.widthMm, heightMm: item.heightMm,
                logicalW: item.logicalW, logicalH: item.logicalH,
                xMm: round1(item.xMm + dx), yMm: round1(item.yMm + dy),
                smartMonitorId: resolvedSmartId
            )
        }

        guard preserveExistingCoordinates, aligned.count >= 2 else { return aligned }

        // Zero-Kick Protection: ONLY truly unrecorded `.osInferred` displays may be pushed outward.
        // `.existing` and `.calibrated` (canonical-anchored) displays MUST stay fixed at their canonical coordinates!
        var result = aligned
        var fixed: [UnifiedDisplayPlacement] = []
        fixed.reserveCapacity(aligned.count)
        for idx in result.indices where tiers[idx] == .existing || tiers[idx] == .calibrated {
            fixed.append(result[idx])
        }
        for idx in result.indices where tiers[idx] == .osInferred {
            let pushed = pushSingleDisplayOutward(
                result[idx],
                fixed: fixed,
                marginMm: 1.0
            )
            result[idx] = pushed
            fixed.append(pushed)
        }
        return result
    }

    /// 当双机建立连接或初次初始化时，将本机与对端活跃显示拓扑融合为单一 `UnifiedWorkspaceLayout`：
    /// - 保留已有布局中仍活跃屏幕的 `(xMm, yMm)` 并刷新其尺寸/方向/名称元数据；
    /// - 自动剔除已下线或切离的屏幕（共享双输入显示器仅保留当前活跃 OS 侧条目）；
    /// - 若某一主机尚无已有排布，优先恢复 `rememberedOrigins` 历史坐标，否则将其 OS 集群整体放置在现有外接包围盒右侧并物理毫米垂直居中。
    static func reconcileUnifiedLayout(
        existingLayout: UnifiedWorkspaceLayout?,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology?,
        updatedByHostId: String,
        updatedAtMs: Int64,
        rememberedOrigins: [String: CGPoint] = [:],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> UnifiedWorkspaceLayout {
        reconcileUnifiedLayout(
            existingLayout: existingLayout,
            localTopology: localTopology,
            peerTopology: peerTopology,
            updatedByHostId: updatedByHostId,
            updatedAtMs: updatedAtMs,
            rememberedOriginRecords: originRecords(from: rememberedOrigins),
            physicalTopology: physicalTopology
        )
    }

    static func reconcileUnifiedLayout(
        existingLayout: UnifiedWorkspaceLayout?,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology?,
        updatedByHostId: String,
        updatedAtMs: Int64,
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> UnifiedWorkspaceLayout {
        let existingDisplays = existingLayout?.displays ?? []
        let effectivePhysicalTopology = physicalTopology ?? existingLayout?.physicalTopology

        // 1. 构建本机活跃屏幕集合（始终经 alignClusterToExistingReference 无状态锚定权威记录，杜绝继承陈旧/棘轮 existing 坐标）
        let localActive = localTopology.displays.filter { $0.isActive && !PeerLayoutEngine.isInvalidDisplayKey($0.displayKey) }
        let existingLocalByKey = Dictionary(
            existingDisplays.filter { $0.hostId == localTopology.hostId }.map { ($0.displayKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )

        var localPlacements: [UnifiedDisplayPlacement] = []
        if !localActive.isEmpty {
            let fallbackAnchor = existingDisplays
                .first(where: { $0.hostId == localTopology.hostId })
                .map { CGPoint(x: $0.xMm, y: $0.yMm) }
            localPlacements = alignClusterToExistingReference(
                topology: localTopology,
                existingByKey: existingLocalByKey,
                fallbackAnchor: fallbackAnchor,
                preserveExistingCoordinates: true,
                rememberedOriginRecords: rememberedOriginRecords,
                existingDisplays: existingDisplays,
                physicalTopology: effectivePhysicalTopology
            )
        }

        // 2. 构建对端活跃屏幕集合
        let peerPlacements = reconcilePeerCluster(
            existingDisplays: existingDisplays,
            localHostId: localTopology.hostId,
            localPlacements: localPlacements,
            peerTopology: peerTopology,
            rememberedOriginRecords: rememberedOriginRecords,
            physicalTopology: effectivePhysicalTopology
        )

        // 3. 共享物理显示器去重（尊重权威 physicalTopology.mergedGroups 与 activePortId，以及 splitPairs 拆分声明）
        let dedup = deduplicateSharedPeerDisplays(
            localPlacements: localPlacements,
            peerPlacements: peerPlacements,
            physicalTopology: effectivePhysicalTopology
        )
        let existingPeerIds = Set(existingDisplays.filter { $0.hostId != localTopology.hostId }.map(\.id))
        var canonicalPeers: [UnifiedDisplayPlacement] = []
        var unrecordedPeers: [UnifiedDisplayPlacement] = []
        canonicalPeers.reserveCapacity(dedup.peers.count)
        for item in dedup.peers {
            let isCanonicalAnchored = existingPeerIds.contains(item.id)
                || resolveReturningOrigin(
                    for: item,
                    existingDisplays: existingDisplays,
                    rememberedOriginRecords: rememberedOriginRecords,
                    physicalTopology: effectivePhysicalTopology
                ) != nil
            if isCanonicalAnchored {
                canonicalPeers.append(item)
            } else {
                unrecordedPeers.append(item)
            }
        }
        let pushedUnrecordedPeers = pushOverlappingDisplaysOutward(
            moving: unrecordedPeers,
            fixed: dedup.locals + canonicalPeers
        )
        var peerById: [String: UnifiedDisplayPlacement] = [:]
        peerById.reserveCapacity(dedup.peers.count)
        for p in canonicalPeers { peerById[p.id] = p }
        for p in pushedUnrecordedPeers { peerById[p.id] = p }
        let shiftedPeers = dedup.peers.map { peerById[$0.id] ?? $0 }

        return UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: updatedAtMs,
            updatedByHostId: updatedByHostId,
            applyToSystem: false,
            displays: dedup.locals + shiftedPeers,
            physicalTopology: effectivePhysicalTopology
        )
    }

    /// 响应用户在本机系统设置中修改屏幕排列（Section 3.3）：
    /// 以本机存活参考屏精确平移对齐按 OS 边界 BFS 重建的本机集群，按已知对端活跃拓扑裁剪离线/软断开屏幕（保留仍活跃对端屏幕并推离重叠 > 1mm）。
    static func updateLocalClusterFromOsChange(
        existingLayout: UnifiedWorkspaceLayout?,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology? = nil,
        updatedAtMs: Int64,
        rememberedOrigins: [String: CGPoint] = [:],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> UnifiedWorkspaceLayout {
        updateLocalClusterFromOsChange(
            existingLayout: existingLayout,
            localTopology: localTopology,
            peerTopology: peerTopology,
            updatedAtMs: updatedAtMs,
            rememberedOriginRecords: originRecords(from: rememberedOrigins),
            physicalTopology: physicalTopology
        )
    }

    static func updateLocalClusterFromOsChange(
        existingLayout: UnifiedWorkspaceLayout?,
        localTopology: PeerHostTopology,
        peerTopology: PeerHostTopology? = nil,
        updatedAtMs: Int64,
        rememberedOriginRecords: [String: PeerRememberedOrigin],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> UnifiedWorkspaceLayout {
        let existingDisplays = existingLayout?.displays ?? []
        let effectivePhysicalTopology = physicalTopology ?? existingLayout?.physicalTopology
        let existingLocalByKey = Dictionary(
            existingDisplays.filter { $0.hostId == localTopology.hostId }.map { ($0.displayKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )
        let fallbackAnchor = existingDisplays
            .first(where: { $0.hostId == localTopology.hostId })
            .map { CGPoint(x: $0.xMm, y: $0.yMm) }

        let updatedLocals = alignClusterToExistingReference(
            topology: localTopology,
            existingByKey: existingLocalByKey,
            fallbackAnchor: fallbackAnchor,
            preserveExistingCoordinates: false,
            rememberedOriginRecords: rememberedOriginRecords,
            existingDisplays: existingDisplays,
            physicalTopology: effectivePhysicalTopology
        )

        let peerPlacements = reconcilePeerCluster(
            existingDisplays: existingDisplays,
            localHostId: localTopology.hostId,
            localPlacements: updatedLocals,
            peerTopology: peerTopology,
            rememberedOriginRecords: rememberedOriginRecords,
            physicalTopology: effectivePhysicalTopology
        )

        let dedup = deduplicateSharedPeerDisplays(
            localPlacements: updatedLocals,
            peerPlacements: peerPlacements,
            physicalTopology: effectivePhysicalTopology
        )
        let adjustedPeers = pushOverlappingDisplaysOutward(moving: dedup.peers, fixed: dedup.locals)

        return UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: updatedAtMs,
            updatedByHostId: localTopology.hostId,
            applyToSystem: false,
            displays: dedup.locals + adjustedPeers,
            physicalTopology: effectivePhysicalTopology
        )
    }

    static func makeRememberedOriginKey(hostId: String, displayKey: String) -> String {
        "\(hostId)#\(displayKey)"
    }

    /// 解除双机配对时，仅剥离远端对端屏幕与远端历史原点记忆，
    /// 100% 保留本机全部屏幕的已校准 `(xMm, yMm, widthMm, heightMm)` 物理毫米相对排布与本机记忆原点。
    static func stripRemotePeerDisplaysOnUnpair(
        from existing: UnifiedWorkspaceLayout?,
        localHostId: String,
        rememberedOrigins: [String: PeerRememberedOrigin],
        nowMs: Int64
    ) -> (layout: UnifiedWorkspaceLayout?, rememberedOrigins: [String: PeerRememberedOrigin]) {
        let localPrefix = "\(localHostId)#"
        let keptOrigins = rememberedOrigins.filter { $0.key.hasPrefix(localPrefix) }

        let localDisplays = (existing?.displays ?? []).filter { $0.hostId == localHostId }
        guard !localDisplays.isEmpty else {
            return (layout: nil, rememberedOrigins: keptOrigins)
        }

        let strippedLayout = UnifiedWorkspaceLayout(
            v: existing?.v ?? PeerWireConstants.protocolVersion,
            updatedAtMs: nowMs,
            updatedByHostId: localHostId,
            applyToSystem: false,
            displays: localDisplays
        )
        return (layout: strippedLayout, rememberedOrigins: keptOrigins)
    }

    private static func reconcilePeerCluster(
        existingDisplays: [UnifiedDisplayPlacement],
        localHostId: String,
        localPlacements: [UnifiedDisplayPlacement],
        peerTopology: PeerHostTopology?,
        rememberedOriginRecords: [String: PeerRememberedOrigin] = [:],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> [UnifiedDisplayPlacement] {
        guard let peerTopo = peerTopology else {
            // 对端暂离线：保留旧布局中的对端条目，避免在断线重连瞬间丢失用户排布
            return existingDisplays.filter { $0.hostId != localHostId }
        }
        let peerActive = peerTopo.displays.filter { $0.isActive && !PeerLayoutEngine.isInvalidDisplayKey($0.displayKey) }
        guard !peerActive.isEmpty else { return [] }

        let existingPeerByKey = Dictionary(
            existingDisplays.filter { $0.hostId == peerTopo.hostId }.map { ($0.displayKey, $0) },
            uniquingKeysWith: { first, _ in first }
        )
        let rawPeers = convertHostTopologyToMmPlacements(topology: peerTopo, anchorOriginMm: .zero)
        let anyPeerExisted = peerActive.contains { existingPeerByKey[$0.displayKey] != nil }
        let anyPeerRestorable = rawPeers.contains { item in
            resolveReturningOrigin(
                for: item,
                existingDisplays: existingDisplays,
                rememberedOriginRecords: rememberedOriginRecords,
                physicalTopology: physicalTopology
            ) != nil
        }
        if anyPeerExisted || anyPeerRestorable {
            return alignClusterToExistingReference(
                topology: peerTopo,
                existingByKey: existingPeerByKey,
                fallbackAnchor: nil,
                preserveExistingCoordinates: true,
                rememberedOriginRecords: rememberedOriginRecords,
                existingDisplays: existingDisplays,
                physicalTopology: physicalTopology
            )
        }
        // 对端集群尚未出现在布局中且无历史记忆坐标 -> 整体放在本机集群右侧并物理毫米垂直居中
        return placeClusterToRight(cluster: rawPeers, existing: localPlacements)
    }

    private static func placeClusterToRight(
        cluster: [UnifiedDisplayPlacement],
        existing: [UnifiedDisplayPlacement]
    ) -> [UnifiedDisplayPlacement] {
        guard !cluster.isEmpty,
              let clusterBox = boundingBoxMm(of: cluster),
              let existingBox = boundingBoxMm(of: existing) else {
            return cluster
        }
        let dx = existingBox.maxX - clusterBox.minX
        let dy = existingBox.midY - clusterBox.midY
        return cluster.map { item in
            var copy = item
            copy.xMm = round1(item.xMm + dx)
            copy.yMm = round1(item.yMm + dy)
            return copy
        }
    }

    private static func deduplicateSharedPeerDisplays(
        localPlacements: [UnifiedDisplayPlacement],
        peerPlacements: [UnifiedDisplayPlacement],
        physicalTopology: PhysicalTopologyConfig? = nil
    ) -> (locals: [UnifiedDisplayPlacement], peers: [UnifiedDisplayPlacement]) {
        guard !localPlacements.isEmpty, !peerPlacements.isEmpty else {
            return (localPlacements, peerPlacements)
        }
        var droppedLocalIds = Set<String>()
        var droppedPeerIds = Set<String>()

        for peerDisp in peerPlacements {
            let peerEp = PhysicalTopologyConfig.endpointKey(hostId: peerDisp.hostId, displayKey: peerDisp.displayKey)
            for localDisp in localPlacements {
                let localEp = PhysicalTopologyConfig.endpointKey(hostId: localDisp.hostId, displayKey: localDisp.displayKey)
                if let mergedGroup = physicalTopology?.mergedGroup(containingEndpointA: localEp, endpointB: peerEp) {
                    // Authoritative merged group:
                    // When activePortId is nil/empty (unconfirmed dual-active), keep BOTH displays
                    // and do NOT fall through to isSamePhysicalDisplay.
                    if let activeId = mergedGroup.activePortId, !activeId.isEmpty,
                       let activePort = mergedGroup.ports.first(where: { $0.portId == activeId }) {
                        let bindsPeer: Bool = {
                            if let ep = activePort.endpointKey, !ep.isEmpty {
                                return ep == peerEp
                            }
                            return activePort.hostId == peerDisp.hostId
                        }()
                        let bindsLocal: Bool = {
                            if let ep = activePort.endpointKey, !ep.isEmpty {
                                return ep == localEp
                            }
                            return activePort.hostId == localDisp.hostId
                        }()
                        if bindsPeer {
                            droppedLocalIds.insert(localDisp.id)
                        } else if bindsLocal {
                            droppedPeerIds.insert(peerDisp.id)
                        }
                    }
                    break
                } else if isSamePhysicalDisplay(localDisp, peerDisp) {
                    // Respect explicit splitPairs override
                    if physicalTopology?.containsSplitPair(localEp, peerEp) == true {
                        continue
                    }
                    droppedPeerIds.insert(peerDisp.id)
                    break
                }
            }
        }

        let keptLocals = localPlacements.filter { !droppedLocalIds.contains($0.id) }
        let keptPeers = peerPlacements.filter { !droppedPeerIds.contains($0.id) }
        return (keptLocals, keptPeers)
    }

    static func pushOverlappingDisplaysOutward(
        moving: [UnifiedDisplayPlacement],
        fixed: [UnifiedDisplayPlacement],
        marginProvider: ((UnifiedDisplayPlacement) -> Double)? = nil
    ) -> [UnifiedDisplayPlacement] {
        guard !fixed.isEmpty else { return moving }
        var placed = fixed
        var out: [UnifiedDisplayPlacement] = []
        out.reserveCapacity(moving.count)
        for item in moving {
            let margin = marginProvider?(item) ?? 1.0
            let adjusted = pushSingleDisplayOutward(item, fixed: placed, marginMm: margin)
            out.append(adjusted)
            placed.append(adjusted)
        }
        return out
    }

    private static func pushSingleDisplayOutward(
        _ item: UnifiedDisplayPlacement,
        fixed: [UnifiedDisplayPlacement],
        marginMm: Double = 1.0
    ) -> UnifiedDisplayPlacement {
        var current = item
        for _ in 0..<(fixed.count * 3 + 4) {
            guard let blocker = fixed.first(where: { overlapExceeds($0, current, marginMm: marginMm) }) else {
                break
            }
            let candidates: [(x: Double, y: Double, dist: Double)] = [
                (blocker.maxXMm, current.yMm, abs(blocker.maxXMm - current.xMm)),
                (blocker.xMm - current.widthMm, current.yMm, abs((blocker.xMm - current.widthMm) - current.xMm)),
                (current.xMm, blocker.maxYMm, abs(blocker.maxYMm - current.yMm)),
                (current.xMm, blocker.yMm - current.heightMm, abs((blocker.yMm - current.heightMm) - current.yMm)),
            ]
            if let best = candidates.min(by: { $0.dist < $1.dist }) {
                current.xMm = round1(best.x)
                current.yMm = round1(best.y)
            } else {
                break
            }
        }
        return current
    }

    private static func overlapExceeds(
        _ a: UnifiedDisplayPlacement,
        _ b: UnifiedDisplayPlacement,
        marginMm: Double
    ) -> Bool {
        let ox = min(a.maxXMm, b.maxXMm) - max(a.xMm, b.xMm)
        let oy = min(a.maxYMm, b.maxYMm) - max(a.yMm, b.yMm)
        return ox > marginMm && oy > marginMm
    }

    static func boundingBoxMm(of displays: [UnifiedDisplayPlacement]) -> CGRect? {
        guard let first = displays.first else { return nil }
        var minX = first.xMm
        var minY = first.yMm
        var maxX = first.maxXMm
        var maxY = first.maxYMm
        for d in displays.dropFirst() {
            minX = min(minX, d.xMm)
            minY = min(minY, d.yMm)
            maxX = max(maxX, d.maxXMm)
            maxY = max(maxY, d.maxYMm)
        }
        return CGRect(x: minX, y: minY, width: max(maxX - minX, 1.0), height: max(maxY - minY, 1.0))
    }

    // MARK: - 6.3 按主机 OS 过滤的多屏无间隙系统坐标投影算法（Contract Section 3.4，纯函数可单测）

    /// 将全局 `UnifiedWorkspaceLayout` 严格过滤为仅属于 `hostId` 的活跃屏幕（完全忽略对端 OS 屏幕），
    /// 闭合因移除跨机屏幕造成的夹心缝隙，保留相对方位与比例对齐，输出可直接写入 macOS `CGConfigureDisplayOrigin` 的整数坐标。
    static func projectHostDisplaysToOsOrigins(
        layout: UnifiedWorkspaceLayout,
        hostId: String,
        localDisplaySizes: [String: CGSize],
        primaryDisplayKey: String? = nil
    ) -> [ProjectedOsDisplayOrigin] {
        // Step 1: Filter strictly by hostId and currently active local display keys
        let filtered: [(entry: UnifiedDisplayPlacement, osW: Int, osH: Int)] = layout.displays.compactMap { entry in
            guard entry.hostId == hostId, let size = localDisplaySizes[entry.displayKey] else {
                return nil
            }
            let w = max(1, Int(size.width.rounded()))
            let h = max(1, Int(size.height.rounded()))
            return (entry, w, h)
        }

        // Step 2: Single or zero display
        guard let firstItem = filtered.first else { return [] }
        if filtered.count == 1 {
            return [ProjectedOsDisplayOrigin(
                displayKey: firstItem.entry.displayKey,
                osX: 0,
                osY: 0,
                osW: firstItem.osW,
                osH: firstItem.osH
            )]
        }

        // Step 3: Multi-Display Gap-Closing Contiguous Projection
        let primaryIndex: Int = {
            if let key = primaryDisplayKey,
               let idx = filtered.firstIndex(where: { $0.entry.displayKey == key }) {
                return idx
            }
            if let idx = filtered.firstIndex(where: { $0.entry.isPrimary }) {
                return idx
            }
            return 0
        }()

        var remaining = filtered
        let primaryItem = remaining.remove(at: primaryIndex)
        let primaryOrigin = ProjectedOsDisplayOrigin(
            displayKey: primaryItem.entry.displayKey,
            osX: 0,
            osY: 0,
            osW: primaryItem.osW,
            osH: primaryItem.osH
        )
        var placed: [(entry: UnifiedDisplayPlacement, origin: ProjectedOsDisplayOrigin)] = [
            (primaryItem.entry, primaryOrigin)
        ]

        enum CardinalDir {
            case right, left, bottom, top
        }

        while !remaining.isEmpty {
            // Pick (D in remaining, A in placed) minimizing Euclidean rect-to-rect mm distance
            var bestRemIdx = 0
            var bestAnchorIdx = 0
            var bestRectDist = Double.greatestFiniteMagnitude
            var bestCenterDist = Double.greatestFiniteMagnitude

            for (rIdx, rem) in remaining.enumerated() {
                let d = rem.entry
                for (aIdx, anc) in placed.enumerated() {
                    let a = anc.entry
                    let dxGap = max(0.0, max(d.xMm - a.maxXMm, a.xMm - d.maxXMm))
                    let dyGap = max(0.0, max(d.yMm - a.maxYMm, a.yMm - d.maxYMm))
                    let rectDist = hypot(dxGap, dyGap)
                    let centerDist = hypot(d.midXMm - a.midXMm, d.midYMm - a.midYMm)

                    let isBetter: Bool
                    if abs(rectDist - bestRectDist) > 1e-6 {
                        isBetter = rectDist < bestRectDist
                    } else if abs(centerDist - bestCenterDist) > 1e-6 {
                        isBetter = centerDist < bestCenterDist
                    } else {
                        isBetter = d.displayKey < remaining[bestRemIdx].entry.displayKey
                    }

                    if isBetter {
                        bestRectDist = rectDist
                        bestCenterDist = centerDist
                        bestRemIdx = rIdx
                        bestAnchorIdx = aIdx
                    }
                }
            }

            let chosen = remaining.remove(at: bestRemIdx)
            let d = chosen.entry
            let dW = chosen.osW
            let dH = chosen.osH
            let a = placed[bestAnchorIdx].entry
            let aOrg = placed[bestAnchorIdx].origin

            let dxNorm = (d.midXMm - a.midXMm) / max((a.widthMm + d.widthMm) * 0.5, 1.0)
            let dyNorm = (d.midYMm - a.midYMm) / max((a.heightMm + d.heightMm) * 0.5, 1.0)

            var osX: Int
            var osY: Int
            let dir: CardinalDir

            if abs(dxNorm) >= abs(dyNorm) {
                if dxNorm >= 0 {
                    dir = .right
                    osX = aOrg.osX + aOrg.osW
                } else {
                    dir = .left
                    osX = aOrg.osX - dW
                }
                let ovStartMm = max(a.yMm, d.yMm)
                let ovEndMm = min(a.maxYMm, d.maxYMm)
                let yRefMm = (ovEndMm >= ovStartMm)
                    ? 0.5 * (ovStartMm + ovEndMm)
                    : min(max(d.midYMm, a.yMm), a.maxYMm)
                let yRefOs = Double(aOrg.osY) + ((yRefMm - a.yMm) / max(a.heightMm, 1.0)) * Double(aOrg.osH)
                let rawY = Int((yRefOs - ((yRefMm - d.yMm) / max(d.heightMm, 1.0)) * Double(dH)).rounded())
                let minOverlapY = min(64, min(aOrg.osH, dH) / 2)
                let minY = aOrg.osY - dH + minOverlapY
                let maxY = aOrg.osY + aOrg.osH - minOverlapY
                osY = min(max(rawY, minY), maxY)
            } else {
                if dyNorm >= 0 {
                    dir = .bottom
                    osY = aOrg.osY + aOrg.osH
                } else {
                    dir = .top
                    osY = aOrg.osY - dH
                }
                let ovStartMm = max(a.xMm, d.xMm)
                let ovEndMm = min(a.maxXMm, d.maxXMm)
                let xRefMm = (ovEndMm >= ovStartMm)
                    ? 0.5 * (ovStartMm + ovEndMm)
                    : min(max(d.midXMm, a.xMm), a.maxXMm)
                let xRefOs = Double(aOrg.osX) + ((xRefMm - a.xMm) / max(a.widthMm, 1.0)) * Double(aOrg.osW)
                let rawX = Int((xRefOs - ((xRefMm - d.xMm) / max(d.widthMm, 1.0)) * Double(dW)).rounded())
                let minOverlapX = min(64, min(aOrg.osW, dW) / 2)
                let minX = aOrg.osX - dW + minOverlapX
                let maxX = aOrg.osX + aOrg.osW - minOverlapX
                osX = min(max(rawX, minX), maxX)
            }

            // Collision Push
            for _ in 0..<(placed.count * 4 + 8) {
                guard let blocker = placed.first(where: { item in
                    let b = item.origin
                    return osX < b.osX + b.osW
                        && osX + dW > b.osX
                        && osY < b.osY + b.osH
                        && osY + dH > b.osY
                })?.origin else {
                    break
                }
                switch dir {
                case .right:
                    osX = blocker.osX + blocker.osW
                case .left:
                    osX = blocker.osX - dW
                case .bottom:
                    osY = blocker.osY + blocker.osH
                case .top:
                    osY = blocker.osY - dH
                }
            }

            placed.append((d, ProjectedOsDisplayOrigin(
                displayKey: d.displayKey,
                osX: osX,
                osY: osY,
                osW: dW,
                osH: dH
            )))
        }

        return placed.map(\.origin)
    }

    // MARK: - 6.4 物理毫米边缘映射与重叠接缝计算

    /// Anchor 屏幕边缘穿越到 Peer 屏幕入口的物理毫米坐标映射
    static func mapAnchorToPeer(
        cursorPoint: CGPoint,
        anchor: PeerDisplayDescriptor,
        peer: PeerDisplayDescriptor,
        edgeOnAnchor: PeerScreenEdge,
        offsetMm: Double
    ) -> CGPoint {
        switch edgeOnAnchor {
        case .right, .left:
            let anchorH = max(anchor.boundsH, 1.0)
            let anchorMmH = max(anchor.orientedHeightMm, 1.0)
            let peerMmH = max(peer.orientedHeightMm, 1.0)
            let t = clamp((Double(cursorPoint.y) - anchor.boundsY) / anchorH, min: 0.0, max: 1.0)
            let pMm = t * anchorMmH
            let qMm = pMm - offsetMm
            let u = clamp(qMm / peerMmH, min: 0.0, max: 1.0)
            let maxPeerY = peer.boundsY + max(peer.boundsH - 1.0, 0.0)
            let yPeer = clamp(peer.boundsY + u * peer.boundsH, min: peer.boundsY, max: maxPeerY)
            let xPeer: Double
            if edgeOnAnchor == .right {
                xPeer = min(peer.boundsX + 1.0, peer.boundsX + max(peer.boundsW - 1.0, 0.0))
            } else {
                xPeer = peer.boundsX + max(peer.boundsW - 1.0, 0.0)
            }
            return CGPoint(x: xPeer, y: yPeer)

        case .top, .bottom:
            let anchorW = max(anchor.boundsW, 1.0)
            let anchorMmW = max(anchor.orientedWidthMm, 1.0)
            let peerMmW = max(peer.orientedWidthMm, 1.0)
            let t = clamp((Double(cursorPoint.x) - anchor.boundsX) / anchorW, min: 0.0, max: 1.0)
            let pMm = t * anchorMmW
            let qMm = pMm - offsetMm
            let u = clamp(qMm / peerMmW, min: 0.0, max: 1.0)
            let maxPeerX = peer.boundsX + max(peer.boundsW - 1.0, 0.0)
            let xPeer = clamp(peer.boundsX + u * peer.boundsW, min: peer.boundsX, max: maxPeerX)
            let yPeer: Double
            if edgeOnAnchor == .bottom {
                yPeer = min(peer.boundsY + 1.0, peer.boundsY + max(peer.boundsH - 1.0, 0.0))
            } else {
                yPeer = peer.boundsY + max(peer.boundsH - 1.0, 0.0)
            }
            return CGPoint(x: xPeer, y: yPeer)
        }
    }

    /// 对称逆映射：从 Peer 屏幕相对边缘穿回 Anchor 屏幕入口（`p_mm = q_mm + offsetMm`）
    static func mapPeerToAnchor(
        cursorPoint: CGPoint,
        anchor: PeerDisplayDescriptor,
        peer: PeerDisplayDescriptor,
        edgeOnAnchor: PeerScreenEdge,
        offsetMm: Double
    ) -> CGPoint {
        switch edgeOnAnchor {
        case .right, .left:
            let peerH = max(peer.boundsH, 1.0)
            let anchorMmH = max(anchor.orientedHeightMm, 1.0)
            let peerMmH = max(peer.orientedHeightMm, 1.0)
            let u = clamp((Double(cursorPoint.y) - peer.boundsY) / peerH, min: 0.0, max: 1.0)
            let qMm = u * peerMmH
            let pMm = qMm + offsetMm
            let t = clamp(pMm / anchorMmH, min: 0.0, max: 1.0)
            let maxAnchorY = anchor.boundsY + max(anchor.boundsH - 1.0, 0.0)
            let yAnchor = clamp(anchor.boundsY + t * anchor.boundsH, min: anchor.boundsY, max: maxAnchorY)
            let xAnchor: Double
            if edgeOnAnchor == .right {
                xAnchor = anchor.boundsX + max(anchor.boundsW - 1.0, 0.0)
            } else {
                xAnchor = min(anchor.boundsX + 1.0, anchor.boundsX + max(anchor.boundsW - 1.0, 0.0))
            }
            return CGPoint(x: xAnchor, y: yAnchor)

        case .top, .bottom:
            let peerW = max(peer.boundsW, 1.0)
            let anchorMmW = max(anchor.orientedWidthMm, 1.0)
            let peerMmW = max(peer.orientedWidthMm, 1.0)
            let u = clamp((Double(cursorPoint.x) - peer.boundsX) / peerW, min: 0.0, max: 1.0)
            let qMm = u * peerMmW
            let pMm = qMm + offsetMm
            let t = clamp(pMm / anchorMmW, min: 0.0, max: 1.0)
            let maxAnchorX = anchor.boundsX + max(anchor.boundsW - 1.0, 0.0)
            let xAnchor = clamp(anchor.boundsX + t * anchor.boundsW, min: anchor.boundsX, max: maxAnchorX)
            let yAnchor: Double
            if edgeOnAnchor == .bottom {
                yAnchor = anchor.boundsY + max(anchor.boundsH - 1.0, 0.0)
            } else {
                yAnchor = min(anchor.boundsY + 1.0, anchor.boundsY + max(anchor.boundsH - 1.0, 0.0))
            }
            return CGPoint(x: xAnchor, y: yAnchor)
        }
    }

    /// 计算两块屏幕在共享边缘上的物理重叠接缝段（逻辑坐标起止点）；无物理重叠时返回 `nil`。
    static func computeOverlapSeam(
        anchor: PeerDisplayDescriptor,
        peer: PeerDisplayDescriptor,
        edgeOnAnchor: PeerScreenEdge,
        offsetMm: Double
    ) -> PeerOverlapSeam? {
        switch edgeOnAnchor {
        case .left, .right:
            let anchorSpanMm = anchor.orientedHeightMm
            let peerSpanMm = peer.orientedHeightMm
            guard anchorSpanMm > 0, peerSpanMm > 0 else { return nil }
            let startMm = max(0.0, offsetMm)
            let endMm = min(anchorSpanMm, offsetMm + peerSpanMm)
            let overlapMm = endMm - startMm
            guard overlapMm > 0 else { return nil }

            let anchorStartPt = anchor.boundsY + (startMm / anchorSpanMm) * anchor.boundsH
            let anchorEndPt = anchor.boundsY + (endMm / anchorSpanMm) * anchor.boundsH
            let peerStartMm = startMm - offsetMm
            let peerEndMm = endMm - offsetMm
            let peerStartPt = peer.boundsY + (peerStartMm / peerSpanMm) * peer.boundsH
            let peerEndPt = peer.boundsY + (peerEndMm / peerSpanMm) * peer.boundsH
            return PeerOverlapSeam(
                edgeOnAnchor: edgeOnAnchor,
                overlapLengthMm: overlapMm,
                anchorStartPt: anchorStartPt,
                anchorEndPt: anchorEndPt,
                peerStartPt: peerStartPt,
                peerEndPt: peerEndPt
            )

        case .top, .bottom:
            let anchorSpanMm = anchor.orientedWidthMm
            let peerSpanMm = peer.orientedWidthMm
            guard anchorSpanMm > 0, peerSpanMm > 0 else { return nil }
            let startMm = max(0.0, offsetMm)
            let endMm = min(anchorSpanMm, offsetMm + peerSpanMm)
            let overlapMm = endMm - startMm
            guard overlapMm > 0 else { return nil }

            let anchorStartPt = anchor.boundsX + (startMm / anchorSpanMm) * anchor.boundsW
            let anchorEndPt = anchor.boundsX + (endMm / anchorSpanMm) * anchor.boundsW
            let peerStartMm = startMm - offsetMm
            let peerEndMm = endMm - offsetMm
            let peerStartPt = peer.boundsX + (peerStartMm / peerSpanMm) * peer.boundsW
            let peerEndPt = peer.boundsX + (peerEndMm / peerSpanMm) * peer.boundsW
            return PeerOverlapSeam(
                edgeOnAnchor: edgeOnAnchor,
                overlapLengthMm: overlapMm,
                anchorStartPt: anchorStartPt,
                anchorEndPt: anchorEndPt,
                peerStartPt: peerStartPt,
                peerEndPt: peerEndPt
            )
        }
    }

    // MARK: - 6.5 全接缝与红光晕补集几何引擎（实屏校准方案 #1）

    /// 同时解析同机相邻屏接缝（`intraHost`）与跨机相邻屏接缝（`crossHost`）（`gap <= 15mm, overlap >= 20mm`），
    /// 并为每块活跃屏的 `left / right / top / bottom` 物理边输出 `[0, spanLogical]` 精确切分的红/蓝补集切片。
    static func resolveAllWorkspaceSeams(
        layout: UnifiedWorkspaceLayout,
        localTopology: PeerHostTopology?,
        peerTopology: PeerHostTopology?
    ) -> WorkspaceSeamResolution {
        struct ResolvedDisplayNode {
            let placement: UnifiedDisplayPlacement
            let logicalW: Double
            let logicalH: Double
        }

        var topoByHost: [String: [String: PeerDisplayDescriptor]] = [:]
        for topo in [localTopology, peerTopology].compactMap({ $0 }) {
            var map: [String: PeerDisplayDescriptor] = [:]
            for d in topo.displays {
                map[d.displayKey] = d
            }
            topoByHost[topo.hostId] = map
        }

        var seenIds = Set<String>()
        var nodes: [ResolvedDisplayNode] = []
        nodes.reserveCapacity(layout.displays.count)

        for p in layout.displays {
            guard !p.hostId.isEmpty, !p.displayKey.isEmpty else { continue }
            let uid = "\(p.hostId)#\(p.displayKey)"
            guard seenIds.insert(uid).inserted else { continue }

            if let hostMap = topoByHost[p.hostId] {
                guard let desc = hostMap[p.displayKey], desc.isActive else { continue }
                let lw = desc.boundsW > 0 ? desc.boundsW : max(p.logicalW, 1.0)
                let lh = desc.boundsH > 0 ? desc.boundsH : max(p.logicalH, 1.0)
                nodes.append(ResolvedDisplayNode(placement: p, logicalW: lw, logicalH: lh))
            } else {
                let lw = max(p.logicalW, 1.0)
                let lh = max(p.logicalH, 1.0)
                nodes.append(ResolvedDisplayNode(placement: p, logicalW: lw, logicalH: lh))
            }
        }

        func isCanonicalFirst(_ a: UnifiedDisplayPlacement, _ b: UnifiedDisplayPlacement) -> Bool {
            if a.hostId != b.hostId {
                return a.hostId < b.hostId
            }
            if a.isPrimary != b.isPrimary {
                return a.isPrimary
            }
            return a.displayKey < b.displayKey
        }

        var seams: [WorkspaceSeamDescriptor] = []
        if nodes.count >= 2 {
            for i in 0..<(nodes.count - 1) {
                for j in (i + 1)..<nodes.count {
                    let firstIsI = isCanonicalFirst(nodes[i].placement, nodes[j].placement)
                    let anchorNode = firstIsI ? nodes[i] : nodes[j]
                    let targetNode = firstIsI ? nodes[j] : nodes[i]
                    let a = anchorNode.placement
                    let b = targetNode.placement

                    let vOverlapStart = max(a.yMm, b.yMm)
                    let vOverlapEnd = min(a.maxYMm, b.maxYMm)
                    let vOverlap = vOverlapEnd - vOverlapStart

                    let hOverlapStart = max(a.xMm, b.xMm)
                    let hOverlapEnd = min(a.maxXMm, b.maxXMm)
                    let hOverlap = hOverlapEnd - hOverlapStart

                    struct EdgeCandidate {
                        let axis: WorkspaceSeamAxis
                        let anchorEdge: PeerScreenEdge
                        let targetEdge: PeerScreenEdge
                        let gapMm: Double
                        let overlapStartMm: Double
                        let overlapEndMm: Double
                        let offsetMm: Double
                    }

                    var candidates: [EdgeCandidate] = []
                    if vOverlap >= seamMinOverlapMm {
                        let gapRight = abs(b.xMm - a.maxXMm)
                        if gapRight <= seamTouchGapMaxMm {
                            candidates.append(EdgeCandidate(
                                axis: .vertical, anchorEdge: .right, targetEdge: .left,
                                gapMm: gapRight, overlapStartMm: vOverlapStart, overlapEndMm: vOverlapEnd,
                                offsetMm: b.yMm - a.yMm
                            ))
                        }
                        let gapLeft = abs(a.xMm - b.maxXMm)
                        if gapLeft <= seamTouchGapMaxMm {
                            candidates.append(EdgeCandidate(
                                axis: .vertical, anchorEdge: .left, targetEdge: .right,
                                gapMm: gapLeft, overlapStartMm: vOverlapStart, overlapEndMm: vOverlapEnd,
                                offsetMm: b.yMm - a.yMm
                            ))
                        }
                    }
                    if hOverlap >= seamMinOverlapMm {
                        let gapBottom = abs(b.yMm - a.maxYMm)
                        if gapBottom <= seamTouchGapMaxMm {
                            candidates.append(EdgeCandidate(
                                axis: .horizontal, anchorEdge: .bottom, targetEdge: .top,
                                gapMm: gapBottom, overlapStartMm: hOverlapStart, overlapEndMm: hOverlapEnd,
                                offsetMm: b.xMm - a.xMm
                            ))
                        }
                        let gapTop = abs(a.yMm - b.maxYMm)
                        if gapTop <= seamTouchGapMaxMm {
                            candidates.append(EdgeCandidate(
                                axis: .horizontal, anchorEdge: .top, targetEdge: .bottom,
                                gapMm: gapTop, overlapStartMm: hOverlapStart, overlapEndMm: hOverlapEnd,
                                offsetMm: b.xMm - a.xMm
                            ))
                        }
                    }

                    guard let best = candidates.min(by: { lhs, rhs in
                        if abs(lhs.gapMm - rhs.gapMm) > 1e-6 {
                            return lhs.gapMm < rhs.gapMm
                        }
                        return (lhs.overlapEndMm - lhs.overlapStartMm) > (rhs.overlapEndMm - rhs.overlapStartMm)
                    }) else {
                        continue
                    }

                    let anchorOriginMm = best.axis == .vertical ? a.yMm : a.xMm
                    let anchorExtentMm = max(best.axis == .vertical ? a.heightMm : a.widthMm, 1.0)
                    let anchorSpanLogical = best.axis == .vertical ? anchorNode.logicalH : anchorNode.logicalW

                    let targetOriginMm = best.axis == .vertical ? b.yMm : b.xMm
                    let targetExtentMm = max(best.axis == .vertical ? b.heightMm : b.widthMm, 1.0)
                    let targetSpanLogical = best.axis == .vertical ? targetNode.logicalH : targetNode.logicalW

                    let aStartRatio = clamp((best.overlapStartMm - anchorOriginMm) / anchorExtentMm, min: 0.0, max: 1.0)
                    let aEndRatio = clamp((best.overlapEndMm - anchorOriginMm) / anchorExtentMm, min: 0.0, max: 1.0)
                    let tStartRatio = clamp((best.overlapStartMm - targetOriginMm) / targetExtentMm, min: 0.0, max: 1.0)
                    let tEndRatio = clamp((best.overlapEndMm - targetOriginMm) / targetExtentMm, min: 0.0, max: 1.0)

                    let kind: WorkspaceSeamKind = (a.hostId == b.hostId) ? .intraHost : .crossHost
                    let seamId = "\(a.hostId)#\(a.displayKey):\(best.anchorEdge.rawValue)->\(b.hostId)#\(b.displayKey):\(best.targetEdge.rawValue)"

                    seams.append(WorkspaceSeamDescriptor(
                        seamId: seamId,
                        kind: kind,
                        axis: best.axis,
                        anchorHostId: a.hostId,
                        anchorDisplayKey: a.displayKey,
                        targetHostId: b.hostId,
                        targetDisplayKey: b.displayKey,
                        anchorEdge: best.anchorEdge,
                        targetEdge: best.targetEdge,
                        anchorStartLogical: aStartRatio * anchorSpanLogical,
                        anchorEndLogical: aEndRatio * anchorSpanLogical,
                        targetStartLogical: tStartRatio * targetSpanLogical,
                        targetEndLogical: tEndRatio * targetSpanLogical,
                        overlapStartMm: best.overlapStartMm,
                        overlapEndMm: best.overlapEndMm,
                        offsetMm: best.offsetMm
                    ))
                }
            }
        }
        seams.sort { $0.seamId < $1.seamId }

        func buildEdgeSegments(
            hostId: String,
            displayKey: String,
            edge: PeerScreenEdge,
            spanLogical: Double
        ) -> [DisplayEdgeSegment] {
            let safeSpan = max(spanLogical, 0.0)
            guard safeSpan > 0.0 else { return [] }

            var blues: [(start: Double, end: Double, seamId: String)] = []
            for seam in seams {
                if seam.anchorHostId == hostId && seam.anchorDisplayKey == displayKey && seam.anchorEdge == edge {
                    let s = clamp(seam.anchorStartLogical, min: 0.0, max: safeSpan)
                    let e = clamp(seam.anchorEndLogical, min: 0.0, max: safeSpan)
                    if e - s > 1e-6 {
                        blues.append((s, e, seam.seamId))
                    }
                }
                if seam.targetHostId == hostId && seam.targetDisplayKey == displayKey && seam.targetEdge == edge {
                    let s = clamp(seam.targetStartLogical, min: 0.0, max: safeSpan)
                    let e = clamp(seam.targetEndLogical, min: 0.0, max: safeSpan)
                    if e - s > 1e-6 {
                        blues.append((s, e, seam.seamId))
                    }
                }
            }

            blues.sort { lhs, rhs in
                if abs(lhs.start - rhs.start) > 1e-6 { return lhs.start < rhs.start }
                if abs(lhs.end - rhs.end) > 1e-6 { return lhs.end < rhs.end }
                return lhs.seamId < rhs.seamId
            }

            var segments: [DisplayEdgeSegment] = []
            var cursor = 0.0
            for b in blues {
                let s = max(b.start, cursor)
                guard b.end > s + 1e-6 else { continue }
                if s > cursor + 1e-6 {
                    segments.append(DisplayEdgeSegment(
                        startLogical: cursor,
                        endLogical: s,
                        isBlueSeam: false,
                        seamId: nil
                    ))
                }
                segments.append(DisplayEdgeSegment(
                    startLogical: s,
                    endLogical: b.end,
                    isBlueSeam: true,
                    seamId: b.seamId
                ))
                cursor = b.end
            }

            if safeSpan - cursor > 1e-6 || segments.isEmpty {
                segments.append(DisplayEdgeSegment(
                    startLogical: cursor,
                    endLogical: safeSpan,
                    isBlueSeam: false,
                    seamId: nil
                ))
            }

            // 严格闭合首尾与相邻段边界，杜绝浮点缝隙与越界
            if !segments.isEmpty {
                var snapped: [DisplayEdgeSegment] = []
                snapped.reserveCapacity(segments.count)
                for idx in segments.indices {
                    let seg = segments[idx]
                    let start = (idx == 0) ? 0.0 : snapped[idx - 1].endLogical
                    let end = (idx == segments.count - 1) ? safeSpan : seg.endLogical
                    snapped.append(DisplayEdgeSegment(
                        startLogical: start,
                        endLogical: end,
                        isBlueSeam: seg.isBlueSeam,
                        seamId: seg.seamId
                    ))
                }
                return snapped
            }
            return segments
        }

        let borders = nodes.map { node in
            DisplayBorderLayout(
                hostId: node.placement.hostId,
                displayKey: node.placement.displayKey,
                left: buildEdgeSegments(hostId: node.placement.hostId, displayKey: node.placement.displayKey, edge: .left, spanLogical: node.logicalH),
                right: buildEdgeSegments(hostId: node.placement.hostId, displayKey: node.placement.displayKey, edge: .right, spanLogical: node.logicalH),
                top: buildEdgeSegments(hostId: node.placement.hostId, displayKey: node.placement.displayKey, edge: .top, spanLogical: node.logicalW),
                bottom: buildEdgeSegments(hostId: node.placement.hostId, displayKey: node.placement.displayKey, edge: .bottom, spanLogical: node.logicalW)
            )
        }

        return WorkspaceSeamResolution(seams: seams, borders: borders)
    }

    /// 基于单根锚点屏 + 全量蓝缝连通图的固定/平移判定与下游刚体子树求解：
    /// 1. 用全量活跃蓝缝构建无向图（强制纳入被拖缝 `(anchorIdx, targetIdx)`）；
    /// 2. 选定唯一全局根锚点屏 `rootIdx`（优先 `anchorHostId` 主屏，再字典序兜底）；
    /// 3. 从 `rootIdx` 做 BFS，按最短跳数与确定性 tie-breaker 判定 `(fixedIdx, movingIdx)`；
    /// 4. 割点隔离移除 `movingIdx` 求解 `anchoredSet`，再从 `movingIdx` 禁入 `anchoredSet` 求解 `movingSubtree`。
    static func resolveSeamFixedAndMovingSubtree(
        layout: UnifiedWorkspaceLayout,
        seam: WorkspaceSeamDescriptor,
        anchorHostId: String,
        allSeams: [WorkspaceSeamDescriptor]? = nil
    ) -> SeamFixedMovingResolution? {
        struct DisplayNodeKey: Hashable {
            let hostId: String
            let displayKey: String
        }

        let displays = layout.displays
        guard !displays.isEmpty else { return nil }

        var indexByKey: [DisplayNodeKey: Int] = [:]
        indexByKey.reserveCapacity(displays.count)
        for (idx, disp) in displays.enumerated() {
            let key = DisplayNodeKey(hostId: disp.hostId, displayKey: disp.displayKey)
            if indexByKey[key] == nil {
                indexByKey[key] = idx
            }
        }

        guard let anchorIdx = indexByKey[DisplayNodeKey(hostId: seam.anchorHostId, displayKey: seam.anchorDisplayKey)],
              let targetIdx = indexByKey[DisplayNodeKey(hostId: seam.targetHostId, displayKey: seam.targetDisplayKey)],
              anchorIdx != targetIdx else {
            return nil
        }

        let seams = allSeams ?? resolveAllWorkspaceSeams(
            layout: layout,
            localTopology: nil,
            peerTopology: nil
        ).seams

        var adj = Array(repeating: Set<Int>(), count: displays.count)
        for item in seams {
            guard let u = indexByKey[DisplayNodeKey(hostId: item.anchorHostId, displayKey: item.anchorDisplayKey)],
                  let v = indexByKey[DisplayNodeKey(hostId: item.targetHostId, displayKey: item.targetDisplayKey)],
                  u != v else {
                continue
            }
            adj[u].insert(v)
            adj[v].insert(u)
        }
        // 强制保证被拖缝位于无向图中（兼容 preResolvedSeam 调用）
        adj[anchorIdx].insert(targetIdx)
        adj[targetIdx].insert(anchorIdx)

        let rootIdx: Int = {
            if !anchorHostId.isEmpty {
                let hostIndices = displays.indices.filter { displays[$0].hostId == anchorHostId }
                if !hostIndices.isEmpty {
                    let primaryIndices = hostIndices.filter { displays[$0].isPrimary }
                    let candidates = primaryIndices.isEmpty ? hostIndices : primaryIndices
                    if let picked = candidates.min(by: { displays[$0].displayKey < displays[$1].displayKey }) {
                        return picked
                    }
                }
            }
            let globalPrimary = displays.indices.filter { displays[$0].isPrimary }
            if let picked = globalPrimary.min(by: {
                let lhs = displays[$0]
                let rhs = displays[$1]
                if lhs.hostId != rhs.hostId { return lhs.hostId < rhs.hostId }
                return lhs.displayKey < rhs.displayKey
            }) {
                return picked
            }
            return 0
        }()

        // 从 rootIdx 做无权 BFS 计算最短跳数
        var hopDist = Array(repeating: Int.max, count: displays.count)
        hopDist[rootIdx] = 0
        var queue: [Int] = [rootIdx]
        queue.reserveCapacity(displays.count)
        var head = 0
        while head < queue.count {
            let u = queue[head]
            head += 1
            let nextDist = hopDist[u] + 1
            for v in adj[u] where hopDist[v] == Int.max {
                hopDist[v] = nextDist
                queue.append(v)
            }
        }

        let fixedIsA: Bool = {
            let hopA = hopDist[anchorIdx]
            let hopB = hopDist[targetIdx]
            if hopA != hopB {
                return hopA < hopB
            }
            let root = displays[rootIdx]
            let dispA = displays[anchorIdx]
            let dispB = displays[targetIdx]
            let distA = hypot(dispA.midXMm - root.midXMm, dispA.midYMm - root.midYMm)
            let distB = hypot(dispB.midXMm - root.midXMm, dispB.midYMm - root.midYMm)
            if abs(distA - distB) > 1e-6 {
                return distA < distB
            }
            if !anchorHostId.isEmpty {
                let aMatches = (dispA.hostId == anchorHostId)
                let bMatches = (dispB.hostId == anchorHostId)
                if aMatches != bMatches {
                    return aMatches
                }
            }
            if dispA.isPrimary != dispB.isPrimary {
                return dispA.isPrimary
            }
            return true
        }()

        let fixedIdx = fixedIsA ? anchorIdx : targetIdx
        let movingIdx = fixedIsA ? targetIdx : anchorIdx

        // 割点隔离：移除 movingIdx（及其所有关联边，含 (fixedIdx, movingIdx)），求解 anchoredSet
        var anchoredSet = Set<Int>()
        var anchorQueue: [Int] = []
        anchorQueue.reserveCapacity(displays.count)
        if rootIdx != movingIdx {
            anchoredSet.insert(rootIdx)
            anchorQueue.append(rootIdx)
        }
        if anchoredSet.insert(fixedIdx).inserted {
            anchorQueue.append(fixedIdx)
        }
        head = 0
        while head < anchorQueue.count {
            let u = anchorQueue[head]
            head += 1
            for v in adj[u] where v != movingIdx && !(u == fixedIdx && v == movingIdx) {
                if anchoredSet.insert(v).inserted {
                    anchorQueue.append(v)
                }
            }
        }

        // 从 movingIdx 出发、禁入 anchoredSet 求解下游刚体平移子树
        var movingSubtree: Set<Int> = [movingIdx]
        var movingQueue: [Int] = [movingIdx]
        movingQueue.reserveCapacity(displays.count)
        head = 0
        while head < movingQueue.count {
            let u = movingQueue[head]
            head += 1
            for v in adj[u] where !anchoredSet.contains(v) {
                if movingSubtree.insert(v).inserted {
                    movingQueue.append(v)
                }
            }
        }

        return SeamFixedMovingResolution(
            rootIdx: rootIdx,
            fixedIdx: fixedIdx,
            movingIdx: movingIdx,
            fixedIsA: fixedIsA,
            movingSubtree: movingSubtree
        )
    }

    static func resolveFixedIsA(
        layout: UnifiedWorkspaceLayout,
        seam: WorkspaceSeamDescriptor,
        anchorHostId: String
    ) -> Bool {
        resolveSeamFixedAndMovingSubtree(
            layout: layout,
            seam: seam,
            anchorHostId: anchorHostId
        )?.fixedIsA ?? true
    }

    /// 仅沿接缝切向（竖缝改 `yMm`、横缝改 `xMm`）平移目标屏及其下游蓝缝连通子树：
    /// - 通过 `resolveSeamFixedAndMovingSubtree` 统一以唯一根锚点屏 BFS 判定固定侧、平移侧与下游刚体子树；
    /// - 限制目标屏保持至少 `seamMinOverlapMm`（20mm）公共重叠段，防止拖脱接缝；
    /// - 对其余非固定且不在下游子树内的屏幕调用 `pushOverlappingDisplaysOutward` 推离 `> 1mm` 重叠。
    static func applySeamTangentDelta(
        layout: UnifiedWorkspaceLayout,
        seamId: String,
        deltaMm: Double,
        anchorHostId: String,
        preResolvedSeam: WorkspaceSeamDescriptor? = nil
    ) -> UnifiedWorkspaceLayout {
        guard deltaMm.isFinite, abs(deltaMm) > 1e-9 else { return layout }
        let seam: WorkspaceSeamDescriptor
        let allSeams: [WorkspaceSeamDescriptor]?
        if let preResolvedSeam, preResolvedSeam.seamId == seamId {
            seam = preResolvedSeam
            allSeams = nil
        } else {
            let resolution = resolveAllWorkspaceSeams(layout: layout, localTopology: nil, peerTopology: nil)
            guard let resolved = resolution.seams.first(where: { $0.seamId == seamId }) else {
                return layout
            }
            seam = resolved
            allSeams = resolution.seams
        }

        guard let resolved = resolveSeamFixedAndMovingSubtree(
            layout: layout,
            seam: seam,
            anchorHostId: anchorHostId,
            allSeams: allSeams
        ) else {
            return layout
        }

        let fixedIdx = resolved.fixedIdx
        let movingIdx = resolved.movingIdx
        let movingSubtree = resolved.movingSubtree

        let fixedDisp = layout.displays[fixedIdx]
        let oldMovingDisp = layout.displays[movingIdx]
        var movedDisp = oldMovingDisp

        switch seam.axis {
        case .vertical:
            var nextY = movedDisp.yMm + deltaMm
            let minY = fixedDisp.yMm - movedDisp.heightMm + seamMinOverlapMm
            let maxY = fixedDisp.maxYMm - seamMinOverlapMm
            if minY <= maxY {
                nextY = clamp(nextY, min: minY, max: maxY)
            }
            movedDisp.yMm = round1(nextY)
        case .horizontal:
            var nextX = movedDisp.xMm + deltaMm
            let minX = fixedDisp.xMm - movedDisp.widthMm + seamMinOverlapMm
            let maxX = fixedDisp.maxXMm - seamMinOverlapMm
            if minX <= maxX {
                nextX = clamp(nextX, min: minX, max: maxX)
            }
            movedDisp.xMm = round1(nextX)
        }

        let appliedDxMm = movedDisp.xMm - oldMovingDisp.xMm
        let appliedDyMm = movedDisp.yMm - oldMovingDisp.yMm
        let didTranslate = abs(appliedDxMm) > 1e-9 || abs(appliedDyMm) > 1e-9

        var updatedDisplays = layout.displays
        updatedDisplays[fixedIdx] = fixedDisp
        updatedDisplays[movingIdx] = movedDisp

        var fixedGroup: [UnifiedDisplayPlacement] = [fixedDisp, movedDisp]
        var others: [(index: Int, display: UnifiedDisplayPlacement)] = []
        others.reserveCapacity(max(0, layout.displays.count - 2))

        for (idx, disp) in layout.displays.enumerated() where idx != fixedIdx && idx != movingIdx {
            if movingSubtree.contains(idx) {
                var rigidSibling = disp
                if didTranslate {
                    rigidSibling.xMm = round1(disp.xMm + appliedDxMm)
                    rigidSibling.yMm = round1(disp.yMm + appliedDyMm)
                }
                updatedDisplays[idx] = rigidSibling
                fixedGroup.append(rigidSibling)
            } else {
                others.append((idx, disp))
            }
        }

        if !others.isEmpty {
            let pushedOthers = pushOverlappingDisplaysOutward(
                moving: others.map(\.display),
                fixed: fixedGroup
            )
            for (item, pushed) in zip(others, pushedOthers) {
                updatedDisplays[item.index] = pushed
            }
        }

        var nextLayout = layout
        nextLayout.displays = updatedDisplays
        return nextLayout
    }

    /// 逻辑坐标（OS 全局点/像素）→ 全局物理毫米坐标投影（与 `mapAnchorToPeer` 严格零误差同构）
    static func logicalPointToPhysicalMm(
        display: PeerDisplayDescriptor,
        placement: UnifiedDisplayPlacement,
        point: CGPoint
    ) -> CGPoint {
        let boundsW = max(display.boundsW, 1.0)
        let boundsH = max(display.boundsH, 1.0)
        let widthMm = placement.widthMm > 0 ? placement.widthMm : max(display.orientedWidthMm, 1.0)
        let heightMm = placement.heightMm > 0 ? placement.heightMm : max(display.orientedHeightMm, 1.0)

        let tx = clamp((Double(point.x) - display.boundsX) / boundsW, min: 0.0, max: 1.0)
        let ty = clamp((Double(point.y) - display.boundsY) / boundsH, min: 0.0, max: 1.0)
        return CGPoint(
            x: placement.xMm + tx * widthMm,
            y: placement.yMm + ty * heightMm
        )
    }

    /// 全局物理毫米坐标 → 逻辑坐标（OS 全局点/像素）逆投影（与 `mapAnchorToPeer` 严格零误差同构）
    static func physicalMmToLogicalPoint(
        display: PeerDisplayDescriptor,
        placement: UnifiedDisplayPlacement,
        pointMm: CGPoint
    ) -> CGPoint {
        let boundsW = max(display.boundsW, 1.0)
        let boundsH = max(display.boundsH, 1.0)
        let widthMm = placement.widthMm > 0 ? placement.widthMm : max(display.orientedWidthMm, 1.0)
        let heightMm = placement.heightMm > 0 ? placement.heightMm : max(display.orientedHeightMm, 1.0)

        let ux = clamp((Double(pointMm.x) - placement.xMm) / widthMm, min: 0.0, max: 1.0)
        let uy = clamp((Double(pointMm.y) - placement.yMm) / heightMm, min: 0.0, max: 1.0)
        let maxX = display.boundsX + max(boundsW - 1.0, 0.0)
        let maxY = display.boundsY + max(boundsH - 1.0, 0.0)
        return CGPoint(
            x: clamp(display.boundsX + ux * boundsW, min: display.boundsX, max: maxX),
            y: clamp(display.boundsY + uy * boundsH, min: display.boundsY, max: maxY)
        )
    }

    static func clamp(_ value: Double, min lower: Double, max upper: Double) -> Double {
        Swift.min(Swift.max(value, lower), upper)
    }

    static func round1(_ value: Double) -> Double {
        (value * 10.0).rounded() / 10.0
    }

    static func currentEpochMs() -> Int64 {
        Int64((Date().timeIntervalSince1970 * 1000.0).rounded())
    }
}

// MARK: - 7. 跨机 DDC 物理显示器匹配与双向切源路由引擎（纯函数，100% 可单测）

struct LocalDdcMonitorIdentity: Equatable, Sendable {
    let displayKey: String
    let displayName: String
    let pnpId: String
    let serialNumber: UInt32
    let isCurrentlyActiveLocally: Bool
    let anchoredLocalVcp60: UInt16?
}

struct PeerMatchedDdcMonitor: Equatable, Identifiable, Sendable {
    let local: LocalDdcMonitorIdentity
    let peerDisplay: PeerDisplayDescriptor
    let peerHostName: String

    var id: String { "\(local.displayKey)->\(peerDisplay.displayKey)" }

    /// 对端锚定的 VCP 0x60 端口码（非 0 时有效，可直接作为「切换至对端」目标）
    var peerAnchoredVcp60: UInt16? {
        peerDisplay.anchoredVcp60 != 0 ? peerDisplay.anchoredVcp60 : nil
    }

    /// 当前该共享显示器是否在对端活跃且在本机处于离线/切离态（适合展示「切回本机（经对端接力）」）
    var canPullBackViaPeerRelay: Bool {
        peerDisplay.isActive
            && peerDisplay.supportsDdcInput
            && !local.isCurrentlyActiveLocally
            && (local.anchoredLocalVcp60 ?? 0) != 0
    }
}

enum PeerDdcMatcher {
    /// 从持久化 `DdcDisplaySettings.edidDisplayKey`（`"%04X:%04X:%08X"`）提取 `(pnpId, serialNumber)`
    static func parseEdidDisplayKey(_ edidKey: String) -> (pnpId: String, serialNumber: UInt32)? {
        let parts = edidKey.split(separator: ":")
        guard parts.count == 3,
              let vendorId = UInt32(parts[0], radix: 16),
              let modelId = UInt32(parts[1], radix: 16),
              let serial = UInt32(parts[2], radix: 16) else {
            return nil
        }
        let pnp = SystemDisplayInfo.computePnpHardwareId(vendorId: vendorId, modelId: modelId)
        guard pnp.count == 7 else { return nil }
        return (pnpId: pnp, serialNumber: serial)
    }

    static func matchMonitors(
        localMonitors: [LocalDdcMonitorIdentity],
        peerTopology: PeerHostTopology
    ) -> [PeerMatchedDdcMonitor] {
        let peerCandidates = peerTopology.displays.filter { !$0.pnpId.isEmpty && !$0.isSmartMonitor }
        var usedLocalKeys = Set<String>()
        var usedPeerKeys = Set<String>()
        var matches: [PeerMatchedDdcMonitor] = []

        // Rule 1: exact (pnpId, serialNumber) when both serialNumber != 0
        for local in localMonitors {
            let pnp = local.pnpId.uppercased()
            guard pnp.count == 7, local.serialNumber != 0, !usedLocalKeys.contains(local.displayKey) else {
                continue
            }
            if let peer = peerCandidates.first(where: {
                !usedPeerKeys.contains($0.displayKey)
                    && $0.pnpId.uppercased() == pnp
                    && $0.serialNumber == local.serialNumber
            }) {
                usedLocalKeys.insert(local.displayKey)
                usedPeerKeys.insert(peer.displayKey)
                matches.append(PeerMatchedDdcMonitor(
                    local: local,
                    peerDisplay: peer,
                    peerHostName: peerTopology.hostName
                ))
            }
        }

        // Rule 2: unique pnpId fallback
        let remainingLocal = localMonitors.filter { !usedLocalKeys.contains($0.displayKey) && $0.pnpId.count == 7 }
        let remainingPeer = peerCandidates.filter { !usedPeerKeys.contains($0.displayKey) && $0.pnpId.count == 7 }

        let localByPnp = Dictionary(grouping: remainingLocal, by: { $0.pnpId.uppercased() })
        let peerByPnp = Dictionary(grouping: remainingPeer, by: { $0.pnpId.uppercased() })

        for (pnp, locals) in localByPnp {
            guard locals.count == 1,
                  let peers = peerByPnp[pnp],
                  peers.count == 1,
                  let local = locals.first,
                  let peer = peers.first else {
                continue
            }
            if local.serialNumber != 0 && peer.serialNumber != 0 && local.serialNumber != peer.serialNumber {
                continue
            }
            usedLocalKeys.insert(local.displayKey)
            usedPeerKeys.insert(peer.displayKey)
            matches.append(PeerMatchedDdcMonitor(
                local: local,
                peerDisplay: peer,
                peerHostName: peerTopology.hostName
            ))
        }

        return matches
    }

    static func matchIncomingRelayTarget(
        request: DdcRelayRequest,
        localActiveMonitors: [LocalDdcMonitorIdentity]
    ) -> LocalDdcMonitorIdentity? {
        let active = localActiveMonitors.filter(\.isCurrentlyActiveLocally)
        if !request.targetDisplayKey.isEmpty,
           let byKey = active.first(where: { $0.displayKey == request.targetDisplayKey }) {
            return byKey
        }
        let targetPnp = request.pnpId.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        guard targetPnp.count == 7 else { return nil }
        if request.serialNumber != 0,
           let exact = active.first(where: { $0.pnpId.uppercased() == targetPnp && $0.serialNumber == request.serialNumber }) {
            return exact
        }
        let byPnp = active.filter {
            $0.pnpId.uppercased() == targetPnp
                && (request.serialNumber == 0 || $0.serialNumber == 0 || $0.serialNumber == request.serialNumber)
        }
        return byPnp.count == 1 ? byPnp.first : nil
    }
}

// MARK: - Phase 5: 跨设备音频混合器控制面 JSON 载荷（0x40..0x46）

public struct AudioSessionHelloPacket: Codable, Equatable, Sendable {
    public let v: Int
    public let hostId: String
    public let hostShortId: UInt32
    public let udpMediaPort: UInt16
    public let sessionKeyHex: String
    public let capabilities: [String]
    public let osVersion: String
    /// 可选单向回握请求标记（旧版自动忽略）：对端缺失本端会话时置 `true`，收到后回发一次本端 `0x40`（`requestReply = nil`），严格 1-RTT 收敛零循环。
    public let requestReply: Bool?

    public init(
        v: Int = 1,
        hostId: String,
        hostShortId: UInt32,
        udpMediaPort: UInt16 = 49530,
        sessionKeyHex: String,
        capabilities: [String] = ["pcm16_5ms", "dtx", "aec3"],
        osVersion: String,
        requestReply: Bool? = nil
    ) {
        self.v = v
        self.hostId = hostId
        self.hostShortId = hostShortId
        self.udpMediaPort = udpMediaPort
        self.sessionKeyHex = sessionKeyHex
        self.capabilities = capabilities
        self.osVersion = osVersion
        self.requestReply = requestReply
    }
}

public struct AudioCatalogSyncPacket: Codable, Equatable, Sendable {
    public let hostId: String
    public let catalogRev: UInt64
    public let hasVirtualMicSink: Bool
    public let virtualMicName: String
    public let mics: [AudioEndpointDescriptor]
    public let outputs: [AudioEndpointDescriptor]

    public init(
        hostId: String,
        catalogRev: UInt64,
        hasVirtualMicSink: Bool,
        virtualMicName: String,
        mics: [AudioEndpointDescriptor],
        outputs: [AudioEndpointDescriptor]
    ) {
        self.hostId = hostId
        self.catalogRev = catalogRev
        self.hasVirtualMicSink = hasVirtualMicSink
        self.virtualMicName = virtualMicName
        self.mics = mics
        self.outputs = outputs
    }
}

public struct AudioMixerStateSyncPacket: Codable, Equatable, Sendable {
    public let stateEpoch: UInt64
    public let writerHostId: String
    public let activeMicId: String?
    public let activeMicSelectionStamp: EntityVersionStamp
    public let micMuted: Bool
    public let micVolume: Int
    public let micStates: [String: VolumeMuteState]
    public let micReceiverHostIds: [String]
    public let micReceivers: [String: Bool]
    public let micReceiverStamps: [String: EntityVersionStamp]
    public let hostStates: [String: VolumeMuteState]
    public let outputStates: [String: VolumeMuteState]
    public let outputRoutes: [String: [String]]
    public let outputRouteStamps: [String: EntityVersionStamp]
    /// 内存元标记（不序列化）：仅当解码 JSON 包含 `"outputRoutes"` 或 `"outputRouteStamps"` 键时为 `true`，
    /// 缺失时为 `false` 以触发旧版节点路由合成兼容。
    public let hasExplicitOutputRoutes: Bool

    private enum CodingKeys: String, CodingKey {
        case stateEpoch
        case writerHostId
        case activeMicId
        case activeMicSelectionStamp
        case micMuted
        case micVolume
        case micStates
        case micReceiverHostIds
        case micReceivers
        case micReceiverStamps
        case hostStates
        case outputStates
        case outputRoutes
        case outputRouteStamps
    }

    public init(
        stateEpoch: UInt64,
        writerHostId: String,
        activeMicId: String?,
        activeMicSelectionStamp: EntityVersionStamp = .zero,
        micMuted: Bool,
        micVolume: Int,
        micStates: [String: VolumeMuteState] = [:],
        micReceiverHostIds: [String] = [],
        micReceivers: [String: Bool] = [:],
        micReceiverStamps: [String: EntityVersionStamp] = [:],
        hostStates: [String: VolumeMuteState] = [:],
        outputStates: [String: VolumeMuteState] = [:],
        outputRoutes: [String: [String]] = [:],
        outputRouteStamps: [String: EntityVersionStamp] = [:],
        hasExplicitOutputRoutes: Bool = true
    ) {
        self.stateEpoch = stateEpoch
        self.writerHostId = writerHostId
        self.activeMicId = activeMicId
        self.activeMicSelectionStamp = activeMicSelectionStamp
        self.micMuted = micMuted
        self.micVolume = micVolume
        self.micStates = micStates
        self.micReceiverHostIds = micReceiverHostIds
        self.micReceivers = micReceivers
        self.micReceiverStamps = micReceiverStamps
        self.hostStates = hostStates
        self.outputStates = outputStates
        var normalizedRoutes: [String: [String]] = [:]
        normalizedRoutes.reserveCapacity(outputRoutes.count)
        for (outId, hosts) in outputRoutes {
            normalizedRoutes[outId] = AudioMixerStateReducer.normalizeRoutedHostIds(hosts)
        }
        self.outputRoutes = normalizedRoutes
        self.outputRouteStamps = outputRouteStamps
        self.hasExplicitOutputRoutes = hasExplicitOutputRoutes
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.stateEpoch = try c.decode(UInt64.self, forKey: .stateEpoch)
        self.writerHostId = try c.decode(String.self, forKey: .writerHostId)
        self.activeMicId = try c.decodeIfPresent(String.self, forKey: .activeMicId)
        self.activeMicSelectionStamp = try c.decodeIfPresent(EntityVersionStamp.self, forKey: .activeMicSelectionStamp) ?? .zero
        self.micMuted = try c.decode(Bool.self, forKey: .micMuted)
        self.micVolume = try c.decode(Int.self, forKey: .micVolume)
        self.micStates = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .micStates) ?? [:]
        self.micReceiverHostIds = try c.decodeIfPresent([String].self, forKey: .micReceiverHostIds) ?? []
        self.micReceivers = try c.decodeIfPresent([String: Bool].self, forKey: .micReceivers) ?? [:]
        self.micReceiverStamps = try c.decodeIfPresent([String: EntityVersionStamp].self, forKey: .micReceiverStamps) ?? [:]
        self.hostStates = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .hostStates) ?? [:]
        self.outputStates = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .outputStates) ?? [:]

        let hasRoutesKey = c.contains(.outputRoutes)
        let hasStampsKey = c.contains(.outputRouteStamps)
        self.hasExplicitOutputRoutes = hasRoutesKey || hasStampsKey

        let rawRoutes = try c.decodeIfPresent([String: [String]].self, forKey: .outputRoutes) ?? [:]
        var normalizedRoutes: [String: [String]] = [:]
        normalizedRoutes.reserveCapacity(rawRoutes.count)
        for (outId, hosts) in rawRoutes {
            normalizedRoutes[outId] = AudioMixerStateReducer.normalizeRoutedHostIds(hosts)
        }
        self.outputRoutes = normalizedRoutes
        self.outputRouteStamps = try c.decodeIfPresent([String: EntityVersionStamp].self, forKey: .outputRouteStamps) ?? [:]
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(stateEpoch, forKey: .stateEpoch)
        try c.encode(writerHostId, forKey: .writerHostId)
        try c.encodeIfPresent(activeMicId, forKey: .activeMicId)
        try c.encode(activeMicSelectionStamp, forKey: .activeMicSelectionStamp)
        try c.encode(micMuted, forKey: .micMuted)
        try c.encode(micVolume, forKey: .micVolume)
        try c.encode(micStates, forKey: .micStates)
        try c.encode(micReceiverHostIds, forKey: .micReceiverHostIds)
        try c.encode(micReceivers, forKey: .micReceivers)
        try c.encode(micReceiverStamps, forKey: .micReceiverStamps)
        try c.encode(hostStates, forKey: .hostStates)
        try c.encode(outputStates, forKey: .outputStates)
        try c.encode(outputRoutes, forKey: .outputRoutes)
        try c.encode(outputRouteStamps, forKey: .outputRouteStamps)
    }
}

public struct AudioTileMutationPacket: Codable, Equatable, Sendable {
    public enum EntityKind: String, Codable, Equatable, Sendable {
        case mic
        case host
        case output
        case micReceiver
        case outputRoute
    }

    public let entityKind: String   // "mic" | "host" | "output" | "micReceiver" | "outputRoute"
    public let entityId: String
    public let volume: Int
    public let preMuteVolume: Int
    public let muted: Bool
    public let enabled: Bool?
    public let routedHostIds: [String]?
    public let lamportSeq: UInt64
    public let writerHostId: String

    public var parsedEntityKind: EntityKind? {
        EntityKind(rawValue: entityKind)
    }

    public init(
        entityKind: String,
        entityId: String,
        volume: Int,
        preMuteVolume: Int,
        muted: Bool,
        enabled: Bool? = nil,
        routedHostIds: [String]? = nil,
        lamportSeq: UInt64,
        writerHostId: String
    ) {
        self.entityKind = entityKind
        self.entityId = entityId
        self.volume = volume
        self.preMuteVolume = preMuteVolume
        self.muted = muted
        self.enabled = enabled
        self.routedHostIds = routedHostIds.map { AudioMixerStateReducer.normalizeRoutedHostIds($0) }
        self.lamportSeq = lamportSeq
        self.writerHostId = writerHostId
    }

    public init(
        entityKind: EntityKind,
        entityId: String,
        volume: Int = 0,
        preMuteVolume: Int = 0,
        muted: Bool = false,
        enabled: Bool? = nil,
        routedHostIds: [String]? = nil,
        lamportSeq: UInt64,
        writerHostId: String
    ) {
        self.init(
            entityKind: entityKind.rawValue,
            entityId: entityId,
            volume: volume,
            preMuteVolume: preMuteVolume,
            muted: muted,
            enabled: enabled,
            routedHostIds: routedHostIds,
            lamportSeq: lamportSeq,
            writerHostId: writerHostId
        )
    }

    public static func outputRoute(
        outputGlobalId: String,
        routedHostIds: [String],
        lamportSeq: UInt64,
        writerHostId: String
    ) -> AudioTileMutationPacket {
        let normalized = AudioMixerStateReducer.normalizeRoutedHostIds(routedHostIds)
        return AudioTileMutationPacket(
            entityKind: .outputRoute,
            entityId: outputGlobalId,
            volume: 0,
            preMuteVolume: 0,
            muted: normalized.isEmpty,
            enabled: !normalized.isEmpty,
            routedHostIds: normalized,
            lamportSeq: lamportSeq,
            writerHostId: writerHostId
        )
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.entityKind = try c.decode(String.self, forKey: .entityKind)
        self.entityId = try c.decode(String.self, forKey: .entityId)
        self.volume = try c.decodeIfPresent(Int.self, forKey: .volume) ?? 0
        self.preMuteVolume = try c.decodeIfPresent(Int.self, forKey: .preMuteVolume) ?? 0
        self.muted = try c.decodeIfPresent(Bool.self, forKey: .muted) ?? false
        self.enabled = try c.decodeIfPresent(Bool.self, forKey: .enabled)
        self.routedHostIds = (try c.decodeIfPresent([String].self, forKey: .routedHostIds))
            .map { AudioMixerStateReducer.normalizeRoutedHostIds($0) }
        self.lamportSeq = try c.decode(UInt64.self, forKey: .lamportSeq)
        self.writerHostId = try c.decode(String.self, forKey: .writerHostId)
    }
}

public struct AudioGlobalVolumeStepPacket: Codable, Equatable, Sendable {
    public let senderHostId: String
    public let action: String       // "up" | "down" | "mute"
    public let deltaPct: Int
    public let eventId: UInt64
    public let targetHostId: String?

    private enum CodingKeys: String, CodingKey {
        case senderHostId
        case action
        case deltaPct
        case eventId
        case targetHostId
    }

    private static func normalizeTargetHostId(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    public init(
        senderHostId: String,
        action: String,
        deltaPct: Int,
        eventId: UInt64,
        targetHostId: String? = nil
    ) {
        self.senderHostId = senderHostId
        self.action = action
        self.deltaPct = deltaPct
        self.eventId = eventId
        self.targetHostId = Self.normalizeTargetHostId(targetHostId)
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.senderHostId = try c.decode(String.self, forKey: .senderHostId)
        self.action = try c.decode(String.self, forKey: .action)
        self.deltaPct = try c.decode(Int.self, forKey: .deltaPct)
        self.eventId = try c.decode(UInt64.self, forKey: .eventId)
        let rawTarget = try c.decodeIfPresent(String.self, forKey: .targetHostId)
        self.targetHostId = Self.normalizeTargetHostId(rawTarget)
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(senderHostId, forKey: .senderHostId)
        try c.encode(action, forKey: .action)
        try c.encode(deltaPct, forKey: .deltaPct)
        try c.encode(eventId, forKey: .eventId)
        try c.encodeIfPresent(Self.normalizeTargetHostId(targetHostId), forKey: .targetHostId)
    }
}

public struct AudioStreamSubscriptionPacket: Codable, Equatable, Sendable {
    public let subscriberHostId: String
    public let wantSystemAudio: Bool
    public let wantActiveMic: Bool
    public let targetUdpPort: UInt16
    public let maxActiveHwLatencyUs: UInt32?

    private enum CodingKeys: String, CodingKey {
        case subscriberHostId
        case wantSystemAudio
        case wantActiveMic
        case targetUdpPort
        case maxActiveHwLatencyUs
    }

    public init(
        subscriberHostId: String,
        wantSystemAudio: Bool,
        wantActiveMic: Bool,
        targetUdpPort: UInt16 = 49530,
        maxActiveHwLatencyUs: UInt32? = nil
    ) {
        self.subscriberHostId = subscriberHostId
        self.wantSystemAudio = wantSystemAudio
        self.wantActiveMic = wantActiveMic
        self.targetUdpPort = targetUdpPort
        self.maxActiveHwLatencyUs = maxActiveHwLatencyUs
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        self.subscriberHostId = try container.decode(String.self, forKey: .subscriberHostId)
        self.wantSystemAudio = try container.decode(Bool.self, forKey: .wantSystemAudio)
        self.wantActiveMic = try container.decode(Bool.self, forKey: .wantActiveMic)
        self.targetUdpPort = try container.decodeIfPresent(UInt16.self, forKey: .targetUdpPort) ?? 49530

        let maxLatencyCap: UInt64 = 350_000
        if !container.contains(.maxActiveHwLatencyUs)
            || ((try? container.decodeNil(forKey: .maxActiveHwLatencyUs)) == true) {
            self.maxActiveHwLatencyUs = nil
        } else if let intVal = try? container.decode(Int64.self, forKey: .maxActiveHwLatencyUs) {
            self.maxActiveHwLatencyUs = UInt32(max(0, min(Int64(maxLatencyCap), intVal)))
        } else if let uintVal = try? container.decode(UInt64.self, forKey: .maxActiveHwLatencyUs) {
            self.maxActiveHwLatencyUs = UInt32(min(maxLatencyCap, uintVal))
        } else if let doubleVal = try? container.decode(Double.self, forKey: .maxActiveHwLatencyUs),
                  doubleVal.isFinite {
            if doubleVal <= 0 {
                self.maxActiveHwLatencyUs = 0
            } else if doubleVal >= Double(maxLatencyCap) {
                self.maxActiveHwLatencyUs = UInt32(maxLatencyCap)
            } else {
                self.maxActiveHwLatencyUs = UInt32(doubleVal.rounded())
            }
        } else {
            self.maxActiveHwLatencyUs = nil
        }
    }
}

public struct AudioDiagnosticStatsPacket: Codable, Equatable, Sendable {
    public let hostId: String
    public let jitterMs: Double
    public let packetLossPermille: Int
    public let asrcRatioPpm: Double
    public let ringLevelMs: Double
    public let aecDelayMs: Int
    public let aecErleDb: Double

    public init(
        hostId: String,
        jitterMs: Double,
        packetLossPermille: Int,
        asrcRatioPpm: Double,
        ringLevelMs: Double,
        aecDelayMs: Int,
        aecErleDb: Double
    ) {
        self.hostId = hostId
        self.jitterMs = jitterMs
        self.packetLossPermille = packetLossPermille
        self.asrcRatioPpm = asrcRatioPpm
        self.ringLevelMs = ringLevelMs
        self.aecDelayMs = aecDelayMs
        self.aecErleDb = aecErleDb
    }
}

// MARK: - 内部大端字节序读写工具

private func appendBE16(_ value: UInt16, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func appendBE32(_ value: UInt32, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func appendBE64(_ value: UInt64, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func readBE16(_ data: Data, offset: Int) -> UInt16 {
    let i0 = data.index(data.startIndex, offsetBy: offset)
    let i1 = data.index(after: i0)
    return (UInt16(data[i0]) << 8) | UInt16(data[i1])
}

private func readBE32(_ data: Data, offset: Int) -> UInt32 {
    let i0 = data.index(data.startIndex, offsetBy: offset)
    let i1 = data.index(after: i0)
    let i2 = data.index(after: i1)
    let i3 = data.index(after: i2)
    return (UInt32(data[i0]) << 24)
        | (UInt32(data[i1]) << 16)
        | (UInt32(data[i2]) << 8)
        | UInt32(data[i3])
}

private func readBE64(_ data: Data, offset: Int) -> UInt64 {
    let hi = UInt64(readBE32(data, offset: offset))
    let lo = UInt64(readBE32(data, offset: offset + 4))
    return (hi << 32) | lo
}

// MARK: - Soft KVM Unlock / Lock / SecureEventInput Gating (Fix 3 · P1, pure & unit-testable)

public enum SoftKvmSessionUnlockGate {
    public static let defaultRecentUnlockLocalFocusWindowMs: Int64 = 2_000

    public enum Decision: Equatable, Sendable {
        case allow
        case reject(wireReason: String, diagnosticReason: String)
    }

    /// 锁屏、休眠、会话非活跃，或 `.locked` 态下 `IsSecureEventInputEnabled()` 时禁止自动入池。
    public static func shouldBlockAutoPool(
        isScreenLockedOrSessionInactive: Bool,
        isSecureEventInputEnabled: Bool,
        isStateLocked: Bool
    ) -> Bool {
        if isScreenLockedOrSessionInactive {
            return true
        }
        if isStateLocked && isSecureEventInputEnabled {
            return true
        }
        return false
    }

    /// 入站 `crossing_mode_sync(active=true)` 在锁屏 / SecureEventInput / 刚解锁 2000ms 本地焦点保护窗内的门控判定。
    /// - 锁屏 / 休眠 / 会话非活跃：一律拒绝，防止锁屏期间原地吞没光标；
    /// - `.locked` 态且 `IsSecureEventInputEnabled()`：拒绝，防止密码输入/系统安全输入态被远端接管；
    /// - `.locked` 态且处于刚解锁 2000ms 保护窗内，收到对端非主动请求的 `auto_pool` 且 `activeFocusHostId` 指向对端：
    ///   拒绝，防止解锁瞬间进入 `.pooledRemoteFocus` 并在 `entry=nil` 处原地隐藏本机光标。
    public static func evaluateIncomingCrossingModeSync(
        crossingActive: Bool,
        isStateLocked: Bool,
        isScreenLockedOrSessionInactive: Bool,
        isSecureEventInputEnabled: Bool,
        nowMs: Int64,
        recentUnlockLocalFocusUntilMs: Int64,
        localHostId: String,
        activeFocusHostId: String?,
        reason: String?
    ) -> Decision {
        guard crossingActive else {
            return .allow
        }
        if isScreenLockedOrSessionInactive {
            return .reject(
                wireReason: "screen_locked",
                diagnosticReason: "screen_locked_or_session_inactive"
            )
        }
        if isStateLocked && isSecureEventInputEnabled {
            return .reject(
                wireReason: "secure_input",
                diagnosticReason: "secure_event_input_enabled"
            )
        }
        if isStateLocked && nowMs < recentUnlockLocalFocusUntilMs {
            let normalizedReason = (reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            let normalizedFocus = (activeFocusHostId ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            let normalizedLocal = localHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            let focusIsPeer = !normalizedFocus.isEmpty && normalizedFocus != normalizedLocal
            if normalizedReason == "auto_pool" && focusIsPeer {
                return .reject(
                    wireReason: "recent_unlock_local_focus",
                    diagnosticReason: "recent_unlock_local_focus_guard"
                )
            }
        }
        return .allow
    }
}

// MARK: - Non-blocking Main RunLoop Dispatcher (avoids holding DispatchQueue.main serial lock)

public enum MainRunLoopDispatcher {
    /// 在主线程 `defaultMode` RunLoop 上调度执行（不持有 `DispatchQueue.main` 串行队列执行锁）。
    /// 当回调内运行 `NSAlert.runModal()` 等模态事件循环时，`DispatchQueue.main.async` 与挂载在
    /// `commonModes` 的 `DispatchSourceTimer(queue: .main)` 仍可流畅流转，不阻塞 `0x32` 保活与心跳；
    /// 同时后续排队的 `defaultMode` 命令会自然等待模态循环结束后再串行执行，避免 UI 命令重入竞争。
    public static func performOnMainRunLoop(_ body: @escaping @MainActor () -> Void) {
        let runLoop = CFRunLoopGetMain()
        CFRunLoopPerformBlock(runLoop, CFRunLoopMode.defaultMode.rawValue) {
            MainActor.assumeIsolated {
                body()
            }
        }
        CFRunLoopWakeUp(runLoop)
    }

    /// 供 `async` / `Task { @MainActor ... }` 脱离 `DispatchQueue.main` 执行器锁后再同步弹窗并返回结果。
    public static func performOnMainRunLoopAsync<T: Sendable>(
        _ body: @escaping @MainActor () -> T
    ) async -> T {
        await withCheckedContinuation { continuation in
            performOnMainRunLoop {
                continuation.resume(returning: body())
            }
        }
    }
}
