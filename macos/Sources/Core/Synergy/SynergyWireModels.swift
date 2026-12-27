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
    /// Bulk 通道单流无并发时单帧分块（256 KB = 262,144 字节）
    static let chunkSizeBytes: Int = 256 * 1024
    /// 多流并发或存在高优先级排队时抗队头阻塞分块（64 KB = 65,536 字节）
    static let concurrentChunkSizeBytes: Int = 64 * 1024
    /// 小文件快车道（P1）总字节阈值（32 MB）
    static let smallFileFastLaneThresholdBytes: UInt64 = 32 * 1024 * 1024
    /// 任意新传输首段突发快车道（P1）字节额度（2 MB）
    static let initialBurstFastLaneBytes: UInt64 = 2 * 1024 * 1024
    /// 磁盘空间预检安全余量（16 MB）
    static let diskSpaceSafetyMarginBytes: UInt64 = 16 * 1024 * 1024
    /// 双机同步进度上报节流间隔（约 200ms）
    static let progressReportIntervalSeconds: TimeInterval = 0.2
}

/// Decode as Decimal too: JSONDecoder can round a fractional JSON number
/// before returning UInt64. A rounded clock must never win arbitration.
@propertyWrapper
struct ClipboardWireClock: Codable, Equatable, Sendable {
    let wrappedValue: UInt64

    init(wrappedValue: UInt64) { self.wrappedValue = wrappedValue }

    init(from decoder: Decoder) throws {
        let field = try decoder.singleValueContainer()
        let n = try field.decode(UInt64.self)
        guard n <= PeerHostTopology.maxClipboardClock, try field.decode(Decimal.self) == Decimal(n) else {
            throw DecodingError.dataCorruptedError(in: field, debugDescription: "Invalid clipboard clock")
        }
        wrappedValue = n
    }

    func encode(to encoder: Encoder) throws {
        var field = encoder.singleValueContainer()
        try field.encode(wrappedValue)
    }
}

// MARK: - 0x20 ClipboardText (Control)

struct ClipboardTextPayload: Codable, Equatable, Sendable {
    @ClipboardWireClock var clock: UInt64
    let originHostId: String
    let text: String
}

// MARK: - 0x21..0x23 ClipboardBlob (Bulk: image/png 或 >768KB text/plain)

struct ClipboardBlobStartPayload: Codable, Equatable, Sendable {
    @ClipboardWireClock var clock: UInt64
    let originHostId: String
    let mime: String
    let totalBytes: UInt64
    let sha256: String
}

struct ClipboardBlobEndPayload: Codable, Equatable, Sendable {
    @ClipboardWireClock var clock: UInt64
    let ok: Bool
}

// MARK: - 0x24 RemoteFileIndex (Control)

struct RemoteFileIndexItem: Codable, Equatable, Sendable {
    let name: String
    let isDir: Bool
    let sizeBytes: UInt64
}

typealias RemoteFileTopEntry = RemoteFileIndexItem

struct RemoteFileIndexPayload: Codable, Equatable, Sendable {
    @ClipboardWireClock var clock: UInt64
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
    var fileChunkVersion: Int? = nil
}

struct FileStreamManifestPayload: Codable, Equatable, Sendable {
    let transferId: String
    let ok: Bool
    let error: String
    let manifestFinal: Bool
    let totalFiles: Int
    let totalBytes: UInt64
    var fileChunkVersion: Int? = nil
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
    enum Action: String, CaseIterable, Equatable, Sendable {
        case cancel
        case progress
        case completeAck = "complete_ack"
        case pause
        case resume
    }

    static let validActions: Set<String> = Set(Action.allCases.map(\.rawValue))
    static let reasonUserPaused = "user_paused"
    static let reasonUserResumed = "user_resumed"
    static let reasonUserCancelled = "user_cancelled"

    let transferId: String
    let action: String // "cancel" | "progress" | "complete_ack" | "pause" | "resume"
    let reason: String
    let bytesDone: UInt64
    let totalBytes: UInt64

    var parsedAction: Action? {
        Action(rawValue: action)
    }

    init(
        transferId: String,
        action: String,
        reason: String = "",
        bytesDone: UInt64 = 0,
        totalBytes: UInt64 = 0
    ) {
        self.transferId = transferId
        self.action = action
        self.reason = reason
        self.bytesDone = bytesDone
        self.totalBytes = totalBytes
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.transferId = try c.decode(String.self, forKey: .transferId)
        self.action = try c.decode(String.self, forKey: .action)
        self.reason = try c.decodeIfPresent(String.self, forKey: .reason) ?? ""
        self.bytesDone = try c.decodeIfPresent(UInt64.self, forKey: .bytesDone) ?? 0
        self.totalBytes = try c.decodeIfPresent(UInt64.self, forKey: .totalBytes) ?? 0
    }
}

// MARK: - 0x2B..0x2C 跨设备拖拽文件传输模型与 10 类统一图标分类

enum DragFileIconKind: String, Codable, CaseIterable, Equatable, Hashable, Sendable {
    case folder
    case multi
    case image
    case video
    case audio
    case archive
    case pdf
    case doc
    case code
    case generic

    private static let imageExts: Set<String> = [
        "png", "jpg", "jpeg", "gif", "webp", "bmp", "tiff", "tif",
        "heic", "heif", "svg", "ico", "raw", "dng", "psd", "avif",
    ]
    private static let videoExts: Set<String> = [
        "mp4", "mov", "mkv", "avi", "webm", "wmv", "flv", "m4v",
        "mpg", "mpeg", "m2ts", "mts", "3gp",
    ]
    private static let audioExts: Set<String> = [
        "mp3", "wav", "flac", "aac", "ogg", "m4a", "wma", "opus",
        "aiff", "aif", "alac", "mid", "midi",
    ]
    private static let archiveExts: Set<String> = [
        "zip", "tar", "gz", "tgz", "bz2", "xz", "7z", "rar",
        "dmg", "iso", "pkg", "zst", "cab",
    ]
    private static let docExts: Set<String> = [
        "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "rtf",
        "md", "markdown", "csv", "pages", "numbers", "key",
        "odt", "ods", "odp", "epub",
    ]
    private static let codeExts: Set<String> = [
        "swift", "c", "h", "cc", "cpp", "cxx", "hpp", "hxx", "m", "mm",
        "cs", "java", "kt", "kts", "py", "js", "mjs", "cjs", "ts", "tsx", "jsx",
        "go", "rs", "rb", "php", "sh", "zsh", "bash", "ps1", "bat", "cmd",
        "json", "yaml", "yml", "toml", "xml", "html", "htm", "css", "scss", "less",
        "sql", "proto", "gradle", "cmake", "lua", "r", "dart", "vue", "svelte",
    ]

    static func resolve(items: [RemoteFileTopEntry]) -> DragFileIconKind {
        resolveDragFileIconKind(items: items)
    }

    fileprivate static func classifyExtension(_ extLowercased: String) -> DragFileIconKind {
        guard !extLowercased.isEmpty else { return .generic }
        if extLowercased == "pdf" { return .pdf }
        if imageExts.contains(extLowercased) { return .image }
        if videoExts.contains(extLowercased) { return .video }
        if audioExts.contains(extLowercased) { return .audio }
        if archiveExts.contains(extLowercased) { return .archive }
        if docExts.contains(extLowercased) { return .doc }
        if codeExts.contains(extLowercased) { return .code }
        return .generic
    }
}

/// 纯函数：将顶层拖拽条目列表映射为跨端 10 类统一图标类型（与 Windows `ClipboardSync::ResolveDragFileIconKind` 1:1 同构）。
func resolveDragFileIconKind(items: [RemoteFileTopEntry]) -> DragFileIconKind {
    guard !items.isEmpty else { return .generic }
    if items.count > 1 { return .multi }
    let first = items[0]
    if first.isDir { return .folder }

    let name = first.name
    let baseStart: String.Index
    if let slash = name.lastIndex(where: { $0 == "/" || $0 == "\\" }) {
        baseStart = name.index(after: slash)
    } else {
        baseStart = name.startIndex
    }
    let base = name[baseStart...]
    guard let dot = base.lastIndex(of: "."),
          dot > base.startIndex,
          base.index(after: dot) < base.endIndex else {
        return .generic
    }
    let ext = base[base.index(after: dot)...].lowercased()
    return DragFileIconKind.classifyExtension(ext)
}

struct DragSessionSyncPayload: Codable, Equatable, Sendable {
    static let actionEnter = "enter"
    static let actionCancel = "cancel"
    static let actionResumeSource = "resume_source"
    static let actionCommitSourceCancel = "commit_source_cancel"

    let dragId: String
    let kvmSessionId: UInt32
    /// 支持 4 种跨设备拖拽协同动作：
    /// - `"enter"`：拖出源端跨过接缝时发出（正向在 `0x30` 之后；反向由受控端严格在 `0x31` 之前发出）
    /// - `"cancel"`：取消跨设备拖拽（正向由源端发出；反向由主控接收端 Path B 或安全中止发出，受控源端吊销 token 并安全取消）
    /// - `"resume_source"`：反向 Path A 主控接收端拖回受控源端时严格在 `0x30` 之前发出（吊销 token、保留挂起的源端拖拽）
    /// - `"commit_source_cancel"`：反向 Path C 主控接收端落点提交时发出（受控源端安全取消拖拽但保留 30s token 供 `0x25` 拉流）
    let action: String // "enter" | "cancel" | "resume_source" | "commit_source_cancel"
    let originHostId: String
    let token: String
    let iconKind: DragFileIconKind
    let itemCount: Int
    let hasDirectories: Bool
    let knownBytes: UInt64
    let items: [RemoteFileTopEntry]

    static func makeControlAction(
        dragId: String,
        kvmSessionId: UInt32,
        action: String,
        originHostId: String = ""
    ) -> DragSessionSyncPayload {
        DragSessionSyncPayload(
            dragId: dragId,
            kvmSessionId: kvmSessionId,
            action: action,
            originHostId: originHostId,
            token: "",
            iconKind: .generic,
            itemCount: 0,
            hasDirectories: false,
            knownBytes: 0,
            items: []
        )
    }

    init(
        dragId: String,
        kvmSessionId: UInt32,
        action: String,
        originHostId: String,
        token: String,
        iconKind: DragFileIconKind,
        itemCount: Int,
        hasDirectories: Bool,
        knownBytes: UInt64,
        items: [RemoteFileTopEntry]
    ) {
        self.dragId = dragId
        self.kvmSessionId = kvmSessionId
        self.action = action
        self.originHostId = originHostId
        self.token = token
        self.iconKind = iconKind
        self.itemCount = itemCount
        self.hasDirectories = hasDirectories
        self.knownBytes = knownBytes
        self.items = items
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.dragId = try c.decodeIfPresent(String.self, forKey: .dragId) ?? ""
        self.kvmSessionId = try c.decodeIfPresent(UInt32.self, forKey: .kvmSessionId) ?? 0
        self.action = try c.decode(String.self, forKey: .action)
        self.originHostId = try c.decodeIfPresent(String.self, forKey: .originHostId) ?? ""
        self.token = try c.decodeIfPresent(String.self, forKey: .token) ?? ""
        if let rawKind = try c.decodeIfPresent(String.self, forKey: .iconKind) {
            self.iconKind = DragFileIconKind(rawValue: rawKind) ?? .generic
        } else {
            self.iconKind = .generic
        }
        let decodedItems = try c.decodeIfPresent([RemoteFileTopEntry].self, forKey: .items) ?? []
        self.items = decodedItems
        let rawCount = try c.decodeIfPresent(Int.self, forKey: .itemCount) ?? 0
        self.itemCount = (rawCount == 0 && !decodedItems.isEmpty) ? decodedItems.count : rawCount
        self.hasDirectories = try c.decodeIfPresent(Bool.self, forKey: .hasDirectories) ?? false
        self.knownBytes = try c.decodeIfPresent(UInt64.self, forKey: .knownBytes) ?? 0
    }
}

struct DragDropCommitPayload: Codable, Equatable, Sendable {
    let dragId: String
    let kvmSessionId: UInt32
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

// MARK: - Bulk 调度优先级、可撤回帧与传输抽象（隔离底层 PeerConnectionEngine 与内存回环测试）

enum PeerBulkPriority: Int, Comparable, Equatable, Sendable {
    /// 即时控制/元信息：0x21..0x23 剪贴板 Blob、0x26 FileManifest、0x27 FileTreeEntry、0x29 FileStreamEnd
    case p0Control = 0
    /// 小文件快车道（manifestFinal && totalBytes <= 32MB）或任意新传输前 2MB 突发阶段
    case p1FastLane = 1
    /// 大文件常规分片（多路 DRR 公平轮询）
    case p2BulkFair = 2

    static func < (lhs: PeerBulkPriority, rhs: PeerBulkPriority) -> Bool {
        lhs.rawValue < rhs.rawValue
    }

    static func defaultPriority(for msgType: PeerMessageType) -> PeerBulkPriority {
        switch msgType {
        case .clipboardBlobStart, .clipboardBlobChunk, .clipboardBlobEnd,
             .fileStreamManifest, .fileTreeEntry, .fileStreamEnd:
            return .p0Control
        case .fileChunkData:
            return .p2BulkFair
        default:
            return .p0Control
        }
    }
}

struct PeerBulkFrame: Equatable, Sendable {
    let msgType: PeerMessageType
    let rawMsgType: UInt8
    let flags: UInt8
    let streamId: UInt16
    let payload: Data
    let priority: PeerBulkPriority

    init(
        msgType: PeerMessageType,
        flags: UInt8 = 0,
        streamId: UInt16,
        payload: Data,
        priority: PeerBulkPriority
    ) {
        self.msgType = msgType
        self.rawMsgType = msgType.rawValue
        self.flags = flags
        self.streamId = streamId
        self.payload = payload
        self.priority = priority
    }
}

enum PeerBulkEnqueueResult: Equatable, Sendable {
    case enqueued
    case suspended
    case purged
    case disconnected
}

protocol SynergyTransport: AnyObject {
    var isControlConnected: Bool { get }
    var isBulkConnected: Bool { get }

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data, priority: PeerBulkPriority) -> Bool

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        streamId: UInt16,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult

    func purgeBulkStream(streamId: UInt16)

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame]

    func resumeBulkStream(streamId: UInt16)

    var hasPendingHighPriorityBulk: Bool { get }
    var activeBulkFileStreamCount: Int { get }
}

extension SynergyTransport {
    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data, priority: PeerBulkPriority) -> Bool {
        sendBulk(msgType: msgType, streamId: streamId, payload: payload)
    }

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        streamId: UInt16,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult {
        sendBulk(msgType: msgType, streamId: streamId, payload: payload, priority: priority) ? .enqueued : .disconnected
    }

    func purgeBulkStream(streamId: UInt16) {}

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        purgeBulkStream(streamId: streamId)
        return []
    }

    func resumeBulkStream(streamId: UInt16) {}

    var hasPendingHighPriorityBulk: Bool { false }
    var activeBulkFileStreamCount: Int { 0 }

    @discardableResult
    func sendControlJSON<T: Encodable>(msgType: PeerMessageType, streamId: UInt16 = 0, value: T) -> Bool {
        guard let data = try? JSONEncoder().encode(value) else { return false }
        return sendControl(msgType: msgType, streamId: streamId, payload: data)
    }

    @discardableResult
    func sendBulkJSON<T: Encodable>(
        msgType: PeerMessageType,
        streamId: UInt16,
        value: T,
        priority: PeerBulkPriority = .p0Control
    ) -> Bool {
        guard let data = try? JSONEncoder().encode(value) else { return false }
        return sendBulk(msgType: msgType, streamId: streamId, payload: data, priority: priority)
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

    var hasPendingHighPriorityBulk: Bool {
        engine?.hasPendingHighPriorityBulk ?? false
    }

    var activeBulkFileStreamCount: Int {
        engine?.activeBulkFileStreamCount ?? 0
    }

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16 = 0, payload: Data) -> Bool {
        engine?.sendControl(msgType: msgType, streamId: streamId, payload: payload) ?? false
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        engine?.sendBulk(msgType: msgType, streamId: streamId, payload: payload) ?? false
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data, priority: PeerBulkPriority) -> Bool {
        engine?.sendBulk(msgType: msgType, streamId: streamId, payload: payload, priority: priority) ?? false
    }

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        streamId: UInt16,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult {
        engine?.sendBulkScheduled(msgType: msgType, streamId: streamId, payload: payload, priority: priority) ?? .disconnected
    }

    func purgeBulkStream(streamId: UInt16) {
        engine?.purgeBulkStream(streamId: streamId)
    }

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        engine?.suspendBulkStream(streamId: streamId) ?? []
    }

    func resumeBulkStream(streamId: UInt16) {
        engine?.resumeBulkStream(streamId: streamId)
    }
}
