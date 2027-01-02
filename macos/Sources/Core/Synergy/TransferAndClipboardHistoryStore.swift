import AVFoundation
import Foundation
import ImageIO
import UniformTypeIdentifiers

// MARK: - 引擎归属的 4 KiB JPEG 缩略图生成器与文件类型分类器（从 GPUI 桥接迁入 Core 引擎层）

/// A thumbnail lives exactly as long as the engine history entries that reference it.
/// No disk cache, pasteboard read or network fetch. A file source must already exist locally.
@MainActor
final class ClipboardPreview {
    enum Source: Sendable {
        case png(Data)
        case file(URL)
    }

    nonisolated static let payloadLimit = 2 * 1024 * 1024
    nonisolated static let maxLargeImageSourceBytes = 16 * 1024 * 1024
    nonisolated static let maxThumbnailRawBytes = 3072
    nonisolated static let maxThumbnailBase64Bytes = 4096

    private(set) var jpeg: String?
    private(set) var kind: String

    var mediaID: ObjectIdentifier? {
        kind == "image" || kind == "video" ? ObjectIdentifier(self) : nil
    }

    private static var preparingLargeImage = false
    private var task: Task<Void, Never>?

    init(_ source: Source, kind: String, notify: @escaping @MainActor @Sendable () -> Void) {
        self.kind = kind
        // A burst of full-resolution copies must not retain ten large buffers.
        let large: Bool
        if case .png(let data) = source, data.count > Self.payloadLimit {
            guard data.count <= Self.maxLargeImageSourceBytes, !Self.preparingLargeImage else { return }
            Self.preparingLargeImage = true
            large = true
        } else {
            large = false
        }
        task = Task.detached(priority: .utility) { [weak self] in
            let result = Task.isCancelled ? nil : await Self.render(source, kind: kind)
            if large { await Self.finishLargeImage() }
            guard let result, !Task.isCancelled else { return }
            await self?.accept(result, notify: notify)
        }
    }

    /// Deterministic initializer for unit tests inspecting thumbnail budgeting and pruning.
    init(preRenderedKind: String, jpegBase64: String?) {
        self.kind = preRenderedKind
        if let jpegBase64, jpegBase64.utf8.count <= Self.maxThumbnailBase64Bytes {
            self.jpeg = jpegBase64
        } else {
            self.jpeg = nil
        }
    }

    private static func finishLargeImage() {
        preparingLargeImage = false
    }

    deinit {
        task?.cancel()
    }

    /// Awaits background thumbnail rendering completion (primarily for deterministic unit tests).
    func awaitRenderCompletion() async {
        await task?.value
    }

    private func accept(_ result: (String, String?), notify: @MainActor () -> Void) {
        kind = result.0
        jpeg = result.1
        notify()
    }

    nonisolated static func fileKind(_ name: String, folder: Bool, count: Int) -> String {
        if count > 1 { return "bundle" }
        if folder { return "folder" }
        guard let type = UTType(filenameExtension: (name as NSString).pathExtension) else { return "file" }
        if type.conforms(to: .image) { return "image" }
        if type.conforms(to: .movie) { return "video" }
        return "file"
    }

    nonisolated static func render(_ source: Source, kind: String) async -> (String, String?)? {
        let image: CGImage?
        switch source {
        case .png(let data):
            image = thumbnail(CGImageSourceCreateWithData(data as CFData, nil))
        case .file(let url):
            guard url.isFileURL, url.host == nil || url.host == "" || url.host == "localhost",
                  let info = try? url.resourceValues(forKeys: [
                      .isRegularFileKey, .isDirectoryKey, .isSymbolicLinkKey, .volumeIsLocalKey,
                      .isUbiquitousItemKey, .ubiquitousItemDownloadingStatusKey,
                  ]), info.volumeIsLocal == true, info.isSymbolicLink != true else { return nil }
            if info.isDirectory == true { return ("folder", nil) }
            guard info.isRegularFile == true, !Task.isCancelled,
                  info.isUbiquitousItem != true || info.ubiquitousItemDownloadingStatus == .current
            else { return nil }
            switch kind {
            case "image":
                image = thumbnail(CGImageSourceCreateWithURL(url as CFURL, nil))
            case "video":
                let asset = AVURLAsset(url: url, options: [
                    AVURLAssetReferenceRestrictionsKey: AVAssetReferenceRestrictions.forbidAll.rawValue
                ])
                let frames = AVAssetImageGenerator(asset: asset)
                frames.maximumSize = CGSize(width: 80, height: 80)
                frames.appliesPreferredTrackTransform = true
                image = try? await frames.image(at: .zero).image
            default:
                return nil
            }
        }
        guard let image, max(image.width, image.height) <= 80, !Task.isCancelled else { return nil }
        // Re-encode pixels alone, without any of the source's EXIF/GPS metadata.
        // Noisy frames can exceed the byte limit even at low JPEG quality.
        for (edge, quality) in [(80, 0.72), (64, 0.56), (40, 0.42)] {
            let bytes = NSMutableData()
            guard let output = CGImageDestinationCreateWithData(
                bytes, UTType.jpeg.identifier as CFString, 1, nil
            ) else { return nil }
            CGImageDestinationAddImage(output, image, [
                kCGImageDestinationImageMaxPixelSize: edge,
                kCGImageDestinationLossyCompressionQuality: quality,
                kCGImageDestinationPreserveGainMap: false,
            ] as CFDictionary)
            if CGImageDestinationFinalize(output), bytes.length <= Self.maxThumbnailRawBytes {
                return (kind, bytes.base64EncodedString())
            }
        }
        return nil
    }

    private nonisolated static func thumbnail(_ source: CGImageSource?) -> CGImage? {
        guard let source else { return nil }
        return CGImageSourceCreateThumbnailAtIndex(source, 0, [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 80,
            kCGImageSourceShouldCacheImmediately: true,
        ] as CFDictionary)
    }
}

// MARK: - 引擎归属的剪贴板历史（10 条）与传输完成归档（20 条）状态存储

struct ClipboardHistoryPeerContext: Equatable, Sendable {
    let isEnabled: Bool
    let localHostId: String
    let localHostName: String
    let pairedPeerHostId: String?
    let pairedPeerHostName: String?
    let pairedPeerOs: String?
    let connectedPeerHostId: String?
    let connectedPeerHostName: String?
    let connectedPeerOs: String?
}

@MainActor
struct ClipboardHistoryItem {
    let sequenceId: UInt64
    let text: String?
    let png: Data?
    let time: Date
    let title: String
    let source: String
    let sourceHostId: String
    let isLocal: Bool
    let kind: String
    /// 1 = macOS / non-Windows, 0 = Windows (matches GPUI host convention)
    let host: Int
    /// Only an incoming file offer has a clock. Never retain its capability token in a history item.
    let clock: UInt64?
    var preview: ClipboardPreview?

    var entryId: String {
        "clip:\(sequenceId)"
    }

    var effectiveKind: String {
        preview?.kind ?? kind
    }

    var thumbnailBase64: String? {
        preview?.jpeg
    }

    var canCopy: Bool {
        text != nil || png != nil
    }
}

struct ClipboardHistoryEntryMetadata: Codable, Equatable, Sendable {
    let id: String
    let kind: String
    let title: String
    let source: String
    let sourceHostId: String
    let isLocal: Bool
    let host: Int
    let timestampMs: Int64
    let canCopy: Bool
    let clock: UInt64?
    let thumbnailBase64: String?

    enum CodingKeys: String, CodingKey {
        case id
        case kind
        case title
        case source
        case sourceHostId = "source_host_id"
        case isLocal = "is_local"
        case host
        case timestampMs = "timestamp_ms"
        case canCopy = "can_copy"
        case clock
        case thumbnailBase64 = "thumbnail_base64"
    }
}

struct TransferHistoryEntryMetadata: Codable, Equatable, Sendable {
    let id: String
    let transferId: String
    let direction: String
    let title: String
    let phase: String
    let errorMessage: String?
    let itemCount: Int
    let completedFiles: Int
    let totalFiles: Int
    let bytesDone: UInt64
    let totalBytes: UInt64
    let percentage: Int
    let isOngoing: Bool
    let isDropFallbackToDefault: Bool
    let startedAtMs: Int64
    let destinationPath: String?
    let finalizedPaths: [String]
    let kind: String
    let thumbnailBase64: String?

    enum CodingKeys: String, CodingKey {
        case id
        case transferId = "transfer_id"
        case direction
        case title
        case phase
        case errorMessage = "error_message"
        case itemCount = "item_count"
        case completedFiles = "completed_files"
        case totalFiles = "total_files"
        case bytesDone = "bytes_done"
        case totalBytes = "total_bytes"
        case percentage
        case isOngoing = "is_ongoing"
        case isDropFallbackToDefault = "is_drop_fallback_to_default"
        case startedAtMs = "started_at_ms"
        case destinationPath = "destination_path"
        case finalizedPaths = "finalized_paths"
        case kind
        case thumbnailBase64 = "thumbnail_base64"
    }
}

/// Engine-owned stateful store for clipboard history (10 items), completed transfer archive
/// (20 items), and bounded 4 KiB JPEG thumbnail metadata. Survives GUI disconnects/restarts
/// and serves both CLI JSON-RPC queries and reconnecting GPUI snapshots.
@MainActor
final class TransferAndClipboardHistoryStore {
    nonisolated static let maxClipboardItems = 10
    nonisolated static let maxFinishedTransfers = 20
    nonisolated static let maxRetainedMediaThumbnails = 10
    nonisolated static let maxSnapshotThumbnailBudgetBytes = 40 * 1024
    nonisolated static let maxTitleScalars = 96
    nonisolated static let maxSourceScalars = 96
    private nonisolated static let maxDismissedIdsRetained = 256

    private(set) var clipboardItems: [ClipboardHistoryItem] = []
    private(set) var finishedTransfers: [TransferProgressSnapshot] = []
    private(set) var transferPreviews: [String: ClipboardPreview] = [:]
    private(set) var ownerHostId: String?
    private(set) var ownerGeneration: UInt64 = 0
    private(set) var historyStartUptime: TimeInterval

    private var nextSequenceId: UInt64 = 1
    private var pastedClocks: [String: UInt64] = [:]
    private var dismissedTransferIds: Set<String> = []

    private let uptimeProvider: () -> TimeInterval
    private let dateProvider: () -> Date

    /// Invoked whenever history items, archived transfers, owner scope, or rendered thumbnails change.
    var onChange: (@MainActor () -> Void)?

    init(
        uptimeProvider: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
        dateProvider: @escaping () -> Date = { Date() }
    ) {
        self.uptimeProvider = uptimeProvider
        self.dateProvider = dateProvider
        self.historyStartUptime = uptimeProvider()
    }

    nonisolated static func sanitizedFileName(_ value: String) -> String {
        let name = value.replacingOccurrences(of: "\\", with: "/").split(separator: "/").last
        return name.map(String.init) ?? "文件"
    }

    /// Synchronizes history ownership to `(isEnabled ? pairedPeerHostId : nil)`.
    /// Clears all retained clips, transfers, previews, and paste-clock links when ownership changes.
    @discardableResult
    func syncOwner(isEnabled: Bool, pairedPeerHostId: String?) -> Bool {
        let nextOwner = isEnabled ? pairedPeerHostId : nil
        guard ownerHostId != nextOwner else { return false }
        clipboardItems.removeAll()
        finishedTransfers.removeAll()
        transferPreviews.removeAll()
        pastedClocks.removeAll()
        dismissedTransferIds.removeAll()
        historyStartUptime = uptimeProvider()
        ownerHostId = nextOwner
        ownerGeneration &+= 1
        onChange?()
        return true
    }

    func resetAll() {
        let hadState = ownerHostId != nil || !clipboardItems.isEmpty || !finishedTransfers.isEmpty
            || !transferPreviews.isEmpty || !pastedClocks.isEmpty
        clipboardItems.removeAll()
        finishedTransfers.removeAll()
        transferPreviews.removeAll()
        pastedClocks.removeAll()
        dismissedTransferIds.removeAll()
        historyStartUptime = uptimeProvider()
        ownerHostId = nil
        ownerGeneration &+= 1
        if hadState {
            onChange?()
        }
    }

    // MARK: - Recording clipboard history (10-item cap)

    @discardableResult
    func recordReceivedText(_ text: String, context: ClipboardHistoryPeerContext) -> ClipboardHistoryItem? {
        remember(kind: "text", title: text, context: context, isLocal: false, text: text)
    }

    @discardableResult
    func recordReceivedImage(_ pngData: Data, context: ClipboardHistoryPeerContext) -> ClipboardHistoryItem? {
        remember(kind: "image", title: "图片", context: context, isLocal: false, png: pngData)
    }

    @discardableResult
    func recordLocalCopy(_ payload: LocalClipboardPayload, context: ClipboardHistoryPeerContext) -> ClipboardHistoryItem? {
        switch payload {
        case .plainText(let text):
            return remember(kind: "text", title: text, context: context, isLocal: true, text: text)
        case .pngImage(let data):
            return remember(kind: "image", title: "图片", context: context, isLocal: true, png: data)
        case .fileURLs(let urls):
            guard let first = urls.first else { return nil }
            let name = Self.sanitizedFileName(first.lastPathComponent)
            let kind = ClipboardPreview.fileKind(name, folder: first.hasDirectoryPath, count: urls.count)
            let title = urls.count > 1 ? "\(name) 等 \(urls.count) 个项目" : name
            return remember(
                kind: kind,
                title: title,
                context: context,
                isLocal: true,
                file: urls.count == 1 ? first : nil
            )
        }
    }

    @discardableResult
    func recordReceivedFileIndex(
        _ index: RemoteFileIndexPayload,
        context: ClipboardHistoryPeerContext
    ) -> ClipboardHistoryItem? {
        guard !index.cleared,
              let first = index.items.first,
              let connectedPeerId = context.connectedPeerHostId,
              index.originHostId == connectedPeerId else {
            return nil
        }
        let kind = ClipboardPreview.fileKind(first.name, folder: first.isDir, count: index.itemCount)
        return remember(
            kind: kind,
            title: Self.sanitizedFileName(index.primaryDisplayTitle),
            context: context,
            isLocal: false,
            clock: index.clock
        )
    }

    @discardableResult
    func remember(
        kind: String,
        title: String,
        context: ClipboardHistoryPeerContext,
        isLocal: Bool = false,
        text: String? = nil,
        png: Data? = nil,
        file: URL? = nil,
        clock: UInt64? = nil
    ) -> ClipboardHistoryItem? {
        guard context.isEnabled,
              let pairedPeerId = context.pairedPeerHostId,
              !pairedPeerId.isEmpty,
              context.connectedPeerHostId == pairedPeerId else {
            return nil
        }
        syncOwner(isEnabled: context.isEnabled, pairedPeerHostId: pairedPeerId)

        let peerName = context.connectedPeerHostName ?? context.pairedPeerHostName ?? pairedPeerId
        let source = isLocal ? context.localHostName : peerName
        let sourceHostId = isLocal ? context.localHostId : pairedPeerId
        let peerOs = (context.connectedPeerOs ?? context.pairedPeerOs ?? "").lowercased()
        let isWindowsPeer = peerOs == "windows"
        let host = (isLocal || !isWindowsPeer) ? 1 : 0

        // Larger copies still have a source and preview. Only retain a payload
        // when it fits the per-item limit for the Copy action.
        let payloadSize = text?.utf8.count ?? png?.count ?? 0
        let reusable = payloadSize <= ClipboardPreview.payloadLimit

        let seq = nextSequenceId
        nextSequenceId &+= 1
        var item = ClipboardHistoryItem(
            sequenceId: seq,
            text: reusable ? text : nil,
            png: reusable ? png : nil,
            time: dateProvider(),
            title: String(title.unicodeScalars.prefix(Self.maxTitleScalars)),
            source: String(source.unicodeScalars.prefix(Self.maxSourceScalars)),
            sourceHostId: sourceHostId,
            isLocal: isLocal,
            kind: kind,
            host: host,
            clock: clock,
            preview: nil
        )

        if let input = png.map(ClipboardPreview.Source.png) ?? file.map(ClipboardPreview.Source.file) {
            item.preview = ClipboardPreview(input, kind: kind) { [weak self] in
                self?.onChange?()
            }
        }

        clipboardItems.insert(item, at: 0)
        if clipboardItems.count > Self.maxClipboardItems {
            clipboardItems = Array(clipboardItems.prefix(Self.maxClipboardItems))
        }
        prunePreviews()
        onChange?()
        return item
    }

    /// Associates a started file pull with an incoming clipboard file offer so its completed
    /// local file thumbnail is shared between the offer row and the archived transfer row.
    func recordFilePaste(transferId: String, offerClock: UInt64) {
        guard clipboardItems.contains(where: { $0.clock == offerClock }) else { return }
        pastedClocks[transferId] = offerClock
    }

    func discardPastedClock(forTransferId transferId: String) {
        pastedClocks.removeValue(forKey: transferId)
    }

    // MARK: - Archiving terminal transfers (20-item cap)

    @discardableResult
    func archiveTransfers(
        _ snapshots: [TransferProgressSnapshot],
        isEnabled: Bool,
        pairedPeerHostId: String?
    ) -> Bool {
        syncOwner(isEnabled: isEnabled, pairedPeerHostId: pairedPeerHostId)
        guard ownerHostId != nil, isEnabled else { return false }

        var changed = false
        for t in snapshots where t.phase.isTerminal && t.startedAtUptime >= historyStartUptime {
            guard !dismissedTransferIds.contains(t.transferId) else { continue }
            guard !finishedTransfers.contains(where: { $0.transferId == t.transferId }) else { continue }
            changed = true
            finishedTransfers.append(t)
            let clock = pastedClocks.removeValue(forKey: t.transferId)
            guard t.phase == .completed,
                  t.direction == .receiving,
                  t.itemCount == 1,
                  t.finalizedURLs.count == 1,
                  let file = t.finalizedURLs.first else {
                continue
            }
            let kind = ClipboardPreview.fileKind(file.lastPathComponent, folder: file.hasDirectoryPath, count: 1)
            let preview = ClipboardPreview(.file(file), kind: kind) { [weak self] in
                self?.onChange?()
            }
            transferPreviews[t.transferId] = preview
            if let clock, let idx = clipboardItems.firstIndex(where: { $0.clock == clock }) {
                clipboardItems[idx].preview = preview
            }
        }

        guard changed else { return false }
        finishedTransfers = Array(
            finishedTransfers
                .sorted { $0.startedAtUptime > $1.startedAtUptime }
                .prefix(Self.maxFinishedTransfers)
        )
        prunePreviews()
        onChange?()
        return true
    }

    /// Test helper to attach a deterministic pre-rendered preview to a clip or transfer and apply pruning.
    func attachPreviewForTesting(_ preview: ClipboardPreview, transferId: String? = nil, clipEntryId: String? = nil) {
        if let transferId {
            transferPreviews[transferId] = preview
        }
        if let clipEntryId, let idx = clipboardItems.firstIndex(where: { $0.entryId == clipEntryId }) {
            clipboardItems[idx].preview = preview
        }
        prunePreviews()
        onChange?()
    }

    private func prunePreviews() {
        // Each entry can own at most one 4 KiB thumbnail. Keep at most ten distinct media thumbnails,
        // sharing a completed download's thumbnail between its clipboard offer and transfer row.
        var kept = Set(clipboardItems.compactMap { $0.preview?.mediaID })
        var current = [String: ClipboardPreview]()
        for t in finishedTransfers {
            guard let preview = transferPreviews[t.transferId] else { continue }
            if let key = preview.mediaID {
                guard kept.count < Self.maxRetainedMediaThumbnails || kept.contains(key) else { continue }
                kept.insert(key)
            }
            current[t.transferId] = preview
        }
        transferPreviews = current
    }

    // MARK: - Mutations & Queries (CLI + GUI)

    func clearClipboardHistory() {
        let hadItems = !clipboardItems.isEmpty || !pastedClocks.isEmpty
        clipboardItems.removeAll()
        pastedClocks.removeAll()
        prunePreviews()
        if hadItems {
            onChange?()
        }
    }

    @discardableResult
    func dismissTransfer(transferId: String) -> Bool {
        let normalized = Self.stripTransferPrefix(transferId)
        if dismissedTransferIds.count >= Self.maxDismissedIdsRetained {
            dismissedTransferIds.removeAll(keepingCapacity: true)
        }
        dismissedTransferIds.insert(normalized)
        let beforeCount = finishedTransfers.count
        finishedTransfers.removeAll { $0.transferId == normalized }
        let removedPreview = transferPreviews.removeValue(forKey: normalized) != nil
        let removedClock = pastedClocks.removeValue(forKey: normalized) != nil
        let changed = (finishedTransfers.count != beforeCount) || removedPreview || removedClock
        if changed {
            prunePreviews()
            onChange?()
        }
        return changed
    }

    func clipboardItem(byEntryId rawId: String) -> ClipboardHistoryItem? {
        let trimmed = rawId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        if let exact = clipboardItems.first(where: { $0.entryId == trimmed }) {
            return exact
        }
        if let num = UInt64(trimmed) {
            return clipboardItems.first(where: { $0.sequenceId == num })
        }
        return nil
    }

    func clipboardItem(forOfferClock clock: UInt64) -> ClipboardHistoryItem? {
        clipboardItems.first { $0.clock == clock }
    }

    func finishedTransfer(byId rawId: String) -> TransferProgressSnapshot? {
        let normalized = Self.stripTransferPrefix(rawId)
        return finishedTransfers.first { $0.transferId == normalized }
    }

    func preview(forTransferId transferId: String) -> ClipboardPreview? {
        transferPreviews[Self.stripTransferPrefix(transferId)]
    }

    /// Returns ongoing transfers started in the current owner scope followed by archived terminal transfers.
    func combinedTransfers(
        liveTransfers: [TransferProgressSnapshot],
        includeFinished: Bool = true
    ) -> [TransferProgressSnapshot] {
        let ongoing = liveTransfers.filter { $0.phase.isOngoing && $0.startedAtUptime >= historyStartUptime }
        guard includeFinished else { return ongoing }
        let ongoingIds = Set(ongoing.map(\.transferId))
        let archived = finishedTransfers.filter { !ongoingIds.contains($0.transferId) }
        return ongoing + archived
    }

    /// Projects clipboard history metadata with bounded total thumbnail budget for CLI / JSON-RPC / GUI.
    func clipboardHistoryMetadata(
        limit: Int? = nil,
        includeThumbnails: Bool = true,
        thumbnailBudgetBytes: Int = maxSnapshotThumbnailBudgetBytes
    ) -> [ClipboardHistoryEntryMetadata] {
        var remainingBudget = max(0, thumbnailBudgetBytes)
        let cap = limit.map { max(0, min($0, Self.maxClipboardItems)) } ?? Self.maxClipboardItems
        return clipboardItems.prefix(cap).map { item in
            let thumb: String?
            if includeThumbnails,
               let jpeg = item.preview?.jpeg,
               jpeg.utf8.count <= ClipboardPreview.maxThumbnailBase64Bytes,
               jpeg.utf8.count <= remainingBudget {
                thumb = jpeg
                remainingBudget -= jpeg.utf8.count
            } else {
                thumb = nil
            }
            return ClipboardHistoryEntryMetadata(
                id: item.entryId,
                kind: item.effectiveKind,
                title: item.title,
                source: item.source,
                sourceHostId: item.sourceHostId,
                isLocal: item.isLocal,
                host: item.host,
                timestampMs: Int64((item.time.timeIntervalSince1970 * 1000.0).rounded()),
                canCopy: item.canCopy,
                clock: item.clock,
                thumbnailBase64: thumb
            )
        }
    }

    /// Projects ongoing + archived transfer metadata with bounded total thumbnail budget.
    func transferHistoryMetadata(
        liveTransfers: [TransferProgressSnapshot],
        includeFinished: Bool = true,
        includeThumbnails: Bool = true,
        thumbnailBudgetBytes: Int = maxSnapshotThumbnailBudgetBytes
    ) -> [TransferHistoryEntryMetadata] {
        var remainingBudget = max(0, thumbnailBudgetBytes)
        let nowUptime = uptimeProvider()
        let nowDate = dateProvider()
        let list = combinedTransfers(liveTransfers: liveTransfers, includeFinished: includeFinished)

        return list.map { t in
            let startedDate = nowDate.addingTimeInterval(t.startedAtUptime - nowUptime)
            let preview = transferPreviews[t.transferId]
            let fallbackKind = ClipboardPreview.fileKind(t.title, folder: t.totalFiles > 1, count: t.itemCount)
            let thumb: String?
            if includeThumbnails,
               let jpeg = preview?.jpeg,
               jpeg.utf8.count <= ClipboardPreview.maxThumbnailBase64Bytes,
               jpeg.utf8.count <= remainingBudget {
                thumb = jpeg
                remainingBudget -= jpeg.utf8.count
            } else {
                thumb = nil
            }
            let phaseString: String
            let errorMessage: String?
            switch t.phase {
            case .preparing:
                phaseString = "preparing"
                errorMessage = nil
            case .active:
                phaseString = "active"
                errorMessage = nil
            case .paused:
                phaseString = "paused"
                errorMessage = nil
            case .completed:
                phaseString = "completed"
                errorMessage = nil
            case .failed(let msg):
                phaseString = "failed"
                errorMessage = msg
            case .cancelled:
                phaseString = "cancelled"
                errorMessage = nil
            }

            return TransferHistoryEntryMetadata(
                id: "xfer:\(t.transferId)",
                transferId: t.transferId,
                direction: t.direction.rawValue,
                title: t.title,
                phase: phaseString,
                errorMessage: errorMessage,
                itemCount: t.itemCount,
                completedFiles: t.completedFiles,
                totalFiles: t.totalFiles,
                bytesDone: t.bytesDone,
                totalBytes: t.totalBytes,
                percentage: t.percentageInt,
                isOngoing: t.phase.isOngoing,
                isDropFallbackToDefault: t.isDropFallbackToDefault,
                startedAtMs: Int64((startedDate.timeIntervalSince1970 * 1000.0).rounded()),
                destinationPath: t.destinationURL?.path,
                finalizedPaths: t.finalizedURLs.map(\.path),
                kind: preview?.kind ?? fallbackKind,
                thumbnailBase64: thumb
            )
        }
    }

    private static func stripTransferPrefix(_ raw: String) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.lowercased().hasPrefix("xfer:") {
            return String(trimmed.dropFirst(5))
        }
        return trimmed
    }
}
