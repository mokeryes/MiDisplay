import CoreGraphics
import Foundation

// MARK: - MiDisplay Peer Link Wire Contract v1 常量与消息注册表

enum PeerWireConstants {
    static let protocolVersion: Int = 1
    static let udpDiscoveryPort: UInt16 = 49527
    static let controlPort: UInt16 = 49528
    static let bulkPort: UInt16 = 49529

    static let udpMagic = Data([0x4D, 0x44, 0x50, 0x31])       // "MDP1"
    static let handshakeMagic = Data([0x4D, 0x44, 0x48, 0x31]) // "MDH1"

    static let maxUdpPacketBytes: Int = 512
    static let maxHandshakeJsonBytes: Int = 16384
    static let maxEncryptedPayloadBytes: Int = 1_048_576
    static let encryptedHeaderSize: Int = 12
    static let gcmTagSize: Int = 16
}

enum PeerChannelKind: String, Codable, Equatable, Sendable {
    case control
    case bulk
}

enum PeerHandshakeMode: String, Codable, Equatable, Sendable {
    case pair
    case resume
}

enum PeerMessageType: UInt8, Codable, CaseIterable, Equatable, Hashable, Sendable {
    // Phase 2: Heartbeat, Topology, Multi-Host Layout & Bidirectional DDC Relay
    case heartbeatPing = 0x01
    case heartbeatPong = 0x02
    case topologyHello = 0x10
    case sharedLayoutSync = 0x11
    case ddcRelayRequest = 0x12
    case ddcRelayAck = 0x13

    // Phase 3: Unified Clipboard & Index-Based File/Folder Streaming (0x20..0x2A)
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

    // Phase 4: Hold-to-Cross Soft KVM & USB HID Input Transport (0x30..0x34)
    case kvmCrossEnter = 0x30
    case kvmCrossLeave = 0x31
    case kvmInputBatch = 0x32
    case kvmKeyUpSweep = 0x33
    case kvmControlSync = 0x34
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

// MARK: - 1. UDP Discovery & RTT Probe 数据包（"MDP1" + UTF-8 JSON <= 512B）

struct PeerBeaconPacket: Codable, Equatable, Sendable {
    let v: Int
    let kind: String
    let hostId: String
    let hostName: String
    let os: String
    let ctrlPort: UInt16
    let bulkPort: UInt16
    let isLinkLocal: Bool
    let isWiredHint: Bool
    let pairingOpen: Bool
    let idFingerprint: String
    let tsMs: Int64

    init(
        v: Int = PeerWireConstants.protocolVersion,
        kind: String = "beacon",
        hostId: String,
        hostName: String,
        os: String = "macos",
        ctrlPort: UInt16 = PeerWireConstants.controlPort,
        bulkPort: UInt16 = PeerWireConstants.bulkPort,
        isLinkLocal: Bool,
        isWiredHint: Bool,
        pairingOpen: Bool,
        idFingerprint: String,
        tsMs: Int64
    ) {
        self.v = v
        self.kind = kind
        self.hostId = hostId
        self.hostName = hostName
        self.os = os
        self.ctrlPort = ctrlPort
        self.bulkPort = bulkPort
        self.isLinkLocal = isLinkLocal
        self.isWiredHint = isWiredHint
        self.pairingOpen = pairingOpen
        self.idFingerprint = idFingerprint
        self.tsMs = tsMs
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
        case "ping", "pong":
            let pkt = try decoder.decode(PeerRttProbePacket.self, from: body)
            return .rttProbe(pkt)
        default:
            throw PeerWireError.invalidJson("unknown udp kind \(probe.kind)")
        }
    }
}

// MARK: - 2. 握手前明文帧（[4B "MDH1"][4B uint32_be jsonLen][UTF-8 JSON]）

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

    /// 追加接收字节并返回完整解码出的握手 JSON 负载数组；余留字节保留用于下次粘包重组。
    mutating func append(_ chunk: Data) throws -> [Data] {
        if !chunk.isEmpty {
            buffer.append(chunk)
        }
        var frames: [Data] = []
        while buffer.count >= PeerHandshakeFraming.headerSize {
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

    /// 将当前剩余未消费字节原样移交（用于握手 `server_ack` 完成后，同包黏连的后续密文帧无缝交接给加密解码器）。
    mutating func drainRemainingBytes() -> Data {
        let remaining = buffer
        buffer.removeAll(keepingCapacity: false)
        return remaining
    }
}

// MARK: - 3. 握手 JSON 报文（严格匹配 Wire Contract 2.3 字段名）

struct PeerClientHello: Codable, Equatable, Sendable {
    let type: String
    let v: Int
    let mode: String
    let channel: String
    let hostId: String
    let hostName: String
    let os: String
    let ephPubHex: String
    let idPubHex: String
    let nonceHex: String

    init(
        mode: PeerHandshakeMode,
        channel: PeerChannelKind,
        hostId: String,
        hostName: String,
        os: String = "macos",
        ephPubHex: String,
        idPubHex: String,
        nonceHex: String
    ) {
        self.type = "client_hello"
        self.v = PeerWireConstants.protocolVersion
        self.mode = mode.rawValue
        self.channel = channel.rawValue
        self.hostId = hostId
        self.hostName = hostName
        self.os = os
        self.ephPubHex = ephPubHex
        self.idPubHex = idPubHex
        self.nonceHex = nonceHex
    }
}

struct PeerServerHello: Codable, Equatable, Sendable {
    let type: String
    let ok: Bool
    let error: String?
    let hostId: String?
    let hostName: String?
    let os: String?
    let ephPubHex: String?
    let idPubHex: String?
    let nonceHex: String?
    let authTagHex: String?
    let idSigHex: String?

    static func accepted(
        hostId: String,
        hostName: String,
        os: String = "macos",
        ephPubHex: String,
        idPubHex: String,
        nonceHex: String,
        authTagHex: String,
        idSigHex: String
    ) -> PeerServerHello {
        PeerServerHello(
            type: "server_hello",
            ok: true,
            error: nil,
            hostId: hostId,
            hostName: hostName,
            os: os,
            ephPubHex: ephPubHex,
            idPubHex: idPubHex,
            nonceHex: nonceHex,
            authTagHex: authTagHex,
            idSigHex: idSigHex
        )
    }

    static func rejected(error: String) -> PeerServerHello {
        PeerServerHello(
            type: "server_hello",
            ok: false,
            error: error,
            hostId: nil,
            hostName: nil,
            os: nil,
            ephPubHex: nil,
            idPubHex: nil,
            nonceHex: nil,
            authTagHex: nil,
            idSigHex: nil
        )
    }
}

struct PeerClientAuth: Codable, Equatable, Sendable {
    let type: String
    let authTagHex: String
    let idSigHex: String

    init(authTagHex: String, idSigHex: String) {
        self.type = "client_auth"
        self.authTagHex = authTagHex
        self.idSigHex = idSigHex
    }
}

struct PeerServerAck: Codable, Equatable, Sendable {
    let type: String
    let ok: Bool
    let error: String?

    init(ok: Bool, error: String? = nil) {
        self.type = "server_ack"
        self.ok = ok
        self.error = error
    }
}

// MARK: - 4. 握手后 12 字节加密二进制帧头与流重组器（Big-Endian, AAD）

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
        out.reserveCapacity(PeerWireConstants.encryptedHeaderSize)
        appendBE32(payloadLen, to: &out)
        out.append(msgType)
        out.append(flags)
        appendBE16(streamId, to: &out)
        appendBE32(seqLow32, to: &out)
        return out
    }

    static func decode(_ data: Data) throws -> PeerFrameHeader {
        guard data.count >= PeerWireConstants.encryptedHeaderSize else {
            throw PeerWireError.malformedHeader
        }
        let payloadLen = readBE32(data, offset: 0)
        guard payloadLen <= UInt32(PeerWireConstants.maxEncryptedPayloadBytes) else {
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

struct PeerEncryptedWireFrame: Equatable, Sendable {
    let header: PeerFrameHeader
    let headerBytes: Data
    let ciphertext: Data
    let tag: Data
}

struct PeerEncryptedFrameStreamDecoder {
    private var buffer = Data()

    var bufferedByteCount: Int { buffer.count }

    mutating func append(_ chunk: Data) throws -> [PeerEncryptedWireFrame] {
        if !chunk.isEmpty {
            buffer.append(chunk)
        }
        var frames: [PeerEncryptedWireFrame] = []
        while buffer.count >= PeerWireConstants.encryptedHeaderSize {
            let headerEnd = buffer.index(buffer.startIndex, offsetBy: PeerWireConstants.encryptedHeaderSize)
            let headerSlice = Data(buffer[buffer.startIndex..<headerEnd])
            let header = try PeerFrameHeader.decode(headerSlice)
            let totalLen = PeerWireConstants.encryptedHeaderSize
                + Int(header.payloadLen)
                + PeerWireConstants.gcmTagSize
            guard buffer.count >= totalLen else {
                break
            }
            let cipherEnd = buffer.index(headerEnd, offsetBy: Int(header.payloadLen))
            let tagEnd = buffer.index(cipherEnd, offsetBy: PeerWireConstants.gcmTagSize)
            let ciphertext = Data(buffer[headerEnd..<cipherEnd])
            let tag = Data(buffer[cipherEnd..<tagEnd])
            frames.append(PeerEncryptedWireFrame(
                header: header,
                headerBytes: headerSlice,
                ciphertext: ciphertext,
                tag: tag
            ))
            buffer.removeSubrange(buffer.startIndex..<tagEnd)
        }
        return frames
    }
}

// MARK: - 5. Phase 2 控制信道 JSON 载荷模型（严格匹配 Wire Contract Section 3）

struct PeerHeartbeatPacket: Codable, Equatable, Sendable {
    let tsMs: Int64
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
    let isSmartMonitor: Bool
    let supportsDdcInput: Bool
    let anchoredVcp60: UInt16

    var id: String { displayKey }
}

struct PeerHostTopology: Codable, Equatable, Sendable {
    let hostId: String
    let hostName: String
    let os: String
    let activeDisplayCount: Int
    let displays: [PeerDisplayDescriptor]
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

// MARK: - 6. 物理毫米坐标映射、重叠接缝计算与多机布局版本冲突解决（纯函数，100% 可单测）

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

enum PeerLayoutEngine {
    /// 首次配对默认布局：对端主屏放在本机主屏右侧，并在物理毫米上垂直居中对齐。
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

    /// 冲突仲裁：高 `revision` 胜出；同版本高 `updatedAtMs` 胜出；仍相同则字典序更大的 `updatedByHostId` 胜出。
    static func resolveConflict(local: SharedPeerLayout?, remote: SharedPeerLayout) -> SharedPeerLayout {
        guard let local else { return remote }
        if remote.revision != local.revision {
            return remote.revision > local.revision ? remote : local
        }
        if remote.updatedAtMs != local.updatedAtMs {
            return remote.updatedAtMs > local.updatedAtMs ? remote : local
        }
        return remote.updatedByHostId >= local.updatedByHostId ? remote : local
    }

    static func nextRevision(local: SharedPeerLayout?, remote: SharedPeerLayout? = nil) -> Int64 {
        max(local?.revision ?? 0, remote?.revision ?? 0) + 1
    }

    /// Anchor 屏幕边缘穿越到 Peer 屏幕入口的物理毫米坐标映射（严格遵循 Wire Contract Section 3.2）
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
                // 穿过 anchor 右边 -> 进入 peer 左边内侧 1 pt/px
                xPeer = min(peer.boundsX + 1.0, peer.boundsX + max(peer.boundsW - 1.0, 0.0))
            } else {
                // 穿过 anchor 左边 -> 进入 peer 右边内侧 1 pt/px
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
                // 穿过 anchor 下边 -> 进入 peer 上边内侧 1 pt/px
                yPeer = min(peer.boundsY + 1.0, peer.boundsY + max(peer.boundsH - 1.0, 0.0))
            } else {
                // 穿过 anchor 上边 -> 进入 peer 下边内侧 1 pt/px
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

    static func clamp(_ value: Double, min lower: Double, max upper: Double) -> Double {
        Swift.min(Swift.max(value, lower), upper)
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

    /// 按 Wire Contract Section 3.3 规则匹配本机 DDC 显示器（含在线与已记忆的离线记录）与对端显示器：
    /// - 规则 1：同 7 字符大写 `pnpId` 且双方 `serialNumber != 0` 且相等；
    /// - 规则 2：同非空 7 字符 `pnpId`，且该 `pnpId` 在双方未匹配集合中唯一（或一方 `serialNumber == 0` 且唯一）。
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

        // Rule 2: unique pnpId fallback (when only 1 unmatched monitor of that pnpId exists on each side)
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
            // 若双方都有非零序列号且明确不同，则绝不误配对为同一台物理显示器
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

    /// 收到对端 `DdcRelayRequest` 时，在本机活跃 DDC 显示器中定位唯一目标显示器。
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

// MARK: - 内部大端字节序读写工具

private func appendBE16(_ value: UInt16, to data: inout Data) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

private func appendBE32(_ value: UInt32, to data: inout Data) {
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
