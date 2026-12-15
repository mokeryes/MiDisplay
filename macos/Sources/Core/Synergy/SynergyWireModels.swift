import CryptoKit
import Foundation

extension SHA256.Digest {
    var peerHexLowercased: String {
        Data(self).peerHexLowercased
    }
}

// MARK: - MiDisplay Wave 3 Wire Contract v1 常量与消息载荷（0x20..0x2A）

enum SynergyWireConstants {
    /// 超过 768 KB 的纯文本自动改走 Bulk 通道（0x21..0x23, mime = "text/plain"）
    static let inlineTextMaxBytes: Int = 768 * 1024
    /// Bulk 通道单帧最大分块（256 KB = 262,144 字节）
    static let chunkSizeBytes: Int = 256 * 1024
    /// 磁盘空间预检安全余量（16 MB）
    static let diskSpaceSafetyMarginBytes: UInt64 = 16 * 1024 * 1024
    /// 双机同步进度上报节流间隔（约 200ms）
    static let progressReportIntervalSeconds: TimeInterval = 0.2
}

// MARK: - 0x20 ClipboardText (Control)

struct ClipboardTextPayload: Codable, Equatable, Sendable {
    let clock: UInt64
    let originHostId: String
    let text: String
}

// MARK: - 0x21..0x23 ClipboardBlob (Bulk: image/png 或 >768KB text/plain)

struct ClipboardBlobStartPayload: Codable, Equatable, Sendable {
    let clock: UInt64
    let originHostId: String
    let mime: String
    let totalBytes: UInt64
    let sha256: String
}

struct ClipboardBlobEndPayload: Codable, Equatable, Sendable {
    let clock: UInt64
    let ok: Bool
}

// MARK: - 0x24 RemoteFileIndex (Control)

struct RemoteFileIndexItem: Codable, Equatable, Sendable {
    let name: String
    let isDir: Bool
    let sizeBytes: UInt64
}

struct RemoteFileIndexPayload: Codable, Equatable, Sendable {
    let clock: UInt64
    let originHostId: String
    let cleared: Bool
    let token: String
    let itemCount: Int
    let hasDirectories: Bool
    let knownBytes: UInt64
    let items: [RemoteFileIndexItem]

    static func clearedIndex(clock: UInt64, originHostId: String) -> RemoteFileIndexPayload {
        RemoteFileIndexPayload(
            clock: clock,
            originHostId: originHostId,
            cleared: true,
            token: "",
            itemCount: 0,
            hasDirectories: false,
            knownBytes: 0,
            items: []
        )
    }

    var primaryDisplayTitle: String {
        guard let first = items.first else {
            return "\(itemCount) 个项目"
        }
        if itemCount <= 1 {
            return first.name
        }
        return "\(first.name) 等 \(itemCount) 个项目"
    }
}

// MARK: - 0x25..0x2A Streaming File & Recursive Folder Transfer

struct FilePullRequestPayload: Codable, Equatable, Sendable {
    let transferId: String
    let token: String
    let streamId: UInt16
    let targetOs: String
}

struct FileStreamManifestPayload: Codable, Equatable, Sendable {
    let transferId: String
    let ok: Bool
    let error: String
    let manifestFinal: Bool
    let totalFiles: Int
    let totalBytes: UInt64
}

struct FileTreeEntryPayload: Codable, Equatable, Sendable {
    let transferId: String
    let entryId: UInt32
    let kind: String // "dir" | "file"
    let relPath: String
    let sizeBytes: UInt64
    let posixMode: UInt32
    let mtimeMs: Int64
}

struct FileStreamEndPayload: Codable, Equatable, Sendable {
    let transferId: String
    let scope: String // "file" | "transfer"
    let entryId: UInt32
    let ok: Bool
    let sha256: String
    let totalBytes: UInt64
    let totalFiles: Int
}

struct FileTransferControlPayload: Codable, Equatable, Sendable {
    let transferId: String
    let action: String // "cancel" | "progress" | "complete_ack"
    let reason: String
    let bytesDone: UInt64
    let totalBytes: UInt64
}

// MARK: - 0x28 FileChunkData 二进制帧编解码（[4B uint32_be entryId][bytes]）

enum FileChunkCodec {
    static let headerSize = 4

    static func encode(entryId: UInt32, data: Data) -> Data {
        var out = Data()
        out.reserveCapacity(headerSize + data.count)
        var be = entryId.bigEndian
        withUnsafeBytes(of: &be) { out.append(contentsOf: $0) }
        out.append(data)
        return out
    }

    static func decode(_ payload: Data) -> (entryId: UInt32, bytes: Data)? {
        guard payload.count >= headerSize else { return nil }
        let i0 = payload.startIndex
        let i1 = payload.index(after: i0)
        let i2 = payload.index(after: i1)
        let i3 = payload.index(after: i2)
        let entryId = (UInt32(payload[i0]) << 24)
            | (UInt32(payload[i1]) << 16)
            | (UInt32(payload[i2]) << 8)
            | UInt32(payload[i3])
        let bodyStart = payload.index(i0, offsetBy: headerSize)
        return (entryId: entryId, bytes: Data(payload[bodyStart..<payload.endIndex]))
    }
}

// MARK: - 传输抽象（隔离底层 PeerConnectionEngine 与内存回环测试）

protocol SynergyTransport: AnyObject {
    var isControlConnected: Bool { get }
    var isBulkConnected: Bool { get }

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool
}

extension SynergyTransport {
    @discardableResult
    func sendControlJSON<T: Encodable>(msgType: PeerMessageType, streamId: UInt16 = 0, value: T) -> Bool {
        guard let data = try? JSONEncoder().encode(value) else { return false }
        return sendControl(msgType: msgType, streamId: streamId, payload: data)
    }

    @discardableResult
    func sendBulkJSON<T: Encodable>(msgType: PeerMessageType, streamId: UInt16, value: T) -> Bool {
        guard let data = try? JSONEncoder().encode(value) else { return false }
        return sendBulk(msgType: msgType, streamId: streamId, payload: data)
    }
}

final class PeerConnectionSynergyTransport: SynergyTransport {
    private weak var engine: PeerConnectionEngine?

    init(engine: PeerConnectionEngine) {
        self.engine = engine
    }

    var isControlConnected: Bool {
        engine?.isControlConnected ?? false
    }

    var isBulkConnected: Bool {
        engine?.isBulkConnected ?? false
    }

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16 = 0, payload: Data) -> Bool {
        engine?.sendControl(msgType: msgType, streamId: streamId, payload: payload) ?? false
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        engine?.sendBulk(msgType: msgType, streamId: streamId, payload: payload) ?? false
    }
}
