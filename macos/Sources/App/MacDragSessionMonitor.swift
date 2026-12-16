import AppKit
import Darwin
import Foundation

// MARK: - 护栏一 & 三：macOS 源端无感起拖异步探测监控器（独立内存域、0 EventTap 阻塞、0 剪贴板污染、10× 按放防风暴）

@MainActor
final class MacDragSessionMonitor: LocalDragLifecycleSink {
    private nonisolated static let maxTopProbeEntries = 64
    private nonisolated static let promisedPasteboardTypes: Set<String> = [
        "com.apple.pasteboard.promised-file-url",
        "com.apple.pasteboard.promised-file-content-type",
        "NSFilesPromisePboardType",
        "com.apple.NSFilePromiseItemMetaData",
    ]

    /// 供 `SoftKvmController` 订阅：当本机拖拽文件探测完成或缓存复用时同步更新门户浮标样式。
    var onOverlayCandidateChanged: (@MainActor (LocalDragCandidateIndex?) -> Void)?

    private var coordinator = LocalDragProbeCoordinator()
    private let dragIndexQueue = DispatchQueue(label: "com.midisplay.drag.index", qos: .userInitiated)
    private let probeStateBox = BackgroundProbeStateBox()

    /// 仅在 `dragIndexQueue` 串行队列内读写的轻量状态箱（彻底隔离主线程/EventTap 与 `.drag` Pasteboard IPC）。
    private final class BackgroundProbeStateBox: @unchecked Sendable {
        private let lock = NSLock()
        private var activeGestureId: UInt64 = 0
        private var baselineByGesture: (gestureId: UInt64, changeCount: Int)?
        private var resolvedGestureId: UInt64 = 0

        func setActiveGesture(_ gestureId: UInt64) {
            lock.lock()
            activeGestureId = gestureId
            baselineByGesture = nil
            resolvedGestureId = 0
            lock.unlock()
        }

        func clearActiveGesture(_ gestureId: UInt64?) {
            lock.lock()
            if gestureId == nil || activeGestureId == gestureId {
                activeGestureId = 0
                baselineByGesture = nil
                resolvedGestureId = 0
            }
            lock.unlock()
        }

        func isStillActive(_ gestureId: UInt64) -> Bool {
            lock.lock()
            defer { lock.unlock() }
            return activeGestureId == gestureId && gestureId != 0
        }

        func recordBaseline(gestureId: UInt64, changeCount: Int) {
            lock.lock()
            if activeGestureId == gestureId {
                baselineByGesture = (gestureId, changeCount)
            }
            lock.unlock()
        }

        func baseline(for gestureId: UInt64) -> Int? {
            lock.lock()
            defer { lock.unlock() }
            guard let entry = baselineByGesture, entry.gestureId == gestureId else {
                return nil
            }
            return entry.changeCount
        }

        func tryMarkResolved(_ gestureId: UInt64) -> Bool {
            lock.lock()
            defer { lock.unlock() }
            guard activeGestureId == gestureId, resolvedGestureId != gestureId else {
                return false
            }
            resolvedGestureId = gestureId
            return true
        }
    }

    // MARK: - LocalDragLifecycleSink（<5µs 非阻塞单向入口）

    func onLocalMouseDown(gestureId: UInt64) {
        let action = coordinator.onLocalMouseDown(gestureId: gestureId)
        probeStateBox.setActiveGesture(gestureId)
        if case .captureBaselineAsync(let gid) = action {
            let box = probeStateBox
            dragIndexQueue.async { [weak self] in
                guard box.isStillActive(gid) else { return }
                let dragPb = NSPasteboard(name: .drag)
                let baseline = dragPb.changeCount
                box.recordBaseline(gestureId: gid, changeCount: baseline)
                DispatchQueue.main.async { [weak self] in
                    self?.coordinator.recordBaseline(gestureId: gid, changeCount: baseline)
                }
            }
        }
    }

    func onLocalDragThresholdMet(gestureId: UInt64, isTriggerArmed: Bool) {
        let action = coordinator.evaluate(
            gestureId: gestureId,
            isLocalDragThresholdMet: true,
            isTriggerArmed: isTriggerArmed
        )
        handleCoordinatorAction(action)
    }

    func onTriggerArmedChanged(
        gestureId: UInt64?,
        isLocalDragThresholdMet: Bool,
        isTriggerArmed: Bool
    ) {
        let action = coordinator.evaluate(
            gestureId: gestureId,
            isLocalDragThresholdMet: isLocalDragThresholdMet,
            isTriggerArmed: isTriggerArmed
        )
        handleCoordinatorAction(action)
    }

    func onLocalMouseUpWithoutCross(gestureId: UInt64) {
        let action = coordinator.onLocalMouseUpWithoutCross(gestureId: gestureId)
        probeStateBox.clearActiveGesture(gestureId)
        handleCoordinatorAction(action)
    }

    func promoteOnSeamCrossed(gestureId: UInt64, sessionId: UInt32) -> LocalDragCandidateIndex? {
        _ = sessionId
        return coordinator.promoteOnSeamCrossed(gestureId: gestureId)
    }

    func cachedCandidate(for gestureId: UInt64) -> LocalDragCandidateIndex? {
        coordinator.candidate(for: gestureId)
    }

    func cancelActiveGesture() {
        coordinator.resetAll()
        probeStateBox.clearActiveGesture(nil)
        onOverlayCandidateChanged?(nil)
    }

    // MARK: - 协调动作分发与后台单次非递归 `.drag` 探测

    private func handleCoordinatorAction(_ action: LocalDragProbeCoordinator.Action) {
        switch action {
        case .none, .captureBaselineAsync:
            break

        case .reuseCachedOverlay(let candidate):
            // 10× 按放防风暴：纯内存 O(1) 复用，0 磁盘 IO / 0 IPC / 0 剪贴板变动
            onOverlayCandidateChanged?(candidate)

        case .hideOverlay:
            onOverlayCandidateChanged?(nil)

        case .startProbeAsync(let gestureId, let expectedBaseline):
            let box = probeStateBox
            dragIndexQueue.async { [weak self] in
                self?.runSingleGestureProbeOnBackgroundQueue(
                    gestureId: gestureId,
                    fallbackBaseline: expectedBaseline,
                    attempt: 0,
                    box: box
                )
            }
        }
    }

    private nonisolated func runSingleGestureProbeOnBackgroundQueue(
        gestureId: UInt64,
        fallbackBaseline: Int?,
        attempt: Int,
        box: BackgroundProbeStateBox
    ) {
        guard box.isStillActive(gestureId) else { return }

        let dragPb = NSPasteboard(name: .drag)
        let baseline = box.baseline(for: gestureId) ?? fallbackBaseline
        let currentCount = dragPb.changeCount

        // 仅当 `.drag` Pasteboard changeCount 在本次手势 leftMouseDown 后发生变化时，才认定发生了新的 OS 拖拽会话。
        // Finder 在收到 leftMouseDragged 后异步调用 beginDraggingSession，可能落后主控 CGEventTap 几毫秒，
        // 因此在同一手势内允许最多 2 次极轻量非阻塞延迟复检（+35ms / +90ms），绝不因触发键反复按放重入。
        guard let baseline else {
            finishBackgroundProbe(gestureId: gestureId, candidate: nil, box: box)
            return
        }

        if currentCount == baseline {
            let retryDelaysMs = [35, 55]
            if attempt < retryDelaysMs.count {
                let delayMs = retryDelaysMs[attempt]
                dragIndexQueue.asyncAfter(deadline: .now() + .milliseconds(delayMs)) { [weak self] in
                    self?.runSingleGestureProbeOnBackgroundQueue(
                        gestureId: gestureId,
                        fallbackBaseline: baseline,
                        attempt: attempt + 1,
                        box: box
                    )
                }
                return
            }
            finishBackgroundProbe(gestureId: gestureId, candidate: nil, box: box)
            return
        }

        let candidate = Self.inspectDragPasteboardNonBlocking(dragPb: dragPb, gestureId: gestureId)
        finishBackgroundProbe(gestureId: gestureId, candidate: candidate, box: box)
    }

    private nonisolated func finishBackgroundProbe(
        gestureId: UInt64,
        candidate: LocalDragCandidateIndex?,
        box: BackgroundProbeStateBox
    ) {
        guard box.tryMarkResolved(gestureId) else { return }
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            if let readyCandidate = self.coordinator.completeProbe(gestureId: gestureId, candidate: candidate) {
                self.onOverlayCandidateChanged?(readyCandidate)
            }
        }
    }

    /// 在后台串行队列中一次性只读探测 `NSPasteboard(name: .drag)`：
    /// - 严格隔离 `NSPasteboard.general`（绝不读写通用剪贴板）；
    /// - 仅以 `[.urlReadingFileURLsOnly: true]` 读取已存在本地文件 URL 并归一化 `file:///.file/id=...`；
    /// - 显式跳过未落盘 `com.apple.pasteboard.promised-file-url`（绝不触发 Promise 落盘）；
    /// - 仅对顶层前 64 项执行单次非递归 `lstat` 构建 `RemoteFileTopEntry` 与 `DragFileIconKind`。
    private nonisolated static func inspectDragPasteboardNonBlocking(
        dragPb: NSPasteboard,
        gestureId: UInt64
    ) -> LocalDragCandidateIndex? {
        let typeNames = Set((dragPb.types ?? []).map(\.rawValue))
        let urlReadOptions: [NSPasteboard.ReadingOptionKey: Any] = [
            .urlReadingFileURLsOnly: true,
        ]
        let rawURLs = (dragPb.readObjects(forClasses: [NSURL.self], options: urlReadOptions) as? [URL]) ?? []

        var normalizedURLs: [URL] = []
        var seenPaths = Set<String>()
        normalizedURLs.reserveCapacity(rawURLs.count)

        for raw in rawURLs {
            guard raw.isFileURL else { continue }
            // 归一化 Finder 的 file:///.file/id=... 引用 URL 为真实标准化路径 URL
            let resolved = ((raw as NSURL).filePathURL ?? raw).standardizedFileURL
            let path = resolved.path
            guard !path.isEmpty, seenPaths.insert(path).inserted else { continue }
            normalizedURLs.append(resolved)
        }

        if normalizedURLs.isEmpty {
            let hasPromisedType = !typeNames.isDisjoint(with: promisedPasteboardTypes)
            if hasPromisedType {
                return LocalDragCandidateIndex(
                    gestureId: gestureId,
                    fileURLs: [],
                    topEntries: [],
                    authorizedRoots: [],
                    iconKind: .generic,
                    itemCount: 0,
                    hasDirectories: false,
                    knownBytes: 0,
                    isUnsupportedPromise: true
                )
            }
            return nil
        }

        // 仅对顶层前 64 项执行单次非递归 lstat（绝不遍历子目录、绝不读文件内容）
        var topEntries: [RemoteFileTopEntry] = []
        var authorizedRoots: [AuthorizedFileRoot] = []
        var validFileURLs: [URL] = []
        var usedNames = Set<String>()
        var hasDirectories = false
        var knownBytes: UInt64 = 0

        let probedSlice = normalizedURLs.prefix(maxTopProbeEntries)
        topEntries.reserveCapacity(probedSlice.count)
        authorizedRoots.reserveCapacity(probedSlice.count)
        validFileURLs.reserveCapacity(normalizedURLs.count)

        for url in probedSlice {
            var lst = stat()
            guard Darwin.lstat(url.path, &lst) == 0 else { continue }

            var effectiveStat = lst
            var modeType = lst.st_mode & S_IFMT
            if modeType == S_IFLNK {
                var targetStat = stat()
                guard Darwin.stat(url.path, &targetStat) == 0 else { continue }
                effectiveStat = targetStat
                modeType = targetStat.st_mode & S_IFMT
            }

            let isDir = (modeType == S_IFDIR)
            let isReg = (modeType == S_IFREG)
            guard isDir || isReg else { continue }

            let rawBaseName = url.lastPathComponent
            let cleanBase = SynergyPathSanitizer.sanitizeFilenameComponent(rawBaseName, forWindows: false) ?? "Item"
            var uniqueName = cleanBase
            if usedNames.contains(uniqueName) {
                var idx = 1
                while usedNames.contains("\(cleanBase) (\(idx))") {
                    idx += 1
                }
                uniqueName = "\(cleanBase) (\(idx))"
            }
            usedNames.insert(uniqueName)

            let sizeBytes: UInt64 = isDir ? 0 : UInt64(max(0, effectiveStat.st_size))
            if isDir {
                hasDirectories = true
            } else {
                knownBytes &+= sizeBytes
            }

            validFileURLs.append(url)
            topEntries.append(RemoteFileTopEntry(
                name: uniqueName,
                isDir: isDir,
                sizeBytes: sizeBytes
            ))
            authorizedRoots.append(AuthorizedFileRoot(
                indexName: uniqueName,
                localURL: url,
                isDirectory: isDir,
                knownSizeBytes: sizeBytes
            ))
        }

        // 若拖拽总数超过 64 项，保留后续未 stat 的 URL 供真正跨过接缝晋升时按需补全授权根
        if normalizedURLs.count > maxTopProbeEntries {
            validFileURLs.append(contentsOf: normalizedURLs.dropFirst(maxTopProbeEntries))
        }

        guard !topEntries.isEmpty else {
            let hasPromisedType = !typeNames.isDisjoint(with: promisedPasteboardTypes)
            if hasPromisedType {
                return LocalDragCandidateIndex(
                    gestureId: gestureId,
                    fileURLs: [],
                    topEntries: [],
                    authorizedRoots: [],
                    iconKind: .generic,
                    itemCount: 0,
                    hasDirectories: false,
                    knownBytes: 0,
                    isUnsupportedPromise: true
                )
            }
            return nil
        }

        let iconKind = resolveDragFileIconKind(items: topEntries)
        return LocalDragCandidateIndex(
            gestureId: gestureId,
            fileURLs: validFileURLs,
            topEntries: topEntries,
            authorizedRoots: authorizedRoots,
            iconKind: iconKind,
            itemCount: validFileURLs.count,
            hasDirectories: hasDirectories,
            knownBytes: knownBytes,
            isUnsupportedPromise: false
        )
    }
}
