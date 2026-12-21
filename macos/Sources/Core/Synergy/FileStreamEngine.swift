import CryptoKit
import Darwin
import Foundation
import MiDisplayCoreFFI

// Owned by the session under stateLock. A paused transfer retains its stage.
struct RustTransferState {
    enum Event: UInt8 {
        case complete = 2, fail, cancel, pause, openReceiver, end, resume, manifest, ack
    }
    private var value: UInt8
    init(receiving: Bool) { value = md_transfer_step(0, receiving ? 6 : 1) }
    var paused: Bool { value == 5 || value == 8 || value == 9 }
    var terminal: Bool { (2...4).contains(value) }
    var cancelled: Bool { value == 4 }
    var preparing: Bool { value == 6 || value == 8 }

    @discardableResult mutating func apply(_ event: Event) -> Bool {
        let next = md_transfer_step(value, event.rawValue)
        guard next != 0 else { return false }
        value = next
        return true
    }
}

enum RustFileChunk {
    static func transform(_ frame: Data, decode: Bool) -> Data? {
        guard frame.count <= 262144 + 41 else { return nil }
        var result = Data(count: decode ? 262144 + 4 : frame.count + 37)
        let n = frame.withUnsafeBytes { src in result.withUnsafeMutableBytes { dst in
            md_file_chunk_v3(src.bindMemory(to: UInt8.self).baseAddress, src.count,
                             dst.bindMemory(to: UInt8.self).baseAddress, dst.count, decode ? 1 : 0)
        }}
        guard n > 0 else { return nil }
        result.count = n
        return result
    }

    static func logicalBytes(_ frame: Data, v3: Bool) -> UInt64 {
        if v3 && frame.count >= 8 {
            return frame.dropFirst(4).prefix(4).reduce(UInt64(0)) { ($0 << 8) | UInt64($1) }
        }
        return UInt64(max(0, frame.count - FileChunkCodec.headerSize))
    }
}

// MARK: - 多流并行文件与递归目录流式传输引擎（0x25..0x2A，支持双向暂停/继续、多 Token TTL、M1-M3 闭环）

final class FileStreamEngine {
    typealias DiskSpaceProvider = (URL) -> UInt64?
    typealias ClockProvider = () -> TimeInterval

    static let maxActiveSendSlots: Int = 4
    static let maxActiveReceiveSlots: Int = 4
    static let maxTotalOngoingSessions: Int = 8
    static let maxAuthorizedTokens: Int = 16
    static let defaultAuthorizedTokenTTLSeconds: TimeInterval = 600.0
    static let defaultDragTokenTTLSeconds: TimeInterval = 30.0
    static let defaultPreparingTimeoutSeconds: TimeInterval = 8.0
    static let defaultActiveStallTimeoutSeconds: TimeInterval = 20.0
    static let defaultWatchdogIntervalSeconds: TimeInterval = 1.0
    static let receiveWriteQueueBackpressureLimit: Int = 16
    static let throughputLogIntervalSeconds: TimeInterval = 5.0

    /// 跨多路并发落盘共享的重命名原子锁，杜绝同名文件并发覆盖
    private static let destinationRenameLock = NSLock()

    private let transport: SynergyTransport
    private let diskSpaceProvider: DiskSpaceProvider
    private let clockProvider: ClockProvider
    private let smallFileFastLaneThresholdBytes: UInt64
    private let initialBurstFastLaneBytes: UInt64
    private let preparingTimeoutSeconds: TimeInterval
    private let activeStallTimeoutSeconds: TimeInterval
    private let watchdogIntervalSeconds: TimeInterval

    private let stateLock = NSLock()
    private let sendWorkerQueue = DispatchQueue(
        label: "com.midisplay.synergy.file.send.workers",
        qos: .utility,
        attributes: .concurrent
    )
    private let statQueue = DispatchQueue(
        label: "com.midisplay.synergy.file.stat",
        qos: .utility,
        attributes: .concurrent
    )
    private let watchdogQueue = DispatchQueue(
        label: "com.midisplay.synergy.file.watchdog",
        qos: .utility
    )
    private var watchdogTimer: DispatchSourceTimer?

    /// 多 Token TTL + LRU 授权表（容量 16、TTL 600s；复制纯文本/图片不再清空近期文件拉取 Token）
    private struct AuthorizedTokenSlot {
        let token: String
        let roots: [AuthorizedFileRoot]
        let createdAt: TimeInterval
        var lastUsedAt: TimeInterval
        let expiresAt: TimeInterval
    }

    /// 跨设备拖拽专用短期一次性能力令牌槽（与常规剪贴板 `authorizedTokens` 彻底隔离）
    private struct DragAuthorizedSlot {
        let roots: [AuthorizedFileRoot]
        let createdAt: TimeInterval
        let expiresAt: TimeInterval
        var isConsumed: Bool
    }

    private var authorizedTokens: [String: AuthorizedTokenSlot] = [:]
    private var dragAuthorizedTokens: [String: DragAuthorizedSlot] = [:]
    private var nextStreamId: UInt16 = 100

    /// 多槽并发会话表（按 `transferId` 索引）+ `streamId` 快速路由表
    private var sendSessions: [String: SendSession] = [:]
    private var receiveSessions: [String: ReceiveSession] = [:]
    private var streamIdToSendId: [UInt16: String] = [:]
    private var streamIdToReceiveId: [UInt16: String] = [:]
    /// 每个 `transferId` 严格单调递增快照序列号（M1 乱序防护）
    private var snapshotSequences: [String: UInt64] = [:]

    var onProgressUpdate: ((TransferProgressSnapshot) -> Void)?
    /// 可选脱敏 `[XFER]` 日志接收器（默认 `nil` 直接写入 `AppLogger.shared` `.peer` 分类）。
    var onXferLog: ((AppLogLevel, String) -> Void)?

    // MARK: - 内部会话状态模型

    // Capture negotiation per transfer, so changing the rollout switch never
    // changes the framing of an in-flight or paused stream.
    var supportsRustChunks: () -> Bool = { false }
    var onChunkProtocol: ((Bool) -> Void)?

    private final class SendSession {
        var rustChunks = false
        let transferId: String
        let streamId: UInt16
        let title: String
        let itemCount: Int
        let isDragDrop: Bool
        let startedAt: TimeInterval
        var totalFiles: Int
        var totalBytes: UInt64
        var manifestFinal: Bool
        var bytesDone: UInt64 = 0
        var enqueuedChunkBytes: UInt64 = 0
        var purgedChunkBytes: UInt64 = 0
        var completedFiles: Int = 0
        var lifecycle = RustTransferState(receiving: false)
        var isPaused: Bool { lifecycle.paused }
        var isCancelled: Bool { lifecycle.cancelled }
        var isFinished: Bool { lifecycle.terminal }
        var ackBytes: UInt64?
        var pendingSuspendCount = 0
        var lastProgressEmitTime: TimeInterval = 0
        var lastThroughputLogTime: TimeInterval
        var lastActivityAt: TimeInterval
        var transferEndSentAt: TimeInterval?
        var sentDirs: Int = 0
        var extensionCounts: [String: Int] = [:]
        var estimator = TransferSpeedEstimator()

        /// 暂停/继续阻塞同步原语与撤回帧保序重放队列
        let pauseCondition = NSCondition()
        var purgedFrames: [PeerBulkFrame] = []
        var needsTransportResume = false

        init(
            transferId: String,
            streamId: UInt16,
            title: String,
            itemCount: Int,
            isDragDrop: Bool,
            totalFiles: Int,
            totalBytes: UInt64,
            manifestFinal: Bool,
            startedAt: TimeInterval
        ) {
            self.transferId = transferId
            self.streamId = streamId
            self.title = title
            self.itemCount = itemCount
            self.isDragDrop = isDragDrop
            self.totalFiles = totalFiles
            self.totalBytes = totalBytes
            self.manifestFinal = manifestFinal
            self.startedAt = startedAt
            self.lastThroughputLogTime = startedAt
            self.lastActivityAt = startedAt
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

    private final class ReceiveSession {
        var offeredRustChunks = false
        var rustChunks: Bool?
        let transferId: String
        let streamId: UInt16
        let destinationDir: URL
        let title: String
        let itemCount: Int
        let isDragDrop: Bool
        let startedAt: TimeInterval
        let writeQueue: DispatchQueue
        let writeBackpressure: DispatchSemaphore

        var preparingAnchorAt: TimeInterval
        var lastActivityAt: TimeInterval
        var receivedManifest: Bool { !lifecycle.preparing }
        var totalFiles: Int
        var totalBytes: UInt64
        var manifestFinal: Bool
        var bytesDone: UInt64 = 0
        var enqueuedChunkBytes: UInt64 = 0
        var purgedChunkBytes: UInt64 = 0
        var completedFiles: Int = 0
        var lifecycle = RustTransferState(receiving: true)
        var isPaused: Bool { lifecycle.paused }
        var isTerminated: Bool { lifecycle.terminal }
        var lastProgressEmitTime: TimeInterval = 0
        var lastThroughputLogTime: TimeInterval
        var estimator = TransferSpeedEstimator()
        var stagedRootsByName: [String: StagedRootRecord] = [:]
        var stagedRootOrder: [String] = []
        var incomingDirMappedRel: [String: [String]] = [:]
        var allocatedFoldedRelPaths: Set<String> = []
        var collisionRenameCount: Int = 0
        var receivedDirs: Int = 0
        var extensionCounts: [String: Int] = [:]
        var openFiles: [UInt32: OpenIncomingFile] = [:]
        var onTerminal: ((TransferProgressSnapshot) -> Void)?

        init(
            transferId: String,
            streamId: UInt16,
            destinationDir: URL,
            title: String,
            itemCount: Int,
            isDragDrop: Bool,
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
            self.isDragDrop = isDragDrop
            self.totalFiles = totalFiles
            self.totalBytes = totalBytes
            self.manifestFinal = manifestFinal
            self.startedAt = startedAt
            self.lastThroughputLogTime = startedAt
            self.preparingAnchorAt = startedAt
            self.lastActivityAt = startedAt
            self.onTerminal = onTerminal
            self.writeQueue = DispatchQueue(
                label: "com.midisplay.synergy.file.rx.\(streamId).\(transferId)",
                qos: .utility
            )
            self.writeBackpressure = DispatchSemaphore(value: FileStreamEngine.receiveWriteQueueBackpressureLimit)
        }
    }

    private enum SendFrameOutcome {
        case sent
        case cancelled
        case failed(String)
    }

    // MARK: - 初始化与看门狗生命周期

    init(
        transport: SynergyTransport,
        diskSpaceProvider: @escaping DiskSpaceProvider = SynergyPathSanitizer.availableDiskSpaceBytes,
        clockProvider: @escaping ClockProvider = { ProcessInfo.processInfo.systemUptime },
        smallFileFastLaneThresholdBytes: UInt64 = SynergyWireConstants.smallFileFastLaneThresholdBytes,
        initialBurstFastLaneBytes: UInt64 = SynergyWireConstants.initialBurstFastLaneBytes,
        preparingTimeoutSeconds: TimeInterval = FileStreamEngine.defaultPreparingTimeoutSeconds,
        activeStallTimeoutSeconds: TimeInterval = FileStreamEngine.defaultActiveStallTimeoutSeconds,
        watchdogIntervalSeconds: TimeInterval = FileStreamEngine.defaultWatchdogIntervalSeconds
    ) {
        self.transport = transport
        self.diskSpaceProvider = diskSpaceProvider
        self.clockProvider = clockProvider
        self.smallFileFastLaneThresholdBytes = smallFileFastLaneThresholdBytes
        self.initialBurstFastLaneBytes = initialBurstFastLaneBytes
        self.preparingTimeoutSeconds = preparingTimeoutSeconds
        self.activeStallTimeoutSeconds = activeStallTimeoutSeconds
        self.watchdogIntervalSeconds = watchdogIntervalSeconds
        startWatchdogTimerIfNeeded()
    }

    deinit {
        stopWatchdogTimer()
        // 确保析构时唤醒任何阻塞在 pauseCondition 的工作线程
        stateLock.lock()
        let sends = Array(sendSessions.values)
        for tx in sends { tx.lifecycle.apply(.cancel) }
        sendSessions.removeAll()
        receiveSessions.removeAll()
        streamIdToSendId.removeAll()
        streamIdToReceiveId.removeAll()
        stateLock.unlock()
        for tx in sends {
            tx.pauseCondition.lock()
            tx.pauseCondition.broadcast()
            tx.pauseCondition.unlock()
        }
    }

    private func startWatchdogTimerIfNeeded() {
        guard watchdogIntervalSeconds > 0 else { return }
        let intervalMs = max(50, Int((watchdogIntervalSeconds * 1000.0).rounded()))
        watchdogQueue.sync {
            watchdogTimer?.cancel()
            let timer = DispatchSource.makeTimerSource(queue: watchdogQueue)
            timer.schedule(
                deadline: .now() + .milliseconds(intervalMs),
                repeating: .milliseconds(intervalMs),
                leeway: .milliseconds(50)
            )
            timer.setEventHandler { [weak self] in
                self?.runWatchdogTick()
            }
            timer.resume()
            watchdogTimer = timer
        }
    }

    private func stopWatchdogTimer() {
        watchdogQueue.sync {
            watchdogTimer?.cancel()
            watchdogTimer = nil
        }
    }

    /// 独立看门狗巡检（M3）：`Preparing > 8s` 判 `manifest_timeout`，`Active > 20s` 无进展判 `stall_timeout`；`.paused` 态完全豁免。
    func runWatchdogTick() {
        let now = clockProvider()
        var timedOutReceives: [(transferId: String, reason: String)] = []
        var timedOutSends: [SendSession] = []

        stateLock.lock()
        for rx in receiveSessions.values {
            guard !rx.isTerminated else { continue }
            if rx.isPaused {
                // 暂停态豁免超时看门狗
                continue
            }
            if !rx.receivedManifest {
                if now - rx.preparingAnchorAt >= preparingTimeoutSeconds {
                    timedOutReceives.append((rx.transferId, "manifest_timeout"))
                }
            } else {
                if now - rx.lastActivityAt >= activeStallTimeoutSeconds {
                    timedOutReceives.append((rx.transferId, "stall_timeout"))
                }
            }
        }

        for tx in Array(sendSessions.values) {
            guard !tx.isCancelled, !tx.isFinished else { continue }
            if tx.isPaused {
                // 暂停态豁免超时看门狗
                continue
            }
            let expired = tx.transferEndSentAt.map { now - $0 >= 15 } ??
                (now - tx.lastActivityAt >= activeStallTimeoutSeconds)
            if expired && tx.lifecycle.apply(.fail) {
                removeSendSessionLocked(tx)
                timedOutSends.append(tx)
            }
        }
        stateLock.unlock()

        for tx in timedOutSends {
            let reason = tx.transferEndSentAt == nil ? "stall_timeout" : "ack_timeout"
            transport.purgeBulkStream(streamId: tx.streamId)
            tx.pauseCondition.lock()
            tx.pauseCondition.broadcast()
            tx.pauseCondition.unlock()
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: tx.transferId,
                    action: "cancel",
                    reason: reason,
                    bytesDone: tx.bytesDone,
                    totalBytes: tx.totalBytes
                )
            )
            stateLock.lock()
            let done = tx.bytesDone
            let total = tx.totalBytes
            let snap = makeSendSnapshotLocked(
                tx,
                phase: .failed(reason == "ack_timeout" ? "等待接收端确认超时" : Self.localizedErrorReason(reason)),
                speed: 0,
                eta: nil
            )
            stateLock.unlock()
            logXfer(.warning, "[XFER #\(tx.transferId)] fail dir=tx reason=\(reason) done=\(done)/\(total) elapsed_ms=\(Self.elapsedMs(since: tx.startedAt, now: now))")
            emitSnapshot(snap)
        }

        for item in timedOutReceives {
            terminateReceiveSynchronously(
                transferId: item.transferId,
                phase: .failed(Self.localizedErrorReason(item.reason)),
                notifyPeerReason: item.reason,
                alreadyOnWriteQueue: false,
                logReasonCode: item.reason
            )
        }
    }

    // MARK: - 多 Token TTL 授权管理（源端：16 槽 / 10 分钟 + 独立拖拽 Token 槽）

    func authorizeToken(
        _ token: String,
        roots: [AuthorizedFileRoot],
        expiresInSeconds: TimeInterval = FileStreamEngine.defaultAuthorizedTokenTTLSeconds
    ) {
        guard !token.isEmpty, !roots.isEmpty else { return }
        let now = clockProvider()
        let ttl = max(expiresInSeconds, 0)
        stateLock.lock()
        pruneAuthorizedTokensLocked(now: now)
        authorizedTokens[token] = AuthorizedTokenSlot(
            token: token,
            roots: roots,
            createdAt: now,
            lastUsedAt: now,
            expiresAt: now + ttl
        )
        while authorizedTokens.count > Self.maxAuthorizedTokens {
            if let oldestKey = authorizedTokens.min(by: { $0.value.lastUsedAt < $1.value.lastUsedAt })?.key {
                authorizedTokens.removeValue(forKey: oldestKey)
            } else {
                break
            }
        }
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
        expiresInSeconds: TimeInterval = FileStreamEngine.defaultDragTokenTTLSeconds
    ) {
        guard !token.isEmpty, !roots.isEmpty else { return }
        let now = clockProvider()
        let ttl = max(expiresInSeconds, 0)
        stateLock.lock()
        pruneDragTokensLocked(now: now)
        dragAuthorizedTokens[token] = DragAuthorizedSlot(
            roots: roots,
            createdAt: now,
            expiresAt: now + ttl,
            isConsumed: false
        )
        while dragAuthorizedTokens.count > Self.maxAuthorizedTokens {
            if let oldestKey = dragAuthorizedTokens.min(by: { $0.value.createdAt < $1.value.createdAt })?.key {
                dragAuthorizedTokens.removeValue(forKey: oldestKey)
            } else {
                break
            }
        }
        stateLock.unlock()
    }

    func revokeDragToken(_ token: String) {
        guard !token.isEmpty else { return }
        stateLock.lock()
        dragAuthorizedTokens.removeValue(forKey: token)
        stateLock.unlock()
    }

    private func pruneAuthorizedTokensLocked(now: TimeInterval) {
        authorizedTokens = authorizedTokens.filter { $0.value.expiresAt >= now }
    }

    private func pruneDragTokensLocked(now: TimeInterval) {
        dragAuthorizedTokens = dragAuthorizedTokens.filter { !$0.value.isConsumed && $0.value.expiresAt >= now }
    }

    // MARK: - 并发状态观测（兼容旧单槽属性 + 新增多槽查询 API）

    var hasActiveTransfer: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return !sendSessions.isEmpty || !receiveSessions.isEmpty
    }

    var activeTransferId: String? {
        stateLock.lock()
        defer { stateLock.unlock() }
        if let rx = receiveSessions.values.sorted(by: { $0.startedAt < $1.startedAt }).first(where: { !$0.isTerminated }) {
            return rx.transferId
        }
        if let tx = sendSessions.values.sorted(by: { $0.startedAt < $1.startedAt }).first(where: { !$0.isFinished && !$0.isCancelled }) {
            return tx.transferId
        }
        return nil
    }

    var activeRunningSendCount: Int {
        stateLock.lock()
        defer { stateLock.unlock() }
        return activeRunningSendCountLocked()
    }

    var activeRunningReceiveCount: Int {
        stateLock.lock()
        defer { stateLock.unlock() }
        return activeRunningReceiveCountLocked()
    }

    var totalOngoingTransferCount: Int {
        stateLock.lock()
        defer { stateLock.unlock() }
        return sendSessions.count + receiveSessions.count
    }

    func activeSnapshots() -> [TransferProgressSnapshot] {
        stateLock.lock()
        defer { stateLock.unlock() }
        var result: [TransferProgressSnapshot] = []
        result.reserveCapacity(sendSessions.count + receiveSessions.count)

        for rx in receiveSessions.values where !rx.isTerminated {
            let phase: TransferPhase
            if rx.isPaused {
                phase = .paused
            } else if !rx.receivedManifest {
                phase = .preparing
            } else {
                phase = .active
            }
            let speed = rx.isPaused ? 0 : rx.estimator.ewmaBytesPerSec
            let eta: Double?
            if rx.isPaused || !rx.manifestFinal || speed <= 1.0 || rx.totalBytes <= rx.bytesDone {
                eta = nil
            } else {
                eta = Double(rx.totalBytes - rx.bytesDone) / speed
            }
            result.append(makeReceiveSnapshotPeekLocked(rx, phase: phase, speed: speed, eta: eta, finalizedURLs: []))
        }

        for tx in sendSessions.values where !tx.isCancelled && !tx.isFinished {
            let phase: TransferPhase = tx.isPaused ? .paused : .active
            let speed = tx.isPaused ? 0 : tx.estimator.ewmaBytesPerSec
            let eta: Double?
            if tx.isPaused || !tx.manifestFinal || speed <= 1.0 || tx.totalBytes <= tx.bytesDone {
                eta = nil
            } else {
                eta = Double(tx.totalBytes - tx.bytesDone) / speed
            }
            result.append(makeSendSnapshotPeekLocked(tx, phase: phase, speed: speed, eta: eta))
        }

        return result.sorted {
            if $0.startedAtUptime != $1.startedAtUptime {
                return $0.startedAtUptime < $1.startedAtUptime
            }
            return $0.transferId < $1.transferId
        }
    }

    private func activeRunningSendCountLocked() -> Int {
        sendSessions.values.reduce(0) { acc, tx in
            acc + ((!tx.isCancelled && !tx.isFinished && !tx.isPaused) ? 1 : 0)
        }
    }

    private func activeRunningReceiveCountLocked() -> Int {
        receiveSessions.values.reduce(0) { acc, rx in
            acc + ((!rx.isTerminated && !rx.isPaused) ? 1 : 0)
        }
    }

    private func allocateStreamIdLocked() -> UInt16 {
        for _ in 0..<65_000 {
            nextStreamId = (nextStreamId == UInt16.max) ? 100 : (nextStreamId + 1)
            if streamIdToReceiveId[nextStreamId] == nil && streamIdToSendId[nextStreamId] == nil {
                return nextStreamId
            }
        }
        nextStreamId = (nextStreamId == UInt16.max) ? 100 : (nextStreamId + 1)
        return nextStreamId
    }

    private func removeSendSessionLocked(_ tx: SendSession) {
        if sendSessions[tx.transferId] === tx {
            sendSessions.removeValue(forKey: tx.transferId)
        }
        if streamIdToSendId[tx.streamId] == tx.transferId {
            streamIdToSendId.removeValue(forKey: tx.streamId)
        }
    }

    private func removeReceiveSessionLocked(_ rx: ReceiveSession) {
        if receiveSessions[rx.transferId] === rx {
            receiveSessions.removeValue(forKey: rx.transferId)
        }
        if streamIdToReceiveId[rx.streamId] == rx.transferId {
            streamIdToReceiveId.removeValue(forKey: rx.streamId)
        }
    }

    // MARK: - 目标端发起拉流（发送 0x25 FilePullRequest，支持多路并行）

    @discardableResult
    func startPull(
        index: RemoteFileIndexPayload,
        destinationDir: URL,
        targetOs: String = "macos",
        isDragDrop: Bool = false,
        onTerminal: ((TransferProgressSnapshot) -> Void)? = nil
    ) -> String? {
        guard !index.cleared, !index.token.isEmpty, !index.items.isEmpty else { return nil }
        guard transport.isControlConnected else { return nil }

        let transferId = "tr-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
        let now = clockProvider()

        stateLock.lock()
        let runningReceives = activeRunningReceiveCountLocked()
        let totalOngoing = sendSessions.count + receiveSessions.count
        if runningReceives >= Self.maxActiveReceiveSlots || totalOngoing >= Self.maxTotalOngoingSessions {
            let rejectSnap = TransferProgressSnapshot(
                transferId: transferId,
                direction: .receiving,
                title: index.primaryDisplayTitle,
                itemCount: index.itemCount,
                completedFiles: 0,
                totalFiles: index.hasDirectories ? index.itemCount : index.items.count,
                bytesDone: 0,
                totalBytes: index.knownBytes,
                manifestFinal: !index.hasDirectories,
                speedBytesPerSec: 0,
                etaSeconds: nil,
                phase: .failed(Self.localizedErrorReason("too_many_concurrent_transfers")),
                destinationURL: destinationDir.standardizedFileURL,
                finalizedURLs: [],
                startedAtUptime: now,
                sequence: nextSequenceLocked(for: transferId),
                isDragDrop: isDragDrop
            )
            stateLock.unlock()
            logXfer(.warning, "[XFER #\(transferId)] fail dir=rx reason=too_many_concurrent_transfers items=\(index.itemCount) bytes=\(index.knownBytes)")
            emitSnapshot(rejectSnap)
            onTerminal?(rejectSnap)
            return nil
        }

        let streamId = allocateStreamIdLocked()
        let rx = ReceiveSession(
            transferId: transferId,
            streamId: streamId,
            destinationDir: destinationDir.standardizedFileURL,
            title: index.primaryDisplayTitle,
            itemCount: index.itemCount,
            isDragDrop: isDragDrop,
            totalFiles: index.hasDirectories ? index.itemCount : index.items.count,
            totalBytes: index.knownBytes,
            manifestFinal: !index.hasDirectories,
            startedAt: now,
            onTerminal: onTerminal
        )
        rx.offeredRustChunks = supportsRustChunks()
        receiveSessions[transferId] = rx
        streamIdToReceiveId[streamId] = transferId
        let prepSnap = makeReceiveSnapshotLocked(rx, phase: .preparing, speed: 0, eta: nil, finalizedURLs: [])
        stateLock.unlock()

        logXfer(.info, "[XFER #\(transferId)] start dir=rx items=\(index.itemCount) files=\(rx.totalFiles) bytes=\(rx.totalBytes) target=\(targetOs) drag=\(isDragDrop ? 1 : 0)")
        emitSnapshot(prepSnap)

        let req = FilePullRequestPayload(
            transferId: transferId,
            token: index.token,
            streamId: streamId,
            targetOs: targetOs,
            fileChunkVersion: rx.offeredRustChunks ? 3 : nil
        )
        guard transport.sendControlJSON(msgType: .filePullRequest, streamId: 0, value: req) else {
            terminateReceiveSynchronously(
                transferId: transferId,
                phase: .failed(Self.localizedErrorReason("control_send_failed")),
                notifyPeerReason: nil,
                alreadyOnWriteQueue: false,
                logReasonCode: "control_send_failed"
            )
            return nil
        }
        return transferId
    }

    // MARK: - 双向单任务 暂停 / 继续 / 取消 与断连清理

    @discardableResult
    func pauseTransfer(transferId: String, reason: String = FileTransferControlPayload.reasonUserPaused) -> Bool {
        pauseTransferInternal(transferId: transferId, reason: reason, notifyPeer: true)
    }

    @discardableResult
    func resumeTransfer(transferId: String, reason: String = FileTransferControlPayload.reasonUserResumed) -> Bool {
        resumeTransferInternal(transferId: transferId, reason: reason, notifyPeer: true)
    }

    @discardableResult
    func cancelTransfer(transferId: String, reason: String = FileTransferControlPayload.reasonUserCancelled) -> Bool {
        var didCancel = false
        if cancelSendInternal(transferId: transferId, reason: reason, notifyPeer: true, phaseOverride: .cancelled) {
            didCancel = true
        }
        if terminateReceiveSynchronously(
            transferId: transferId,
            phase: .cancelled,
            notifyPeerReason: reason,
            alreadyOnWriteQueue: false
        ) {
            didCancel = true
        }
        return didCancel
    }

    /// 兼容既有单槽取消 API：取消所有未终结发送与接收会话。
    func cancelActiveTransfer(reason: String = FileTransferControlPayload.reasonUserCancelled) {
        stateLock.lock()
        let sendIds = Array(sendSessions.keys)
        let recvIds = Array(receiveSessions.keys)
        stateLock.unlock()

        for id in sendIds {
            _ = cancelSendInternal(transferId: id, reason: reason, notifyPeer: true, phaseOverride: .cancelled)
        }
        for id in recvIds {
            _ = terminateReceiveSynchronously(
                transferId: id,
                phase: .cancelled,
                notifyPeerReason: reason,
                alreadyOnWriteQueue: false
            )
        }
    }

    func handleBulkDisconnected() {
        handleTransportDisconnected()
    }

    func handleTransportDisconnected() {
        let disconnectMsg = "传输通道已断开"
        let now = clockProvider()
        stateLock.lock()
        let sends = Array(sendSessions.values)
        let receives = Array(receiveSessions.values)
        var sendFailSnapshots: [(snap: TransferProgressSnapshot, logMsg: String)] = []
        var recvFailPayloads: [(rx: ReceiveSession, snap: TransferProgressSnapshot, cb: ((TransferProgressSnapshot) -> Void)?, logMsg: String)] = []

        for tx in sends where !tx.isCancelled && !tx.isFinished {
            tx.lifecycle.apply(.fail)
            removeSendSessionLocked(tx)
            let snap = makeSendSnapshotLocked(tx, phase: .failed(disconnectMsg), speed: 0, eta: nil)
            let logMsg = "[XFER #\(tx.transferId)] fail dir=tx reason=bulk_disconnected done=\(tx.bytesDone)/\(tx.totalBytes) elapsed_ms=\(Self.elapsedMs(since: tx.startedAt, now: now))"
            sendFailSnapshots.append((snap, logMsg))
        }

        for rx in receives where !rx.isTerminated {
            rx.lifecycle.apply(.fail)
            removeReceiveSessionLocked(rx)
            let cb = rx.onTerminal
            rx.onTerminal = nil
            let snap = makeReceiveSnapshotLocked(rx, phase: .failed(disconnectMsg), speed: 0, eta: nil, finalizedURLs: [])
            let logMsg = "[XFER #\(rx.transferId)] fail dir=rx reason=bulk_disconnected done=\(rx.bytesDone)/\(rx.totalBytes) elapsed_ms=\(Self.elapsedMs(since: rx.startedAt, now: now))"
            recvFailPayloads.append((rx, snap, cb, logMsg))
        }
        stateLock.unlock()

        for tx in sends {
            transport.purgeBulkStream(streamId: tx.streamId)
            tx.pauseCondition.lock()
            tx.pauseCondition.broadcast()
            tx.pauseCondition.unlock()
        }

        for item in sendFailSnapshots {
            logXfer(.warning, item.logMsg)
            emitSnapshot(item.snap)
        }

        for item in recvFailPayloads {
            logXfer(.warning, item.logMsg)
            emitSnapshot(item.snap)
            item.cb?(item.snap)
            let rx = item.rx
            rx.writeQueue.async { [weak self] in
                self?.cleanupStaging(for: rx)
            }
        }
    }

    @discardableResult
    private func pauseTransferInternal(transferId: String, reason: String, notifyPeer: Bool) -> Bool {
        var matchedSend: SendSession?
        var recvPauseSnap: TransferProgressSnapshot?
        var recvPauseCtrl: FileTransferControlPayload?

        stateLock.lock()
        if let tx = sendSessions[transferId], !tx.isCancelled, !tx.isFinished, tx.lifecycle.apply(.pause) {
            tx.pendingSuspendCount += 1
            matchedSend = tx
        } else if let rx = receiveSessions[transferId], !rx.isTerminated, rx.lifecycle.apply(.pause) {
            recvPauseSnap = makeReceiveSnapshotLocked(rx, phase: .paused, speed: 0, eta: nil, finalizedURLs: [])
            if notifyPeer {
                recvPauseCtrl = FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: FileTransferControlPayload.Action.pause.rawValue,
                    reason: reason,
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            }
        }
        stateLock.unlock()

        if let tx = matchedSend {
            // 释放带宽：在锁外原子挂起并撤回调度器中尚未写入 socket 的待发帧
            let purged = transport.suspendBulkStream(streamId: tx.streamId)
            let purgedChunkBytes: UInt64 = purged.reduce(0) { acc, frame in
                guard frame.msgType == .fileChunkData else { return acc }
                return acc &+ RustFileChunk.logicalBytes(frame.payload, v3: tx.rustChunks)
            }

            tx.pauseCondition.lock()
            if !purged.isEmpty {
                // suspendBulkStream 返回的帧严格早于工作线程尚未入队的帧，因此前置插入
                tx.purgedFrames.insert(contentsOf: purged, at: 0)
            }
            tx.needsTransportResume = true
            tx.pauseCondition.unlock()

            var sendPauseSnap: TransferProgressSnapshot?
            var sendPauseCtrl: FileTransferControlPayload?
            stateLock.lock()
            tx.pendingSuspendCount = max(0, tx.pendingSuspendCount - 1)
            if purgedChunkBytes > 0 {
                tx.purgedChunkBytes &+= purgedChunkBytes
                tx.bytesDone = tx.enqueuedChunkBytes >= tx.purgedChunkBytes
                    ? (tx.enqueuedChunkBytes - tx.purgedChunkBytes)
                    : 0
            }
            if !tx.isCancelled && !tx.isFinished && tx.isPaused {
                sendPauseSnap = makeSendSnapshotLocked(tx, phase: .paused, speed: 0, eta: nil)
                if notifyPeer {
                    sendPauseCtrl = FileTransferControlPayload(
                        transferId: tx.transferId,
                        action: FileTransferControlPayload.Action.pause.rawValue,
                        reason: reason,
                        bytesDone: tx.bytesDone,
                        totalBytes: tx.totalBytes
                    )
                }
            }
            stateLock.unlock()

            tx.pauseCondition.lock()
            tx.pauseCondition.broadcast()
            tx.pauseCondition.unlock()

            if let ctrl = sendPauseCtrl {
                _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: ctrl)
            }
            if let snap = sendPauseSnap {
                logXfer(.info, "[XFER #\(tx.transferId)] pause dir=tx reason=\(reason) done=\(snap.bytesDone)/\(snap.totalBytes)")
                emitSnapshot(snap)
            }
            return true
        }

        if let ctrl = recvPauseCtrl {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: ctrl)
        }
        if let snap = recvPauseSnap {
            logXfer(.info, "[XFER #\(snap.transferId)] pause dir=rx reason=\(reason) done=\(snap.bytesDone)/\(snap.totalBytes)")
            emitSnapshot(snap)
            return true
        }
        return false
    }

    @discardableResult
    private func resumeTransferInternal(transferId: String, reason: String, notifyPeer: Bool) -> Bool {
        let now = clockProvider()
        var matchedSend: SendSession?
        var emitSnap: TransferProgressSnapshot?
        var resumeCtrl: FileTransferControlPayload?

        stateLock.lock()
        if let tx = sendSessions[transferId], !tx.isCancelled, !tx.isFinished, tx.lifecycle.apply(.resume) {
            if tx.transferEndSentAt != nil { tx.transferEndSentAt = now }
            tx.estimator.reset()
            tx.lastActivityAt = now
            matchedSend = tx
            emitSnap = makeSendSnapshotLocked(tx, phase: .active, speed: 0, eta: nil)
            if notifyPeer {
                resumeCtrl = FileTransferControlPayload(
                    transferId: tx.transferId,
                    action: FileTransferControlPayload.Action.resume.rawValue,
                    reason: reason,
                    bytesDone: tx.bytesDone,
                    totalBytes: tx.totalBytes
                )
            }
        } else if let rx = receiveSessions[transferId], !rx.isTerminated, rx.lifecycle.apply(.resume) {
            rx.estimator.reset()
            rx.lastActivityAt = now
            if !rx.receivedManifest {
                rx.preparingAnchorAt = now
            }
            let nextPhase: TransferPhase = rx.receivedManifest ? .active : .preparing
            emitSnap = makeReceiveSnapshotLocked(rx, phase: nextPhase, speed: 0, eta: nil, finalizedURLs: [])
            if notifyPeer {
                resumeCtrl = FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: FileTransferControlPayload.Action.resume.rawValue,
                    reason: reason,
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            }
        }
        stateLock.unlock()

        if let tx = matchedSend {
            tx.pauseCondition.lock()
            tx.pauseCondition.broadcast()
            tx.pauseCondition.unlock()
        }

        if let ctrl = resumeCtrl {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: ctrl)
        }
        if let snap = emitSnap {
            let dirTag = (snap.direction == .sending) ? "tx" : "rx"
            logXfer(.info, "[XFER #\(snap.transferId)] resume dir=\(dirTag) reason=\(reason) done=\(snap.bytesDone)/\(snap.totalBytes)")
            emitSnapshot(snap)
            return true
        }
        return false
    }

    @discardableResult
    private func cancelSendInternal(
        transferId: String,
        reason: String,
        notifyPeer: Bool,
        phaseOverride: TransferPhase?
    ) -> Bool {
        var matchedSend: SendSession?
        var cancelPayload: FileTransferControlPayload?
        var cancelSnap: TransferProgressSnapshot?
        var logLine: String?
        let now = clockProvider()

        stateLock.lock()
        if let tx = sendSessions[transferId], !tx.isCancelled, !tx.isFinished {
            removeSendSessionLocked(tx)
            matchedSend = tx
            let resolvedPhase: TransferPhase
            if let phaseOverride {
                resolvedPhase = phaseOverride
            } else if reason == "insufficient_space" {
                resolvedPhase = .failed("对端磁盘空间不足")
            } else if reason == FileTransferControlPayload.reasonUserCancelled || reason.isEmpty {
                resolvedPhase = .cancelled
            } else {
                resolvedPhase = .failed(Self.localizedErrorReason(reason))
            }
            tx.lifecycle.apply(resolvedPhase == .cancelled ? .cancel : .fail)
            cancelSnap = makeSendSnapshotLocked(tx, phase: resolvedPhase, speed: 0, eta: nil)
            let safeReason = reason.isEmpty ? "user_cancelled" : reason
            let eventTag = (resolvedPhase == .cancelled) ? "cancel" : "fail"
            logLine = "[XFER #\(tx.transferId)] \(eventTag) dir=tx reason=\(safeReason) done=\(tx.bytesDone)/\(tx.totalBytes) elapsed_ms=\(Self.elapsedMs(since: tx.startedAt, now: now))"
            if notifyPeer {
                cancelPayload = FileTransferControlPayload(
                    transferId: tx.transferId,
                    action: FileTransferControlPayload.Action.cancel.rawValue,
                    reason: reason,
                    bytesDone: tx.bytesDone,
                    totalBytes: tx.totalBytes
                )
            }
        }
        stateLock.unlock()

        guard let tx = matchedSend else { return false }

        if let logLine {
            logXfer(.warning, logLine)
        }

        // 立即从调度器撤回该流未发分片并唤醒阻塞工作线程
        transport.purgeBulkStream(streamId: tx.streamId)
        tx.pauseCondition.lock()
        tx.purgedFrames.removeAll()
        tx.pauseCondition.broadcast()
        tx.pauseCondition.unlock()

        if let cancelPayload {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: cancelPayload)
        }
        if let cancelSnap {
            emitSnapshot(cancelSnap)
        }
        return true
    }

    // MARK: - 入站帧分发（0x25..0x2A；Bulk 读回调零重盘 IO，按 streamId 路由至专属写盘队列）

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
            guard let rx = activeReceiveMatching(transferId: manifest.transferId, streamId: streamId) else { return }
            enqueueReceiveWork(for: rx) { [weak self] in
                self?.handleIncomingManifest(manifest, rx: rx)
            }

        case .fileTreeEntry:
            guard let entry = try? JSONDecoder().decode(FileTreeEntryPayload.self, from: payload) else { return }
            guard let rx = activeReceiveMatching(transferId: entry.transferId, streamId: streamId) else { return }
            enqueueReceiveWork(for: rx) { [weak self] in
                self?.handleIncomingTreeEntry(entry, rx: rx)
            }

        case .fileChunkData:
            guard let rx = activeReceiveMatching(transferId: nil, streamId: streamId) else { return }
            enqueueReceiveWork(for: rx) { [weak self] in
                guard let self, !self.isReceiveTerminated(rx) else { return }
                guard let v3 = rx.rustChunks,
                      let frame = v3 ? RustFileChunk.transform(payload, decode: true) : payload,
                      let chunk = FileChunkCodec.decode(frame) else {
                    self.failChunk(rx)
                    return
                }
                self.handleIncomingChunk(rx: rx, entryId: chunk.entryId, data: chunk.bytes)
            }

        case .fileStreamEnd:
            guard let end = try? JSONDecoder().decode(FileStreamEndPayload.self, from: payload) else { return }
            guard let rx = activeReceiveMatching(transferId: end.transferId, streamId: streamId) else { return }
            enqueueReceiveWork(for: rx) { [weak self] in
                self?.handleIncomingStreamEnd(end, rx: rx)
            }

        default:
            break
        }
    }

    private func enqueueReceiveWork(for rx: ReceiveSession, _ work: @escaping () -> Void) {
        let sem = rx.writeBackpressure
        sem.wait()
        rx.writeQueue.async {
            defer { sem.signal() }
            work()
        }
    }

    // MARK: - 源端流式发送实现（多路并行 + 0ms Manifest + 动态 64KB/256KB 分块 + P0/P1/P2 优先级 + 暂停/继续）

    private func handleIncomingPullRequest(_ req: FilePullRequestPayload) {
        let pullNow = clockProvider()
        var resolvedRoots: [AuthorizedFileRoot]?
        var isDragToken = false

        stateLock.lock()
        pruneAuthorizedTokensLocked(now: pullNow)
        pruneDragTokensLocked(now: pullNow)
        if var slot = authorizedTokens[req.token], pullNow <= slot.expiresAt {
            slot.lastUsedAt = pullNow
            authorizedTokens[req.token] = slot
            resolvedRoots = slot.roots
        } else if var dragSlot = dragAuthorizedTokens[req.token] {
            if !dragSlot.isConsumed && pullNow <= dragSlot.expiresAt {
                dragSlot.isConsumed = true
                dragAuthorizedTokens[req.token] = dragSlot
                resolvedRoots = dragSlot.roots
                isDragToken = true
            }
        }
        stateLock.unlock()

        guard let roots = resolvedRoots, !roots.isEmpty else {
            rejectPullRequest(req: req, error: "invalid_or_expired_token")
            return
        }

        // Bulk 通道已离线时直接经 Control 回发 0x2A cancel(bulk_disconnected)，避免对端干等 8s
        guard transport.isBulkConnected else {
            logXfer(.warning, "[XFER #\(req.transferId)] fail dir=tx reason=bulk_disconnected")
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: req.transferId,
                    action: FileTransferControlPayload.Action.cancel.rawValue,
                    reason: "bulk_disconnected",
                    bytesDone: 0,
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
        let tx = SendSession(
            transferId: req.transferId,
            streamId: req.streamId,
            title: title,
            itemCount: roots.count,
            isDragDrop: isDragToken,
            totalFiles: roots.count,
            totalBytes: knownBytes,
            manifestFinal: !hasDirectories,
            startedAt: now
        )

        tx.rustChunks = req.fileChunkVersion == 3 && supportsRustChunks()
        var startSnap: TransferProgressSnapshot?
        stateLock.lock()
        let runningSends = activeRunningSendCountLocked()
        let totalOngoing = sendSessions.count + receiveSessions.count
        if runningSends >= Self.maxActiveSendSlots || totalOngoing >= Self.maxTotalOngoingSessions {
            stateLock.unlock()
            rejectPullRequest(req: req, error: "too_many_concurrent_transfers")
            return
        }
        sendSessions[tx.transferId] = tx
        streamIdToSendId[tx.streamId] = tx.transferId
        startSnap = makeSendSnapshotLocked(tx, phase: .active, speed: 0, eta: nil)
        stateLock.unlock()

        if let startSnap {
            logXfer(.info, "[XFER #\(tx.transferId)] start dir=tx items=\(tx.itemCount) files=\(tx.totalFiles) bytes=\(tx.totalBytes) target=\(req.targetOs) drag=\(tx.isDragDrop ? 1 : 0)")
            emitSnapshot(startSnap)
        }

        // 0ms 立即发送初始 0x26 Manifest（P0 优先级）
        onChunkProtocol?(tx.rustChunks)
        logXfer(.info, "[XFER #\(tx.transferId)] tx fileChunkVersion=\(tx.rustChunks ? 3 : 2)")
        let initialManifest = FileStreamManifestPayload(
            transferId: req.transferId,
            ok: true,
            error: "",
            manifestFinal: !hasDirectories,
            totalFiles: roots.count,
            totalBytes: knownBytes,
            fileChunkVersion: tx.rustChunks ? 3 : nil
        )
        guard transport.sendBulkJSON(
            msgType: .fileStreamManifest,
            streamId: req.streamId,
            value: initialManifest,
            priority: .p0Control
        ) else {
            // M3 兜底：Bulk 离线导致无法发 Manifest，通过 Control 回发 0x2A cancel(bulk_disconnected)
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: req.transferId,
                    action: FileTransferControlPayload.Action.cancel.rawValue,
                    reason: "bulk_disconnected",
                    bytesDone: 0,
                    totalBytes: knownBytes
                )
            )
            finishSendWithFailure(tx, message: "数据通道未就绪", reasonCode: "bulk_disconnected", sendStreamEnd: false)
            return
        }

        // 若包含目录，并发启动后台快速 stat 统计并在完成后追加 manifestFinal = true 的 0x26（M1 锁内终态复检）
        if hasDirectories {
            statQueue.async { [weak self] in
                guard let self else { return }
                let stats = FileTreeWalker.computeTotals(roots: roots, targetOs: req.targetOs) {
                    self.isSendCancelledOrFinished(tx)
                }
                guard !self.isSendCancelledOrFinished(tx) else { return }

                var snap: TransferProgressSnapshot?
                self.stateLock.lock()
                guard self.sendSessions[tx.transferId] === tx, !tx.isCancelled, !tx.isFinished else {
                    self.stateLock.unlock()
                    return
                }
                tx.totalFiles = stats.totalFiles
                tx.totalBytes = stats.totalBytes
                tx.manifestFinal = true
                if tx.isPaused {
                    snap = self.makeSendSnapshotLocked(tx, phase: .paused, speed: 0, eta: nil)
                } else {
                    snap = self.makeSendSnapshotLocked(
                        tx,
                        phase: .active,
                        speed: tx.estimator.ewmaBytesPerSec,
                        eta: nil
                    )
                }
                self.stateLock.unlock()

                let finalManifest = FileStreamManifestPayload(
                    transferId: req.transferId,
                    ok: true,
                    error: "",
                    manifestFinal: true,
                    totalFiles: stats.totalFiles,
                    totalBytes: stats.totalBytes,
                    fileChunkVersion: tx.rustChunks ? 3 : nil
                )
                _ = self.transport.sendBulkJSON(
                    msgType: .fileStreamManifest,
                    streamId: req.streamId,
                    value: finalManifest,
                    priority: .p0Control
                )
                if let snap {
                    self.emitSnapshot(snap)
                }
            }
        }

        // 每路发送使用独立并发工作线程，多路流式传输完全并行、互不阻塞
        sendWorkerQueue.async { [weak self] in
            self?.runSourceStreaming(tx: tx, roots: roots, targetOs: req.targetOs)
        }
    }

    private func rejectPullRequest(req: FilePullRequestPayload, error: String) {
        logXfer(.warning, "[XFER #\(req.transferId)] fail dir=tx reason=\(error)")
        let sentBulk = transport.isBulkConnected && transport.sendBulkJSON(
            msgType: .fileStreamManifest,
            streamId: req.streamId,
            value: FileStreamManifestPayload(
                transferId: req.transferId,
                ok: false,
                error: error,
                manifestFinal: true,
                totalFiles: 0,
                totalBytes: 0
            ),
            priority: .p0Control
        )
        if !sentBulk {
            _ = transport.sendControlJSON(
                msgType: .fileTransferControl,
                streamId: 0,
                value: FileTransferControlPayload(
                    transferId: req.transferId,
                    action: FileTransferControlPayload.Action.cancel.rawValue,
                    reason: error,
                    bytesDone: 0,
                    totalBytes: 0
                )
            )
        }
    }

    private func isSendCancelledOrFinished(_ tx: SendSession) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return tx.isCancelled || tx.isFinished
    }

    private func currentChunkPriority(for tx: SendSession, streamedBytes: UInt64) -> PeerBulkPriority {
        stateLock.lock()
        let isSmallFile = tx.manifestFinal && tx.totalBytes <= smallFileFastLaneThresholdBytes
        stateLock.unlock()
        if isSmallFile || streamedBytes < initialBurstFastLaneBytes {
            return .p1FastLane
        }
        return .p2BulkFair
    }

    private func currentChunkSizeBytes() -> Int {
        stateLock.lock()
        let runningSends = activeRunningSendCountLocked()
        stateLock.unlock()
        if runningSends > 1
            || transport.activeBulkFileStreamCount > 1
            || transport.hasPendingHighPriorityBulk {
            return SynergyWireConstants.concurrentChunkSizeBytes
        }
        return SynergyWireConstants.chunkSizeBytes
    }

    private func sendStreamFrame(
        tx: SendSession,
        msgType: PeerMessageType,
        payload: Data,
        priority: PeerBulkPriority,
        failMessage: String
    ) -> SendFrameOutcome {
        let targetFrame = PeerBulkFrame(
            msgType: msgType,
            streamId: tx.streamId,
            payload: payload,
            priority: priority
        )

        while true {
            tx.pauseCondition.lock()
            while true {
                stateLock.lock()
                let cancelledOrDone = tx.isCancelled || tx.isFinished
                let pausedOrSuspending = tx.isPaused || tx.pendingSuspendCount > 0
                stateLock.unlock()

                if cancelledOrDone {
                    tx.pauseCondition.unlock()
                    return .cancelled
                }
                if !pausedOrSuspending {
                    break
                }
                tx.pauseCondition.wait()
            }
            let replayFrames = tx.purgedFrames
            if !replayFrames.isEmpty {
                tx.purgedFrames.removeAll()
            }
            let needsResume = tx.needsTransportResume
            tx.needsTransportResume = false
            tx.pauseCondition.unlock()

            if needsResume || !replayFrames.isEmpty {
                transport.resumeBulkStream(streamId: tx.streamId)
            }

            if !replayFrames.isEmpty {
                var reSuspended = false
                for (idx, replayFrame) in replayFrames.enumerated() {
                    let res = transport.sendBulkScheduled(
                        msgType: replayFrame.msgType,
                        streamId: replayFrame.streamId,
                        payload: replayFrame.payload,
                        priority: replayFrame.priority
                    )
                    switch res {
                    case .enqueued:
                        if replayFrame.msgType == .fileChunkData {
                            let dataLen = RustFileChunk.logicalBytes(replayFrame.payload, v3: tx.rustChunks)
                            let now = clockProvider()
                            stateLock.lock()
                            if !tx.isCancelled && !tx.isFinished {
                                tx.purgedChunkBytes = tx.purgedChunkBytes >= dataLen ? (tx.purgedChunkBytes - dataLen) : 0
                                tx.bytesDone = tx.enqueuedChunkBytes >= tx.purgedChunkBytes
                                    ? (tx.enqueuedChunkBytes - tx.purgedChunkBytes)
                                    : 0
                                tx.lastActivityAt = now
                            }
                            stateLock.unlock()
                        }
                    case .suspended:
                        let remaining = Array(replayFrames[idx...])
                        tx.pauseCondition.lock()
                        // 尚未重放的新帧严格晚于 suspendBulkStream 撤回的已入队旧帧，因此追加到尾部
                        tx.purgedFrames.append(contentsOf: remaining)
                        tx.needsTransportResume = true
                        tx.pauseCondition.unlock()
                        reSuspended = true
                    case .purged, .disconnected:
                        if isSendCancelledOrFinished(tx) {
                            return .cancelled
                        }
                        return .failed(failMessage)
                    }
                    if reSuspended {
                        break
                    }
                }
                if reSuspended {
                    continue
                }
            }

            let res = transport.sendBulkScheduled(
                msgType: targetFrame.msgType,
                streamId: targetFrame.streamId,
                payload: targetFrame.payload,
                priority: targetFrame.priority
            )
            switch res {
            case .enqueued:
                return .sent
            case .suspended:
                tx.pauseCondition.lock()
                tx.needsTransportResume = true
                tx.pauseCondition.unlock()
                continue
            case .purged, .disconnected:
                if isSendCancelledOrFinished(tx) {
                    return .cancelled
                }
                return .failed(failMessage)
            }
        }
    }

    private func sendStreamJSON<T: Encodable>(
        tx: SendSession,
        msgType: PeerMessageType,
        value: T,
        priority: PeerBulkPriority = .p0Control,
        failMessage: String
    ) -> SendFrameOutcome {
        guard let json = try? JSONEncoder().encode(value) else {
            return .failed(failMessage)
        }
        return sendStreamFrame(
            tx: tx,
            msgType: msgType,
            payload: json,
            priority: priority,
            failMessage: failMessage
        )
    }

    private func runSourceStreaming(tx: SendSession, roots: [AuthorizedFileRoot], targetOs: String) {
        var nextEntryId: UInt32 = 1
        var streamedFiles = 0
        var streamedBytes: UInt64 = 0
        var streamFailedMessage: String?
        var streamFailedReasonCode: String = "send_stream_failed"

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
            switch self.sendStreamJSON(
                tx: tx,
                msgType: .fileTreeEntry,
                value: treePayload,
                priority: .p0Control,
                failMessage: "发送文件条目失败"
            ) {
            case .sent:
                break
            case .cancelled:
                return false
            case .failed(let msg):
                streamFailedMessage = msg
                streamFailedReasonCode = "send_tree_entry_failed"
                return false
            }

            if entry.isDirectory {
                self.stateLock.lock()
                tx.sentDirs += 1
                self.stateLock.unlock()
                return true
            }

            let safeExt = Self.safeExtensionKey(fromRelativePath: entry.relPath)
            self.stateLock.lock()
            tx.extensionCounts[safeExt, default: 0] += 1
            self.stateLock.unlock()

            // 流式读取文件（按并发动态选择 64KB / 256KB 分块）并边读边算 SHA-256
            let handle: FileHandle
            do {
                handle = try FileHandle(forReadingFrom: entry.localURL)
            } catch {
                streamFailedMessage = "无法读取源文件：\(entry.localURL.lastPathComponent)"
                streamFailedReasonCode = "source_open_failed"
                return false
            }
            defer { try? handle.close() }

            var hasher = SHA256()
            var fileBytesSent: UInt64 = 0

            while true {
                if self.isSendCancelledOrFinished(tx) {
                    return false
                }

                // 在读盘前如果已暂停，先挂起在 pauseCondition（避免多读一块滞留内存）
                if self.waitIfPausedOrCancelled(tx) {
                    return false
                }

                let readSize = self.currentChunkSizeBytes()
                let chunkData: Data
                do {
                    if let read = try handle.read(upToCount: readSize), !read.isEmpty {
                        chunkData = read
                    } else {
                        break
                    }
                } catch {
                    streamFailedMessage = "读取源文件失败：\(entry.localURL.lastPathComponent)"
                    streamFailedReasonCode = "source_read_failed"
                    return false
                }

                let prio = self.currentChunkPriority(for: tx, streamedBytes: streamedBytes)
                let rawFrame = FileChunkCodec.encode(entryId: entryId, data: chunkData)
                guard let framePayload = tx.rustChunks ? RustFileChunk.transform(rawFrame, decode: false) : rawFrame else {
                    streamFailedMessage = "文件分块编码失败"
                    streamFailedReasonCode = "invalid_chunk"
                    return false
                }

                switch self.sendStreamFrame(
                    tx: tx,
                    msgType: .fileChunkData,
                    payload: framePayload,
                    priority: prio,
                    failMessage: "发送文件数据块失败"
                ) {
                case .sent:
                    break
                case .cancelled:
                    return false
                case .failed(let msg):
                    streamFailedMessage = msg
                    streamFailedReasonCode = "send_chunk_failed"
                    return false
                }

                hasher.update(data: chunkData)
                fileBytesSent &+= UInt64(chunkData.count)
                streamedBytes &+= UInt64(chunkData.count)

                let now = self.clockProvider()
                var snapshot: TransferProgressSnapshot?
                var throughputLog: String?
                self.stateLock.lock()
                // M1 铁律：sendBulk 返回后必须在 stateLock 内复检终态与暂停态
                if !tx.isCancelled, !tx.isFinished, self.sendSessions[tx.transferId] === tx {
                    tx.enqueuedChunkBytes &+= UInt64(chunkData.count)
                    tx.bytesDone = tx.enqueuedChunkBytes >= tx.purgedChunkBytes
                        ? (tx.enqueuedChunkBytes - tx.purgedChunkBytes)
                        : 0
                    tx.lastActivityAt = now
                    if !tx.isPaused {
                        let (speed, eta) = tx.estimator.record(
                            bytesDone: tx.bytesDone,
                            totalBytes: tx.totalBytes,
                            manifestFinal: tx.manifestFinal,
                            at: now
                        )
                        if now - tx.lastProgressEmitTime >= SynergyWireConstants.progressReportIntervalSeconds {
                            tx.lastProgressEmitTime = now
                            snapshot = self.makeSendSnapshotLocked(tx, phase: .active, speed: speed, eta: eta)
                        }
                        if now - tx.lastThroughputLogTime >= Self.throughputLogIntervalSeconds {
                            tx.lastThroughputLogTime = now
                            let rateStr = Self.formatMbps(bytes: tx.bytesDone, elapsedSeconds: now - tx.startedAt)
                            throughputLog = "[XFER #\(tx.transferId)] progress dir=tx done=\(tx.bytesDone)/\(tx.totalBytes) files=\(tx.completedFiles)/\(tx.totalFiles) rate=\(rateStr)MB/s"
                        }
                    }
                }
                self.stateLock.unlock()

                if let throughputLog {
                    self.logXfer(.info, throughputLog)
                }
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
            switch self.sendStreamJSON(
                tx: tx,
                msgType: .fileStreamEnd,
                value: fileEnd,
                priority: .p0Control,
                failMessage: "发送文件校验尾帧失败"
            ) {
            case .sent:
                break
            case .cancelled:
                return false
            case .failed(let msg):
                streamFailedMessage = msg
                streamFailedReasonCode = "send_file_end_failed"
                return false
            }

            streamedFiles += 1
            let now = self.clockProvider()
            self.stateLock.lock()
            if !tx.isCancelled && !tx.isFinished {
                tx.completedFiles = streamedFiles
                tx.lastActivityAt = now
            }
            self.stateLock.unlock()
            return true
        }

        // M2 铁律：主动取消严禁伪造 0x29 FileStreamEnd(ok=false)
        if isSendCancelledOrFinished(tx) {
            return
        }

        if let streamFailedMessage {
            finishSendWithFailure(tx, message: streamFailedMessage, reasonCode: streamFailedReasonCode, sendStreamEnd: true)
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
        // Arm before enqueue. A loopback peer may ACK synchronously.
        stateLock.lock()
        let canEnd = tx.lifecycle.apply(.end)
        tx.ackBytes = streamedBytes
        stateLock.unlock()
        guard canEnd else { return }
        switch sendStreamJSON(
            tx: tx,
            msgType: .fileStreamEnd,
            value: transferEnd,
            priority: .p0Control,
            failMessage: "发送传输完成帧失败"
        ) {
        case .sent:
            break
        case .cancelled:
            return
        case .failed(let msg):
            finishSendWithFailure(tx, message: msg, reasonCode: "send_transfer_end_failed", sendStreamEnd: false)
            return
        }

        // 等待接收端落盘校验后回传 complete_ack 再切 .completed（15s 未确认则失败）
        let endNow = clockProvider()
        var activeSnap: TransferProgressSnapshot?
        stateLock.lock()
        if !tx.isFinished && !tx.isCancelled && sendSessions[tx.transferId] === tx {
            tx.manifestFinal = true
            tx.bytesDone = max(tx.bytesDone, streamedBytes)
            tx.totalBytes = max(tx.totalBytes, streamedBytes)
            tx.completedFiles = streamedFiles
            tx.totalFiles = max(tx.totalFiles, streamedFiles)
            tx.transferEndSentAt = endNow
            tx.lastActivityAt = endNow
            if !tx.isPaused {
                activeSnap = makeSendSnapshotLocked(tx, phase: .active, speed: tx.estimator.ewmaBytesPerSec, eta: nil)
            }
        }
        stateLock.unlock()

        if let activeSnap {
            emitSnapshot(activeSnap)
        }
    }

    /// 若当前处于暂停态则阻塞等待恢复或取消；返回 `true` 表示会话已取消或结束。
    private func waitIfPausedOrCancelled(_ tx: SendSession) -> Bool {
        tx.pauseCondition.lock()
        defer { tx.pauseCondition.unlock() }
        while true {
            stateLock.lock()
            let cancelledOrDone = tx.isCancelled || tx.isFinished
            let pausedOrSuspending = tx.isPaused || tx.pendingSuspendCount > 0
            stateLock.unlock()

            if cancelledOrDone {
                return true
            }
            if !pausedOrSuspending {
                return false
            }
            tx.pauseCondition.wait()
        }
    }

    private func finishSendWithFailure(_ tx: SendSession, message: String, reasonCode: String, sendStreamEnd: Bool) {
        let now = clockProvider()
        stateLock.lock()
        guard !tx.isFinished, !tx.isCancelled else {
            stateLock.unlock()
            return
        }
        tx.lifecycle.apply(.fail)
        removeSendSessionLocked(tx)
        let bytesDone = tx.bytesDone
        let totalBytes = tx.totalBytes
        let completedFiles = tx.completedFiles
        let snap = makeSendSnapshotLocked(tx, phase: .failed(message), speed: 0, eta: nil)
        stateLock.unlock()

        logXfer(.warning, "[XFER #\(tx.transferId)] fail dir=tx reason=\(reasonCode) done=\(bytesDone)/\(totalBytes) elapsed_ms=\(Self.elapsedMs(since: tx.startedAt, now: now))")

        if sendStreamEnd && transport.isBulkConnected {
            _ = transport.sendBulkJSON(
                msgType: .fileStreamEnd,
                streamId: tx.streamId,
                value: FileStreamEndPayload(
                    transferId: tx.transferId,
                    scope: "transfer",
                    entryId: 0,
                    ok: false,
                    sha256: "",
                    totalBytes: bytesDone,
                    totalFiles: completedFiles
                ),
                priority: .p0Control
            )
        }
        emitSnapshot(snap)
    }

    // MARK: - 0x2A Control 消息处理（进度同步 / 暂停 / 继续 / 取消 / 完成确认）

    private func handleIncomingTransferControl(_ ctrl: FileTransferControlPayload) {
        switch ctrl.action {
        case FileTransferControlPayload.Action.cancel.rawValue:
            _ = cancelSendInternal(
                transferId: ctrl.transferId,
                reason: ctrl.reason,
                notifyPeer: false,
                phaseOverride: nil
            )
            let recvPhase: TransferPhase
            let recvLogReason: String
            if ctrl.reason == FileTransferControlPayload.reasonUserCancelled || ctrl.reason.isEmpty {
                recvPhase = .cancelled
                recvLogReason = "user_cancelled"
            } else {
                recvPhase = .failed(Self.localizedErrorReason(ctrl.reason))
                recvLogReason = ctrl.reason
            }
            _ = terminateReceiveSynchronously(
                transferId: ctrl.transferId,
                phase: recvPhase,
                notifyPeerReason: nil,
                alreadyOnWriteQueue: false,
                logReasonCode: recvLogReason
            )

        case FileTransferControlPayload.Action.pause.rawValue:
            let reason = ctrl.reason.isEmpty ? FileTransferControlPayload.reasonUserPaused : ctrl.reason
            _ = pauseTransferInternal(transferId: ctrl.transferId, reason: reason, notifyPeer: false)

        case FileTransferControlPayload.Action.resume.rawValue:
            let reason = ctrl.reason.isEmpty ? FileTransferControlPayload.reasonUserResumed : ctrl.reason
            _ = resumeTransferInternal(transferId: ctrl.transferId, reason: reason, notifyPeer: false)

        case FileTransferControlPayload.Action.progress.rawValue:
            let now = clockProvider()
            var snap: TransferProgressSnapshot?
            stateLock.lock()
            // M1 铁律：锁内复检终态与暂停态；暂停态严禁发射 .active 覆盖 .paused
            guard let tx = sendSessions[ctrl.transferId], !tx.isFinished, !tx.isCancelled else {
                stateLock.unlock()
                return
            }
            if ctrl.bytesDone > tx.bytesDone {
                tx.bytesDone = ctrl.bytesDone
            }
            if ctrl.totalBytes > 0 && tx.totalBytes == 0 {
                tx.totalBytes = ctrl.totalBytes
            }
            tx.lastActivityAt = now
            if !tx.isPaused {
                let (speed, eta) = tx.estimator.record(
                    bytesDone: tx.bytesDone,
                    totalBytes: tx.totalBytes,
                    manifestFinal: tx.manifestFinal,
                    at: now
                )
                snap = makeSendSnapshotLocked(tx, phase: .active, speed: speed, eta: eta)
            }
            stateLock.unlock()
            if let snap {
                emitSnapshot(snap)
            }

        case FileTransferControlPayload.Action.completeAck.rawValue:
            let now = clockProvider()
            var snap: TransferProgressSnapshot?
            var logLine: String?
            stateLock.lock()
            guard let tx = sendSessions[ctrl.transferId], !tx.isFinished, !tx.isCancelled else {
                stateLock.unlock()
                return
            }
            guard tx.ackBytes == ctrl.totalBytes, ctrl.bytesDone == ctrl.totalBytes,
                  tx.lifecycle.apply(.ack) else {
                stateLock.unlock()
                return
            }
            if ctrl.totalBytes > 0 {
                tx.bytesDone = ctrl.totalBytes
                tx.totalBytes = ctrl.totalBytes
            }
            tx.manifestFinal = true
            removeSendSessionLocked(tx)
            snap = makeSendSnapshotLocked(tx, phase: .completed, speed: tx.estimator.ewmaBytesPerSec, eta: 0)
            logLine = Self.formatCompleteLog(
                transferId: tx.transferId,
                dir: "tx",
                files: tx.completedFiles,
                dirs: tx.sentDirs,
                bytes: tx.bytesDone,
                elapsedSeconds: now - tx.startedAt,
                renames: 0,
                extCounts: tx.extensionCounts
            )
            stateLock.unlock()
            if let logLine {
                logXfer(.info, logLine)
            }
            if let snap {
                emitSnapshot(snap)
            }

        default:
            break
        }
    }

    // MARK: - 目标端流式接收实现（每路独立写盘队列 + 同名锁 + 暂停态在途分片无损吸收）

    private func failChunk(_ rx: ReceiveSession) {
        terminateReceiveSynchronously(transferId: rx.transferId, phase: .failed("文件分块校验失败"),
            notifyPeerReason: "invalid_chunk", alreadyOnWriteQueue: true, logReasonCode: "invalid_chunk")
    }

    private func handleIncomingManifest(_ manifest: FileStreamManifestPayload, rx: ReceiveSession) {
        guard !isReceiveTerminated(rx) else { return }
        guard manifest.ok else {
            let errCode = manifest.error.isEmpty ? "source_rejected" : manifest.error
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason(errCode)),
                notifyPeerReason: nil,
                alreadyOnWriteQueue: true,
                logReasonCode: errCode
            )
            return
        }

        let selected = manifest.fileChunkVersion == 3
        guard (!selected || rx.offeredRustChunks), rx.rustChunks == nil || rx.rustChunks == selected else {
            failChunk(rx)
            return
        }
        if rx.rustChunks == nil {
            rx.rustChunks = selected
            onChunkProtocol?(selected)
            logXfer(.info, "[XFER #\(rx.transferId)] rx fileChunkVersion=\(selected ? 3 : 2)")
        }

        // 磁盘可用空间预检（剩余所需字节 + 16MB 安全余量）
        stateLock.lock()
        let alreadyWritten = rx.bytesDone
        stateLock.unlock()
        if manifest.totalBytes > 0, let available = diskSpaceProvider(rx.destinationDir) {
            let remaining = manifest.totalBytes > alreadyWritten ? (manifest.totalBytes - alreadyWritten) : 0
            let required = remaining &+ SynergyWireConstants.diskSpaceSafetyMarginBytes
            if available < required {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("insufficient_space")),
                    notifyPeerReason: "insufficient_space",
                    alreadyOnWriteQueue: true
                )
                return
            }
        }

        let now = clockProvider()
        var snap: TransferProgressSnapshot?
        stateLock.lock()
        guard !rx.isTerminated, receiveSessions[rx.transferId] === rx else {
            stateLock.unlock()
            return
        }
        rx.lifecycle.apply(.manifest)
        rx.lastActivityAt = now
        if manifest.manifestFinal {
            rx.totalFiles = manifest.totalFiles
            rx.totalBytes = manifest.totalBytes
            rx.manifestFinal = true
        } else {
            rx.totalFiles = max(manifest.totalFiles, rx.totalFiles)
            rx.totalBytes = max(manifest.totalBytes, rx.totalBytes)
        }
        if rx.isPaused {
            snap = makeReceiveSnapshotLocked(rx, phase: .paused, speed: 0, eta: nil, finalizedURLs: [])
        } else {
            let (speed, eta) = rx.estimator.record(
                bytesDone: rx.bytesDone,
                totalBytes: rx.totalBytes,
                manifestFinal: rx.manifestFinal,
                at: now
            )
            snap = makeReceiveSnapshotLocked(rx, phase: .active, speed: speed, eta: eta, finalizedURLs: [])
        }
        stateLock.unlock()

        if let snap {
            logXfer(.info, "[XFER #\(rx.transferId)] manifest dir=rx final=\(manifest.manifestFinal ? 1 : 0) files=\(manifest.totalFiles) bytes=\(manifest.totalBytes)")
            emitSnapshot(snap)
        }
    }

    private func allocateChildName(
        preferredName: String,
        isDirectory: Bool,
        parentURL: URL,
        foldedParentPrefix: String,
        rx: ReceiveSession,
        fileManager fm: FileManager
    ) -> String {
        let baseFold = "\(foldedParentPrefix)/\(SynergyPathSanitizer.caseFoldKey(preferredName))"
        let baseCandidateURL = parentURL.appendingPathComponent(preferredName, isDirectory: isDirectory)
        if !rx.allocatedFoldedRelPaths.contains(baseFold) && !fm.fileExists(atPath: baseCandidateURL.path) {
            rx.allocatedFoldedRelPaths.insert(baseFold)
            return preferredName
        }

        let (stem, ext) = SynergyPathSanitizer.splitStemAndExtension(preferredName, isDirectory: isDirectory)
        for index in 1...100_000 {
            let candidate = ext.isEmpty ? "\(stem) (\(index))" : "\(stem) (\(index)).\(ext)"
            let fold = "\(foldedParentPrefix)/\(SynergyPathSanitizer.caseFoldKey(candidate))"
            let candidateURL = parentURL.appendingPathComponent(candidate, isDirectory: isDirectory)
            if !rx.allocatedFoldedRelPaths.contains(fold) && !fm.fileExists(atPath: candidateURL.path) {
                rx.allocatedFoldedRelPaths.insert(fold)
                rx.collisionRenameCount += 1
                return candidate
            }
        }

        let uniqueSuffix = UUID().uuidString.prefix(8)
        let fallback = ext.isEmpty ? "\(stem) (\(uniqueSuffix))" : "\(stem) (\(uniqueSuffix)).\(ext)"
        rx.allocatedFoldedRelPaths.insert("\(foldedParentPrefix)/\(SynergyPathSanitizer.caseFoldKey(fallback))")
        rx.collisionRenameCount += 1
        return fallback
    }

    private func resolveOrAllocateDirectory(
        rawSegments: [String],
        sanitizedSegments: [String],
        depth: Int,
        rx: ReceiveSession,
        fileManager fm: FileManager
    ) -> [String] {
        var mapped: [String] = []
        for level in 0..<depth {
            let rawPrefix = rawSegments[0...level].joined(separator: "/")
            if let existing = rx.incomingDirMappedRel[rawPrefix] {
                mapped = existing
                continue
            }

            if level == 0 {
                let (allocatedRoot, renamed) = SynergyPathSanitizer.allocateUniqueName(
                    preferredName: sanitizedSegments[0],
                    isDirectory: true,
                    usedFoldedNames: &rx.allocatedFoldedRelPaths
                ) { cand in
                    let url = SynergyPathSanitizer.stagingURL(
                        in: rx.destinationDir,
                        rootName: cand,
                        transferId: rx.transferId,
                        isDirectory: true
                    )
                    return fm.fileExists(atPath: url.path)
                }
                if renamed {
                    rx.collisionRenameCount += 1
                }
                let rootKey = SynergyPathSanitizer.caseFoldKey(allocatedRoot)
                let stagedURL = SynergyPathSanitizer.stagingURL(
                    in: rx.destinationDir,
                    rootName: allocatedRoot,
                    transferId: rx.transferId,
                    isDirectory: true
                )
                let created = StagedRootRecord(rootName: allocatedRoot, stagedURL: stagedURL, isDirectory: true)
                rx.stagedRootsByName[rootKey] = created
                rx.stagedRootOrder.append(rootKey)
                mapped = [allocatedRoot]
                rx.incomingDirMappedRel[rawPrefix] = mapped
            } else {
                let rootKey = SynergyPathSanitizer.caseFoldKey(mapped[0])
                var parentURL = rx.stagedRootsByName[rootKey]!.stagedURL
                for seg in mapped.dropFirst() {
                    parentURL = parentURL.appendingPathComponent(seg, isDirectory: true)
                }
                let foldedParentPrefix = mapped.map(SynergyPathSanitizer.caseFoldKey).joined(separator: "/")
                let allocatedChild = allocateChildName(
                    preferredName: sanitizedSegments[level],
                    isDirectory: true,
                    parentURL: parentURL,
                    foldedParentPrefix: foldedParentPrefix,
                    rx: rx,
                    fileManager: fm
                )
                mapped.append(allocatedChild)
                rx.incomingDirMappedRel[rawPrefix] = mapped
            }
        }
        return mapped
    }

    private func handleIncomingTreeEntry(_ entry: FileTreeEntryPayload, rx: ReceiveSession) {
        guard !isReceiveTerminated(rx) else { return }

        guard let rawSegments = SynergyPathSanitizer.validateAndSplitRawSegments(entry.relPath, rejectDriveRelative: false),
              let segments = SynergyPathSanitizer.validateAndSplitRelativePath(entry.relPath, forWindows: false),
              rawSegments.count == segments.count,
              !segments.isEmpty else {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("invalid_path")),
                notifyPeerReason: "invalid_path",
                alreadyOnWriteQueue: true
            )
            return
        }

        let fm = FileManager.default
        do {
            try fm.createDirectory(at: rx.destinationDir, withIntermediateDirectories: true)
        } catch {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("create_destination_failed")),
                notifyPeerReason: "create_destination_failed",
                alreadyOnWriteQueue: true
            )
            return
        }

        let now = clockProvider()
        stateLock.lock()
        if !rx.isTerminated {
            rx.lastActivityAt = now
        }
        stateLock.unlock()

        if entry.kind == "dir" {
            let mapped = resolveOrAllocateDirectory(
                rawSegments: rawSegments,
                sanitizedSegments: segments,
                depth: segments.count,
                rx: rx,
                fileManager: fm
            )
            let rootKey = SynergyPathSanitizer.caseFoldKey(mapped[0])
            var targetURL = rx.stagedRootsByName[rootKey]!.stagedURL
            for seg in mapped.dropFirst() {
                targetURL = targetURL.appendingPathComponent(seg, isDirectory: true)
            }
            do {
                try fm.createDirectory(at: targetURL, withIntermediateDirectories: true)
                rx.receivedDirs += 1
                if entry.mtimeMs > 0 {
                    let date = Date(timeIntervalSince1970: Double(entry.mtimeMs) / 1000.0)
                    try? fm.setAttributes([.modificationDate: date], ofItemAtPath: targetURL.path)
                }
            } catch {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("create_dir_failed")),
                    notifyPeerReason: "create_dir_failed",
                    alreadyOnWriteQueue: true
                )
            }
            return
        }

        guard entry.kind == "file" else {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("unknown_entry_kind")),
                notifyPeerReason: "unknown_entry_kind",
                alreadyOnWriteQueue: true
            )
            return
        }

        let targetURL: URL
        if segments.count == 1 {
            let (allocatedRoot, renamed) = SynergyPathSanitizer.allocateUniqueName(
                preferredName: segments[0],
                isDirectory: false,
                usedFoldedNames: &rx.allocatedFoldedRelPaths
            ) { cand in
                let url = SynergyPathSanitizer.stagingURL(
                    in: rx.destinationDir,
                    rootName: cand,
                    transferId: rx.transferId,
                    isDirectory: false
                )
                return fm.fileExists(atPath: url.path)
            }
            if renamed {
                rx.collisionRenameCount += 1
            }
            let rootKey = SynergyPathSanitizer.caseFoldKey(allocatedRoot)
            let stagedURL = SynergyPathSanitizer.stagingURL(
                in: rx.destinationDir,
                rootName: allocatedRoot,
                transferId: rx.transferId,
                isDirectory: false
            )
            let created = StagedRootRecord(rootName: allocatedRoot, stagedURL: stagedURL, isDirectory: false)
            rx.stagedRootsByName[rootKey] = created
            rx.stagedRootOrder.append(rootKey)
            targetURL = stagedURL
        } else {
            let parentMapped = resolveOrAllocateDirectory(
                rawSegments: rawSegments,
                sanitizedSegments: segments,
                depth: segments.count - 1,
                rx: rx,
                fileManager: fm
            )
            let rootKey = SynergyPathSanitizer.caseFoldKey(parentMapped[0])
            var parentURL = rx.stagedRootsByName[rootKey]!.stagedURL
            for seg in parentMapped.dropFirst() {
                parentURL = parentURL.appendingPathComponent(seg, isDirectory: true)
            }
            let foldedParentPrefix = parentMapped.map(SynergyPathSanitizer.caseFoldKey).joined(separator: "/")
            let allocatedLeaf = allocateChildName(
                preferredName: segments[segments.count - 1],
                isDirectory: false,
                parentURL: parentURL,
                foldedParentPrefix: foldedParentPrefix,
                rx: rx,
                fileManager: fm
            )
            targetURL = parentURL.appendingPathComponent(allocatedLeaf, isDirectory: false)
        }

        do {
            let parentDir = targetURL.deletingLastPathComponent()
            try fm.createDirectory(at: parentDir, withIntermediateDirectories: true)
            // 严禁对同批次已落盘条目执行 removeItem 覆盖
            if fm.fileExists(atPath: targetURL.path) {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("file_collision_unexpected")),
                    notifyPeerReason: "file_collision_unexpected",
                    alreadyOnWriteQueue: true
                )
                return
            }
            guard fm.createFile(atPath: targetURL.path, contents: nil) else {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("create_file_failed")),
                    notifyPeerReason: "create_file_failed",
                    alreadyOnWriteQueue: true
                )
                return
            }
            let handle = try FileHandle(forWritingTo: targetURL)
            let safeExt = Self.safeExtensionKey(fromRelativePath: entry.relPath)
            rx.extensionCounts[safeExt, default: 0] += 1
            rx.openFiles[entry.entryId] = OpenIncomingFile(
                entryId: entry.entryId,
                stagedURL: targetURL,
                expectedSize: entry.sizeBytes,
                posixMode: entry.posixMode,
                mtimeMs: entry.mtimeMs,
                fileHandle: handle
            )
        } catch {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("open_file_failed")),
                notifyPeerReason: "open_file_failed",
                alreadyOnWriteQueue: true
            )
        }
    }

    private func handleIncomingChunk(rx: ReceiveSession, entryId: UInt32, data: Data) {
        guard !isReceiveTerminated(rx) else { return }
        guard let openFile = rx.openFiles[entryId],
              md_transfer_accept_chunk(openFile.bytesWritten, UInt64(data.count), openFile.expectedSize) != 0 else {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("unexpected_chunk_entry")),
                notifyPeerReason: "unexpected_chunk_entry",
                alreadyOnWriteQueue: true
            )
            return
        }

        // 即使处于 .paused 态，对已到达的在途分片照常按序落盘并累加 SHA-256（零丢包无损吸收）
        do {
            try openFile.fileHandle.write(contentsOf: data)
        } catch {
            terminateReceiveSynchronously(
                transferId: rx.transferId,
                phase: .failed(Self.localizedErrorReason("write_failed")),
                notifyPeerReason: "write_failed",
                alreadyOnWriteQueue: true
            )
            return
        }

        openFile.hasher.update(data: data)
        openFile.bytesWritten &+= UInt64(data.count)

        let now = clockProvider()
        var snapshot: TransferProgressSnapshot?
        var progressCtrl: FileTransferControlPayload?
        var throughputLog: String?

        stateLock.lock()
        guard !rx.isTerminated, receiveSessions[rx.transferId] === rx else {
            stateLock.unlock()
            return
        }
        rx.bytesDone &+= UInt64(data.count)
        rx.lastActivityAt = now

        if rx.isPaused {
            // 暂停期间吸收在途分片：更新 bytesDone，但绝不切回 .active、绝不计入 EWMA 速度
            snapshot = makeReceiveSnapshotLocked(rx, phase: .paused, speed: 0, eta: nil, finalizedURLs: [])
        } else {
            let (speed, eta) = rx.estimator.record(
                bytesDone: rx.bytesDone,
                totalBytes: rx.totalBytes,
                manifestFinal: rx.manifestFinal,
                at: now
            )
            if now - rx.lastProgressEmitTime >= SynergyWireConstants.progressReportIntervalSeconds {
                rx.lastProgressEmitTime = now
                snapshot = makeReceiveSnapshotLocked(rx, phase: .active, speed: speed, eta: eta, finalizedURLs: [])
                progressCtrl = FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: FileTransferControlPayload.Action.progress.rawValue,
                    reason: "",
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            }
            if now - rx.lastThroughputLogTime >= Self.throughputLogIntervalSeconds {
                rx.lastThroughputLogTime = now
                let rateStr = Self.formatMbps(bytes: rx.bytesDone, elapsedSeconds: now - rx.startedAt)
                throughputLog = "[XFER #\(rx.transferId)] progress dir=rx done=\(rx.bytesDone)/\(rx.totalBytes) files=\(rx.completedFiles)/\(rx.totalFiles) rate=\(rateStr)MB/s"
            }
        }
        stateLock.unlock()

        if let throughputLog {
            logXfer(.info, throughputLog)
        }
        if let progressCtrl {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: progressCtrl)
        }
        if let snapshot {
            emitSnapshot(snapshot)
        }
    }

    private func handleIncomingStreamEnd(_ end: FileStreamEndPayload, rx: ReceiveSession) {
        guard !isReceiveTerminated(rx) else { return }

        if end.scope == "file" {
            guard let openFile = rx.openFiles.removeValue(forKey: end.entryId) else {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("missing_open_file")),
                    notifyPeerReason: "missing_open_file",
                    alreadyOnWriteQueue: true
                )
                return
            }
            do { try openFile.fileHandle.close() } catch {
                terminateReceiveSynchronously(transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("write_failed")),
                    notifyPeerReason: "write_failed", alreadyOnWriteQueue: true)
                return
            }
            guard end.ok, openFile.bytesWritten == openFile.expectedSize, end.totalBytes == openFile.bytesWritten else {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("source_file_error")),
                    notifyPeerReason: "source_file_error",
                    alreadyOnWriteQueue: true
                )
                return
            }

            let actualSha256 = openFile.hasher.finalize().peerHexLowercased
            guard actualSha256 == end.sha256.lowercased() else {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("sha256_mismatch")),
                    notifyPeerReason: "sha256_mismatch",
                    alreadyOnWriteQueue: true
                )
                return
            }

            if (openFile.posixMode & 0o111) != 0 {
                let desiredMode = mode_t((openFile.posixMode & 0o777) | 0o600)
                _ = Darwin.chmod(openFile.stagedURL.path, desiredMode)
            }
            if openFile.mtimeMs > 0 {
                let date = Date(timeIntervalSince1970: Double(openFile.mtimeMs) / 1000.0)
                try? FileManager.default.setAttributes([.modificationDate: date], ofItemAtPath: openFile.stagedURL.path)
            }

            let now = clockProvider()
            stateLock.lock()
            if !rx.isTerminated {
                rx.completedFiles += 1
                rx.lastActivityAt = now
            }
            stateLock.unlock()
            return
        }

        if end.scope == "transfer" {
            stateLock.lock()
            let consistent = rx.receivedManifest && md_transfer_validate_end(
                rx.bytesDone, Int64(rx.completedFiles), end.totalBytes, Int64(end.totalFiles),
                rx.totalBytes, Int64(rx.totalFiles), rx.manifestFinal ? 1 : 0) != 0
            stateLock.unlock()
            guard end.ok, consistent, rx.openFiles.isEmpty else {
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("incomplete_transfer")),
                    notifyPeerReason: nil,
                    alreadyOnWriteQueue: true
                )
                return
            }

            let fm = FileManager.default
            var finalizedURLs: [URL] = []
            do {
                // 使用共享重命名锁串行执行 resolveCollisionFreeURL + moveItem，杜绝并发同名覆盖
                Self.destinationRenameLock.lock()
                defer { Self.destinationRenameLock.unlock() }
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
                terminateReceiveSynchronously(
                    transferId: rx.transferId,
                    phase: .failed(Self.localizedErrorReason("finalize_move_failed")),
                    notifyPeerReason: nil,
                    alreadyOnWriteQueue: true
                )
                return
            }

            let endNow = clockProvider()
            var snap: TransferProgressSnapshot?
            var terminalCb: ((TransferProgressSnapshot) -> Void)?
            var ackPayload: FileTransferControlPayload?
            var completeLog: String?

            stateLock.lock()
            guard !rx.isTerminated, receiveSessions[rx.transferId] === rx else {
                stateLock.unlock()
                return
            }
            rx.lifecycle.apply(.complete)
            rx.manifestFinal = true
            if end.totalFiles > 0 { rx.totalFiles = end.totalFiles }
            if end.totalBytes > 0 {
                rx.totalBytes = end.totalBytes
                rx.bytesDone = end.totalBytes
            }
            removeReceiveSessionLocked(rx)
            snap = makeReceiveSnapshotLocked(
                rx,
                phase: .completed,
                speed: rx.estimator.ewmaBytesPerSec,
                eta: 0,
                finalizedURLs: finalizedURLs
            )
            completeLog = Self.formatCompleteLog(
                transferId: rx.transferId,
                dir: "rx",
                files: rx.completedFiles,
                dirs: rx.receivedDirs,
                bytes: rx.bytesDone,
                elapsedSeconds: endNow - rx.startedAt,
                renames: rx.collisionRenameCount,
                extCounts: rx.extensionCounts
            )
            terminalCb = rx.onTerminal
            rx.onTerminal = nil
            ackPayload = FileTransferControlPayload(
                transferId: rx.transferId,
                action: FileTransferControlPayload.Action.completeAck.rawValue,
                reason: "",
                bytesDone: rx.bytesDone,
                totalBytes: rx.totalBytes
            )
            stateLock.unlock()

            if let completeLog {
                logXfer(.info, completeLog)
            }
            if let ackPayload {
                _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: ackPayload)
            }
            if let snap {
                emitSnapshot(snap)
                terminalCb?(snap)
            }
        }
    }

    private func isReceiveTerminated(_ rx: ReceiveSession) -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return rx.isTerminated
    }

    private func activeReceiveMatching(transferId: String?, streamId: UInt16) -> ReceiveSession? {
        stateLock.lock()
        defer { stateLock.unlock() }
        let rx: ReceiveSession?
        if let transferId, !transferId.isEmpty {
            rx = receiveSessions[transferId]
        } else if streamId != 0, let mappedId = streamIdToReceiveId[streamId] {
            rx = receiveSessions[mappedId]
        } else {
            rx = nil
        }
        guard let rx, !rx.isTerminated else { return nil }
        if streamId != 0 && rx.streamId != streamId { return nil }
        if let transferId, !transferId.isEmpty, rx.transferId != transferId { return nil }
        return rx
    }

    private func cleanupStaging(for rx: ReceiveSession) {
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
        rx.incomingDirMappedRel.removeAll()
        rx.allocatedFoldedRelPaths.removeAll()
    }

    /// M2 铁律：接收端在 `stateLock` 内**同步**置 `isTerminated = true`、摘除活跃表与 `streamId` 映射、立刻发送 0x2A cancel 与终态快照；
    /// 若当前已在 `rx.writeQueue` 上则就地清理暂存，否则异步派发到 `rx.writeQueue` 关句柄与删除 `.midisplay-part`。
    @discardableResult
    private func terminateReceiveSynchronously(
        transferId: String,
        phase: TransferPhase,
        notifyPeerReason: String?,
        alreadyOnWriteQueue: Bool,
        logReasonCode: String? = nil
    ) -> Bool {
        var matchedRx: ReceiveSession?
        var terminalCb: ((TransferProgressSnapshot) -> Void)?
        var terminalSnap: TransferProgressSnapshot?
        var cancelPayload: FileTransferControlPayload?
        var logLine: String?
        let now = clockProvider()

        stateLock.lock()
        if let rx = receiveSessions[transferId], !rx.isTerminated {
            rx.lifecycle.apply(phase == .cancelled ? .cancel : .fail)
            removeReceiveSessionLocked(rx)
            matchedRx = rx
            terminalCb = rx.onTerminal
            rx.onTerminal = nil
            terminalSnap = makeReceiveSnapshotLocked(rx, phase: phase, speed: 0, eta: nil, finalizedURLs: [])
            let reasonCode = logReasonCode ?? notifyPeerReason ?? ((phase == .cancelled) ? "user_cancelled" : "receive_failed")
            let eventTag = (phase == .cancelled) ? "cancel" : "fail"
            logLine = "[XFER #\(rx.transferId)] \(eventTag) dir=rx reason=\(reasonCode) done=\(rx.bytesDone)/\(rx.totalBytes) elapsed_ms=\(Self.elapsedMs(since: rx.startedAt, now: now))"
            if let notifyPeerReason {
                cancelPayload = FileTransferControlPayload(
                    transferId: rx.transferId,
                    action: FileTransferControlPayload.Action.cancel.rawValue,
                    reason: notifyPeerReason,
                    bytesDone: rx.bytesDone,
                    totalBytes: rx.totalBytes
                )
            }
        }
        stateLock.unlock()

        guard let rx = matchedRx else { return false }

        if let logLine {
            logXfer(.warning, logLine)
        }

        if alreadyOnWriteQueue {
            cleanupStaging(for: rx)
        } else {
            rx.writeQueue.async { [weak self] in
                self?.cleanupStaging(for: rx)
            }
        }

        if let cancelPayload {
            _ = transport.sendControlJSON(msgType: .fileTransferControl, streamId: 0, value: cancelPayload)
        }
        if let terminalSnap {
            emitSnapshot(terminalSnap)
            terminalCb?(terminalSnap)
        }
        return true
    }

    // MARK: - Snapshot 构造（含单调 seq 与 isDragDrop）与错误本地化

    private func nextSequenceLocked(for transferId: String) -> UInt64 {
        let next = (snapshotSequences[transferId] ?? 0) &+ 1
        snapshotSequences[transferId] = next
        return next
    }

    private func makeSendSnapshotLocked(
        _ tx: SendSession,
        phase: TransferPhase,
        speed: Double,
        eta: Double?
    ) -> TransferProgressSnapshot {
        let seq = nextSequenceLocked(for: tx.transferId)
        return TransferProgressSnapshot(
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
            startedAtUptime: tx.startedAt,
            sequence: seq,
            isDragDrop: tx.isDragDrop
        )
    }

    private func makeSendSnapshotPeekLocked(
        _ tx: SendSession,
        phase: TransferPhase,
        speed: Double,
        eta: Double?
    ) -> TransferProgressSnapshot {
        let seq = snapshotSequences[tx.transferId] ?? 0
        return TransferProgressSnapshot(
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
            startedAtUptime: tx.startedAt,
            sequence: seq,
            isDragDrop: tx.isDragDrop
        )
    }

    private func makeReceiveSnapshotLocked(
        _ rx: ReceiveSession,
        phase: TransferPhase,
        speed: Double,
        eta: Double?,
        finalizedURLs: [URL]
    ) -> TransferProgressSnapshot {
        let seq = nextSequenceLocked(for: rx.transferId)
        return TransferProgressSnapshot(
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
            startedAtUptime: rx.startedAt,
            sequence: seq,
            isDragDrop: rx.isDragDrop
        )
    }

    private func makeReceiveSnapshotPeekLocked(
        _ rx: ReceiveSession,
        phase: TransferPhase,
        speed: Double,
        eta: Double?,
        finalizedURLs: [URL]
    ) -> TransferProgressSnapshot {
        let seq = snapshotSequences[rx.transferId] ?? 0
        return TransferProgressSnapshot(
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
            startedAtUptime: rx.startedAt,
            sequence: seq,
            isDragDrop: rx.isDragDrop
        )
    }

    private func emitSnapshot(_ snapshot: TransferProgressSnapshot) {
        onProgressUpdate?(snapshot)
    }

    // MARK: - 脱敏 [XFER] 结构化日志工具（严禁输出真实文件名明文）

    private func logXfer(_ level: AppLogLevel, _ message: String) {
        if let sink = onXferLog {
            sink(level, message)
        } else {
            AppLogger.shared.log(level, category: .peer, message)
        }
    }

    static func safeExtensionKey(fromRelativePath relPath: String) -> String {
        let leaf: Substring
        if let slash = relPath.lastIndex(of: "/") {
            leaf = relPath[relPath.index(after: slash)...]
        } else {
            leaf = Substring(relPath)
        }
        guard let dot = leaf.lastIndex(of: "."), dot > leaf.startIndex else {
            return "(none)"
        }
        let extPart = leaf[leaf.index(after: dot)...]
        guard !extPart.isEmpty else { return "(none)" }
        if extPart.count > 12 {
            return "(other)"
        }
        let lower = extPart.lowercased()
        for scalar in lower.unicodeScalars {
            let isAlphaNum = (scalar.value >= 48 && scalar.value <= 57)
                || (scalar.value >= 97 && scalar.value <= 122)
            if !isAlphaNum {
                return "(other)"
            }
        }
        return ".\(lower)"
    }

    static func formatTopExtensions(_ counts: [String: Int], maxItems: Int = 5) -> String {
        guard !counts.isEmpty else { return "none" }
        let sorted = counts.sorted { lhs, rhs in
            if lhs.value != rhs.value { return lhs.value > rhs.value }
            return lhs.key < rhs.key
        }
        return sorted.prefix(maxItems).map { "\($0.key):\($0.value)" }.joined(separator: ",")
    }

    static func elapsedMs(since start: TimeInterval, now: TimeInterval) -> Int64 {
        max(0, Int64(((now - start) * 1000.0).rounded()))
    }

    static func formatMbps(bytes: UInt64, elapsedSeconds: TimeInterval) -> String {
        let secs = max(0.001, elapsedSeconds)
        let mbps = (Double(bytes) / 1_048_576.0) / secs
        return String(format: "%.2f", locale: Locale(identifier: "en_US_POSIX"), mbps)
    }

    private static func formatCompleteLog(
        transferId: String,
        dir: String,
        files: Int,
        dirs: Int,
        bytes: UInt64,
        elapsedSeconds: TimeInterval,
        renames: Int,
        extCounts: [String: Int]
    ) -> String {
        let ms = max(0, Int64((elapsedSeconds * 1000.0).rounded()))
        let avg = formatMbps(bytes: bytes, elapsedSeconds: elapsedSeconds)
        let exts = formatTopExtensions(extCounts)
        return "[XFER #\(transferId)] complete dir=\(dir) files=\(files) dirs=\(dirs) bytes=\(bytes) elapsed_ms=\(ms) avg=\(avg)MB/s renames=\(renames) exts=\(exts)"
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
        case "disconnected", "bulk_disconnected":
            return "传输通道已断开"
        case "manifest_timeout":
            return "等待对端文件清单超时（8 秒未响应）"
        case "stall_timeout":
            return "传输长时间停滞超时（20 秒无新数据）"
        case "too_many_concurrent_transfers":
            return "当前并发传输任务已达上限（最多 4 路活跃 / 8 路总计）"
        case "user_cancelled":
            return "已取消传输"
        default:
            return "文件传输失败（\(reason)）"
        }
    }
}
