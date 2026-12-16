import CryptoKit
import Darwin
import Foundation

// MARK: - 无上限文件与递归目录流式传输引擎（0x25..0x2A，纯 Core 可回环单测）

final class FileStreamEngine {
    typealias DiskSpaceProvider = (URL) -> UInt64?
    typealias ClockProvider = () -> TimeInterval

    private let transport: SynergyTransport
    private let diskSpaceProvider: DiskSpaceProvider
    private let clockProvider: ClockProvider
    private let stateLock = NSLock()
    private let streamQueue = DispatchQueue(label: "com.midisplay.synergy.file.stream", qos: .utility)
    private let statQueue = DispatchQueue(label: "com.midisplay.synergy.file.stat", qos: .utility)
    private let receiveQueue = DispatchQueue(label: "com.midisplay.synergy.file.receive", qos: .utility)

    /// 源端已授权能力令牌 -> 顶层授权路径（支持同一次复制多次粘贴到不同目录，直至被新复制覆盖）
    private var authorizedTokens: [String: [AuthorizedFileRoot]] = [:]

    /// 跨设备拖拽专用短期一次性能力令牌槽（与常规剪贴板 `authorizedTokens` 彻底隔离，绝不互相覆盖）
    private struct DragAuthorizedSlot {
        let roots: [AuthorizedFileRoot]
        let expiresAt: TimeInterval
        var isConsumed: Bool
    }

    private var dragAuthorizedTokens: [String: DragAuthorizedSlot] = [:]
    private var nextStreamId: UInt16 = 100

    private var activeSend: ActiveSendState?
    private var activeReceive: ActiveReceiveState?

    var onProgressUpdate: ((TransferProgressSnapshot) -> Void)?

    private final class ActiveSendState {
        let transferId: String
        let streamId: UInt16
        let title: String
        let itemCount: Int
        let startedAt: TimeInterval
        var totalFiles: Int
        var totalBytes: UInt64
        var manifestFinal: Bool
        var bytesDone: UInt64 = 0
        var completedFiles: Int = 0
        var isCancelled = false
        var isFinished = false
        var lastProgressEmitTime: TimeInterval = 0
        var estimator = TransferSpeedEstimator()

        init(
            transferId: String,
            streamId: UInt16,
            title: String,
            itemCount: Int,
            totalFiles: Int,
            totalBytes: UInt64,
            manifestFinal: Bool,
            startedAt: TimeInterval
        ) {
            self.transferId = transferId
            self.streamId = streamId
            self.title = title
            self.itemCount = itemCount
            self.totalFiles = totalFiles
            self.totalBytes = totalBytes
            self.manifestFinal = manifestFinal
            self.startedAt = startedAt
        }
    }

    private final class OpenIncomingFile {
        let entryId: UInt32
        let stagedURL: URL
        let expectedSize: UInt64
        let posixMode: UInt32
        let mtimeMs: Int64
        let fileHandle: FileHandle
        var hasher: SHA256
        var bytesWritten: UInt64 = 0

        init(
            entryId: UInt32,
            stagedURL: URL,
            expectedSize: UInt64,
            posixMode: UInt32,
            mtimeMs: Int64,
            fileHandle: FileHandle
        ) {
            self.entryId = entryId
            self.stagedURL = stagedURL
            self.expectedSize = expectedSize
            self.posixMode = posixMode
            self.mtimeMs = mtimeMs
            self.fileHandle = fileHandle
            self.hasher = SHA256()
        }
    }

    private struct StagedRootRecord {
        let rootName: String
        let stagedURL: URL
        var isDirectory: Bool
    }

    private final class ActiveReceiveState {
        let transferId: String
        let streamId: UInt16
        let destinationDir: URL
        let title: String
        let itemCount: Int
        let startedAt: TimeInterval
        var totalFiles: Int
        var totalBytes: UInt64
        var manifestFinal: Bool
        var bytesDone: UInt64 = 0
        var completedFiles: Int = 0
        var isTerminated = false
        var lastProgressEmitTime: TimeInterval = 0
        var estimator = TransferSpeedEstimator()
        var stagedRootsByName: [String: StagedRootRecord] = [:]
        var stagedRootOrder: [String] = []
        var openFiles: [UInt32: OpenIncomingFile] = [:]
        var onTerminal: ((TransferProgressSnapshot) -> Void)?

        init(
            transferId: String,
            streamId: UInt16,
            destinationDir: URL,
            title: String,
            itemCount: Int,
            totalFiles: Int,
            totalBytes: UInt64,
            manifestFinal: Bool,
            startedAt: TimeInterval,
            onTerminal: ((TransferProgressSnapshot) -> Void)? = nil
        ) {
            self.transferId = transferId
            self.streamId = streamId
            self.destinationDir = destinationDir
            self.title = title
            self.itemCount = itemCount
            self.totalFiles = totalFiles
            self.totalBytes = totalBytes
            self.manifestFinal = manifestFinal
            self.startedAt = startedAt
            self.onTerminal = onTerminal
        }
    }

    init(
        transport: SynergyTransport,
        diskSpaceProvider: @escaping DiskSpaceProvider = SynergyPathSanitizer.availableDiskSpaceBytes,
        clockProvider: @escaping ClockProvider = { ProcessInfo.processInfo.systemUptime }
    ) {
        self.transport = transport
        self.diskSpaceProvider = diskSpaceProvider
        self.clockProvider = clockProvider
    }

    // MARK: - 令牌授权管理（源端）

    func authorizeToken(_ token: String, roots: [AuthorizedFileRoot]) {
        stateLock.lock()
        authorizedTokens = [token: roots]
        stateLock.unlock()
    }

    func revokeAllTokens() {
        stateLock.lock()
        authorizedTokens.removeAll()
        stateLock.unlock()
    }

    func authorizeDragToken(
        _ token: String,
        roots: [AuthorizedFileRoot],
        expiresInSeconds: TimeInterval = 30
    ) {
        guard !token.isEmpty, !roots.isEmpty else { return }
        let now = clockProvider()
        let ttl = max(expiresInSeconds, 0)
        stateLock.lock()
        dragAuthorizedTokens = dragAuthorizedTokens.filter { !$0.value.isConsumed && $0.value.expiresAt >= now }
        dragAuthorizedTokens[token] = DragAuthorizedSlot(
            roots: roots,
            expiresAt: now + ttl,
            isConsumed: false
        )
        stateLock.unlock()
    }

    func revokeDragToken(_ token: String) {
        guard !token.isEmpty else { return }
        stateLock.lock()
        dragAuthorizedTokens.removeValue(forKey: token)
        stateLock.unlock()
    }

    var hasActiveTransfer: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        let sending = activeSend != nil && !(activeSend?.isFinished ?? true) && !(activeSend?.isCancelled ?? true)
        let receiving = activeReceive != nil && !(activeReceive?.isTerminated ?? true)
        return sending || receiving
    }

    var activeTransferId: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        if let rx = activeReceive, !rx.isTerminated { return rx.transferId }
        if let tx = activeSend, !tx.isFinished, !tx.isCancelled { return tx.transferId }
        return nil
    }

    // MARK: - 目标端发起拉流（发送 0x25 FilePullRequest）

    @discardableResult
    func startPull(
        index: RemoteFileIndexPayload,
        destinationDir: URL,
        targetOs: String = "macos",
        onTerminal: ((TransferProgressSnapshot) -> Void)? = nil
    ) -> String? {
        guard !index.cleared, !index.token.isEmpty, !index.items.isEmpty else { return nil }
        guard transport.isControlConnected else { return nil }

        let transferId = "tr-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
        let now = clockProvider()

        stateLock.lock()
        if let existing = activeReceive, !existing.isTerminated {
            stateLock.unlock()
            return nil
        }
        nextStreamId = nextStreamId == UInt16.max ? 100 : (nextStreamId + 1)
        let streamId = nextStreamId
        let rx = ActiveReceiveState(
            transferId: transferId,
            streamId: streamId,
            destinationDir: destinationDir.standardizedFileURL,
            title: index.primaryDisplayTitle,
            itemCount: index.itemCount,
            totalFiles: index.hasDirectories ? index.itemCount : index.items.count,
            totalBytes: index.knownBytes,
            manifestFinal: !index.hasDirectories,
            startedAt: now,
            onTerminal: onTerminal
        )
        activeReceive = rx
        stateLock.unlock()

        emitSnapshot(makeReceiveSnapshot(rx, phase: .preparing, speed: 0, eta: nil, finalizedURLs: []))

        let req = FilePullRequestPayload(
            transferId: transferId,
            token: index.token,
            streamId: streamId,
            targetOs: targetOs
        )
        guard transport.sendControlJSON(msgType: .filePullRequest, streamId: 0, value: req) else {
            receiveQueue.async { [weak self] in
                self?.failReceive(transferId: transferId, reason: "control_send_failed", sendCancel: false)
            }
            return nil
        }
        return transferId
    }

    // MARK: - 主动取消与断连清理

    func cancelActiveTransfer(reason: String = "user_cancelled") {
        stateLock.lock()
        let tx = activeSend
        let rx = activeReceive
        var cancelSendPayload: FileTransferControlPayload?
        var cancelSendSnapshot: TransferProgressSnapshot?
        if let tx, !tx.isFinished, !tx.isCancelled {
            tx.isCancelled = true
            tx.isFinished = true
            cancelSendPayload = FileTransferControlPayload(
                transferId: tx.transferId,
                action: "cancel",
                reason: reason,
                bytesDone: tx.bytesDone,
                totalBytes: tx.totalBytes
            )
            cancelSendSnapshot = makeSendSnapshot(tx, phase: .cancelled, speed: 0, eta: nil)
            if activeSend === tx { activeSend = nil }
        }
        stateLock.unlock()

        if let cancelSendPayload, let cancelSendSnapshot {
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: cancelSendPayload
            )
            emitSnapshot(cancelSendSnapshot)
        }

        if let rx, !rx.isTerminated {
            receiveQueue.async { [weak self] in
                self?.cancelReceiveInternal(transferId: rx.transferId, reason: reason, notifyPeer: true)
            }
        }
    }

    func handleTransportDisconnected() {
        stateLock.lock()
        let tx = activeSend
        let rx = activeReceive
        var failedSendSnapshot: TransferProgressSnapshot?
        if let tx, !tx.isFinished, !tx.isCancelled {
            tx.isCancelled = true
            tx.isFinished = true
            failedSendSnapshot = makeSendSnapshot(tx, phase: .failed("连接已断开"), speed: 0, eta: nil)
            if activeSend === tx { activeSend = nil }
        }
        stateLock.unlock()

        if let failedSendSnapshot {
            emitSnapshot(failedSendSnapshot)
        }

        if let rx, !rx.isTerminated {
            receiveQueue.async { [weak self] in
                self?.failReceive(transferId: rx.transferId, reason: "disconnected", sendCancel: false)
            }
        }
    }

    // MARK: - 入站帧分发（0x25..0x2A）

    func handleIncomingControlFrame(msgType: PeerMessageType, payload: Data) {
        switch msgType {
        case .filePullRequest:
            guard let req = try? JSONDecoder().decode(FilePullRequestPayload.self, from: payload) else { return }
            handleIncomingPullRequest(req)
        case .fileTransferControl:
            guard let ctrl = try? JSONDecoder().decode(FileTransferControlPayload.self, from: payload) else { return }
            handleIncomingTransferControl(ctrl)
        default:
            break
        }
    }

    func handleIncomingBulkFrame(msgType: PeerMessageType, streamId: UInt16, payload: Data) {
        switch msgType {
        case .filePullRequest:
            guard let req = try? JSONDecoder().decode(FilePullRequestPayload.self, from: payload) else { return }
            handleIncomingPullRequest(req)
        case .fileStreamManifest:
            guard let manifest = try? JSONDecoder().decode(FileStreamManifestPayload.self, from: payload) else { return }
            receiveQueue.async { [weak self] in
                self?.handleIncomingManifest(manifest, streamId: streamId)
            }
        case .fileTreeEntry:
            guard let entry = try? JSONDecoder().decode(FileTreeEntryPayload.self, from: payload) else { return }
            receiveQueue.async { [weak self] in
                self?.handleIncomingTreeEntry(entry, streamId: streamId)
            }
        case .fileChunkData:
            guard let chunk = FileChunkCodec.decode(payload) else { return }
            receiveQueue.async { [weak self] in
                self?.handleIncomingChunk(streamId: streamId, entryId: chunk.entryId, data: chunk.bytes)
            }
        case .fileStreamEnd:
            guard let end = try? JSONDecoder().decode(FileStreamEndPayload.self, from: payload) else { return }
            receiveQueue.async { [weak self] in
                self?.handleIncomingStreamEnd(end, streamId: streamId)
            }
        default:
            break
        }
    }

    // MARK: - 源端流式发送实现（0ms Manifest + 并发目录统计 + 256KB 分块 + SHA-256）

    private func handleIncomingPullRequest(_ req: FilePullRequestPayload) {
        let pullNow = clockProvider()
        stateLock.lock()
        dragAuthorizedTokens = dragAuthorizedTokens.filter { !$0.value.isConsumed && $0.value.expiresAt >= pullNow }
        var resolvedRoots = authorizedTokens[req.token]
        if resolvedRoots == nil, var dragSlot = dragAuthorizedTokens[req.token] {
            if !dragSlot.isConsumed && pullNow <= dragSlot.expiresAt {
                dragSlot.isConsumed = true
                dragAuthorizedTokens[req.token] = dragSlot
                resolvedRoots = dragSlot.roots
            }
        }
        stateLock.unlock()

        guard let roots = resolvedRoots, !roots.isEmpty else {
            _ = transport.sendBulkJSON(
                msgType: .fileStreamManifest,
                streamId: req.streamId,
                value: FileStreamManifestPayload(
                    transferId: req.transferId,
                    ok: false,
                    error: "invalid_or_expired_token",
                    manifestFinal: true,
                    totalFiles: 0,
                    totalBytes: 0
                )
            )
            return
        }

        let hasDirectories = roots.contains(where: \.isDirectory)
        let knownBytes = roots.reduce(UInt64(0)) { $0 &+ $1.knownSizeBytes }
        let title: String
        if roots.count == 1 {
            title = roots[0].indexName
        } else {
            title = "\(roots[0].indexName) 等 \(roots.count) 个项目"
        }

        let now = clockProvider()
        let tx = ActiveSendState(
            transferId: req.transferId,
            streamId: req.streamId,
            title: title,
            itemCount: roots.count,
            totalFiles: roots.count,
            totalBytes: knownBytes,
            manifestFinal: !hasDirectories,
            startedAt: now
        )

        stateLock.lock()
        if let prev = activeSend, !prev.isFinished {
            prev.isCancelled = true
        }
        activeSend = tx
        stateLock.unlock()

        emitSnapshot(makeSendSnapshot(tx, phase: .active, speed: 0, eta: nil))

        // 0ms 立即发送初始 0x26 Manifest
        let initialManifest = FileStreamManifestPayload(
            transferId: req.transferId,
            ok: true,
            error: "",
            manifestFinal: !hasDirectories,
            totalFiles: roots.count,
            totalBytes: knownBytes
        )
        guard transport.sendBulkJSON(msgType: .fileStreamManifest, streamId: req.streamId, value: initialManifest) else {
            finishSendWithFailure(tx, message: "数据通道未就绪")
            return
        }

        // 若包含目录，并发启动后台快速 stat 统计并在完成后追加 manifestFinal = true 的 0x26
        if hasDirectories {
            statQueue.async { [weak self] in
                guard let self else { return }
                let stats = FileTreeWalker.computeTotals(roots: roots, targetOs: req.targetOs) {
                    self.isSendCancelledOrFinished(tx)
                }
                guard !self.isSendCancelledOrFinished(tx) else { return }
                self.stateLock.lock()
                guard !tx.isCancelled, !tx.isFinished else {
                    self.stateLock.unlock()
                    return
                }
                tx.totalFiles = stats.totalFiles
                tx.totalBytes = stats.totalBytes
                tx.manifestFinal = true
                let snap = self.makeSendSnapshot(
                    tx,
                    phase: .active,
                    speed: tx.estimator.ewmaBytesPerSec,
                    eta: nil
                )
                self.stateLock.unlock()

                let finalManifest = FileStreamManifestPayload(
                    transferId: req.transferId,
                    ok: true,
                    error: "",
                    manifestFinal: true,
                    totalFiles: stats.totalFiles,
                    totalBytes: stats.totalBytes
                )
                _ = self.transport.sendBulkJSON(msgType: .fileStreamManifest, streamId: req.streamId, value: finalManifest)
                self.emitSnapshot(snap)
            }
        }

        // 独立队列顺序流式遍历并发送 0x27 / 0x28 / 0x29
        streamQueue.async { [weak self] in
            self?.runSourceStreaming(tx: tx, roots: roots, targetOs: req.targetOs)
        }
    }

    private func isSendCancelledOrFinished(_ tx: ActiveSendState) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return tx.isCancelled || tx.isFinished
    }

    private func runSourceStreaming(tx: ActiveSendState, roots: [AuthorizedFileRoot], targetOs: String) {
        var nextEntryId: UInt32 = 1
        var streamedFiles = 0
        var streamedBytes: UInt64 = 0
        var streamFailedMessage: String?

        FileTreeWalker.walkEntries(
            roots: roots,
            targetOs: targetOs,
            isCancelled: { [weak self] in self?.isSendCancelledOrFinished(tx) ?? true }
        ) { entry in
            let entryId = nextEntryId
            nextEntryId &+= 1

            let treePayload = FileTreeEntryPayload(
                transferId: tx.transferId,
                entryId: entryId,
                kind: entry.isDirectory ? "dir" : "file",
                relPath: entry.relPath,
                sizeBytes: entry.sizeBytes,
                posixMode: entry.posixMode,
                mtimeMs: entry.mtimeMs
            )
            guard self.transport.sendBulkJSON(msgType: .fileTreeEntry, streamId: tx.streamId, value: treePayload) else {
                streamFailedMessage = "发送文件条目失败"
                return false
            }

            if entry.isDirectory {
                return true
            }

            // 流式读取文件（256KB 分块）并边读边算 SHA-256
            let handle: FileHandle
            do {
                handle = try FileHandle(forReadingFrom: entry.localURL)
            } catch {
                streamFailedMessage = "无法读取源文件：\(entry.localURL.lastPathComponent)"
                return false
            }
            defer { try? handle.close() }

            var hasher = SHA256()
            var fileBytesSent: UInt64 = 0

            while true {
                if self.isSendCancelledOrFinished(tx) {
                    return false
                }
                let chunkData: Data
                do {
                    if let read = try handle.read(upToCount: SynergyWireConstants.chunkSizeBytes), !read.isEmpty {
                        chunkData = read
                    } else {
                        break
                    }
                } catch {
                    streamFailedMessage = "读取源文件失败：\(entry.localURL.lastPathComponent)"
                    return false
                }

                hasher.update(data: chunkData)
                let framePayload = FileChunkCodec.encode(entryId: entryId, data: chunkData)
                guard self.transport.sendBulk(msgType: .fileChunkData, streamId: tx.streamId, payload: framePayload) else {
                    streamFailedMessage = "发送文件数据块失败"
                    return false
                }
                fileBytesSent &+= UInt64(chunkData.count)
                streamedBytes &+= UInt64(chunkData.count)

                let now = self.clockProvider()
                self.stateLock.lock()
                tx.bytesDone = streamedBytes
                let (speed, eta) = tx.estimator.record(
                    bytesDone: tx.bytesDone,
                    totalBytes: tx.totalBytes,
                    manifestFinal: tx.manifestFinal,
                    at: now
                )
                let shouldEmit = (now - tx.lastProgressEmitTime >= SynergyWireConstants.progressReportIntervalSeconds)
                var snapshot: TransferProgressSnapshot?
                if shouldEmit {
                    tx.lastProgressEmitTime = now
                    snapshot = self.makeSendSnapshot(tx, phase: .active, speed: speed, eta: eta)
                }
                self.stateLock.unlock()
                if let snapshot {
                    self.emitSnapshot(snapshot)
                }
            }

            let shaHex = hasher.finalize().peerHexLowercased
            let fileEnd = FileStreamEndPayload(
                transferId: tx.transferId,
                scope: "file",
                entryId: entryId,
                ok: true,
                sha256: shaHex,
                totalBytes: fileBytesSent,
                totalFiles: 1
            )
            guard self.transport.sendBulkJSON(msgType: .fileStreamEnd, streamId: tx.streamId, value: fileEnd) else {
                streamFailedMessage = "发送文件校验尾帧失败"
                return false
            }

            streamedFiles += 1
            self.stateLock.lock()
            tx.completedFiles = streamedFiles
            self.stateLock.unlock()
            return true
        }

        if let streamFailedMessage {
            finishSendWithFailure(tx, message: streamFailedMessage)
            return
        }

        stateLock.lock()
        let wasCancelledOrFinished = tx.isCancelled || tx.isFinished
        if !wasCancelledOrFinished {
            tx.manifestFinal = true
            tx.bytesDone = max(tx.bytesDone, streamedBytes)
            tx.totalBytes = max(tx.totalBytes, streamedBytes)
            tx.completedFiles = streamedFiles
            tx.totalFiles = max(tx.totalFiles, streamedFiles)
        }
        stateLock.unlock()

        if wasCancelledOrFinished {
            return
        }

        let transferEnd = FileStreamEndPayload(
            transferId: tx.transferId,
            scope: "transfer",
            entryId: 0,
            ok: true,
            sha256: "",
            totalBytes: streamedBytes,
            totalFiles: streamedFiles
        )
        guard transport.sendBulkJSON(msgType: .fileStreamEnd, streamId: tx.streamId, value: transferEnd) else {
            finishSendWithFailure(tx, message: "发送传输完成帧失败")
            return
        }

        // 等待接收端落盘校验后回传 complete_ack 再切 .completed，保持进度胶囊常驻显示
        stateLock.lock()
        tx.manifestFinal = true
        tx.bytesDone = max(tx.bytesDone, streamedBytes)
        tx.totalBytes = max(tx.totalBytes, streamedBytes)
        tx.completedFiles = streamedFiles
        tx.totalFiles = max(tx.totalFiles, streamedFiles)
        let activeSnap: TransferProgressSnapshot?
        if !tx.isFinished && !tx.isCancelled && activeSend === tx {
            activeSnap = makeSendSnapshot(tx, phase: .active, speed: tx.estimator.ewmaBytesPerSec, eta: nil)
        } else {
            activeSnap = nil
        }
        stateLock.unlock()

        if let activeSnap {
            emitSnapshot(activeSnap)
            // 15 秒兜底收尾：防止旧端不回 complete_ack 导致发送端悬挂
            streamQueue.asyncAfter(deadline: .now() + 15.0) { [weak self] in
                guard let self else { return }
                self.stateLock.lock()
                guard self.activeSend === tx, !tx.isFinished, !tx.isCancelled else {
                    self.stateLock.unlock()
                    return
                }
                tx.isFinished = true
                let fallbackSnap = self.makeSendSnapshot(tx, phase: .completed, speed: tx.estimator.ewmaBytesPerSec, eta: 0)
                self.activeSend = nil
                self.stateLock.unlock()
                self.emitSnapshot(fallbackSnap)
            }
        }
    }

    private func finishSendWithFailure(_ tx: ActiveSendState, message: String) {
        stateLock.lock()
        guard !tx.isFinished, !tx.isCancelled else {
            stateLock.unlock()
            return
        }
        tx.isFinished = true
        let snap = makeSendSnapshot(tx, phase: .failed(message), speed: 0, eta: nil)
        if activeSend === tx { activeSend = nil }
        stateLock.unlock()

        _ = transport.sendBulkJSON(
            msgType: .fileStreamEnd,
            streamId: tx.streamId,
            value: FileStreamEndPayload(
                transferId: tx.transferId,
                scope: "transfer",
                entryId: 0,
                ok: false,
                sha256: "",
                totalBytes: tx.bytesDone,
                totalFiles: tx.completedFiles
            )
        )
        emitSnapshot(snap)
    }

    // MARK: - 0x2A Control 消息处理（进度同步 / 取消 / 完成确认）

    private func handleIncomingTransferControl(_ ctrl: FileTransferControlPayload) {
        switch ctrl.action {
        case "cancel":
            stateLock.lock()
            let matchingSend = (activeSend?.transferId == ctrl.transferId) ? activeSend : nil
            let matchingRecv = (activeReceive?.transferId == ctrl.transferId) ? activeReceive : nil
            var sendCancelSnap: TransferProgressSnapshot?
            if let tx = matchingSend, !tx.isFinished, !tx.isCancelled {
                tx.isCancelled = true
                tx.isFinished = true
                let phase: TransferPhase = (ctrl.reason == "insufficient_space")
                    ? .failed("对端磁盘空间不足")
                    : (ctrl.reason == "user_cancelled" ? .cancelled : .failed(Self.localizedErrorReason(ctrl.reason)))
                sendCancelSnap = makeSendSnapshot(tx, phase: phase, speed: 0, eta: nil)
                if activeSend === tx { activeSend = nil }
            }
            stateLock.unlock()

            if let sendCancelSnap {
                emitSnapshot(sendCancelSnap)
            }
            if matchingRecv != nil {
                receiveQueue.async { [weak self] in
                    self?.cancelReceiveInternal(transferId: ctrl.transferId, reason: ctrl.reason, notifyPeer: false)
                }
            }

        case "progress":
            let now = clockProvider()
            stateLock.lock()
            guard let tx = activeSend, tx.transferId == ctrl.transferId, !tx.isFinished, !tx.isCancelled else {
                stateLock.unlock()
                return
            }
            if ctrl.bytesDone > tx.bytesDone {
                tx.bytesDone = ctrl.bytesDone
            }
            if ctrl.totalBytes > 0 && tx.totalBytes == 0 {
                tx.totalBytes = ctrl.totalBytes
            }
            let (speed, eta) = tx.estimator.record(
                bytesDone: tx.bytesDone,
                totalBytes: tx.totalBytes,
                manifestFinal: tx.manifestFinal,
                at: now
            )
            let snap = makeSendSnapshot(tx, phase: .active, speed: speed, eta: eta)
            stateLock.unlock()
            emitSnapshot(snap)

        case "complete_ack":
            stateLock.lock()
            guard let tx = activeSend, tx.transferId == ctrl.transferId, !tx.isFinished, !tx.isCancelled else {
                stateLock.unlock()
                return
            }
            tx.isFinished = true
            if ctrl.totalBytes > 0 {
                tx.bytesDone = ctrl.totalBytes
                tx.totalBytes = ctrl.totalBytes
            }
            tx.manifestFinal = true
            let snap = makeSendSnapshot(tx, phase: .completed, speed: tx.estimator.ewmaBytesPerSec, eta: 0)
            if activeSend === tx { activeSend = nil }
            stateLock.unlock()
            emitSnapshot(snap)

        default:
            break
        }
    }

    // MARK: - 目标端流式接收实现（0x26..0x29 + statvfs + .midisplay-part + SHA-256 + 防覆写原子落盘）

    private func handleIncomingManifest(_ manifest: FileStreamManifestPayload, streamId: UInt16) {
        guard let rx = activeReceiveMatching(transferId: manifest.transferId, streamId: streamId) else { return }
        guard manifest.ok else {
            failReceive(transferId: rx.transferId, reason: manifest.error.isEmpty ? "source_rejected" : manifest.error, sendCancel: false)
            return
        }

        // 磁盘可用空间预检（剩余所需字节 + 16MB 安全余量；初始 0ms 时 bytesDone == 0 即 totalBytes + 16MB）
        stateLock.lock()
        let alreadyWritten = rx.bytesDone
        stateLock.unlock()
        if manifest.totalBytes > 0, let available = diskSpaceProvider(rx.destinationDir) {
            let remaining = manifest.totalBytes > alreadyWritten ? (manifest.totalBytes - alreadyWritten) : 0
            let required = remaining &+ SynergyWireConstants.diskSpaceSafetyMarginBytes
            if available < required {
                failReceive(transferId: rx.transferId, reason: "insufficient_space", sendCancel: true)
                return
            }
        }

        stateLock.lock()
        if manifest.manifestFinal {
            rx.totalFiles = manifest.totalFiles
            rx.totalBytes = manifest.totalBytes
            rx.manifestFinal = true
        } else {
            rx.totalFiles = max(manifest.totalFiles, rx.totalFiles)
            rx.totalBytes = max(manifest.totalBytes, rx.totalBytes)
        }
        let now = clockProvider()
        let (speed, eta) = rx.estimator.record(
            bytesDone: rx.bytesDone,
            totalBytes: rx.totalBytes,
            manifestFinal: rx.manifestFinal,
            at: now
        )
        let snap = makeReceiveSnapshot(rx, phase: .active, speed: speed, eta: eta, finalizedURLs: [])
        stateLock.unlock()

        emitSnapshot(snap)
    }

    private func handleIncomingTreeEntry(_ entry: FileTreeEntryPayload, streamId: UInt16) {
        guard let rx = activeReceiveMatching(transferId: entry.transferId, streamId: streamId) else { return }

        guard let segments = SynergyPathSanitizer.validateAndSplitRelativePath(entry.relPath, forWindows: false),
              let rootName = segments.first else {
            failReceive(transferId: rx.transferId, reason: "invalid_path", sendCancel: true)
            return
        }

        let fm = FileManager.default
        do {
            try fm.createDirectory(at: rx.destinationDir, withIntermediateDirectories: true)
        } catch {
            failReceive(transferId: rx.transferId, reason: "create_destination_failed", sendCancel: true)
            return
        }

        let rootIsDir = (segments.count > 1) || (entry.kind == "dir")
        let stagedRoot: StagedRootRecord
        if var existing = rx.stagedRootsByName[rootName] {
            if rootIsDir && !existing.isDirectory {
                existing.isDirectory = true
                rx.stagedRootsByName[rootName] = existing
            }
            stagedRoot = existing
        } else {
            let stagedURL = SynergyPathSanitizer.stagingURL(
                in: rx.destinationDir,
                rootName: rootName,
                transferId: rx.transferId,
                isDirectory: rootIsDir
            )
            let created = StagedRootRecord(rootName: rootName, stagedURL: stagedURL, isDirectory: rootIsDir)
            rx.stagedRootsByName[rootName] = created
            rx.stagedRootOrder.append(rootName)
            stagedRoot = created
        }

        var targetURL = stagedRoot.stagedURL
        if segments.count > 1 {
            for seg in segments.dropFirst() {
                targetURL = targetURL.appendingPathComponent(seg)
            }
        }

        if entry.kind == "dir" {
            do {
                try fm.createDirectory(at: targetURL, withIntermediateDirectories: true)
                if entry.mtimeMs > 0 {
                    let date = Date(timeIntervalSince1970: Double(entry.mtimeMs) / 1000.0)
                    try? fm.setAttributes([.modificationDate: date], ofItemAtPath: targetURL.path)
                }
            } catch {
                failReceive(transferId: rx.transferId, reason: "create_dir_failed", sendCancel: true)
            }
            return
        }

        guard entry.kind == "file" else {
            failReceive(transferId: rx.transferId, reason: "unknown_entry_kind", sendCancel: true)
            return
        }

        do {
            let parentDir = targetURL.deletingLastPathComponent()
            try fm.createDirectory(at: parentDir, withIntermediateDirectories: true)
            if fm.fileExists(atPath: targetURL.path) {
                try fm.removeItem(at: targetURL)
            }
            guard fm.createFile(atPath: targetURL.path, contents: nil) else {
                failReceive(transferId: rx.transferId, reason: "create_file_failed", sendCancel: true)
                return
            }
            let handle = try FileHandle(forWritingTo: targetURL)
            rx.openFiles[entry.entryId] = OpenIncomingFile(
                entryId: entry.entryId,
                stagedURL: targetURL,
                expectedSize: entry.sizeBytes,
                posixMode: entry.posixMode,
                mtimeMs: entry.mtimeMs,
                fileHandle: handle
            )
        } catch {
            failReceive(transferId: rx.transferId, reason: "open_file_failed", sendCancel: true)
        }
    }

    private func handleIncomingChunk(streamId: UInt16, entryId: UInt32, data: Data) {
        guard let rx = activeReceiveMatching(transferId: nil, streamId: streamId) else { return }
        guard let openFile = rx.openFiles[entryId] else {
            failReceive(transferId: rx.transferId, reason: "unexpected_chunk_entry", sendCancel: true)
            return
        }

        do {
            try openFile.fileHandle.write(contentsOf: data)
        } catch {
            failReceive(transferId: rx.transferId, reason: "write_failed", sendCancel: true)
            return
        }

        openFile.hasher.update(data: data)
        openFile.bytesWritten &+= UInt64(data.count)

        let now = clockProvider()
        stateLock.lock()
        rx.bytesDone &+= UInt64(data.count)
        let (speed, eta) = rx.estimator.record(
            bytesDone: rx.bytesDone,
            totalBytes: rx.totalBytes,
            manifestFinal: rx.manifestFinal,
            at: now
        )
        let shouldEmit = (now - rx.lastProgressEmitTime >= SynergyWireConstants.progressReportIntervalSeconds)
        var snapshot: TransferProgressSnapshot?
        var progressCtrl: FileTransferControlPayload?
        if shouldEmit {
            rx.lastProgressEmitTime = now
            snapshot = makeReceiveSnapshot(rx, phase: .active, speed: speed, eta: eta, finalizedURLs: [])
            progressCtrl = FileTransferControlPayload(
                transferId: rx.transferId,
                action: "progress",
                reason: "",
                bytesDone: rx.bytesDone,
                totalBytes: rx.totalBytes
            )
        }
        stateLock.unlock()

        if let progressCtrl {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: progressCtrl)
        }
        if let snapshot {
            emitSnapshot(snapshot)
        }
    }

    private func handleIncomingStreamEnd(_ end: FileStreamEndPayload, streamId: UInt16) {
        guard let rx = activeReceiveMatching(transferId: end.transferId, streamId: streamId) else { return }

        if end.scope == "file" {
            guard let openFile = rx.openFiles.removeValue(forKey: end.entryId) else {
                failReceive(transferId: rx.transferId, reason: "missing_open_file", sendCancel: true)
                return
            }
            try? openFile.fileHandle.close()

            guard end.ok else {
                failReceive(transferId: rx.transferId, reason: "source_file_error", sendCancel: true)
                return
            }

            let actualSha256 = openFile.hasher.finalize().peerHexLowercased
            guard actualSha256 == end.sha256.lowercased() else {
                failReceive(transferId: rx.transferId, reason: "sha256_mismatch", sendCancel: true)
                return
            }

            // 保留可执行位（+x）并恢复 mtime
            if (openFile.posixMode & 0o111) != 0 {
                let desiredMode = mode_t((openFile.posixMode & 0o777) | 0o600)
                _ = Darwin.chmod(openFile.stagedURL.path, desiredMode)
            }
            if openFile.mtimeMs > 0 {
                let date = Date(timeIntervalSince1970: Double(openFile.mtimeMs) / 1000.0)
                try? FileManager.default.setAttributes([.modificationDate: date], ofItemAtPath: openFile.stagedURL.path)
            }

            stateLock.lock()
            rx.completedFiles += 1
            stateLock.unlock()
            return
        }

        if end.scope == "transfer" {
            guard end.ok, rx.openFiles.isEmpty else {
                failReceive(transferId: rx.transferId, reason: "incomplete_transfer", sendCancel: false)
                return
            }

            let fm = FileManager.default
            var finalizedURLs: [URL] = []
            do {
                try fm.createDirectory(at: rx.destinationDir, withIntermediateDirectories: true)
                for rootName in rx.stagedRootOrder {
                    guard let staged = rx.stagedRootsByName[rootName] else { continue }
                    guard fm.fileExists(atPath: staged.stagedURL.path) else { continue }
                    let finalURL = SynergyPathSanitizer.resolveCollisionFreeURL(
                        in: rx.destinationDir,
                        preferredName: staged.rootName,
                        isDirectory: staged.isDirectory,
                        fileManager: fm
                    )
                    try fm.moveItem(at: staged.stagedURL, to: finalURL)
                    finalizedURLs.append(finalURL)
                }
            } catch {
                failReceive(transferId: rx.transferId, reason: "finalize_move_failed", sendCancel: false)
                return
            }

            stateLock.lock()
            rx.isTerminated = true
            rx.manifestFinal = true
            if end.totalFiles > 0 { rx.totalFiles = end.totalFiles }
            if end.totalBytes > 0 {
                rx.totalBytes = end.totalBytes
                rx.bytesDone = end.totalBytes
            }
            let snap = makeReceiveSnapshot(
                rx,
                phase: .completed,
                speed: rx.estimator.ewmaBytesPerSec,
                eta: 0,
                finalizedURLs: finalizedURLs
            )
            let terminalCb = rx.onTerminal
            rx.onTerminal = nil
            if activeReceive === rx { activeReceive = nil }
            stateLock.unlock()

            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: "complete_ack",
                    reason: "",
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            )
            emitSnapshot(snap)
            terminalCb?(snap)
        }
    }

    private func activeReceiveMatching(transferId: String?, streamId: UInt16) -> ActiveReceiveState? {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard let rx = activeReceive, !rx.isTerminated else { return nil }
        if streamId != 0 && rx.streamId != streamId { return nil }
        if let transferId, !transferId.isEmpty, rx.transferId != transferId { return nil }
        return rx
    }

    private func cleanupStaging(for rx: ActiveReceiveState) {
        for (_, openFile) in rx.openFiles {
            try? openFile.fileHandle.close()
        }
        rx.openFiles.removeAll()

        let fm = FileManager.default
        for (_, record) in rx.stagedRootsByName {
            if fm.fileExists(atPath: record.stagedURL.path) {
                try? fm.removeItem(at: record.stagedURL)
            }
        }
        rx.stagedRootsByName.removeAll()
        rx.stagedRootOrder.removeAll()
    }

    private func cancelReceiveInternal(transferId: String, reason: String, notifyPeer: Bool) {
        stateLock.lock()
        guard let rx = activeReceive, rx.transferId == transferId, !rx.isTerminated else {
            stateLock.unlock()
            return
        }
        rx.isTerminated = true
        let terminalCb = rx.onTerminal
        rx.onTerminal = nil
        if activeReceive === rx { activeReceive = nil }
        stateLock.unlock()

        cleanupStaging(for: rx)

        if notifyPeer {
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: "cancel",
                    reason: reason,
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            )
        }

        let snap = makeReceiveSnapshot(rx, phase: .cancelled, speed: 0, eta: nil, finalizedURLs: [])
        emitSnapshot(snap)
        terminalCb?(snap)
    }

    private func failReceive(transferId: String, reason: String, sendCancel: Bool) {
        stateLock.lock()
        guard let rx = activeReceive, rx.transferId == transferId, !rx.isTerminated else {
            stateLock.unlock()
            return
        }
        rx.isTerminated = true
        let terminalCb = rx.onTerminal
        rx.onTerminal = nil
        if activeReceive === rx { activeReceive = nil }
        stateLock.unlock()

        cleanupStaging(for: rx)

        if sendCancel {
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: "cancel",
                    reason: reason,
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            )
        }

        let message = Self.localizedErrorReason(reason)
        let snap = makeReceiveSnapshot(rx, phase: .failed(message), speed: 0, eta: nil, finalizedURLs: [])
        emitSnapshot(snap)
        terminalCb?(snap)
    }

    // MARK: - Snapshot 构造与错误本地化

    private func makeSendSnapshot(
        _ tx: ActiveSendState,
        phase: TransferPhase,
        speed: Double,
        eta: Double?
    ) -> TransferProgressSnapshot {
        TransferProgressSnapshot(
            transferId: tx.transferId,
            direction: .sending,
            title: tx.title,
            itemCount: tx.itemCount,
            completedFiles: tx.completedFiles,
            totalFiles: tx.totalFiles,
            bytesDone: tx.bytesDone,
            totalBytes: tx.totalBytes,
            manifestFinal: tx.manifestFinal,
            speedBytesPerSec: speed,
            etaSeconds: eta,
            phase: phase,
            destinationURL: nil,
            finalizedURLs: [],
            startedAtUptime: tx.startedAt
        )
    }

    private func makeReceiveSnapshot(
        _ rx: ActiveReceiveState,
        phase: TransferPhase,
        speed: Double,
        eta: Double?,
        finalizedURLs: [URL]
    ) -> TransferProgressSnapshot {
        TransferProgressSnapshot(
            transferId: rx.transferId,
            direction: .receiving,
            title: rx.title,
            itemCount: rx.itemCount,
            completedFiles: rx.completedFiles,
            totalFiles: rx.totalFiles,
            bytesDone: rx.bytesDone,
            totalBytes: rx.totalBytes,
            manifestFinal: rx.manifestFinal,
            speedBytesPerSec: speed,
            etaSeconds: eta,
            phase: phase,
            destinationURL: rx.destinationDir,
            finalizedURLs: finalizedURLs,
            startedAtUptime: rx.startedAt
        )
    }

    private func emitSnapshot(_ snapshot: TransferProgressSnapshot) {
        onProgressUpdate?(snapshot)
    }

    static func localizedErrorReason(_ reason: String) -> String {
        switch reason {
        case "insufficient_space":
            return "目标磁盘剩余空间不足（需额外预留 16 MB）"
        case "sha256_mismatch":
            return "文件完整性校验失败（SHA-256 不匹配），已自动清理暂存"
        case "invalid_path":
            return "检测到不安全的相对路径，已拦截传输"
        case "invalid_or_expired_token":
            return "文件索引已过期，请在对端重新复制"
        case "disconnected":
            return "双机连接已断开，已清理未完成暂存"
        case "user_cancelled":
            return "已取消传输"
        default:
            return "文件传输失败（\(reason)）"
        }
    }
}
