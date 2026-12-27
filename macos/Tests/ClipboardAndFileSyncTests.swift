import CoreGraphics
import CryptoKit
import Darwin
import Foundation

private struct ClipFileTestError: Error, CustomStringConvertible {
    let description: String
}

private func cfExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw ClipFileTestError(description: message)
    }
}

private func cfExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ClipFileTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

/// 内存双端回环传输器（支持可选帧拦截/篡改以测试 SHA-256 校验失败回滚）
private final class LoopbackSynergyTransport: SynergyTransport {
    weak var peerEngine: ClipboardSyncEngine?
    var isControlConnected: Bool = true
    var isBulkConnected: Bool = true

    private let lock = NSLock()
    var sentControlFrames: [(PeerMessageType, UInt16, Data)] = []
    var sentBulkFrames: [(PeerMessageType, UInt16, Data)] = []
    var bulkPayloadInterceptor: ((PeerMessageType, UInt16, Data) -> Data)?

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        guard isControlConnected else { return false }
        lock.lock()
        sentControlFrames.append((msgType, streamId, payload))
        lock.unlock()
        peerEngine?.handleIncomingControlFrame(msgType: msgType, streamId: streamId, payload: payload)
        return true
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        guard isBulkConnected else { return false }
        let finalPayload = bulkPayloadInterceptor?(msgType, streamId, payload) ?? payload
        lock.lock()
        sentBulkFrames.append((msgType, streamId, finalPayload))
        lock.unlock()
        peerEngine?.handleIncomingBulkFrame(msgType: msgType, streamId: streamId, payload: finalPayload)
        return true
    }
}

/// 基于真实 `PeerBulkScheduler` 的内存回环传输器（支持可选步进/延迟以精确验证 P0/P1/P2 优先级抢占、DRR、暂停撤回与取消竞态）
private final class ScheduledLoopbackSynergyTransport: SynergyTransport {
    weak var peerFileStream: FileStreamEngine?
    weak var peerClipboard: ClipboardSyncEngine?

    private let stateLock = NSLock()
    private var _isControlConnected: Bool = true
    private var _isBulkConnected: Bool = true

    var isControlConnected: Bool {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _isControlConnected
        }
        set {
            stateLock.lock()
            _isControlConnected = newValue
            stateLock.unlock()
        }
    }

    var isBulkConnected: Bool {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _isBulkConnected
        }
        set {
            stateLock.lock()
            _isBulkConnected = newValue
            stateLock.unlock()
            if !newValue {
                scheduler.close()
            }
        }
    }

    var sentControlFrames: [(PeerMessageType, UInt16, Data)] = []
    var sentBulkFrames: [PeerBulkFrame] = []
    /// 每次写入 Bulk 帧前的钩子（可用于模拟网络限速或确定性门控测试）
    var onBeforeDeliverBulkFrame: ((PeerBulkFrame) -> Void)?

    private(set) var scheduler: PeerBulkScheduler!
    private let controlDeliveryQueue = DispatchQueue(label: "com.midisplay.test.loopback.ctrl", qos: .utility)

    init(maxQueuedFramesPerStream: Int = 2) {
        self.scheduler = PeerBulkScheduler(
            maxQueuedFramesPerStream: maxQueuedFramesPerStream,
            autoStartWriter: true
        ) { [weak self] frame in
            guard let self, self.isBulkConnected else { return false }
            self.onBeforeDeliverBulkFrame?(frame)
            guard self.isBulkConnected else { return false }
            self.stateLock.lock()
            self.sentBulkFrames.append(frame)
            self.stateLock.unlock()
            if let clip = self.peerClipboard {
                clip.handleIncomingBulkFrame(msgType: frame.msgType, streamId: frame.streamId, payload: frame.payload)
            } else {
                self.peerFileStream?.handleIncomingBulkFrame(
                    msgType: frame.msgType,
                    streamId: frame.streamId,
                    payload: frame.payload
                )
            }
            return true
        }
    }

    deinit {
        scheduler.close()
    }

    var hasPendingHighPriorityBulk: Bool {
        scheduler.hasPendingHighPriorityBulk
    }

    var activeBulkFileStreamCount: Int {
        scheduler.activeBulkFileStreamCount
    }

    @discardableResult
    func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        guard isControlConnected else { return false }
        stateLock.lock()
        sentControlFrames.append((msgType, streamId, payload))
        stateLock.unlock()
        // 异步投递 Control 帧，模拟真实网络信道解耦（避免同线程同步递归）
        controlDeliveryQueue.async { [weak self] in
            guard let self else { return }
            if let clip = self.peerClipboard {
                clip.handleIncomingControlFrame(msgType: msgType, streamId: streamId, payload: payload)
            } else {
                self.peerFileStream?.handleIncomingControlFrame(msgType: msgType, payload: payload)
            }
        }
        return true
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
        sendBulk(msgType: msgType, streamId: streamId, payload: payload, priority: PeerBulkPriority.defaultPriority(for: msgType))
    }

    @discardableResult
    func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data, priority: PeerBulkPriority) -> Bool {
        sendBulkScheduled(msgType: msgType, streamId: streamId, payload: payload, priority: priority) == .enqueued
    }

    @discardableResult
    func sendBulkScheduled(
        msgType: PeerMessageType,
        streamId: UInt16,
        payload: Data,
        priority: PeerBulkPriority
    ) -> PeerBulkEnqueueResult {
        guard isBulkConnected else { return .disconnected }
        let frame = PeerBulkFrame(
            msgType: msgType,
            streamId: streamId,
            payload: payload,
            priority: priority
        )
        return scheduler.enqueue(frame)
    }

    func purgeBulkStream(streamId: UInt16) {
        scheduler.purgeBulkStream(streamId: streamId)
    }

    @discardableResult
    func suspendBulkStream(streamId: UInt16) -> [PeerBulkFrame] {
        scheduler.suspendBulkStream(streamId: streamId)
    }

    func resumeBulkStream(streamId: UInt16) {
        scheduler.resumeBulkStream(streamId: streamId)
    }

    func closeScheduler() {
        scheduler.close()
    }
}

private func waitUntil(timeoutSeconds: TimeInterval = 5.0, pollInterval: TimeInterval = 0.005, _ condition: () -> Bool) -> Bool {
    let deadline = Date().addingTimeInterval(timeoutSeconds)
    while Date() < deadline {
        if condition() { return true }
        Thread.sleep(forTimeInterval: pollInterval)
    }
    return condition()
}

private func makePatternData(count: Int, mul: Int, add: Int) -> Data {
    var bytes = [UInt8](repeating: 0, count: count)
    for i in 0..<count {
        bytes[i] = UInt8((i &* mul &+ add) & 0xFF)
    }
    return Data(bytes)
}

func runClipboardAndFileSyncTests() {
    print("Clipboard & File Streaming Synergy:")
    var passed = 0
    var failed = 0

    func test(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    // 1. Wire Contract enum byte alignment (0x20..0x2A)
    test("Wire Contract v1 消息号 0x20..0x2A 与 FileChunkCodec 字节级对齐") {
        try cfExpectEqual(PeerMessageType.clipboardText.rawValue, 0x20)
        try cfExpectEqual(PeerMessageType.clipboardBlobStart.rawValue, 0x21)
        try cfExpectEqual(PeerMessageType.clipboardBlobChunk.rawValue, 0x22)
        try cfExpectEqual(PeerMessageType.clipboardBlobEnd.rawValue, 0x23)
        try cfExpectEqual(PeerMessageType.remoteFileIndex.rawValue, 0x24)
        try cfExpectEqual(PeerMessageType.filePullRequest.rawValue, 0x25)
        try cfExpectEqual(PeerMessageType.fileStreamManifest.rawValue, 0x26)
        try cfExpectEqual(PeerMessageType.fileTreeEntry.rawValue, 0x27)
        try cfExpectEqual(PeerMessageType.fileChunkData.rawValue, 0x28)
        try cfExpectEqual(PeerMessageType.fileStreamEnd.rawValue, 0x29)
        try cfExpectEqual(PeerMessageType.fileTransferControl.rawValue, 0x2A)

        let body = Data([0xDE, 0xAD, 0xBE, 0xEF])
        let encoded = FileChunkCodec.encode(entryId: 0x0102_0304, data: body)
        try cfExpectEqual(encoded.prefix(4), Data([0x01, 0x02, 0x03, 0x04]))
        let decoded = FileChunkCodec.decode(encoded)
        try cfExpectEqual(decoded?.entryId, 0x0102_0304)
        try cfExpectEqual(decoded?.bytes, body)
        try cfExpect(FileChunkCodec.decode(Data([1, 2, 3])) == nil, "short payload must fail")
    }

    test("Clipboard clock restart and reconnect without copying stale content") {
        let a = LoopbackSynergyTransport()
        let b = LoopbackSynergyTransport()
        let restarted = ClipboardSyncEngine(localHostId: "mac", transport: a)
        let survivor = ClipboardSyncEngine(localHostId: "win", transport: b)
        a.peerEngine = survivor
        b.peerEngine = restarted
        let types = ["public.utf8-plain-text"]
        survivor.observeClock(1_800_000_000_000)
        restarted.observeClock(survivor.clockWatermark)
        try cfExpectEqual(restarted.logicalClock, 0)
        try cfExpect(a.sentControlFrames.isEmpty)
        try cfExpect(restarted.handleLocalCopy(changeCount: 1, pasteboardTypes: types, payload: .plainText("first")))
        try cfExpectEqual(survivor.logicalClock, 1_800_000_000_001)
        try cfExpect(survivor.handleLocalCopy(changeCount: 2, pasteboardTypes: types, payload: .plainText("reply")))
        try cfExpectEqual(restarted.logicalClock, 1_800_000_000_002)
        restarted.handleTransportDisconnected()
        restarted.observeClock(1_800_000_000_010)
        restarted.observeClock(1)
        restarted.observeClock(UInt64.max)
        try cfExpect(restarted.handleLocalCopy(changeCount: 3, pasteboardTypes: types, payload: .plainText("重连")))
        try cfExpectEqual(survivor.logicalClock, 1_800_000_000_011)
        try cfExpect(survivor.handleLocalCopy(changeCount: 4, pasteboardTypes: types, payload: .plainText("return")))
        try cfExpectEqual(restarted.logicalClock, 1_800_000_000_012)
    }

    test("Re-enable after missed copies observes only the clock and sends the first new copy") {
        let a = LoopbackSynergyTransport()
        let b = LoopbackSynergyTransport()
        let mac = ClipboardSyncEngine(localHostId: "mac", transport: a)
        let win = ClipboardSyncEngine(localHostId: "win", transport: b)
        a.peerEngine = win
        b.peerEngine = mac
        var writes: [String] = []
        mac.onApplyRemoteText = { text, _ in writes.append(text) }
        mac.isEnabled = false
        for i in 1...3 {
            try cfExpect(win.handleLocalCopy(changeCount: i, pasteboardTypes: [], payload: .plainText("off-\(i)")))
        }
        mac.isEnabled = true
        try cfExpectEqual(mac.logicalClock, 0)
        try cfExpect(writes.isEmpty && a.sentControlFrames.isEmpty)
        try cfExpect(mac.handleLocalCopy(changeCount: 4, pasteboardTypes: [], payload: .plainText("first")))
        try cfExpectEqual(win.logicalClock, 4)
        try cfExpectEqual(win.currentOriginHostId, "mac")
    }

    test("A deliberate re-copy is distinct from a pasteboard self-write") {
        let tx = LoopbackSynergyTransport()
        let engine = ClipboardSyncEngine(localHostId: "mac", transport: tx)
        engine.markLocalSelfWrite(changeCount: 42)
        for count in [42, 42, 43, 44] {
            let sent = engine.handleLocalCopy(changeCount: count, pasteboardTypes: [], payload: .plainText("repeat"))
            try cfExpectEqual(sent, count != 42)
        }
        try cfExpectEqual(tx.sentControlFrames.count, 2)
    }

    test("Invalid clock jumps cannot poison the next copy or wrap the counter") {
        let engine = ClipboardSyncEngine(localHostId: "mac", transport: LoopbackSynergyTransport())
        for clock: UInt64 in [UInt64.max, 1 << 53, (1 << 53) - 1, (1 << 42) + 1] {
            engine.observeClock(clock)
            let msg = ClipboardTextPayload(clock: clock, originHostId: "win", text: "invalid")
            engine.handleIncomingControlFrame(msgType: .clipboardText, streamId: 0, payload: try JSONEncoder().encode(msg))
        }
        try cfExpectEqual(engine.clockWatermark, 0)
        try cfExpect(engine.handleLocalCopy(changeCount: 1, pasteboardTypes: [], payload: .plainText("ok")))
        try cfExpectEqual(engine.logicalClock, 1)
    }

    test("A disabled, disconnected or mismatched clipboard blob cannot finish later") {
        let engine = ClipboardSyncEngine(localHostId: "mac", transport: LoopbackSynergyTransport())
        let data = Data([1, 2, 3])
        let start = ClipboardBlobStartPayload(clock: 1, originHostId: "win", mime: "image/png",
                                             totalBytes: 3, sha256: SHA256.hash(data: data).peerHexLowercased)
        for i in 0...3 {
            engine.handleIncomingBulkFrame(msgType: .clipboardBlobStart, streamId: 7, payload: try JSONEncoder().encode(start))
            engine.handleIncomingBulkFrame(msgType: .clipboardBlobChunk, streamId: 7, payload: data)
            if i == 0 {
                engine.isEnabled = false
                engine.isEnabled = true
            } else if i == 1 {
                engine.handleTransportDisconnected()
            } else if i == 3 {
                engine.handleIncomingBulkFrame(msgType: .clipboardBlobStart, streamId: 7, payload: Data("{}".utf8))
            }
            let end = ClipboardBlobEndPayload(clock: i == 2 ? 2 : 1, ok: true)
            engine.handleIncomingBulkFrame(msgType: .clipboardBlobEnd, streamId: 7, payload: try JSONEncoder().encode(end))
            try cfExpectEqual(engine.currentState, .none)
        }
    }

    test("Clock gate accepts only the current refresh and supports a legacy timeout") {
        var gate = ClipboardClockGate()
        gate.startSession()
        try cfExpect(gate.isWaiting && gate.receiveHello(reply: nil))
        try cfExpect(!gate.receiveHello(reply: nil))
        gate.requestRefresh(41)
        gate.requestRefresh(42)
        try cfExpect(!gate.receiveHello(reply: 41))
        try cfExpect(!gate.receiveHello(reply: nil) && gate.isWaiting)
        try cfExpect(gate.receiveHello(reply: 42))
        try cfExpect(!gate.isWaiting && !gate.receiveHello(reply: 42))
        gate.requestRefresh(43)
        gate.cancel()
        try cfExpect(!gate.isWaiting && !gate.receiveHello(reply: 43))
    }

    test("Topology clock fields are optional, bounded and do not round fractional clocks") {
        var hello = PeerHostTopology(hostId: "win", hostName: "peer", os: "windows", activeDisplayCount: 0, displays: [])
        let legacy = try JSONEncoder().encode(hello)
        try cfExpectEqual(try JSONDecoder().decode(PeerHostTopology.self, from: legacy), hello)
        hello.clipboardClock = 0
        hello.clipboardClockRequest = PeerHostTopology.maxClipboardClock
        try cfExpectEqual(try JSONDecoder().decode(PeerHostTopology.self, from: JSONEncoder().encode(hello)), hello)
        hello.clipboardClockRequest = nil
        hello.clipboardClockReply = 42
        try cfExpectEqual(try JSONDecoder().decode(PeerHostTopology.self, from: JSONEncoder().encode(hello)), hello)
        for value in ["-1", "1.5", "1.0000000000000001", "4398046511103.9999", "9007199254740992", "true", "\"3\""] {
            let data = Data((String(decoding: legacy.dropLast(), as: UTF8.self)
                + ",\"clipboardClock\":\(value),\"clipboardClockReply\":\(value),\"clipboardClockRequest\":0}").utf8)
            let parsed = try JSONDecoder().decode(PeerHostTopology.self, from: data)
            try cfExpect(parsed.clipboardClock == nil && parsed.clipboardClockReply == nil && parsed.clipboardClockRequest == nil)
            try cfExpectEqual(parsed.hostId, "win")
        }
    }

    test("A Hello does not suppress in-flight content and queued writes expire on toggle or replacement") {
        let engine = ClipboardSyncEngine(localHostId: "mac", transport: LoopbackSynergyTransport())
        var accepted: [UInt64] = []
        engine.onApplyRemoteText = { _, version in accepted.append(version) }
        try cfExpect(engine.observeClock(120))
        try cfExpect(engine.observeClock(80))
        for clock: UInt64 in [101, 102, 100] {
            let msg = ClipboardTextPayload(clock: clock, originHostId: "win", text: "in-flight")
            engine.handleIncomingControlFrame(msgType: .clipboardText, streamId: 0, payload: try JSONEncoder().encode(msg))
        }
        try cfExpectEqual(accepted.count, 2)
        try cfExpect(!engine.isCurrentRevision(accepted[0]) && engine.isCurrentRevision(accepted[1]))
        engine.isEnabled = false
        let file = RemoteFileIndexPayload.clearedIndex(clock: 130, originHostId: "win")
        engine.handleIncomingControlFrame(msgType: .remoteFileIndex, streamId: 0, payload: try JSONEncoder().encode(file))
        let blob = ClipboardBlobStartPayload(clock: 140, originHostId: "win", mime: "image/png", totalBytes: 4, sha256: "")
        engine.handleIncomingBulkFrame(msgType: .clipboardBlobStart, streamId: 1, payload: try JSONEncoder().encode(blob))
        engine.isEnabled = true
        try cfExpect(!engine.isCurrentRevision(accepted[1]))
        try cfExpectEqual(engine.logicalClock, 102)
        try cfExpectEqual(engine.clockWatermark, 140)
        try cfExpect(engine.handleLocalCopy(changeCount: 1, pasteboardTypes: [], payload: .plainText("fresh")))
        try cfExpectEqual(engine.logicalClock, 141)
        let final = ClipboardTextPayload(clock: 142, originHostId: "win", text: "pending")
        engine.handleIncomingControlFrame(msgType: .clipboardText, streamId: 0, payload: try JSONEncoder().encode(final))
        try cfExpectEqual(accepted.count, 3)
        engine.handleControlSessionReplaced()
        try cfExpect(!engine.isCurrentRevision(accepted[2]))
    }

    test("Clock saturation never emits duplicate versions") {
        let tx = LoopbackSynergyTransport()
        let engine = ClipboardSyncEngine(localHostId: "mac", transport: tx)
        while engine.clockWatermark < PeerHostTopology.maxClipboardClock {
            let next = min(engine.clockWatermark + (1 << 42), PeerHostTopology.maxClipboardClock)
            try cfExpect(engine.observeClock(next))
            try cfExpectEqual(engine.clockWatermark, next)
        }
        try cfExpect(!engine.handleLocalCopy(changeCount: 1, pasteboardTypes: [], payload: .plainText("saturated")))
        try cfExpect(tx.sentControlFrames.isEmpty)
    }

    // 2. Last-Copy-Wins, self-write suppression, privacy filter, and RemoteFileIndex auto-invalidation
    test("Last-Copy-Wins 时钟仲裁、自写防回环、密码管理器隐私过滤与 RemoteFileIndex 自动失效") {
        // Privacy filter checks
        try cfExpect(ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: ["public.utf8-plain-text", "org.nspasteboard.ConcealedType"]))
        try cfExpect(ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: ["com.agilebits.onepassword", "public.utf8-plain-text"]))
        try cfExpect(ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: ["org.nspasteboard.AutoGeneratedType", "org.nspasteboard.TransientType"]))
        try cfExpect(!ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: ["public.utf8-plain-text", "public.rtf"]))

        let txA = LoopbackSynergyTransport()
        let txB = LoopbackSynergyTransport()
        let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA)
        let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB)
        txA.peerEngine = hostB
        txB.peerEngine = hostA

        var receivedTextsOnB: [String] = []
        var armedEventsOnB: [RemoteFileIndexPayload?] = []
        hostB.onApplyRemoteText = { text, _ in
            receivedTextsOnB.append(text)
            // 模拟 B 写入本地剪贴板后记录自写防回环
            hostB.markLocalSelfWrite(changeCount: 42)
        }
        hostB.onArmedRemoteFileIndexChanged = { idx in
            armedEventsOnB.append(idx)
        }

        // 2a. 隐私类型绝不发送
        let skipped = hostA.handleLocalCopy(
            changeCount: 1,
            pasteboardTypes: ["public.utf8-plain-text", "org.nspasteboard.ConcealedType"],
            payload: .plainText("super-secret-password")
        )
        try cfExpectEqual(skipped, false)
        try cfExpectEqual(receivedTextsOnB, [])

        // 2b. 正常纯文本复制（<= 768KB -> Control 0x20）
        let sent = hostA.handleLocalCopy(
            changeCount: 2,
            pasteboardTypes: ["public.utf8-plain-text"],
            payload: .plainText("Hello Synergy")
        )
        try cfExpectEqual(sent, true)
        try cfExpectEqual(receivedTextsOnB, ["Hello Synergy"])
        try cfExpectEqual(hostA.logicalClock, 1)
        try cfExpectEqual(hostB.logicalClock, 1)

        // 2c. 自写防回环：B 的轮询看到 changeCount == 42 不得回传给 A
        let echoed = hostB.handleLocalCopy(
            changeCount: 42,
            pasteboardTypes: ["public.utf8-plain-text"],
            payload: .plainText("Hello Synergy")
        )
        try cfExpectEqual(echoed, false)
        try cfExpectEqual(txB.sentControlFrames.count, 0)

        // 2d. Last-Copy-Wins 同 clock 比字典序 originHostId（"host-Z" > "host-A" 胜出；旧 clock 被拒）
        let staleMsg = ClipboardTextPayload(clock: 1, originHostId: "host-0", text: "stale")
        hostB.handleIncomingControlFrame(
            msgType: .clipboardText,
            streamId: 0,
            payload: try JSONEncoder().encode(staleMsg)
        )
        try cfExpectEqual(receivedTextsOnB, ["Hello Synergy"], "lower originHostId at same clock must be rejected")

        let tieBreakWin = ClipboardTextPayload(clock: 1, originHostId: "host-Z", text: "tie-winner")
        hostB.handleIncomingControlFrame(
            msgType: .clipboardText,
            streamId: 0,
            payload: try JSONEncoder().encode(tieBreakWin)
        )
        try cfExpectEqual(receivedTextsOnB, ["Hello Synergy", "tie-winner"])

        // 2e. 武装 RemoteFileIndex 后，若本机新复制任何文本或收到 cleared / 远端新文本，立即自动解除
        let fileIndex = RemoteFileIndexPayload(
            clock: 5,
            originHostId: "host-A",
            cleared: false,
            token: String(repeating: "a", count: 64),
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 1024,
            items: [RemoteFileIndexItem(name: "Spec.pdf", isDir: false, sizeBytes: 1024)]
        )
        hostB.handleIncomingControlFrame(
            msgType: .remoteFileIndex,
            streamId: 0,
            payload: try JSONEncoder().encode(fileIndex)
        )
        try cfExpectEqual(hostB.armedRemoteFileIndex?.token, fileIndex.token)

        // B 本机复制新文本 -> 立刻解除 RemoteFileIndex
        _ = hostB.handleLocalCopy(
            changeCount: 43,
            pasteboardTypes: ["public.utf8-plain-text"],
            payload: .plainText("Local override")
        )
        try cfExpect(hostB.armedRemoteFileIndex == nil, "local copy must immediately disarm RemoteFileIndex")
        try cfExpect(armedEventsOnB.last ?? fileIndex == nil, "disarm callback should fire with nil")

        // 2f. 图片 PNG 与大文本 (>768KB) 走 Bulk 0x21..0x23 并校验 SHA-256
        let imgSem = DispatchSemaphore(value: 0)
        var receivedImg: Data?
        hostB.onApplyRemoteImage = { png, _ in
            receivedImg = png
            imgSem.signal()
        }
        let samplePng = Data(repeating: 0x89, count: 300_000) // > 256KB，跨 2 帧
        _ = hostA.handleLocalCopy(changeCount: 3, pasteboardTypes: ["public.png"], payload: .pngImage(samplePng))
        try cfExpect(imgSem.wait(timeout: .now() + 2.0) == .success, "should receive chunked PNG over bulk")
        try cfExpectEqual(receivedImg, samplePng)
    }

    // 3. Cross-OS path sanitization & .DS_Store filtering
    test("跨系统路径安全校验：拒绝 .. 穿越与绝对路径、清洗 Windows 非法字符与保留名、按目标系统过滤 .DS_Store") {
        // Reject traversal & absolute paths
        for bad in ["", "/etc/passwd", "\\Windows\\System32", "C:\\Windows\\win.ini", "C:/foo", "../secret.txt", "a/../b", "a/./b", "a//b", "foo\0bar"] {
            try cfExpect(
                SynergyPathSanitizer.validateAndSplitRelativePath(bad) == nil,
                "must reject unsafe path: \(bad)"
            )
        }

        // Cross-OS illegal char replacement
        let sanitized = SynergyPathSanitizer.validateAndSplitRelativePath("Reports/Q1:Draft*2026?.pdf", forWindows: true)
        try cfExpectEqual(sanitized, ["Reports", "Q1_Draft_2026_.pdf"])

        // Windows trailing dot/space trimming & reserved device names
        try cfExpectEqual(SynergyPathSanitizer.sanitizeFilenameComponent("CON.txt", forWindows: true), "_CON.txt")
        try cfExpectEqual(SynergyPathSanitizer.sanitizeFilenameComponent("nul", forWindows: true), "_nul")
        try cfExpectEqual(SynergyPathSanitizer.sanitizeFilenameComponent("notes.  ", forWindows: true), "notes")

        // .DS_Store skip on Windows target only
        try cfExpectEqual(SynergyPathSanitizer.shouldSkipEntry(name: ".DS_Store", targetOs: "windows"), true)
        try cfExpectEqual(SynergyPathSanitizer.shouldSkipEntry(name: ".DS_Store", targetOs: "macos"), false)
    }

    // 4. Full loopback streaming transfer: multi-file + nested directory tree + empty dir + +x bit + symlink cycle/escape + collision-safe rename + SHA-256 rollback + insufficient space
    test("完整流式回环传输：多文件嵌套目录树、空子目录、+x 可执行位、符号链接环路与越界拦截、防覆写重命名") {
        let rootTmp = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-synergy-test-\(UUID().uuidString)", isDirectory: true)
        let srcDir = rootTmp.appendingPathComponent("source", isDirectory: true)
        let outsideDir = rootTmp.appendingPathComponent("outside", isDirectory: true)
        let dstDir = rootTmp.appendingPathComponent("dest", isDirectory: true)
        let fm = FileManager.default
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: outsideDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: rootTmp) }

        // 构造源测试数据：
        // 1) 顶层文件 Report.pdf（300KB，跨 256KB 分块）
        let reportURL = srcDir.appendingPathComponent("Report.pdf")
        let reportBytes = Data((0..<300_000).map { UInt8($0 % 251) })
        try reportBytes.write(to: reportURL)

        // 2) 顶层目录 DatasetFolder（含嵌套子目录、空子目录、+x 脚本、0 字节文件、指向父级的符号链接环路、指向根目录外的越界符号链接、.DS_Store）
        let folderURL = srcDir.appendingPathComponent("DatasetFolder", isDirectory: true)
        let emptySubDir = folderURL.appendingPathComponent("EmptySubDir", isDirectory: true)
        let binDir = folderURL.appendingPathComponent("bin", isDirectory: true)
        try fm.createDirectory(at: emptySubDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: binDir, withIntermediateDirectories: true)

        let scriptURL = binDir.appendingPathComponent("run.sh")
        try Data("#!/bin/sh\necho ok\n".utf8).write(to: scriptURL)
        _ = Darwin.chmod(scriptURL.path, 0o755)

        let zeroByteURL = folderURL.appendingPathComponent("empty.txt")
        try Data().write(to: zeroByteURL)

        let dsStoreURL = folderURL.appendingPathComponent(".DS_Store")
        try Data([0x00, 0x01, 0x02]).write(to: dsStoreURL)

        // 符号链接环路：DatasetFolder/loop -> DatasetFolder
        let loopLink = folderURL.appendingPathComponent("loop")
        try fm.createSymbolicLink(atPath: loopLink.path, withDestinationPath: folderURL.path)

        // 越界符号链接：DatasetFolder/escape.txt -> outside/secret.txt
        let outsideSecret = outsideDir.appendingPathComponent("secret.txt")
        try Data("TOP_SECRET".utf8).write(to: outsideSecret)
        let escapeLink = folderURL.appendingPathComponent("escape.txt")
        try fm.createSymbolicLink(atPath: escapeLink.path, withDestinationPath: outsideSecret.path)

        // 先在目标目录预置同名文件与同名文件夹，验证绝不覆写（自动生成 Report (1).pdf 与 DatasetFolder (1)）
        let existingReport = dstDir.appendingPathComponent("Report.pdf")
        try Data("USER_ORIGINAL_FILE".utf8).write(to: existingReport)
        let existingFolder = dstDir.appendingPathComponent("DatasetFolder", isDirectory: true)
        try fm.createDirectory(at: existingFolder, withIntermediateDirectories: true)
        try Data("KEEP_ME".utf8).write(to: existingFolder.appendingPathComponent("keep.txt"))

        // 验证对 Windows 目标遍历自动跳过 .DS_Store 且安全处理符号链接
        let builtForWin = FileTreeWalker.buildTopLevelIndex(urls: [folderURL], clock: 1, originHostId: "host-A")!
        var walkedForWin: [String] = []
        FileTreeWalker.walkEntries(roots: builtForWin.roots, targetOs: "windows") { entry in
            walkedForWin.append(entry.relPath)
            return true
        }
        try cfExpect(!walkedForWin.contains(where: { $0.hasSuffix(".DS_Store") }), "Windows target must skip .DS_Store")
        try cfExpect(!walkedForWin.contains(where: { $0.contains("escape.txt") }), "must reject root-escape symlink")
        try cfExpect(!walkedForWin.contains(where: { $0.contains("loop") }), "must block symlink directory cycle")
        try cfExpect(walkedForWin.contains("DatasetFolder/EmptySubDir"), "must preserve empty subdirectory")

        // 端到端回环流式传输（macOS -> macOS）
        let txA = LoopbackSynergyTransport()
        let txB = LoopbackSynergyTransport()
        let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA)
        let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB)
        txA.peerEngine = hostB
        txB.peerEngine = hostA

        let doneSem = DispatchSemaphore(value: 0)
        let senderDoneSem = DispatchSemaphore(value: 0)
        var finalSnapshot: TransferProgressSnapshot?
        var senderFinalSnapshot: TransferProgressSnapshot?
        hostB.fileStream.onProgressUpdate = { snap in
            if snap.phase.isTerminal {
                finalSnapshot = snap
                doneSem.signal()
            }
        }
        hostA.fileStream.onProgressUpdate = { snap in
            if snap.phase.isTerminal {
                senderFinalSnapshot = snap
                senderDoneSem.signal()
            }
        }

        let indexed = hostA.handleLocalCopy(
            changeCount: 10,
            pasteboardTypes: ["public.file-url"],
            payload: .fileURLs([reportURL, folderURL])
        )
        try cfExpectEqual(indexed, true)
        try cfExpectEqual(hostB.armedRemoteFileIndex?.itemCount, 2)
        try cfExpectEqual(hostB.armedRemoteFileIndex?.hasDirectories, true)

        let transferId = hostB.pullArmedRemoteFiles(to: dstDir, targetOs: "macos")
        try cfExpect(transferId != nil, "pull should start")
        try cfExpect(doneSem.wait(timeout: .now() + 5.0) == .success, "receiver streaming transfer should finish")
        try cfExpect(senderDoneSem.wait(timeout: .now() + 5.0) == .success, "sender should finish after complete_ack")
        try cfExpectEqual(finalSnapshot?.phase, .completed)
        try cfExpectEqual(senderFinalSnapshot?.phase, .completed)

        // 校验既有用户文件未被覆盖
        try cfExpectEqual(try Data(contentsOf: existingReport), Data("USER_ORIGINAL_FILE".utf8))
        try cfExpectEqual(try Data(contentsOf: existingFolder.appendingPathComponent("keep.txt")), Data("KEEP_ME".utf8))

        // 校验防覆写重命名后的落盘产物
        let renamedReport = dstDir.appendingPathComponent("Report (1).pdf")
        let renamedFolder = dstDir.appendingPathComponent("DatasetFolder (1)", isDirectory: true)
        try cfExpectEqual(try Data(contentsOf: renamedReport), reportBytes, "300KB file content should match byte-for-byte")

        var isDirFlag: ObjCBool = false
        try cfExpect(
            fm.fileExists(atPath: renamedFolder.appendingPathComponent("EmptySubDir").path, isDirectory: &isDirFlag) && isDirFlag.boolValue,
            "empty subdirectory must be preserved"
        )
        let copiedScript = renamedFolder.appendingPathComponent("bin/run.sh")
        try cfExpectEqual(try Data(contentsOf: copiedScript), Data("#!/bin/sh\necho ok\n".utf8))
        var scriptStat = stat()
        try cfExpectEqual(stat(copiedScript.path, &scriptStat), 0)
        try cfExpect((scriptStat.st_mode & 0o111) != 0, "+x executable bit must be preserved")

        try cfExpect(fm.fileExists(atPath: renamedFolder.appendingPathComponent("empty.txt").path), "0-byte file must exist")
        try cfExpect(!fm.fileExists(atPath: renamedFolder.appendingPathComponent("escape.txt").path), "escape symlink must not be copied")

        // 确认无残留 .midisplay-part 暂存文件
        let leftovers = try fm.contentsOfDirectory(atPath: dstDir.path).filter { $0.contains(".midisplay-part") }
        try cfExpectEqual(leftovers, [], "no .midisplay-part staging leftovers allowed after completion")
    }

    // 5. SHA-256 mismatch rollback & insufficient disk space rejection
    test("SHA-256 校验篡改自动回滚清理 .midisplay-part 与磁盘空间不足预检拦截") {
        let rootTmp = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-synergy-err-\(UUID().uuidString)", isDirectory: true)
        let srcDir = rootTmp.appendingPathComponent("src", isDirectory: true)
        let dstDir = rootTmp.appendingPathComponent("dst", isDirectory: true)
        let fm = FileManager.default
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: rootTmp) }

        let fileURL = srcDir.appendingPathComponent("Payload.bin")
        try Data(repeating: 0x42, count: 65_536).write(to: fileURL)

        // 5a. 篡改 0x28 数据块触发 SHA-256 失败并清理 .midisplay-part
        do {
            let txA = LoopbackSynergyTransport()
            let txB = LoopbackSynergyTransport()
            let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA)
            let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB)
            txA.peerEngine = hostB
            txB.peerEngine = hostA

            txA.bulkPayloadInterceptor = { msgType, _, payload in
                if msgType == .fileChunkData, payload.count > 10 {
                    var corrupted = payload
                    corrupted[8] ^= 0xFF
                    return corrupted
                }
                return payload
            }

            let failSem = DispatchSemaphore(value: 0)
            var terminalPhase: TransferPhase?
            hostB.fileStream.onProgressUpdate = { snap in
                if snap.phase.isTerminal {
                    terminalPhase = snap.phase
                    failSem.signal()
                }
            }

            _ = hostA.handleLocalCopy(changeCount: 1, pasteboardTypes: ["public.file-url"], payload: .fileURLs([fileURL]))
            _ = hostB.pullArmedRemoteFiles(to: dstDir)
            try cfExpect(failSem.wait(timeout: .now() + 3.0) == .success, "corrupted transfer must terminate")
            if case .failed(let msg) = terminalPhase {
                try cfExpect(msg.contains("SHA-256"), "error should report SHA-256 mismatch: \(msg)")
            } else {
                throw ClipFileTestError(description: "expected .failed phase, got \(String(describing: terminalPhase))")
            }

            let itemsInDst = try fm.contentsOfDirectory(atPath: dstDir.path)
            try cfExpectEqual(itemsInDst, [], "staging .midisplay-part must be cleaned up on SHA-256 mismatch")
        }

        // 5b. 模拟磁盘空间不足（仅剩 4 MB < 64KB + 16MB 安全余量）-> 发送 0x2A cancel insufficient_space
        do {
            let txA = LoopbackSynergyTransport()
            let txB = LoopbackSynergyTransport()
            let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA)
            let hostB = ClipboardSyncEngine(
                localHostId: "host-B",
                transport: txB,
                diskSpaceProvider: { _ in 4 * 1024 * 1024 }
            )
            txA.peerEngine = hostB
            txB.peerEngine = hostA

            let failSem = DispatchSemaphore(value: 0)
            var terminalPhase: TransferPhase?
            hostB.fileStream.onProgressUpdate = { snap in
                if snap.phase.isTerminal {
                    terminalPhase = snap.phase
                    failSem.signal()
                }
            }

            _ = hostA.handleLocalCopy(changeCount: 2, pasteboardTypes: ["public.file-url"], payload: .fileURLs([fileURL]))
            _ = hostB.pullArmedRemoteFiles(to: dstDir)
            try cfExpect(failSem.wait(timeout: .now() + 3.0) == .success, "insufficient space should terminate")
            if case .failed(let msg) = terminalPhase {
                try cfExpect(msg.contains("空间不足"), "error should report insufficient disk space: \(msg)")
            } else {
                throw ClipFileTestError(description: "expected .failed phase, got \(String(describing: terminalPhase))")
            }
            let sentCancel = txB.sentControlFrames.contains { frame in
                guard frame.0 == .fileTransferControl,
                      let ctrl = try? JSONDecoder().decode(FileTransferControlPayload.self, from: frame.2) else {
                    return false
                }
                return ctrl.action == "cancel" && ctrl.reason == "insufficient_space"
            }
            try cfExpect(sentCancel, "target must send 0x2A cancel with insufficient_space")
        }
    }

    // 6. EWMA speed/ETA & always-visible capsule visibility state machine
    test("EWMA 速率/ETA 计算与传输全程常驻 / 小文件 1s / 大文件 3s / 失败 5s / 重复 Cmd+V 状态机") {
        var est = TransferSpeedEstimator(alpha: 0.5, minSampleInterval: 0.1)
        let s0 = est.record(bytesDone: 0, totalBytes: 10_000_000, manifestFinal: true, at: 10.0)
        try cfExpectEqual(s0.speedBytesPerSec, 0)
        try cfExpect(s0.etaSeconds == nil, "initial ETA should be nil")

        // 1s 传输 2 MB -> 2 MB/s, 剩余 8 MB -> 4s
        let s1 = est.record(bytesDone: 2_000_000, totalBytes: 10_000_000, manifestFinal: true, at: 11.0)
        try cfExpect(abs(s1.speedBytesPerSec - 2_000_000) < 1.0, "first sample speed should be 2 MB/s")
        try cfExpect(abs((s1.etaSeconds ?? 0) - 4.0) < 0.05, "ETA should be ~4s")

        // 下一秒传输 4 MB -> EWMA(0.5) = 3 MB/s, 剩余 4 MB -> 1.33s
        let s2 = est.record(bytesDone: 6_000_000, totalBytes: 10_000_000, manifestFinal: true, at: 12.0)
        try cfExpect(abs(s2.speedBytesPerSec - 3_000_000) < 1.0, "EWMA speed should smooth to 3 MB/s")
        try cfExpect(abs((s2.etaSeconds ?? 0) - (4.0 / 3.0)) < 0.05, "ETA should be ~1.33s")

        // manifestFinal == false 时不返回 ETA
        let sUnknown = est.record(bytesDone: 7_000_000, totalBytes: 10_000_000, manifestFinal: false, at: 13.0)
        try cfExpect(sUnknown.etaSeconds == nil, "ETA must be nil while manifestFinal == false")

        // Capsule visibility state machine
        var sm = TransferCapsuleVisibilityStateMachine()

        // 1) 极速小文件（<= 250ms 完成）：启动即展示 -> 完成后保持可见 1.0s 再隐藏
        sm.onTransferStarted(transferId: "tr-fast", at: 100.0)
        try cfExpectEqual(sm.presentation, .expanded(transferId: "tr-fast", startedAt: 100.0))
        try cfExpectEqual(sm.presentation.isCapsuleVisible, true)
        try cfExpectEqual(sm.presentation.isMenuBarIndicatorActive, true)

        let fastHold = sm.onTransferCompleted(transferId: "tr-fast", at: 100.12, isFastTransfer: true)
        try cfExpectEqual(fastHold, TransferCapsuleVisibilityStateMachine.fastCompletionFadeSeconds)
        try cfExpectEqual(sm.presentation.isCapsuleVisible, true)
        try cfExpectEqual(sm.presentation.isMenuBarIndicatorActive, false)
        try cfExpectEqual(sm.onTick(at: 101.02).isCapsuleVisible, true)  // +0.90s 仍可见
        try cfExpectEqual(sm.onTick(at: 101.17), .hidden)               // +1.05s 隐藏

        // 2) 长时间传输（+4.5s / +30s / +120s 持续 tick）全程保持 .expanded，绝不自动隐藏
        sm.onTransferStarted(transferId: "tr-big", at: 200.0)
        try cfExpectEqual(sm.presentation, .expanded(transferId: "tr-big", startedAt: 200.0))
        for offset in [4.5, 30.0, 120.0] {
            let state = sm.onTick(at: 200.0 + offset)
            try cfExpectEqual(state, .expanded(transferId: "tr-big", startedAt: 200.0))
            try cfExpectEqual(state.isCapsuleVisible, true)
            try cfExpectEqual(state.isMenuBarIndicatorActive, true)
        }

        // 3) 重复 Cmd+V 递增 flashGeneration 且保留原 startedAt
        let prevFlash = sm.flashGeneration
        sm.onRepeatPasteWhileActive(transferId: "tr-big", at: 325.0)
        try cfExpectEqual(sm.flashGeneration, prevFlash + 1)
        try cfExpectEqual(sm.presentation, .expanded(transferId: "tr-big", startedAt: 200.0))

        // 4) 普通/大文件（> 250ms 完成）：完成后停留 3.0s 再隐藏
        let normalHold = sm.onTransferCompleted(transferId: "tr-big", at: 330.0, isFastTransfer: false)
        try cfExpectEqual(normalHold, TransferCapsuleVisibilityStateMachine.completionFadeSeconds)
        try cfExpectEqual(sm.presentation.isCapsuleVisible, true)
        try cfExpectEqual(sm.onTick(at: 332.9).isCapsuleVisible, true)  // +2.9s 仍可见
        try cfExpectEqual(sm.onTick(at: 333.1), .hidden)                // +3.1s 隐藏

        // 5) 失败态 5.0s 淡出
        sm.onTransferStarted(transferId: "tr-err", at: 400.0)
        sm.onTransferFailed(transferId: "tr-err", at: 401.0)
        try cfExpectEqual(sm.presentation.isCapsuleVisible, true)
        try cfExpectEqual(sm.onTick(at: 405.9).isCapsuleVisible, true)  // +4.9s 仍可见
        try cfExpectEqual(sm.onTick(at: 406.1), .hidden)                // +5.1s 隐藏
    }

    // 7. PasteTargetPolicy: Finder automation permission, adaptive timeout, AX subtree skip, AppleScript parsing, privacy-safe summary
    test("PasteTargetPolicy 权限状态映射、自适应超时、AX 子树过滤、AppleScript 解析与脱敏诊断摘要") {
        // 7a. FinderAutomationPermissionStatus.from(osStatus:)
        try cfExpectEqual(FinderAutomationPermissionStatus.from(osStatus: 0), .authorized)
        try cfExpectEqual(FinderAutomationPermissionStatus.from(osStatus: -1744), .requiresUserConsent)
        try cfExpectEqual(FinderAutomationPermissionStatus.from(osStatus: -1743), .denied)
        try cfExpectEqual(FinderAutomationPermissionStatus.from(osStatus: -600), .targetNotRunning)
        try cfExpectEqual(FinderAutomationPermissionStatus.from(osStatus: -50), .unknown(-50))

        // 7b. PasteTargetPolicy.appleScriptTimeoutSeconds
        try cfExpectEqual(PasteTargetPolicy.appleScriptTimeoutSeconds(for: .authorized), 1.0)
        try cfExpectEqual(PasteTargetPolicy.appleScriptTimeoutSeconds(for: .requiresUserConsent), 15.0)
        try cfExpectEqual(PasteTargetPolicy.appleScriptTimeoutSeconds(for: .denied), nil)
        try cfExpectEqual(PasteTargetPolicy.appleScriptTimeoutSeconds(for: .targetNotRunning), nil)
        try cfExpectEqual(PasteTargetPolicy.appleScriptTimeoutSeconds(for: .unknown(-1)), 1.0)

        // 7c. PasteTargetPolicy.shouldSkipAXSubtree
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXToolbar", identifier: "", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXButton", identifier: "", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXTabGroup", identifier: "", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXMenuBar", identifier: "", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXPopover", identifier: "", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXOutline", identifier: "FinderSidebar", description: ""), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXGroup", identifier: "", description: "sidebar"), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXScrollArea", identifier: "", description: "左侧边栏"), true)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXSplitGroup", identifier: "", description: ""), false)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXPathControl", identifier: "PathBar", description: "路径栏"), false)
        try cfExpectEqual(PasteTargetPolicy.shouldSkipAXSubtree(role: "AXGroup", identifier: "MainContent", description: ""), false)

        // 7d. PasteTargetPolicy.parseAppleScriptResult
        let parsedInsertion = PasteTargetPolicy.parseAppleScriptResult("insertion:/Users/test/Desktop\n")
        try cfExpectEqual(parsedInsertion?.source, .appleScriptInsertion)
        try cfExpectEqual(parsedInsertion?.path, "/Users/test/Desktop")

        let parsedFrontWindow = PasteTargetPolicy.parseAppleScriptResult("front_window:/tmp/dir")
        try cfExpectEqual(parsedFrontWindow?.source, .appleScriptFrontWindow)
        try cfExpectEqual(parsedFrontWindow?.path, "/tmp/dir")

        let parsedPlainPath = PasteTargetPolicy.parseAppleScriptResult("/tmp/dir\n")
        try cfExpectEqual(parsedPlainPath?.source, .appleScriptInsertion)
        try cfExpectEqual(parsedPlainPath?.path, "/tmp/dir")

        try cfExpect(PasteTargetPolicy.parseAppleScriptResult("") == nil, "empty string must return nil")
        try cfExpect(PasteTargetPolicy.parseAppleScriptResult("   \n ") == nil, "whitespace must return nil")
        try cfExpect(PasteTargetPolicy.parseAppleScriptResult("relative/path") == nil, "relative path must return nil")
        try cfExpect(PasteTargetPolicy.parseAppleScriptResult("insertion:relative/path") == nil, "prefixed relative path must return nil")
        try cfExpect(PasteTargetPolicy.parseAppleScriptResult("front_window:") == nil, "empty prefixed path must return nil")

        // 7e. PasteTargetPolicy.formatPrivacySafeDiagnosticSummary
        let summary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
            frontmostBundleId: "com.apple.finder",
            targetKindLabel: "finderWindow",
            source: .appleScriptInsertion,
            elapsedMs: 9.44,
            itemCount: 1
        )
        try cfExpectEqual(
            summary,
            "跨机文件粘贴目标解析: app=com.apple.finder kind=finderWindow source=applescript_insertion items=1 cost=9.4ms"
        )
        try cfExpect(!summary.contains("/Users/"), "summary must not contain private paths")
        try cfExpect(!summary.contains("Desktop"), "summary must not contain folder names")

        let unknownAppSummary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
            frontmostBundleId: nil,
            targetKindLabel: "otherApp",
            source: .otherAppDefault,
            elapsedMs: 0.2,
            itemCount: 3
        )
        try cfExpect(unknownAppSummary.contains("app=unknown"), "nil bundleId should format as unknown")
        try cfExpect(unknownAppSummary.contains("source=other_app_default"), "should include resolution source rawValue")
    }

    // 8. 0x2B / 0x2C Cross-Device Drag Payloads & 10-Category DragFileIconKind Coverage
    test("跨设备拖拽 0x2B/0x2C JSON 往返编解码与 DragFileIconKind 10 类全覆盖") {
        try cfExpectEqual(PeerMessageType.dragSessionSync.rawValue, 0x2B)
        try cfExpectEqual(PeerMessageType.dragDropCommit.rawValue, 0x2C)

        // 10 类统一图标全覆盖
        try cfExpectEqual(DragFileIconKind.allCases.count, 10)
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "ProjectDir", isDir: true, sizeBytes: 0)]),
            .folder
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [
                RemoteFileTopEntry(name: "a.png", isDir: false, sizeBytes: 100),
                RemoteFileTopEntry(name: "ProjectDir", isDir: true, sizeBytes: 0),
            ]),
            .multi
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "Photo.PNG", isDir: false, sizeBytes: 512)]),
            .image
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "clip.mp4", isDir: false, sizeBytes: 1024)]),
            .video
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "track.FLAC", isDir: false, sizeBytes: 2048)]),
            .audio
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "bundle.tar.gz", isDir: false, sizeBytes: 4096)]),
            .archive
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "Manual.PDF", isDir: false, sizeBytes: 8192)]),
            .pdf
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "Notes.docx", isDir: false, sizeBytes: 512)]),
            .doc
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "App.swift", isDir: false, sizeBytes: 256)]),
            .code
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "main.ts", isDir: false, sizeBytes: 256)]),
            .code
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "firmware.bin", isDir: false, sizeBytes: 999)]),
            .generic
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: ".gitignore", isDir: false, sizeBytes: 12)]),
            .generic
        )
        try cfExpectEqual(
            resolveDragFileIconKind(items: [RemoteFileTopEntry(name: "Makefile", isDir: false, sizeBytes: 40)]),
            .generic
        )
        try cfExpectEqual(resolveDragFileIconKind(items: []), .generic)

        // 0x2B DragSessionSync round-trip ("enter" & "cancel")
        let items = [
            RemoteFileTopEntry(name: "Design.pdf", isDir: false, sizeBytes: 20480),
            RemoteFileTopEntry(name: "Assets", isDir: true, sizeBytes: 0),
        ]
        let syncEnter = DragSessionSyncPayload(
            dragId: "drag-a1b2c3d4",
            kvmSessionId: 42,
            action: "enter",
            originHostId: "mac-1",
            token: "drag-cap-token-0123456789abcdef",
            iconKind: resolveDragFileIconKind(items: items),
            itemCount: 2,
            hasDirectories: true,
            knownBytes: 20480,
            items: items
        )
        try cfExpectEqual(syncEnter.iconKind, .multi)
        let syncData = try JSONEncoder().encode(syncEnter)
        let syncDecoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: syncData)
        try cfExpectEqual(syncDecoded, syncEnter)

        let syncCancel = DragSessionSyncPayload(
            dragId: "drag-a1b2c3d4",
            kvmSessionId: 42,
            action: "cancel",
            originHostId: "mac-1",
            token: "",
            iconKind: .generic,
            itemCount: 0,
            hasDirectories: false,
            knownBytes: 0,
            items: []
        )
        let cancelDecoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: try JSONEncoder().encode(syncCancel))
        try cfExpectEqual(cancelDecoded, syncCancel)

        // 0x2C DragDropCommit round-trip
        let commit = DragDropCommitPayload(dragId: "drag-a1b2c3d4", kvmSessionId: 42)
        let commitDecoded = try JSONDecoder().decode(DragDropCommitPayload.self, from: try JSONEncoder().encode(commit))
        try cfExpectEqual(commitDecoded, commit)
    }

    test("旧拖拽的取消和投放不清理新会话，匹配的终止帧只消费一次") {
        let current = DragSessionSyncPayload.makeControlAction(dragId: "B", kvmSessionId: 42, action: "enter")
        var pending: DragSessionSyncPayload? = current
        func finish(_ id: String, _ sid: UInt32, live: UInt32 = 42, cancel: Bool = false) -> DragSessionSyncPayload? {
            DragSessionSyncPayload.takeMatchingInbound(
                &pending, dragId: id, kvmSessionId: sid, currentSessionId: live, allowAnonymousCancel: cancel
            )
        }
        for cancel in [true, false] {
            try cfExpect(finish("A", 42, cancel: cancel) == nil)
            try cfExpect(finish("B", 41, cancel: cancel) == nil)
            try cfExpect(finish("B", 42, live: 43, cancel: cancel) == nil)
            try cfExpect(finish("B", 0, live: 43, cancel: cancel) == nil)
            try cfExpect(finish("", 41, cancel: cancel) == nil)
            try cfExpect(finish("", 0, cancel: cancel) == nil)
            try cfExpectEqual(pending, current)
            try cfExpectEqual(finish("B", 42, cancel: cancel), current)
            try cfExpect(pending == nil && finish("B", 42, cancel: !cancel) == nil)
            pending = current
        }
        try cfExpect(finish("", 42) == nil)
        try cfExpectEqual(finish("", 42, cancel: true), current)
        pending = current
        try cfExpectEqual(finish("B", 0), current)
    }

    // 9. FileStreamEngine Drag Token Slot Isolation (authorize / consume / expire / revoke without polluting clipboard)
    test("FileStreamEngine 拖拽令牌槽与常规剪贴板令牌完全隔离（授权/单次消费/过期/吊销零污染）") {
        let fm = FileManager.default
        let tempRoot = fm.temporaryDirectory.appendingPathComponent("midisplay-drag-token-\(UUID().uuidString)", isDirectory: true)
        try fm.createDirectory(at: tempRoot, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tempRoot) }

        let clipFile = tempRoot.appendingPathComponent("clip.txt")
        let dragFile = tempRoot.appendingPathComponent("drag.txt")
        try Data("CLIPBOARD_CONTENT".utf8).write(to: clipFile)
        try Data("DRAG_CONTENT".utf8).write(to: dragFile)

        let clipRoot = AuthorizedFileRoot(indexName: "clip.txt", localURL: clipFile, isDirectory: false, knownSizeBytes: 17)
        let dragRoot = AuthorizedFileRoot(indexName: "drag.txt", localURL: dragFile, isDirectory: false, knownSizeBytes: 12)

        final class DirectFileLoopback: SynergyTransport {
            weak var target: FileStreamEngine?
            var isControlConnected: Bool = true
            var isBulkConnected: Bool = true
            private let lock = NSLock()
            var manifests: [FileStreamManifestPayload] = []

            @discardableResult
            func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
                target?.handleIncomingControlFrame(msgType: msgType, payload: payload)
                return true
            }

            @discardableResult
            func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
                if msgType == .fileStreamManifest,
                   let mf = try? JSONDecoder().decode(FileStreamManifestPayload.self, from: payload) {
                    lock.lock()
                    manifests.append(mf)
                    lock.unlock()
                }
                target?.handleIncomingBulkFrame(msgType: msgType, streamId: streamId, payload: payload)
                return true
            }
        }

        let clockLock = NSLock()
        var mockNow: TimeInterval = 100.0
        let nowProvider: () -> TimeInterval = {
            clockLock.lock()
            defer { clockLock.unlock() }
            return mockNow
        }

        let txTransport = DirectFileLoopback()
        let rxTransport = DirectFileLoopback()
        let sender = FileStreamEngine(transport: txTransport, clockProvider: nowProvider)
        let receiver = FileStreamEngine(transport: rxTransport, clockProvider: nowProvider)
        txTransport.target = receiver
        rxTransport.target = sender

        // 1. 同时授权常规剪贴板令牌与拖拽令牌
        sender.authorizeToken("clip-token-1", roots: [clipRoot])
        sender.authorizeDragToken("drag-token-1", roots: [dragRoot], expiresInSeconds: 30)

        func runPull(token: String, itemName: String, destName: String) throws -> TransferProgressSnapshot {
            let dest = tempRoot.appendingPathComponent(destName, isDirectory: true)
            try fm.createDirectory(at: dest, withIntermediateDirectories: true)
            let sem = DispatchSemaphore(value: 0)
            var terminal: TransferProgressSnapshot?
            let idx = RemoteFileIndexPayload(
                clock: 1,
                originHostId: "mac-1",
                cleared: false,
                token: token,
                itemCount: 1,
                hasDirectories: false,
                knownBytes: 12,
                items: [RemoteFileIndexItem(name: itemName, isDir: false, sizeBytes: 12)]
            )
            let tid = receiver.startPull(index: idx, destinationDir: dest, targetOs: "macos") { snap in
                terminal = snap
                sem.signal()
            }
            try cfExpect(tid != nil, "startPull should succeed")
            try cfExpect(sem.wait(timeout: .now() + 5.0) == .success, "pull \(token) timed out")
            return terminal!
        }

        // 2. 拉取拖拽令牌成功，并落地 drag.txt
        let dragSnap = try runPull(token: "drag-token-1", itemName: "drag.txt", destName: "dest-drag-1")
        try cfExpectEqual(dragSnap.phase, .completed)
        let landedDrag = try String(contentsOf: tempRoot.appendingPathComponent("dest-drag-1/drag.txt"), encoding: .utf8)
        try cfExpectEqual(landedDrag, "DRAG_CONTENT")

        // 3. 已消费的拖拽令牌二次拉取必须被拒绝
        let dragReplay = try runPull(token: "drag-token-1", itemName: "drag.txt", destName: "dest-drag-replay")
        if case .failed = dragReplay.phase {
            // expected
        } else {
            throw ClipFileTestError(description: "replayed drag token must fail, got \(dragReplay.phase)")
        }

        // 4. 常规剪贴板令牌丝毫未受影响，仍可正常拉取（且支持多次粘贴）
        let clipSnap1 = try runPull(token: "clip-token-1", itemName: "clip.txt", destName: "dest-clip-1")
        try cfExpectEqual(clipSnap1.phase, .completed)
        let landedClip = try String(contentsOf: tempRoot.appendingPathComponent("dest-clip-1/clip.txt"), encoding: .utf8)
        try cfExpectEqual(landedClip, "CLIPBOARD_CONTENT")

        // 5. 吊销常规剪贴板令牌 (revokeAllTokens) 不影响活跃拖拽令牌
        sender.authorizeDragToken("drag-token-2", roots: [dragRoot], expiresInSeconds: 30)
        sender.revokeAllTokens()
        let clipAfterRevoke = try runPull(token: "clip-token-1", itemName: "clip.txt", destName: "dest-clip-revoked")
        if case .failed = clipAfterRevoke.phase {
            // expected
        } else {
            throw ClipFileTestError(description: "revoked clipboard token must fail")
        }
        let dragAfterClipRevoke = try runPull(token: "drag-token-2", itemName: "drag.txt", destName: "dest-drag-2")
        try cfExpectEqual(dragAfterClipRevoke.phase, .completed)

        // 6. revokeDragToken 仅吊销指定拖拽令牌，不影响常规剪贴板令牌
        sender.authorizeToken("clip-token-2", roots: [clipRoot])
        sender.authorizeDragToken("drag-token-3", roots: [dragRoot], expiresInSeconds: 30)
        sender.revokeDragToken("drag-token-3")
        let dragRevoked = try runPull(token: "drag-token-3", itemName: "drag.txt", destName: "dest-drag-3")
        if case .failed = dragRevoked.phase {
            // expected
        } else {
            throw ClipFileTestError(description: "revoked drag token must fail")
        }
        let clipStillValid = try runPull(token: "clip-token-2", itemName: "clip.txt", destName: "dest-clip-2")
        try cfExpectEqual(clipStillValid.phase, .completed)

        // 7. 过期拖拽令牌必须被拒绝
        sender.authorizeDragToken("drag-token-exp", roots: [dragRoot], expiresInSeconds: 10)
        clockLock.lock()
        mockNow += 15.0
        clockLock.unlock()
        let dragExpired = try runPull(token: "drag-token-exp", itemName: "drag.txt", destName: "dest-drag-exp")
        if case .failed = dragExpired.phase {
            // expected
        } else {
            throw ClipFileTestError(description: "expired drag token must fail")
        }
    }

    // 10. LocalDragCandidateIndex & LocalDragProbeCoordinator 10× 按放防风暴与未跨屏零干预
    test("方案 #4 护栏一/三：LocalDragProbeCoordinator 10× 按放快捷键 O(1) 缓存复用与未跨屏零干预") {
        var coord = LocalDragProbeCoordinator()
        let fileURL = URL(fileURLWithPath: "/tmp/Spec.pdf")
        let entry = RemoteFileTopEntry(name: "Spec.pdf", isDir: false, sizeBytes: 4096)
        let root = AuthorizedFileRoot(indexName: "Spec.pdf", localURL: fileURL, isDirectory: false, knownSizeBytes: 4096)
        let candidate = LocalDragCandidateIndex(
            gestureId: 7,
            fileURLs: [fileURL],
            topEntries: [entry],
            authorizedRoots: [root],
            iconKind: resolveDragFileIconKind(items: [entry]),
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 4096
        )
        try cfExpectEqual(candidate.iconKind, .pdf)
        try cfExpectEqual(candidate.isTransferableFileDrag, true)

        // 1. leftMouseDown -> 仅触发异步基准采集
        let downAction = coord.onLocalMouseDown(gestureId: 7)
        try cfExpectEqual(downAction, .captureBaselineAsync(gestureId: 7))
        coord.recordBaseline(gestureId: 7, changeCount: 101)

        // 2. 达到 4pt 位移且武装 -> 首次派发单次后台探测
        let firstEval = coord.evaluate(gestureId: 7, isLocalDragThresholdMet: true, isTriggerArmed: true)
        try cfExpectEqual(firstEval, .startProbeAsync(gestureId: 7, expectedBaseline: 101))
        try cfExpectEqual(coord.probeDispatchCount, 1)

        // 探测在途时再次评估绝不重复派发
        try cfExpectEqual(coord.evaluate(gestureId: 7, isLocalDragThresholdMet: true, isTriggerArmed: true), .none)
        try cfExpectEqual(coord.probeDispatchCount, 1)

        // 陈旧手势的探测回填必须被忽略
        let staleResult = coord.completeProbe(gestureId: 6, candidate: candidate)
        try cfExpect(staleResult == nil, "stale gestureId probe completion must be ignored")

        // 当前手势回填成功
        let resolved = coord.completeProbe(gestureId: 7, candidate: candidate)
        try cfExpectEqual(resolved, candidate)

        // 3. 10× 反复按放跨屏快捷键：0 新增探测，全部 O(1) 复用内存缓存
        for _ in 0..<10 {
            try cfExpectEqual(
                coord.evaluate(gestureId: 7, isLocalDragThresholdMet: true, isTriggerArmed: false),
                .hideOverlay
            )
            try cfExpectEqual(
                coord.evaluate(gestureId: 7, isLocalDragThresholdMet: true, isTriggerArmed: true),
                .reuseCachedOverlay(candidate)
            )
        }
        try cfExpectEqual(coord.probeDispatchCount, 1, "10x toggle must never re-probe .drag pasteboard")
        try cfExpectEqual(coord.cacheReuseCount, 10, "10x toggle must reuse in-memory cache every time")

        // 4. 跨边晋升成功
        try cfExpectEqual(coord.promoteOnSeamCrossed(gestureId: 7), candidate)

        // 5. 未跨屏直接 leftMouseUp：静默清空内存域，后续晋升返回 nil
        try cfExpectEqual(coord.onLocalMouseUpWithoutCross(gestureId: 7), .hideOverlay)
        try cfExpect(coord.promoteOnSeamCrossed(gestureId: 7) == nil, "mouseUp without cross must clear candidate")

        // 6. 未落盘 Promise 绝不可晋升为跨设备传输
        _ = coord.onLocalMouseDown(gestureId: 8)
        coord.recordBaseline(gestureId: 8, changeCount: 105)
        _ = coord.evaluate(gestureId: 8, isLocalDragThresholdMet: true, isTriggerArmed: true)
        let promised = LocalDragCandidateIndex(
            gestureId: 8,
            fileURLs: [],
            topEntries: [],
            authorizedRoots: [],
            iconKind: .generic,
            itemCount: 0,
            hasDirectories: false,
            knownBytes: 0,
            isUnsupportedPromise: true
        )
        _ = coord.completeProbe(gestureId: 8, candidate: promised)
        try cfExpectEqual(promised.isTransferableFileDrag, false)
        try cfExpect(coord.promoteOnSeamCrossed(gestureId: 8) == nil, "promised-only drag must never promote")
    }

    // 11. Deferred Source-Drag Cancellation 三路径（A 拖回 / B 松快捷键反悔 / C 正式复制投放）+ 断连兜底 + 菜单栏安全停泊点
    test("延迟取消三路径（A 拖回续接 / B 提前松快捷键反悔吞 up / C 正式投放取消源端）与菜单栏安全停泊点") {
        let displayRect = CGRect(x: 1920, y: 0, width: 2560, height: 1440)
        let parkPt = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: displayRect)
        try cfExpectEqual(parkPt, CGPoint(x: 3070, y: 1), "safe parking must stay in menu bar dead zone left of center")
        try cfExpect(parkPt.x >= displayRect.minX + 96.0 && parkPt.x <= displayRect.maxX - 96.0, "safe parking must avoid corner hot zones and menu items")
        try cfExpectEqual(parkPt.y, displayRect.minY + 1.0, "safe parking y must sit 1pt below menu bar top edge")

        let fileURL = URL(fileURLWithPath: "/tmp/Deck.pptx")
        let entry = RemoteFileTopEntry(name: "Deck.pptx", isDir: false, sizeBytes: 8192)
        let candidate = LocalDragCandidateIndex(
            gestureId: 21,
            fileURLs: [fileURL],
            topEntries: [entry],
            authorizedRoots: [AuthorizedFileRoot(indexName: "Deck.pptx", localURL: fileURL, isDirectory: false, knownSizeBytes: 8192)],
            iconKind: .doc,
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 8192
        )

        // 路径 A：跨入后拖错经 0x31 CrossLeave 拉回源端 -> cancel + revokeToken + preserveSourceDragForResume
        do {
            var sm = DeferredSourceDragStateMachine()
            let enterEffects = sm.beginOutboundDrag(
                dragId: "drag-path-a",
                kvmSessionId: 10,
                gestureId: 21,
                originHostId: "mac-1",
                token: "tok-a",
                candidate: candidate
            )
            try cfExpectEqual(enterEffects.count, 1)
            if case .sendDragSyncEnter(let sync) = enterEffects[0] {
                try cfExpectEqual(sync.action, "enter")
                try cfExpectEqual(sync.token, "tok-a")
                try cfExpectEqual(sync.iconKind, .doc)
            } else {
                throw ClipFileTestError(description: "expected sendDragSyncEnter")
            }

            let returnEffects = sm.handleCrossLeaveReturnedToSource(sessionId: 10)
            try cfExpectEqual(returnEffects.count, 3)
            if case .sendDragSyncCancel(let cancel) = returnEffects[0] {
                try cfExpectEqual(cancel.dragId, "drag-path-a")
                try cfExpectEqual(cancel.action, "cancel")
            } else {
                throw ClipFileTestError(description: "expected sendDragSyncCancel on Path A")
            }
            try cfExpectEqual(returnEffects[1], .revokeDragToken("tok-a"))
            try cfExpectEqual(returnEffects[2], .preserveSourceDragForResume)
            try cfExpectEqual(sm.hasActiveSession, false)
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, false, "Path A must NOT swallow local leftMouseUp")
        }

        // 路径 B：跨入后先松跨屏快捷键 -> cancel + revokeToken + 原子取消序列 + 吞并后续物理 leftMouseUp
        do {
            var sm = DeferredSourceDragStateMachine()
            _ = sm.beginOutboundDrag(
                dragId: "drag-path-b",
                kvmSessionId: 11,
                gestureId: 22,
                originHostId: "mac-1",
                token: "tok-b",
                candidate: candidate
            )
            let bEffects = sm.handleTriggerReleasedWhileCrossed()
            try cfExpectEqual(bEffects.count, 3)
            if case .sendDragSyncCancel(let cancel) = bEffects[0] {
                try cfExpectEqual(cancel.dragId, "drag-path-b")
            } else {
                throw ClipFileTestError(description: "expected sendDragSyncCancel on Path B")
            }
            try cfExpectEqual(bEffects[1], .revokeDragToken("tok-b"))
            try cfExpectEqual(bEffects[2], .performAtomicSourceCancelSequence)
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, true)

            // 后续真正松开物理左键 -> 必须被无副作用吞并，绝不泄漏到任何一端
            let (consumed, upEffects) = sm.handlePhysicalLeftMouseUpWhileCrossed(isTriggerStillHeld: false)
            try cfExpectEqual(consumed, true)
            try cfExpectEqual(upEffects, [])
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, false)
        }

        // 路径 B 变体：若在吞并物理左键前先回到了本地态，本地态 leftMouseUp 也必须被吞并
        do {
            var sm = DeferredSourceDragStateMachine()
            _ = sm.beginOutboundDrag(
                dragId: "drag-path-b2",
                kvmSessionId: 12,
                gestureId: 23,
                originHostId: "mac-1",
                token: "tok-b2",
                candidate: candidate
            )
            _ = sm.handleTriggerReleasedWhileCrossed()
            try cfExpectEqual(sm.handlePhysicalLeftMouseUpWhileLocal(), true)
            try cfExpectEqual(sm.handlePhysicalLeftMouseUpWhileLocal(), false)
        }

        // 路径 C：保持按住快捷键并松左键 -> 消费物理 up、发 0x2C DragDropCommit + 原子取消源端（不吊销 token）
        do {
            var sm = DeferredSourceDragStateMachine()
            _ = sm.beginOutboundDrag(
                dragId: "drag-path-c",
                kvmSessionId: 13,
                gestureId: 24,
                originHostId: "mac-1",
                token: "tok-c",
                candidate: candidate
            )
            let (consumed, cEffects) = sm.handlePhysicalLeftMouseUpWhileCrossed(isTriggerStillHeld: true)
            try cfExpectEqual(consumed, true)
            try cfExpectEqual(cEffects, [
                .sendDragDropCommit(DragDropCommitPayload(dragId: "drag-path-c", kvmSessionId: 13)),
                .performAtomicSourceCancelSequence,
            ])
            try cfExpectEqual(sm.hasActiveSession, false)
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, false)
        }

        // 断连 / 3×Esc 兜底
        do {
            var sm = DeferredSourceDragStateMachine()
            _ = sm.beginOutboundDrag(
                dragId: "drag-abort",
                kvmSessionId: 14,
                gestureId: 25,
                originHostId: "mac-1",
                token: "tok-abort",
                candidate: candidate
            )
            let abortEffects = sm.handleAbortOrDisconnect(wasLeftButtonPhysicallyHeld: true)
            try cfExpectEqual(abortEffects.count, 3)
            try cfExpectEqual(abortEffects[1], .revokeDragToken("tok-abort"))
            try cfExpectEqual(abortEffects[2], .performAtomicSourceCancelSequence)
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, true)
            // 新的物理左键按下重置陈旧吞并标记
            sm.handlePhysicalLeftMouseDown()
            try cfExpectEqual(sm.consumeNextPhysicalLeftUp, false)
        }
    }

    // 12. 护栏二：拖拽浮标右上象限锚定 + 四边四角翻转 >= 12pt 热点绝对净空
    test("方案 #4 护栏二：拖拽浮标右上象限锚定与贴边/四角翻转 >= 12pt 光标热点绝对净空") {
        let screen = CGRect(x: 0, y: 0, width: 1728, height: 1117)
        let haloSize = CGSize(width: 112, height: 38)

        // 屏幕中央：必须严格落在右上方 (x + 18, y + 14)
        let centerCursor = CGPoint(x: 800, y: 500)
        let centerOrigin = DragHaloPlacementPolicy.computeOrigin(
            cocoaCursor: centerCursor,
            haloSize: haloSize,
            screenFrame: screen,
            isDragStyle: true
        )
        try cfExpectEqual(centerOrigin, CGPoint(x: 818, y: 514))
        let centerRect = CGRect(origin: centerOrigin, size: haloSize)
        try cfExpect(
            DragHaloPlacementPolicy.distanceFromPoint(centerCursor, to: centerRect) >= 12.0,
            "center drag halo must keep >= 12pt hotspot clearance"
        )

        // 全屏四边与四角极限坐标：无论如何翻转与钳位，都必须在屏内且距光标热点 >= 12pt
        let edgePoints: [CGPoint] = [
            CGPoint(x: 0, y: 0),
            CGPoint(x: 1727, y: 0),
            CGPoint(x: 0, y: 1116),
            CGPoint(x: 1727, y: 1116),
            CGPoint(x: 1700, y: 1095),
            CGPoint(x: 10, y: 1100),
            CGPoint(x: 1715, y: 500),
            CGPoint(x: 864, y: 1110),
        ]
        for pt in edgePoints {
            let origin = DragHaloPlacementPolicy.computeOrigin(
                cocoaCursor: pt,
                haloSize: haloSize,
                screenFrame: screen,
                isDragStyle: true
            )
            let rect = CGRect(origin: origin, size: haloSize)
            let dist = DragHaloPlacementPolicy.distanceFromPoint(pt, to: rect)
            try cfExpect(dist >= 12.0, "drag halo at \(pt) violated >= 12pt clearance: got \(dist)")
            try cfExpect(rect.minX >= screen.minX && rect.maxX <= screen.maxX, "drag halo X out of screen at \(pt)")
            try cfExpect(rect.minY >= screen.minY && rect.maxY <= screen.maxY, "drag halo Y out of screen at \(pt)")
        }
    }

    // 13. 回退默认目录胶囊 6.0s 停留时长与跨设备拖拽零剪贴板污染验证
    test("回退默认目录胶囊 6.0s 完成态停留时长与跨设备拖拽零剪贴板状态污染") {
        // 13a. 回退默认目录强制 6.0s 停留（即便为 <250ms 极速小文件也延长至 6.0s）
        var sm = TransferCapsuleVisibilityStateMachine()
        sm.onTransferStarted(transferId: "tr-drop-fallback", at: 500.0)
        let hold = sm.onTransferCompleted(
            transferId: "tr-drop-fallback",
            at: 500.05,
            isFastTransfer: true,
            isDropFallbackToDefault: true
        )
        try cfExpectEqual(hold, TransferCapsuleVisibilityStateMachine.fallbackCompletionFadeSeconds)
        try cfExpectEqual(hold, 6.0)
        try cfExpectEqual(sm.onTick(at: 505.85).isCapsuleVisible, true)  // +5.8s 仍清晰可见
        try cfExpectEqual(sm.onTick(at: 506.10), .hidden)               // +6.05s 自动淡出

        let baseSnap = TransferProgressSnapshot(
            transferId: "tr-drop-fallback",
            direction: .receiving,
            title: "Photo.png",
            itemCount: 1,
            completedFiles: 1,
            totalFiles: 1,
            bytesDone: 2048,
            totalBytes: 2048,
            manifestFinal: true,
            speedBytesPerSec: 10240,
            etaSeconds: 0,
            phase: .completed,
            destinationURL: URL(fileURLWithPath: "/tmp/Downloads", isDirectory: true),
            finalizedURLs: [URL(fileURLWithPath: "/tmp/Downloads/Photo.png")],
            startedAtUptime: 500.0
        )
        let enriched = baseSnap.withDropFallbackNotice(
            title: "未识别落点目录，已存至默认目录",
            pathSummary: "~/Downloads"
        )
        try cfExpectEqual(enriched.isDropFallbackToDefault, true)
        try cfExpectEqual(enriched.fallbackNoticeTitle, "未识别落点目录，已存至默认目录")
        try cfExpectEqual(enriched.fallbackNoticePathSummary, "~/Downloads")

        // 13b. 跨设备拖拽走 FileStreamEngine 独立令牌槽拉流时，双端 ClipboardSyncEngine 的逻辑时钟与剪贴板状态 100% 零污染
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-drag-zero-clip-\(UUID().uuidString)", isDirectory: true)
        let srcFile = tmpDir.appendingPathComponent("Contract.pdf")
        let dstDir = tmpDir.appendingPathComponent("out", isDirectory: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmpDir) }
        try Data("DRAG_PDF_BYTES".utf8).write(to: srcFile)

        let txA = LoopbackSynergyTransport()
        let txB = LoopbackSynergyTransport()
        let engineA = ClipboardSyncEngine(localHostId: "mac-src", transport: txA)
        let engineB = ClipboardSyncEngine(localHostId: "mac-dst", transport: txB)
        txA.peerEngine = engineB
        txB.peerEngine = engineA

        // 先在常规剪贴板中写入一条用户文本（clock=1），随后执行一次完整跨设备拖拽拉流
        _ = engineA.handleLocalCopy(changeCount: 1, pasteboardTypes: ["public.utf8-plain-text"], payload: .plainText("keep-clipboard-intact"))
        try cfExpectEqual(engineA.logicalClock, 1)
        try cfExpectEqual(engineB.logicalClock, 1)
        try cfExpectEqual(engineB.currentState, .remoteText)
        try cfExpect(engineB.armedRemoteFileIndex == nil)

        let dragToken = FileTreeWalker.generateCapabilityToken()
        engineA.fileStream.authorizeDragToken(
            dragToken,
            roots: [AuthorizedFileRoot(indexName: "Contract.pdf", localURL: srcFile, isDirectory: false, knownSizeBytes: 14)],
            expiresInSeconds: 30
        )
        let dragDoneSem = DispatchSemaphore(value: 0)
        var dragTerminal: TransferProgressSnapshot?
        let ephemeralIndex = RemoteFileIndexPayload(
            clock: 0,
            originHostId: "mac-src",
            cleared: false,
            token: dragToken,
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 14,
            items: [RemoteFileTopEntry(name: "Contract.pdf", isDir: false, sizeBytes: 14)]
        )
        let tid = engineB.fileStream.startPull(index: ephemeralIndex, destinationDir: dstDir, targetOs: "macos") { snap in
            dragTerminal = snap
            dragDoneSem.signal()
        }
        try cfExpect(tid != nil)
        try cfExpect(dragDoneSem.wait(timeout: .now() + 5.0) == .success)
        try cfExpectEqual(dragTerminal?.phase, .completed)
        try cfExpectEqual(try String(contentsOf: dstDir.appendingPathComponent("Contract.pdf"), encoding: .utf8), "DRAG_PDF_BYTES")

        // 拖拽完成后双端常规剪贴板逻辑时钟、当前状态与 armedRemoteFileIndex 纹丝未动！
        try cfExpectEqual(engineA.logicalClock, 1)
        try cfExpectEqual(engineB.logicalClock, 1)
        try cfExpectEqual(engineB.currentState, .remoteText)
        try cfExpect(engineB.armedRemoteFileIndex == nil)
    }

    // 14. Drop Target Resolution Policy: window layers, Desktop AX subroles, MenuBar chrome roles, Finder bounds matching & privacy-safe drop logging
    test("PasteTargetPolicy 跨设备拖拽落点策略：窗口层级过滤、桌面 subrole、菜单栏角色、访达 bounds 匹配与脱敏诊断") {
        let dockLevel = 20

        // 14a. isInteractiveAppWindowLayer
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(0, dockWindowLevel: dockLevel), true)   // normal
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(3, dockWindowLevel: dockLevel), true)   // floating
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(8, dockWindowLevel: dockLevel), true)   // modal
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(19, dockWindowLevel: dockLevel), true)  // utility
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(-2_147_483_623, dockWindowLevel: dockLevel), false) // desktop
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(-20, dockWindowLevel: dockLevel), false)            // backstop
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(20, dockWindowLevel: dockLevel), false)             // dock
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(24, dockWindowLevel: dockLevel), false)             // mainMenu / screencaptureui
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(25, dockWindowLevel: dockLevel), false)             // status
        try cfExpectEqual(PasteTargetPolicy.isInteractiveAppWindowLayer(500, dockWindowLevel: dockLevel), false)            // dragging

        // 14b. isDesktopAXSubrole
        try cfExpectEqual(PasteTargetPolicy.isDesktopAXSubrole("AXDesktop"), true)
        try cfExpectEqual(PasteTargetPolicy.isDesktopAXSubrole("AXDesktopWindow"), true)
        try cfExpectEqual(PasteTargetPolicy.isDesktopAXSubrole("AXStandardWindow"), false)
        try cfExpectEqual(PasteTargetPolicy.isDesktopAXSubrole(nil), false)

        // 14c. isMenuChromeAXRole
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXMenuBar"), true)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXMenuBarItem"), true)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXMenu"), true)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXMenuItem"), true)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXWindow"), false)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole("AXGroup"), false)
        try cfExpectEqual(PasteTargetPolicy.isMenuChromeAXRole(nil), false)

        // 14d. parseFinderBoundsAppleScriptOutput & matchFinderWindowBounds
        let sampleOutput = """
        100,120,900,720|virtual:
        100,120,900,720|path:/Users/test/Downloads/
        -2560,-535,-1000,400|path:/Users/test/Projects/
        malformed-line-without-pipe
        1,2,3|path:/bad
        """
        let parsed = PasteTargetPolicy.parseFinderBoundsAppleScriptOutput(sampleOutput)
        try cfExpectEqual(parsed.count, 3)
        try cfExpectEqual(parsed[0].rect, CGRect(x: 100, y: 120, width: 800, height: 600))
        try cfExpectEqual(parsed[0].path, nil)
        try cfExpectEqual(parsed[1].path, "/Users/test/Downloads/")
        try cfExpectEqual(parsed[2].rect, CGRect(x: -2560, y: -535, width: 1560, height: 935))
        try cfExpectEqual(parsed[2].path, "/Users/test/Projects/")

        // 前层虚拟视图与后层普通窗重叠时，bounds 精确命中前层虚拟视图 -> 返回 .virtualView，绝不穿透到后层普通窗
        let frontVirtualMatch = PasteTargetPolicy.matchFinderWindowBounds(
            windows: parsed,
            targetWindowBounds: CGRect(x: 100, y: 120, width: 800, height: 600),
            dropCGPoint: CGPoint(x: 300, y: 300)
        )
        try cfExpectEqual(frontVirtualMatch, .virtualView)

        // Z-order 回退（targetWindowBounds == nil）：同样优先命中排在前面的虚拟视图，绝不穿透到后层
        let zOrderVirtualMatch = PasteTargetPolicy.matchFinderWindowBounds(
            windows: parsed,
            targetWindowBounds: nil,
            dropCGPoint: CGPoint(x: 300, y: 300)
        )
        try cfExpectEqual(zOrderVirtualMatch, .virtualView)

        // 多显示器负坐标精确匹配（容差 <= 16pt 内）
        let negDisplayMatch = PasteTargetPolicy.matchFinderWindowBounds(
            windows: parsed,
            targetWindowBounds: CGRect(x: -2555, y: -530, width: 1550, height: 930),
            dropCGPoint: CGPoint(x: -1800, y: -100)
        )
        try cfExpectEqual(negDisplayMatch, .matchedPath("/Users/test/Projects/"))

        // Z-order 点包含回退命中多显示器负坐标实体访达窗口
        let zOrderNegMatch = PasteTargetPolicy.matchFinderWindowBounds(
            windows: parsed,
            targetWindowBounds: nil,
            dropCGPoint: CGPoint(x: -1800, y: -100)
        )
        try cfExpectEqual(zOrderNegMatch, .matchedPath("/Users/test/Projects/"))

        // 坐标不在任何访达窗口内 -> .noMatch
        let outsideMatch = PasteTargetPolicy.matchFinderWindowBounds(
            windows: parsed,
            targetWindowBounds: nil,
            dropCGPoint: CGPoint(x: 1400, y: 900)
        )
        try cfExpectEqual(outsideMatch, .noMatch)

        // 14e. formatPrivacySafeDiagnosticSummary with & without dropPoint / resolutionStage
        let baseSummary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
            frontmostBundleId: "com.apple.finder",
            targetKindLabel: "desktop",
            source: .axDesktop,
            elapsedMs: 1.25,
            itemCount: 2
        )
        try cfExpectEqual(
            baseSummary,
            "跨机文件粘贴目标解析: app=com.apple.finder kind=desktop source=ax_desktop items=2 cost=1.2ms"
        )

        let dropSummary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
            frontmostBundleId: "com.apple.finder",
            targetKindLabel: "finderWindow",
            source: .appleScriptFrontWindow,
            elapsedMs: 12.6,
            itemCount: 1,
            dropPoint: CGPoint(x: -1200.4, y: 345.7),
            resolutionStage: "applescript_bounds"
        )
        try cfExpectEqual(
            dropSummary,
            "跨机文件粘贴目标解析: app=com.apple.finder kind=finderWindow source=applescript_front_window items=1 cost=12.6ms pt=(-1200,346) stage=applescript_bounds"
        )
        try cfExpect(!dropSummary.contains("/Users/"), "drop summary must not leak directory paths")
    }

    // 15. PeerBulkScheduler 优先级/DRR/背压撤回 + 大小文件并发 P1 抢占 + 同名无冲突落盘
    test("并发大小文件 + PeerBulkScheduler P0/P1/P2 抢占、DRR 公平轮询、背压撤回与同名并发无覆盖落盘") {
        // 15a. 确定性单步验证 PeerBulkScheduler：P0 > P1 > P2 与双流 DRR
        do {
            let sched = PeerBulkScheduler(maxQueuedFramesPerStream: 2, drrQuantumBytes: 64 * 1024, autoStartWriter: false) { _ in true }
            defer { sched.close() }

            // 先入队两路 P2 大文件（流 101 256KB，流 102 64KB），再入队 P1 小文件（流 103）与 P0 元信息（流 104）
            let p2Big = Data(repeating: 0xAA, count: 128 * 1024)
            let p2Mid = Data(repeating: 0xBB, count: 64 * 1024)
            let p1Small = Data(repeating: 0xCC, count: 32 * 1024)
            let p0Meta = Data("manifest".utf8)

            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 101, payload: p2Big, priority: .p2BulkFair)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 102, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 102, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 103, payload: p1Small, priority: .p1FastLane)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileStreamManifest, streamId: 104, payload: p0Meta, priority: .p0Control)), .enqueued)

            try cfExpectEqual(sched.hasPendingHighPriorityBulk, true)

            // 出队顺序严格为：P0(104) -> P1(103) -> P2 DRR（流 102 64KB 先达 deficit，随后流 101 128KB 与流 102 64KB 交替）
            let d1 = sched.dequeueNextForTesting()
            let d2 = sched.dequeueNextForTesting()
            let d3 = sched.dequeueNextForTesting()
            let d4 = sched.dequeueNextForTesting()
            let d5 = sched.dequeueNextForTesting()
            try cfExpectEqual(d1?.streamId, 104, "P0 manifest must dequeue first")
            try cfExpectEqual(d2?.streamId, 103, "P1 fast-lane chunk must preempt P2")
            try cfExpectEqual(d3?.streamId, 102, "DRR 64KB stream should qualify before 128KB stream on first 64KB quantum")
            try cfExpect(Set([d4?.streamId, d5?.streamId]) == Set([101, 102]), "both P2 streams must complete fairly")

            // 验证单流 2 帧背压阻塞 & purgeBulkStream 立即唤醒 + close() 立即返回 .disconnected
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 200, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 200, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            let blockedSem = DispatchSemaphore(value: 0)
            var blockedResult: PeerBulkEnqueueResult?
            DispatchQueue.global().async {
                blockedResult = sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 200, payload: p2Mid, priority: .p2BulkFair))
                blockedSem.signal()
            }
            // 等待后台线程进入背压阻塞，随后撤回流 200
            Thread.sleep(forTimeInterval: 0.02)
            sched.purgeBulkStream(streamId: 200)
            try cfExpect(blockedSem.wait(timeout: .now() + 2.0) == .success, "purgeBulkStream must wake blocked sender")
            try cfExpectEqual(blockedResult, .purged)

            // close() 唤醒阻塞发送者返回 .disconnected
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 201, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            try cfExpectEqual(sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 201, payload: p2Mid, priority: .p2BulkFair)), .enqueued)
            let closeSem = DispatchSemaphore(value: 0)
            var closeResult: PeerBulkEnqueueResult?
            DispatchQueue.global().async {
                closeResult = sched.enqueue(PeerBulkFrame(msgType: .fileChunkData, streamId: 201, payload: p2Mid, priority: .p2BulkFair))
                closeSem.signal()
            }
            Thread.sleep(forTimeInterval: 0.02)
            sched.close()
            try cfExpect(closeSem.wait(timeout: .now() + 2.0) == .success, "close() must wake blocked sender")
            try cfExpectEqual(closeResult, .disconnected)
        }

        // 15b. 端到端大小文件并发传输：大文件进行中拉取小文件，小文件经 P1 快车道抢先完成，双方 SHA-256 100% 匹配
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-prio-test-\(UUID().uuidString)", isDirectory: true)
        let srcDir = tmpDir.appendingPathComponent("src", isDirectory: true)
        let dstDir = tmpDir.appendingPathComponent("dst", isDirectory: true)
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmpDir) }

        // 构造大文件（2.5 MB，测试中将快车道阈值设为 512KB、首段突发 128KB，使大文件迅速进入 P2）与小文件（192 KB -> 全程 P1）
        let bigData = makePatternData(count: 2_560 * 1024, mul: 31, add: 7)
        let smallData = makePatternData(count: 192 * 1024, mul: 17, add: 3)
        let bigURL = srcDir.appendingPathComponent("BigArchive.bin")
        let smallURL = srcDir.appendingPathComponent("QuickNote.bin")
        try bigData.write(to: bigURL)
        try smallData.write(to: smallURL)

        let txA = ScheduledLoopbackSynergyTransport()
        let txB = ScheduledLoopbackSynergyTransport()
        let engineA = FileStreamEngine(
            transport: txA,
            smallFileFastLaneThresholdBytes: 512 * 1024,
            initialBurstFastLaneBytes: 128 * 1024
        )
        let engineB = FileStreamEngine(
            transport: txB,
            smallFileFastLaneThresholdBytes: 512 * 1024,
            initialBurstFastLaneBytes: 128 * 1024
        )
        txA.peerFileStream = engineB
        txB.peerFileStream = engineA
        defer {
            txA.closeScheduler()
            txB.closeScheduler()
        }

        // 对大文件的 P2 帧施加轻微限速（3ms/帧），确保测试稳定观察 P1 抢占大文件先完成
        let bigStartedSem = DispatchSemaphore(value: 0)
        var bigP2ChunksSeen = 0
        let seenLock = NSLock()
        txA.onBeforeDeliverBulkFrame = { frame in
            if frame.msgType == .fileChunkData && frame.priority == .p2BulkFair {
                seenLock.lock()
                bigP2ChunksSeen += 1
                let count = bigP2ChunksSeen
                seenLock.unlock()
                if count == 2 {
                    bigStartedSem.signal()
                }
                Thread.sleep(forTimeInterval: 0.004)
            }
        }

        engineA.authorizeToken("tok-big", roots: [
            AuthorizedFileRoot(indexName: "BigArchive.bin", localURL: bigURL, isDirectory: false, knownSizeBytes: UInt64(bigData.count))
        ])
        engineA.authorizeToken("tok-small", roots: [
            AuthorizedFileRoot(indexName: "QuickNote.bin", localURL: smallURL, isDirectory: false, knownSizeBytes: UInt64(smallData.count))
        ])

        let completionLock = NSLock()
        var completionOrder: [String] = []
        let bigDoneSem = DispatchSemaphore(value: 0)
        let smallDoneSem = DispatchSemaphore(value: 0)
        var bigFinalSnap: TransferProgressSnapshot?
        var smallFinalSnap: TransferProgressSnapshot?

        let bigIdx = RemoteFileIndexPayload(
            clock: 1, originHostId: "A", cleared: false, token: "tok-big",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(bigData.count),
            items: [RemoteFileIndexItem(name: "BigArchive.bin", isDir: false, sizeBytes: UInt64(bigData.count))]
        )
        let smallIdx = RemoteFileIndexPayload(
            clock: 2, originHostId: "A", cleared: false, token: "tok-small",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(smallData.count),
            items: [RemoteFileIndexItem(name: "QuickNote.bin", isDir: false, sizeBytes: UInt64(smallData.count))]
        )

        let bigTid = engineB.startPull(index: bigIdx, destinationDir: dstDir) { snap in
            completionLock.lock()
            completionOrder.append("big")
            bigFinalSnap = snap
            completionLock.unlock()
            bigDoneSem.signal()
        }
        try cfExpect(bigTid != nil, "big pull must start")
        try cfExpect(bigStartedSem.wait(timeout: .now() + 3.0) == .success, "big transfer must enter P2 phase")

        // 在大文件传输中途并发拉取小文件
        let smallTid = engineB.startPull(index: smallIdx, destinationDir: dstDir) { snap in
            completionLock.lock()
            completionOrder.append("small")
            smallFinalSnap = snap
            completionLock.unlock()
            smallDoneSem.signal()
        }
        try cfExpect(smallTid != nil, "concurrent small pull must start while big pull is active")

        try cfExpect(smallDoneSem.wait(timeout: .now() + 5.0) == .success, "small transfer should finish rapidly via P1")
        try cfExpect(bigDoneSem.wait(timeout: .now() + 8.0) == .success, "big transfer should also finish cleanly")
        try cfExpectEqual(smallFinalSnap?.phase, .completed)
        try cfExpectEqual(bigFinalSnap?.phase, .completed)
        try cfExpectEqual(completionOrder, ["small", "big"], "P1 small file must overtake and complete before P2 big file")

        // 校验双方落盘内容 100% 匹配
        let landedBig = try Data(contentsOf: dstDir.appendingPathComponent("BigArchive.bin"))
        let landedSmall = try Data(contentsOf: dstDir.appendingPathComponent("QuickNote.bin"))
        try cfExpectEqual(SHA256.hash(data: landedBig).peerHexLowercased, SHA256.hash(data: bigData).peerHexLowercased)
        try cfExpectEqual(SHA256.hash(data: landedSmall).peerHexLowercased, SHA256.hash(data: smallData).peerHexLowercased)

        // 15c. 并发同名文件落盘（共享 destinationRenameLock 绝不互相覆盖）
        let sameDst = tmpDir.appendingPathComponent("same-dst", isDirectory: true)
        try fm.createDirectory(at: sameDst, withIntermediateDirectories: true)
        let dup1Data = Data(repeating: 0x11, count: 64 * 1024)
        let dup2Data = Data(repeating: 0x22, count: 64 * 1024)
        let dup1URL = srcDir.appendingPathComponent("Same.dat")
        let dup2Dir = srcDir.appendingPathComponent("sub", isDirectory: true)
        try fm.createDirectory(at: dup2Dir, withIntermediateDirectories: true)
        let dup2URL = dup2Dir.appendingPathComponent("Same.dat")
        try dup1Data.write(to: dup1URL)
        try dup2Data.write(to: dup2URL)

        engineA.authorizeToken("tok-dup-1", roots: [
            AuthorizedFileRoot(indexName: "Same.dat", localURL: dup1URL, isDirectory: false, knownSizeBytes: UInt64(dup1Data.count))
        ])
        engineA.authorizeToken("tok-dup-2", roots: [
            AuthorizedFileRoot(indexName: "Same.dat", localURL: dup2URL, isDirectory: false, knownSizeBytes: UInt64(dup2Data.count))
        ])
        let dupSem1 = DispatchSemaphore(value: 0)
        let dupSem2 = DispatchSemaphore(value: 0)
        var dupSnap1: TransferProgressSnapshot?
        var dupSnap2: TransferProgressSnapshot?
        let idx1 = RemoteFileIndexPayload(
            clock: 3, originHostId: "A", cleared: false, token: "tok-dup-1",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(dup1Data.count),
            items: [RemoteFileIndexItem(name: "Same.dat", isDir: false, sizeBytes: UInt64(dup1Data.count))]
        )
        let idx2 = RemoteFileIndexPayload(
            clock: 4, originHostId: "A", cleared: false, token: "tok-dup-2",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(dup2Data.count),
            items: [RemoteFileIndexItem(name: "Same.dat", isDir: false, sizeBytes: UInt64(dup2Data.count))]
        )
        _ = engineB.startPull(index: idx1, destinationDir: sameDst) { s in dupSnap1 = s; dupSem1.signal() }
        _ = engineB.startPull(index: idx2, destinationDir: sameDst) { s in dupSnap2 = s; dupSem2.signal() }
        try cfExpect(dupSem1.wait(timeout: .now() + 5.0) == .success)
        try cfExpect(dupSem2.wait(timeout: .now() + 5.0) == .success)
        try cfExpectEqual(dupSnap1?.phase, .completed)
        try cfExpectEqual(dupSnap2?.phase, .completed)
        let urls = Set((dupSnap1?.finalizedURLs ?? []) + (dupSnap2?.finalizedURLs ?? []))
        try cfExpectEqual(urls.count, 2, "concurrent same-name drops must produce 2 distinct files without overwrite")
        let landedSet = Set(try urls.map { try Data(contentsOf: $0) })
        try cfExpectEqual(landedSet, Set([dup1Data, dup2Data]))
    }

    // 16. 双向并发测试：A->B 与 B->A 同时流式传输互不阻塞且均完整落盘
    test("双向并发流式传输：A->B 与 B->A 同时传输互不阻塞且 SHA-256 双双匹配") {
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-bidir-\(UUID().uuidString)", isDirectory: true)
        let srcA = tmpDir.appendingPathComponent("srcA", isDirectory: true)
        let srcB = tmpDir.appendingPathComponent("srcB", isDirectory: true)
        let dstA = tmpDir.appendingPathComponent("dstA", isDirectory: true)
        let dstB = tmpDir.appendingPathComponent("dstB", isDirectory: true)
        for d in [srcA, srcB, dstA, dstB] {
            try fm.createDirectory(at: d, withIntermediateDirectories: true)
        }
        defer { try? fm.removeItem(at: tmpDir) }

        let dataAB = makePatternData(count: 1024 * 1024, mul: 13, add: 5)
        let dataBA = makePatternData(count: 1024 * 1024, mul: 29, add: 11)
        let fileAB = srcA.appendingPathComponent("FromA.bin")
        let fileBA = srcB.appendingPathComponent("FromB.bin")
        try dataAB.write(to: fileAB)
        try dataBA.write(to: fileBA)

        let txA = ScheduledLoopbackSynergyTransport()
        let txB = ScheduledLoopbackSynergyTransport()
        let engineA = FileStreamEngine(transport: txA)
        let engineB = FileStreamEngine(transport: txB)
        engineA.supportsRustChunks = { true }
        engineB.supportsRustChunks = { true }
        txA.peerFileStream = engineB
        txB.peerFileStream = engineA
        defer {
            txA.closeScheduler()
            txB.closeScheduler()
        }

        engineA.authorizeToken("tok-ab", roots: [
            AuthorizedFileRoot(indexName: "FromA.bin", localURL: fileAB, isDirectory: false, knownSizeBytes: UInt64(dataAB.count))
        ])
        engineB.authorizeToken("tok-ba", roots: [
            AuthorizedFileRoot(indexName: "FromB.bin", localURL: fileBA, isDirectory: false, knownSizeBytes: UInt64(dataBA.count))
        ])

        let idxAB = RemoteFileIndexPayload(
            clock: 1, originHostId: "A", cleared: false, token: "tok-ab",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(dataAB.count),
            items: [RemoteFileIndexItem(name: "FromA.bin", isDir: false, sizeBytes: UInt64(dataAB.count))]
        )
        let idxBA = RemoteFileIndexPayload(
            clock: 2, originHostId: "B", cleared: false, token: "tok-ba",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(dataBA.count),
            items: [RemoteFileIndexItem(name: "FromB.bin", isDir: false, sizeBytes: UInt64(dataBA.count))]
        )

        let receivedV3 = DispatchSemaphore(value: 0)
        engineB.onChunkProtocol = { v3 in if v3 { receivedV3.signal() } }
        let semAB = DispatchSemaphore(value: 0)
        let semBA = DispatchSemaphore(value: 0)
        var snapAB: TransferProgressSnapshot?
        var snapBA: TransferProgressSnapshot?

        let tidAB = engineB.startPull(index: idxAB, destinationDir: dstB) { s in snapAB = s; semAB.signal() }
        let tidBA = engineA.startPull(index: idxBA, destinationDir: dstA) { s in snapBA = s; semBA.signal() }
        try cfExpect(tidAB != nil && tidBA != nil, "both bidirectional pulls must start concurrently")

        try cfExpect(semAB.wait(timeout: .now() + 6.0) == .success, "A->B transfer timed out")
        try cfExpect(semBA.wait(timeout: .now() + 6.0) == .success, "B->A transfer timed out")
        try cfExpect(receivedV3.wait(timeout: .now() + 1) == .success &&
                     receivedV3.wait(timeout: .now() + 1) == .success, "both directions negotiated v3")
        try cfExpectEqual(snapAB?.phase, .completed)
        try cfExpectEqual(snapBA?.phase, .completed)

        try cfExpectEqual(try Data(contentsOf: dstB.appendingPathComponent("FromA.bin")), dataAB)
        try cfExpectEqual(try Data(contentsOf: dstA.appendingPathComponent("FromB.bin")), dataBA)
    }

    // 17. 取消死锁回归（M1/M2）：严禁在 .cancelled 后发出任何 .active 快照、严禁伪造 0x29(ok=false)、单调 seq 且立即发起新传输成功
    test("M1/M2 取消死锁回归：单调 seq、取消后零僵尸 .active、不伪造 0x29(ok=false) 且立即发起新传输成功") {
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-cancel-m1m2-\(UUID().uuidString)", isDirectory: true)
        let srcDir = tmpDir.appendingPathComponent("src", isDirectory: true)
        let dstDir = tmpDir.appendingPathComponent("dst", isDirectory: true)
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmpDir) }

        let largeData = makePatternData(count: 2 * 1024 * 1024, mul: 1, add: 0)
        let freshData = Data("FRESH_TRANSFER_AFTER_CANCEL".utf8)
        let largeURL = srcDir.appendingPathComponent("CancelMe.bin")
        let freshURL = srcDir.appendingPathComponent("Fresh.txt")
        try largeData.write(to: largeURL)
        try freshData.write(to: freshURL)

        let txA = ScheduledLoopbackSynergyTransport()
        let txB = ScheduledLoopbackSynergyTransport()
        let engineA = FileStreamEngine(transport: txA)
        let engineB = FileStreamEngine(transport: txB)
        txA.peerFileStream = engineB
        txB.peerFileStream = engineA
        defer {
            txA.closeScheduler()
            txB.closeScheduler()
        }

        // 在第 3 个分片时发信号并轻微节流，使我们在传输中段确定性触发取消
        let midFlightSem = DispatchSemaphore(value: 0)
        var chunkCount = 0
        let countLock = NSLock()
        var slowDownEnabled = true
        txA.onBeforeDeliverBulkFrame = { frame in
            if frame.msgType == .fileChunkData {
                countLock.lock()
                chunkCount += 1
                let c = chunkCount
                let slow = slowDownEnabled
                countLock.unlock()
                if c == 3 {
                    midFlightSem.signal()
                }
                if slow {
                    Thread.sleep(forTimeInterval: 0.015)
                }
            }
        }

        let snapLock = NSLock()
        var senderSnaps: [TransferProgressSnapshot] = []
        var receiverSnaps: [TransferProgressSnapshot] = []
        let senderCancelledSem = DispatchSemaphore(value: 0)
        let receiverCancelledSem = DispatchSemaphore(value: 0)

        engineA.onProgressUpdate = { snap in
            snapLock.lock()
            senderSnaps.append(snap)
            snapLock.unlock()
            if snap.phase == .cancelled {
                senderCancelledSem.signal()
            }
        }
        engineB.onProgressUpdate = { snap in
            snapLock.lock()
            receiverSnaps.append(snap)
            snapLock.unlock()
            if snap.phase == .cancelled {
                receiverCancelledSem.signal()
            }
        }

        engineA.authorizeToken("tok-cancel", roots: [
            AuthorizedFileRoot(indexName: "CancelMe.bin", localURL: largeURL, isDirectory: false, knownSizeBytes: UInt64(largeData.count))
        ])
        engineA.authorizeToken("tok-fresh", roots: [
            AuthorizedFileRoot(indexName: "Fresh.txt", localURL: freshURL, isDirectory: false, knownSizeBytes: UInt64(freshData.count))
        ])

        let cancelIdx = RemoteFileIndexPayload(
            clock: 1, originHostId: "A", cleared: false, token: "tok-cancel",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(largeData.count),
            items: [RemoteFileIndexItem(name: "CancelMe.bin", isDir: false, sizeBytes: UInt64(largeData.count))]
        )
        guard let cancelTid = engineB.startPull(index: cancelIdx, destinationDir: dstDir) else {
            throw ClipFileTestError(description: "startPull should succeed")
        }
        try cfExpect(midFlightSem.wait(timeout: .now() + 3.0) == .success, "should reach mid-flight")

        // 接收端同步发起取消
        try cfExpectEqual(engineB.cancelTransfer(transferId: cancelTid), true)
        // M2：同步摘除后接收端立刻无活跃任务
        try cfExpectEqual(engineB.hasActiveTransfer, false, "M2: receive slot must be freed synchronously on cancel")
        try cfExpect(receiverCancelledSem.wait(timeout: .now() + 2.0) == .success)
        try cfExpect(senderCancelledSem.wait(timeout: .now() + 2.0) == .success)

        // 稍作短暂等待以捕获任何可能晚到的乱序僵尸快照（如果有 bug 会在这里暴露）
        Thread.sleep(forTimeInterval: 0.08)

        // 验证单调 seq 与取消后绝对零 .active/.preparing/.paused 僵尸帧
        snapLock.lock()
        let txList = senderSnaps.filter { $0.transferId == cancelTid }
        let rxList = receiverSnaps.filter { $0.transferId == cancelTid }
        snapLock.unlock()

        for (label, list) in [("sender", txList), ("receiver", rxList)] {
            var prevSeq: UInt64 = 0
            var sawCancelled = false
            for s in list {
                try cfExpect(s.sequence > prevSeq, "\(label) sequence must strictly increase: \(s.sequence) <= \(prevSeq)")
                prevSeq = s.sequence
                if sawCancelled {
                    throw ClipFileTestError(description: "\(label) emitted zombie snapshot \(s.phase) after .cancelled!")
                }
                if s.phase == .cancelled {
                    sawCancelled = true
                }
            }
            try cfExpect(sawCancelled, "\(label) must have emitted .cancelled")
        }

        // M2：严禁发送端伪造 0x29 FileStreamEnd(ok=false)
        let forgedFailedStreamEnd = txA.sentBulkFrames.contains { frame in
            guard frame.msgType == .fileStreamEnd,
                  let end = try? JSONDecoder().decode(FileStreamEndPayload.self, from: frame.payload) else {
                return false
            }
            return end.transferId == cancelTid && !end.ok
        }
        try cfExpectEqual(forgedFailedStreamEnd, false, "M2: cancelled sender must never emit 0x29 FileStreamEnd(ok=false)")

        // .midisplay-part 暂存文件已被异步清理
        let cleaned = waitUntil(timeoutSeconds: 2.0) {
            let items = (try? fm.contentsOfDirectory(atPath: dstDir.path)) ?? []
            return items.filter { $0.contains(".midisplay-part") }.isEmpty
        }
        try cfExpect(cleaned, "cancelled receive must clean up .midisplay-part")

        // 取消后立即发起新传输必须 100% 正常完成（绝不锁死）
        countLock.lock()
        slowDownEnabled = false
        countLock.unlock()
        let freshSem = DispatchSemaphore(value: 0)
        var freshSnap: TransferProgressSnapshot?
        let freshIdx = RemoteFileIndexPayload(
            clock: 2, originHostId: "A", cleared: false, token: "tok-fresh",
            itemCount: 1, hasDirectories: false, knownBytes: UInt64(freshData.count),
            items: [RemoteFileIndexItem(name: "Fresh.txt", isDir: false, sizeBytes: UInt64(freshData.count))]
        )
        let freshTid = engineB.startPull(index: freshIdx, destinationDir: dstDir) { s in
            freshSnap = s
            freshSem.signal()
        }
        try cfExpect(freshTid != nil, "new pull immediately after cancel must succeed")
        try cfExpect(freshSem.wait(timeout: .now() + 3.0) == .success)
        try cfExpectEqual(freshSnap?.phase, .completed)
        try cfExpectEqual(try Data(contentsOf: dstDir.appendingPathComponent("Fresh.txt")), freshData)
    }

    // 18. 单任务暂停/继续 + 带宽让渡 + 接收端在途分片无损吸收 + 取消已暂停任务
    test("双向单任务暂停/继续：带宽让渡并发传完小文件、对端触发续传零重传 SHA-256 校验、在途分片吸收与取消已暂停任务") {
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-pause-resume-\(UUID().uuidString)", isDirectory: true)
        let srcDir = tmpDir.appendingPathComponent("src", isDirectory: true)
        let dstDir = tmpDir.appendingPathComponent("dst", isDirectory: true)
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmpDir) }

        // 18a. 发送端暂停 -> 对端同步 .paused -> 暂停期间并发传完小文件 -> 接收端触发恢复 -> 大文件零重传完成且 SHA-256 匹配
        do {
            let bigData = makePatternData(count: 1_536 * 1024, mul: 37, add: 9)
            let smallData = makePatternData(count: 96 * 1024, mul: 19, add: 1)
            let bigURL = srcDir.appendingPathComponent("Movie.bin")
            let smallURL = srcDir.appendingPathComponent("Note.bin")
            try bigData.write(to: bigURL)
            try smallData.write(to: smallURL)

            let txA = ScheduledLoopbackSynergyTransport()
            let txB = ScheduledLoopbackSynergyTransport()
            let engineA = FileStreamEngine(
                transport: txA,
                smallFileFastLaneThresholdBytes: 512 * 1024,
                initialBurstFastLaneBytes: 128 * 1024
            )
            let engineB = FileStreamEngine(
                transport: txB,
                smallFileFastLaneThresholdBytes: 512 * 1024,
                initialBurstFastLaneBytes: 128 * 1024
            )
            engineA.supportsRustChunks = { true }
            engineB.supportsRustChunks = { true }
            txA.peerFileStream = engineB
            txB.peerFileStream = engineA
            defer {
                txA.closeScheduler()
                txB.closeScheduler()
            }

            let gateLock = NSLock()
            var bigChunksDelivered = 0
            var paceBig = true
            let bigReadyToPauseSem = DispatchSemaphore(value: 0)
            txA.onBeforeDeliverBulkFrame = { frame in
                if frame.msgType == .fileChunkData {
                    gateLock.lock()
                    let shouldPace = paceBig && frame.priority == .p2BulkFair
                    if shouldPace {
                        bigChunksDelivered += 1
                        if bigChunksDelivered == 2 {
                            bigReadyToPauseSem.signal()
                        }
                    }
                    gateLock.unlock()
                    if shouldPace {
                        Thread.sleep(forTimeInterval: 0.015)
                    }
                }
            }

            let senderPausedSem = DispatchSemaphore(value: 0)
            let receiverPausedSem = DispatchSemaphore(value: 0)
            let senderResumedSem = DispatchSemaphore(value: 0)
            let bigDoneSem = DispatchSemaphore(value: 0)
            let senderDoneSem = DispatchSemaphore(value: 0)
            var senderPausedSnap: TransferProgressSnapshot?
            var receiverPausedSnap: TransferProgressSnapshot?
            var bigFinalSnap: TransferProgressSnapshot?
            var bigTidRef: String = ""

            engineA.onProgressUpdate = { snap in
                if snap.transferId == bigTidRef {
                    if snap.phase == .paused {
                        senderPausedSnap = snap
                        senderPausedSem.signal()
                    } else if snap.phase == .active && senderPausedSnap != nil {
                        senderResumedSem.signal()
                    } else if snap.phase == .completed {
                        senderDoneSem.signal()
                    }
                }
            }
            engineB.onProgressUpdate = { snap in
                if snap.transferId == bigTidRef && snap.phase == .paused {
                    receiverPausedSnap = snap
                    receiverPausedSem.signal()
                }
            }

            engineA.authorizeToken("tok-movie", roots: [
                AuthorizedFileRoot(indexName: "Movie.bin", localURL: bigURL, isDirectory: false, knownSizeBytes: UInt64(bigData.count))
            ])
            engineA.authorizeToken("tok-note", roots: [
                AuthorizedFileRoot(indexName: "Note.bin", localURL: smallURL, isDirectory: false, knownSizeBytes: UInt64(smallData.count))
            ])

            let movieIdx = RemoteFileIndexPayload(
                clock: 1, originHostId: "A", cleared: false, token: "tok-movie",
                itemCount: 1, hasDirectories: false, knownBytes: UInt64(bigData.count),
                items: [RemoteFileIndexItem(name: "Movie.bin", isDir: false, sizeBytes: UInt64(bigData.count))]
            )
            guard let bigTid = engineB.startPull(index: movieIdx, destinationDir: dstDir, onTerminal: { s in
                bigFinalSnap = s
                bigDoneSem.signal()
            }) else {
                throw ClipFileTestError(description: "movie pull failed to start")
            }
            bigTidRef = bigTid

            try cfExpect(bigReadyToPauseSem.wait(timeout: .now() + 3.0) == .success, "movie transfer should be mid-stream")

            // 发送端触发暂停
            try cfExpectEqual(engineA.pauseTransfer(transferId: bigTid), true)
            try cfExpect(senderPausedSem.wait(timeout: .now() + 2.0) == .success, "sender must enter .paused")
            try cfExpect(receiverPausedSem.wait(timeout: .now() + 2.0) == .success, "receiver must sync to .paused")
            try cfExpectEqual(senderPausedSnap?.speedBytesPerSec, 0)
            try cfExpectEqual(receiverPausedSnap?.speedBytesPerSec, 0)
            try cfExpectEqual(senderPausedSnap?.phase.isPaused, true)
            try cfExpectEqual(senderPausedSnap?.phase.isOngoing, true)
            try cfExpectEqual(senderPausedSnap?.phase.isRunning, false)
            // 暂停态不计入活跃并发配额
            try cfExpectEqual(engineA.activeRunningSendCount, 0)
            try cfExpectEqual(engineB.activeRunningReceiveCount, 0)
            try cfExpectEqual(engineB.activeSnapshots().first(where: { $0.transferId == bigTid })?.phase, .paused)

            // 暂停期间并发传完另一个小文件（验证带宽让渡）
            let smallDoneSem = DispatchSemaphore(value: 0)
            var smallSnap: TransferProgressSnapshot?
            let noteIdx = RemoteFileIndexPayload(
                clock: 2, originHostId: "A", cleared: false, token: "tok-note",
                itemCount: 1, hasDirectories: false, knownBytes: UInt64(smallData.count),
                items: [RemoteFileIndexItem(name: "Note.bin", isDir: false, sizeBytes: UInt64(smallData.count))]
            )
            let smallTid = engineB.startPull(index: noteIdx, destinationDir: dstDir) { s in
                smallSnap = s
                smallDoneSem.signal()
            }
            try cfExpect(smallTid != nil)
            try cfExpect(smallDoneSem.wait(timeout: .now() + 3.0) == .success, "small file must complete while big file is paused")
            try cfExpectEqual(smallSnap?.phase, .completed)
            try cfExpectEqual(try Data(contentsOf: dstDir.appendingPathComponent("Note.bin")), smallData)
            // 此时大文件仍处于 .paused
            try cfExpectEqual(engineB.activeSnapshots().first(where: { $0.transferId == bigTid })?.phase, .paused)

            // 从接收端触发恢复
            gateLock.lock()
            paceBig = false
            gateLock.unlock()
            try cfExpectEqual(engineB.resumeTransfer(transferId: bigTid), true)
            try cfExpect(senderResumedSem.wait(timeout: .now() + 2.0) == .success, "sender must resume after peer 0x2A resume")
            try cfExpect(bigDoneSem.wait(timeout: .now() + 5.0) == .success, "resumed big file must complete")
            try cfExpect(senderDoneSem.wait(timeout: .now() + 5.0) == .success, "sender must receive complete_ack")
            try cfExpectEqual(bigFinalSnap?.phase, .completed)

            let landedBig = try Data(contentsOf: dstDir.appendingPathComponent("Movie.bin"))
            try cfExpectEqual(SHA256.hash(data: landedBig).peerHexLowercased, SHA256.hash(data: bigData).peerHexLowercased, "resumed file SHA-256 must match 100%")
        }

        // 18b. 接收端在 .paused 态无损吸收在途分片（落盘 + SHA-256 无损 + phase 保持 .paused）
        do {
            final class ManualTransport: SynergyTransport {
                var isControlConnected: Bool = true
                var isBulkConnected: Bool = true
                var sentControls: [FileTransferControlPayload] = []
                func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool {
                    if msgType == .fileTransferControl,
                       let ctrl = try? JSONDecoder().decode(FileTransferControlPayload.self, from: payload) {
                        sentControls.append(ctrl)
                    }
                    return true
                }
                func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool { true }
            }

            let manualTx = ManualTransport()
            let rxEngine = FileStreamEngine(transport: manualTx)
            let subDst = tmpDir.appendingPathComponent("inflight-dst", isDirectory: true)
            try fm.createDirectory(at: subDst, withIntermediateDirectories: true)

            let chunk1 = Data(repeating: 0x31, count: 4096)
            let chunk2 = Data(repeating: 0x32, count: 4096) // 暂停期间到达的在途分片
            let chunk3 = Data(repeating: 0x33, count: 4096)
            var fullData = Data()
            fullData.append(chunk1)
            fullData.append(chunk2)
            fullData.append(chunk3)
            let fullSha = SHA256.hash(data: fullData).peerHexLowercased

            let idx = RemoteFileIndexPayload(
                clock: 1, originHostId: "A", cleared: false, token: "tok-inflight",
                itemCount: 1, hasDirectories: false, knownBytes: UInt64(fullData.count),
                items: [RemoteFileIndexItem(name: "InFlight.bin", isDir: false, sizeBytes: UInt64(fullData.count))]
            )
            let doneSem = DispatchSemaphore(value: 0)
            var rxSnaps: [TransferProgressSnapshot] = []
            let snapLock = NSLock()
            rxEngine.onProgressUpdate = { snap in
                snapLock.lock()
                rxSnaps.append(snap)
                snapLock.unlock()
            }

            guard let tid = rxEngine.startPull(index: idx, destinationDir: subDst, onTerminal: { _ in doneSem.signal() }) else {
                throw ClipFileTestError(description: "manual startPull failed")
            }
            // 获取分配的 streamId：首次分配为 101
            let streamId: UInt16 = 101
            let enc = JSONEncoder()
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileStreamManifest,
                streamId: streamId,
                payload: try enc.encode(FileStreamManifestPayload(
                    transferId: tid, ok: true, error: "", manifestFinal: true, totalFiles: 1, totalBytes: UInt64(fullData.count)
                ))
            )
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileTreeEntry,
                streamId: streamId,
                payload: try enc.encode(FileTreeEntryPayload(
                    transferId: tid, entryId: 1, kind: "file", relPath: "InFlight.bin",
                    sizeBytes: UInt64(fullData.count), posixMode: 0o644, mtimeMs: 0
                ))
            )
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileChunkData,
                streamId: streamId,
                payload: FileChunkCodec.encode(entryId: 1, data: chunk1)
            )
            try cfExpect(waitUntil { rxEngine.activeSnapshots().first?.bytesDone == UInt64(chunk1.count) }, "chunk1 should be written")

            // 切入暂停态
            try cfExpectEqual(rxEngine.pauseTransfer(transferId: tid), true)
            try cfExpectEqual(rxEngine.activeSnapshots().first?.phase, .paused)

            // 暂停态下到达在途分片 chunk2
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileChunkData,
                streamId: streamId,
                payload: FileChunkCodec.encode(entryId: 1, data: chunk2)
            )
            try cfExpect(
                waitUntil { rxEngine.activeSnapshots().first?.bytesDone == UInt64(chunk1.count + chunk2.count) },
                "in-flight chunk2 must be absorbed while paused"
            )
            let pausedSnapNow = rxEngine.activeSnapshots().first
            try cfExpectEqual(pausedSnapNow?.phase, .paused, "phase must remain .paused after absorbing in-flight chunk")
            try cfExpectEqual(pausedSnapNow?.speedBytesPerSec, 0, "speed must stay 0 while paused")

            // 恢复并发送 chunk3 + 校验尾帧
            try cfExpectEqual(rxEngine.resumeTransfer(transferId: tid), true)
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileChunkData,
                streamId: streamId,
                payload: FileChunkCodec.encode(entryId: 1, data: chunk3)
            )
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileStreamEnd,
                streamId: streamId,
                payload: try enc.encode(FileStreamEndPayload(
                    transferId: tid, scope: "file", entryId: 1, ok: true,
                    sha256: fullSha, totalBytes: UInt64(fullData.count), totalFiles: 1
                ))
            )
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileStreamEnd,
                streamId: streamId,
                payload: try enc.encode(FileStreamEndPayload(
                    transferId: tid, scope: "transfer", entryId: 0, ok: true,
                    sha256: "", totalBytes: UInt64(fullData.count), totalFiles: 1
                ))
            )
            try cfExpect(doneSem.wait(timeout: .now() + 3.0) == .success)
            let landed = try Data(contentsOf: subDst.appendingPathComponent("InFlight.bin"))
            try cfExpectEqual(landed, fullData, "in-flight absorbed bytes + resumed bytes must match byte-for-byte")
        }

        // 18c. 取消已暂停任务：立即唤醒阻塞循环、清理 .midisplay-part 并释放槽位
        do {
            let pausedCancelDst = tmpDir.appendingPathComponent("paused-cancel-dst", isDirectory: true)
            try fm.createDirectory(at: pausedCancelDst, withIntermediateDirectories: true)
            let bigData = Data(repeating: 0x55, count: 1_024 * 1024)
            let bigURL = srcDir.appendingPathComponent("CancelPaused.bin")
            try bigData.write(to: bigURL)

            let txA = ScheduledLoopbackSynergyTransport()
            let txB = ScheduledLoopbackSynergyTransport()
            let engineA = FileStreamEngine(
                transport: txA,
                smallFileFastLaneThresholdBytes: 256 * 1024,
                initialBurstFastLaneBytes: 64 * 1024
            )
            let engineB = FileStreamEngine(
                transport: txB,
                smallFileFastLaneThresholdBytes: 256 * 1024,
                initialBurstFastLaneBytes: 64 * 1024
            )
            txA.peerFileStream = engineB
            txB.peerFileStream = engineA
            defer {
                txA.closeScheduler()
                txB.closeScheduler()
            }

            let readySem = DispatchSemaphore(value: 0)
            var seen = 0
            let lock = NSLock()
            txA.onBeforeDeliverBulkFrame = { frame in
                if frame.msgType == .fileChunkData {
                    lock.lock()
                    seen += 1
                    let c = seen
                    lock.unlock()
                    if c == 2 { readySem.signal() }
                    Thread.sleep(forTimeInterval: 0.015)
                }
            }

            engineA.authorizeToken("tok-pc", roots: [
                AuthorizedFileRoot(indexName: "CancelPaused.bin", localURL: bigURL, isDirectory: false, knownSizeBytes: UInt64(bigData.count))
            ])
            let idx = RemoteFileIndexPayload(
                clock: 1, originHostId: "A", cleared: false, token: "tok-pc",
                itemCount: 1, hasDirectories: false, knownBytes: UInt64(bigData.count),
                items: [RemoteFileIndexItem(name: "CancelPaused.bin", isDir: false, sizeBytes: UInt64(bigData.count))]
            )
            let cancelledSem = DispatchSemaphore(value: 0)
            var terminalSnap: TransferProgressSnapshot?
            guard let tid = engineB.startPull(index: idx, destinationDir: pausedCancelDst, onTerminal: { s in
                terminalSnap = s
                cancelledSem.signal()
            }) else {
                throw ClipFileTestError(description: "startPull failed")
            }

            try cfExpect(readySem.wait(timeout: .now() + 3.0) == .success)
            try cfExpectEqual(engineA.pauseTransfer(transferId: tid), true)
            try cfExpect(waitUntil { engineB.activeSnapshots().first?.phase == .paused }, "receiver should enter .paused")

            // 在暂停态发起取消
            try cfExpectEqual(engineA.cancelTransfer(transferId: tid), true)
            try cfExpect(cancelledSem.wait(timeout: .now() + 3.0) == .success, "paused transfer must wake and cancel immediately")
            try cfExpectEqual(terminalSnap?.phase, .cancelled)
            try cfExpectEqual(engineA.totalOngoingTransferCount, 0)
            try cfExpectEqual(engineB.totalOngoingTransferCount, 0)
            let cleaned = waitUntil(timeoutSeconds: 2.0) {
                let items = (try? fm.contentsOfDirectory(atPath: pausedCancelDst.path)) ?? []
                return items.isEmpty
            }
            try cfExpect(cleaned, "cancelling paused transfer must clean up .midisplay-part")
        }
    }

    // 19. M3 看门狗超时与暂停豁免 + Bulk 离线兜底 + 断连全量清理 + 多 Token TTL 抗文本覆盖 + 并发上限 4/8
    test("M3 看门狗（暂停豁免/8s Manifest/20s 停滞）、Bulk 离线回发 cancel、断连清理、多 Token TTL 与 4/8 并发配额") {
        let fm = FileManager.default
        let tmpDir = fm.temporaryDirectory.appendingPathComponent("midisplay-m3-\(UUID().uuidString)", isDirectory: true)
        let srcDir = tmpDir.appendingPathComponent("src", isDirectory: true)
        let dstDir = tmpDir.appendingPathComponent("dst", isDirectory: true)
        try fm.createDirectory(at: srcDir, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmpDir) }

        // 19a. 看门狗：Preparing 8s 超时、Paused 100s 豁免、Active 20s 停滞超时
        do {
            final class SilentTransport: SynergyTransport {
                var isControlConnected = true
                var isBulkConnected = true
                func sendControl(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool { true }
                func sendBulk(msgType: PeerMessageType, streamId: UInt16, payload: Data) -> Bool { true }
            }
            let clockLock = NSLock()
            var mockNow: TimeInterval = 1000.0
            let nowFn: () -> TimeInterval = {
                clockLock.lock()
                defer { clockLock.unlock() }
                return mockNow
            }
            let rxEngine = FileStreamEngine(
                transport: SilentTransport(),
                clockProvider: nowFn,
                watchdogIntervalSeconds: 0 // 测试中手动调用 runWatchdogTick() 实现 0ms 确定性推进
            )

            // 1) Preparing 超 8s -> manifest_timeout
            var prepTerminal: TransferProgressSnapshot?
            let idx1 = RemoteFileIndexPayload(
                clock: 1, originHostId: "A", cleared: false, token: "t1",
                itemCount: 1, hasDirectories: false, knownBytes: 1024,
                items: [RemoteFileIndexItem(name: "A.bin", isDir: false, sizeBytes: 1024)]
            )
            _ = rxEngine.startPull(index: idx1, destinationDir: dstDir) { prepTerminal = $0 }
            clockLock.lock(); mockNow += 9.0; clockLock.unlock()
            rxEngine.runWatchdogTick()
            if case .failed(let msg) = prepTerminal?.phase {
                try cfExpect(msg.contains("8 秒") || msg.contains("超时"), "expected manifest timeout error, got \(msg)")
            } else {
                throw ClipFileTestError(description: "expected manifest timeout .failed, got \(String(describing: prepTerminal?.phase))")
            }
            try cfExpectEqual(rxEngine.totalOngoingTransferCount, 0)

            // 2) Active 进入 .paused 后推进 100s 绝不超时；恢复后推进 21s 无数据判 stall_timeout
            var stallTerminal: TransferProgressSnapshot?
            guard let tid2 = rxEngine.startPull(index: idx1, destinationDir: dstDir, onTerminal: { stallTerminal = $0 }) else {
                throw ClipFileTestError(description: "startPull 2 failed")
            }
            let streamId2: UInt16 = 102
            rxEngine.handleIncomingBulkFrame(
                msgType: .fileStreamManifest,
                streamId: streamId2,
                payload: try JSONEncoder().encode(FileStreamManifestPayload(
                    transferId: tid2, ok: true, error: "", manifestFinal: true, totalFiles: 1, totalBytes: 1024
                ))
            )
            try cfExpect(waitUntil { rxEngine.activeSnapshots().first?.phase == .active })

            try cfExpectEqual(rxEngine.pauseTransfer(transferId: tid2), true)
            clockLock.lock(); mockNow += 120.0; clockLock.unlock()
            rxEngine.runWatchdogTick()
            try cfExpect(stallTerminal == nil, ".paused transfer must be exempt from stall watchdog")
            try cfExpectEqual(rxEngine.activeSnapshots().first?.phase, .paused)

            try cfExpectEqual(rxEngine.resumeTransfer(transferId: tid2), true)
            clockLock.lock(); mockNow += 21.0; clockLock.unlock()
            rxEngine.runWatchdogTick()
            if case .failed(let msg) = stallTerminal?.phase {
                try cfExpect(msg.contains("停滞") || msg.contains("20 秒"), "expected stall timeout, got \(msg)")
            } else {
                throw ClipFileTestError(description: "expected stall timeout .failed, got \(String(describing: stallTerminal?.phase))")
            }
            try cfExpectEqual(rxEngine.totalOngoingTransferCount, 0)

            // 3) 4 路活跃接收配额与暂停态不占配额验证
            var activeIds: [String] = []
            for i in 0..<4 {
                let id = rxEngine.startPull(index: idx1, destinationDir: dstDir)
                try cfExpect(id != nil, "pull #\(i + 1) should be accepted")
                activeIds.append(id!)
            }
            var rejectedSnap: TransferProgressSnapshot?
            let fifthId = rxEngine.startPull(index: idx1, destinationDir: dstDir) { rejectedSnap = $0 }
            try cfExpect(fifthId == nil, "5th active receive must be rejected without disrupting existing 4")
            if case .failed = rejectedSnap?.phase {
                // expected
            } else {
                throw ClipFileTestError(description: "expected rejection .failed snapshot")
            }
            try cfExpectEqual(rxEngine.activeRunningReceiveCount, 4)

            // 暂停其中 1 路后，活跃接收变为 3 路 -> 新建第 5 路必须放行！
            try cfExpectEqual(rxEngine.pauseTransfer(transferId: activeIds[0]), true)
            try cfExpectEqual(rxEngine.activeRunningReceiveCount, 3)
            let allowedAfterPause = rxEngine.startPull(index: idx1, destinationDir: dstDir)
            try cfExpect(allowedAfterPause != nil, "paused session must not count against active 4-slot quota")
            try cfExpectEqual(rxEngine.activeRunningReceiveCount, 4)
            try cfExpectEqual(rxEngine.totalOngoingTransferCount, 5)

            // 4) Bulk 断开时，所有活跃与已暂停会话统一转 .failed("传输通道已断开") 并释放全部槽位
            var disconnectedErrors: [String] = []
            rxEngine.onProgressUpdate = { snap in
                if case .failed(let msg) = snap.phase {
                    disconnectedErrors.append(msg)
                }
            }
            rxEngine.handleBulkDisconnected()
            try cfExpectEqual(rxEngine.totalOngoingTransferCount, 0)
            try cfExpectEqual(disconnectedErrors.count, 5, "all 4 active + 1 paused sessions must transition to .failed")
            try cfExpect(disconnectedErrors.allSatisfy { $0.contains("传输通道已断开") })
        }

        // 19b. Bulk 离线时发送端收到 0x25 立即经 Control 回发 0x2A cancel(bulk_disconnected)，避免对端干等 8s
        do {
            let sampleFile = srcDir.appendingPathComponent("Offline.txt")
            try Data("OFFLINE".utf8).write(to: sampleFile)
            let txA = ScheduledLoopbackSynergyTransport()
            let txB = ScheduledLoopbackSynergyTransport()
            txA.isBulkConnected = false // 模拟 Bulk 已离线但 Control 仍在线
            let engineA = FileStreamEngine(transport: txA)
            let engineB = FileStreamEngine(transport: txB)
            txA.peerFileStream = engineB
            txB.peerFileStream = engineA
            defer {
                txA.closeScheduler()
                txB.closeScheduler()
            }

            engineA.authorizeToken("tok-offline", roots: [
                AuthorizedFileRoot(indexName: "Offline.txt", localURL: sampleFile, isDirectory: false, knownSizeBytes: 7)
            ])
            let failSem = DispatchSemaphore(value: 0)
            var terminal: TransferProgressSnapshot?
            let idx = RemoteFileIndexPayload(
                clock: 1, originHostId: "A", cleared: false, token: "tok-offline",
                itemCount: 1, hasDirectories: false, knownBytes: 7,
                items: [RemoteFileIndexItem(name: "Offline.txt", isDir: false, sizeBytes: 7)]
            )
            _ = engineB.startPull(index: idx, destinationDir: dstDir) { s in
                terminal = s
                failSem.signal()
            }
            try cfExpect(failSem.wait(timeout: .now() + 2.0) == .success, "receiver must fail immediately via Control 0x2A cancel(bulk_disconnected)")
            if case .failed(let msg) = terminal?.phase {
                try cfExpect(msg.contains("断开"), "expected disconnect error, got \(msg)")
            } else {
                throw ClipFileTestError(description: "expected .failed, got \(String(describing: terminal?.phase))")
            }
        }

        // 19c. 多 Token TTL 表（16 槽 / 600s）：复制纯文本/图片不破坏既有文件拉取 Token
        do {
            let clipFile = srcDir.appendingPathComponent("KeepToken.txt")
            try Data("TOKEN_SURVIVED_TEXT_COPY".utf8).write(to: clipFile)
            let txA = LoopbackSynergyTransport()
            let txB = LoopbackSynergyTransport()
            let clockLock = NSLock()
            var mockNow: TimeInterval = 500.0
            let nowFn: () -> TimeInterval = {
                clockLock.lock()
                defer { clockLock.unlock() }
                return mockNow
            }
            let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA, clockProvider: nowFn)
            let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB, clockProvider: nowFn)
            txA.peerEngine = hostB
            txB.peerEngine = hostA

            // 1) A 复制文件 -> B 收到文件索引并保存该索引
            _ = hostA.handleLocalCopy(changeCount: 1, pasteboardTypes: ["public.file-url"], payload: .fileURLs([clipFile]))
            guard let savedFileIdx = hostB.armedRemoteFileIndex else {
                throw ClipFileTestError(description: "B should receive armedRemoteFileIndex")
            }

            // 2) A 接着复制纯文本 -> B 的待粘贴索引提示被清除，但 A 的多 Token TTL 表仍保留刚才的文件 Token！
            _ = hostA.handleLocalCopy(changeCount: 2, pasteboardTypes: ["public.utf8-plain-text"], payload: .plainText("New text copy"))
            try cfExpect(hostB.armedRemoteFileIndex == nil, "text copy must disarm remote file index prompt")

            // 3) 用先前捕获的 savedFileIdx 发起拉流，仍能成功拉取文件
            let tokenDst = tmpDir.appendingPathComponent("token-survive-dst", isDirectory: true)
            try fm.createDirectory(at: tokenDst, withIntermediateDirectories: true)
            let sem = DispatchSemaphore(value: 0)
            var term: TransferProgressSnapshot?
            let tid = hostB.fileStream.startPull(index: savedFileIdx, destinationDir: tokenDst) { s in
                term = s
                sem.signal()
            }
            try cfExpect(tid != nil)
            try cfExpect(sem.wait(timeout: .now() + 3.0) == .success)
            try cfExpectEqual(term?.phase, .completed)
            try cfExpectEqual(try String(contentsOf: tokenDst.appendingPathComponent("KeepToken.txt"), encoding: .utf8), "TOKEN_SURVIVED_TEXT_COPY")

            // 4) 超过 600s TTL 后 Token 自动过期拒绝
            clockLock.lock(); mockNow += 605.0; clockLock.unlock()
            let expSem = DispatchSemaphore(value: 0)
            var expTerm: TransferProgressSnapshot?
            _ = hostB.fileStream.startPull(index: savedFileIdx, destinationDir: tokenDst) { s in
                expTerm = s
                expSem.signal()
            }
            try cfExpect(expSem.wait(timeout: .now() + 3.0) == .success)
            if case .failed = expTerm?.phase {
                // expected
            } else {
                throw ClipFileTestError(description: "token older than 600s must expire, got \(String(describing: expTerm?.phase))")
            }
        }
    }

    // 14. Mac->Mac 合法文件名无损保留 + FileTreeWalker 同目录去重 + 接收端大小写/子目录/顶层同批防静默覆盖
    test("Mac->Mac 无损保留 APFS 合法字符、Mac->Win 子目录清洗去重，以及接收端大小写/同批撞名零删除覆盖") {
        // 14a. SynergyPathSanitizer: forWindows == false 保留 APFS 合法字符 : * ? " < > |
        try cfExpectEqual(
            SynergyPathSanitizer.sanitizeFilenameComponent("Q1:Draft*2026?\"<>|.pdf", forWindows: false),
            "Q1:Draft*2026?\"<>|.pdf"
        )
        try cfExpectEqual(
            SynergyPathSanitizer.validateAndSplitRelativePath("Reports/a:b.txt", forWindows: false),
            ["Reports", "a:b.txt"]
        )
        try cfExpectEqual(
            SynergyPathSanitizer.validateAndSplitRelativePath("a:b.txt", forWindows: false),
            ["a:b.txt"]
        )
        try cfExpect(
            SynergyPathSanitizer.validateAndSplitRelativePath("C:/foo", forWindows: false) == nil,
            "must still reject C:/foo"
        )
        try cfExpect(
            SynergyPathSanitizer.validateAndSplitRelativePath("C:evil.txt", forWindows: true) == nil,
            "must reject drive-relative path for Windows"
        )
        try cfExpectEqual(
            SynergyPathSanitizer.sanitizeFilenameComponent("a:b.txt", forWindows: true),
            "a_b.txt"
        )

        let fm = FileManager.default
        let rootTmp = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-collision-test-\(UUID().uuidString)", isDirectory: true)
        let srcDir = rootTmp.appendingPathComponent("src", isDirectory: true)
        let folder = srcDir.appendingPathComponent("CollisionFolder", isDirectory: true)
        let dstMac = rootTmp.appendingPathComponent("dst-mac", isDirectory: true)
        let dstRx = rootTmp.appendingPathComponent("dst-rx", isDirectory: true)
        try fm.createDirectory(at: folder, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstMac, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstRx, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: rootTmp) }

        // 14b. 源目录构造 a:b.txt 与 a?b.txt（Mac->Mac 保留原名，Mac->Win 清洗后自动去重为 a_b.txt 与 a_b (1).txt）
        let colonFile = folder.appendingPathComponent("a:b.txt")
        let questFile = folder.appendingPathComponent("a?b.txt")
        try Data("COLON_CONTENT".utf8).write(to: colonFile)
        try Data("QUEST_CONTENT".utf8).write(to: questFile)

        let built = FileTreeWalker.buildTopLevelIndex(urls: [folder], clock: 1, originHostId: "host-A")!

        var macWalked: [String] = []
        FileTreeWalker.walkEntries(roots: built.roots, targetOs: "macos") { entry in
            macWalked.append(entry.relPath)
            return true
        }
        try cfExpect(macWalked.contains("CollisionFolder/a:b.txt"), "Mac->Mac walk must preserve colon: \(macWalked)")
        try cfExpect(macWalked.contains("CollisionFolder/a?b.txt"), "Mac->Mac walk must preserve question mark: \(macWalked)")

        var winWalked: [String] = []
        FileTreeWalker.walkEntries(roots: built.roots, targetOs: "windows") { entry in
            winWalked.append(entry.relPath)
            return true
        }
        try cfExpect(winWalked.contains("CollisionFolder/a_b.txt"), "Mac->Win walk must sanitize first sibling: \(winWalked)")
        try cfExpect(winWalked.contains("CollisionFolder/a_b (1).txt"), "Mac->Win walk must deduplicate second sibling: \(winWalked)")

        // 14c. Mac->Mac 回环传输验证 : 与 ? 无损落盘
        do {
            let txA = LoopbackSynergyTransport()
            let txB = LoopbackSynergyTransport()
            let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA)
            let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB)
            txA.peerEngine = hostB
            txB.peerEngine = hostA

            let sem = DispatchSemaphore(value: 0)
            var snap: TransferProgressSnapshot?
            hostB.fileStream.onProgressUpdate = { s in
                if s.phase.isTerminal { snap = s; sem.signal() }
            }
            _ = hostA.handleLocalCopy(changeCount: 1, pasteboardTypes: ["public.file-url"], payload: .fileURLs([folder]))
            _ = hostB.pullArmedRemoteFiles(to: dstMac, targetOs: "macos")
            try cfExpect(sem.wait(timeout: .now() + 5.0) == .success)
            try cfExpectEqual(snap?.phase, .completed)

            let outFolder = dstMac.appendingPathComponent("CollisionFolder", isDirectory: true)
            try cfExpectEqual(try String(contentsOf: outFolder.appendingPathComponent("a:b.txt"), encoding: .utf8), "COLON_CONTENT")
            try cfExpectEqual(try String(contentsOf: outFolder.appendingPathComponent("a?b.txt"), encoding: .utf8), "QUEST_CONTENT")
        }

        // 14d. 接收端直接接收大小写撞名（子目录 README.md vs Readme.md、同批顶层 Report.txt vs report.txt、兄弟子目录 Sub vs sub）
        do {
            let txRx = LoopbackSynergyTransport()
            let engine = FileStreamEngine(transport: txRx, watchdogIntervalSeconds: 0)
            let idx = RemoteFileIndexPayload(
                clock: 1,
                originHostId: "peer-linux",
                cleared: false,
                token: String(repeating: "c", count: 64),
                itemCount: 3,
                hasDirectories: true,
                knownBytes: 0,
                items: [
                    RemoteFileIndexItem(name: "Report.txt", isDir: false, sizeBytes: 5),
                    RemoteFileIndexItem(name: "report.txt", isDir: false, sizeBytes: 5),
                    RemoteFileIndexItem(name: "Docs", isDir: true, sizeBytes: 0),
                ]
            )
            let doneSem = DispatchSemaphore(value: 0)
            var finalSnap: TransferProgressSnapshot?
            guard let tid = engine.startPull(index: idx, destinationDir: dstRx, targetOs: "macos", onTerminal: { snap in
                finalSnap = snap
                doneSem.signal()
            }) else {
                throw ClipFileTestError(description: "startPull failed")
            }

            // 获取 startPull 分配的 streamId
            let pullFrame = txRx.sentControlFrames.first { $0.0 == .filePullRequest }
            guard let pullPayload = pullFrame?.2,
                  let pullReq = try? JSONDecoder().decode(FilePullRequestPayload.self, from: pullPayload) else {
                throw ClipFileTestError(description: "missing FilePullRequest")
            }
            let sid = pullReq.streamId

            func sendJSON<T: Encodable>(_ type: PeerMessageType, _ val: T) throws {
                let data = try JSONEncoder().encode(val)
                engine.handleIncomingBulkFrame(msgType: type, streamId: sid, payload: data)
            }
            func sendFile(entryId: UInt32, relPath: String, content: String) throws {
                let bytes = Data(content.utf8)
                try sendJSON(.fileTreeEntry, FileTreeEntryPayload(
                    transferId: tid, entryId: entryId, kind: "file", relPath: relPath,
                    sizeBytes: UInt64(bytes.count), posixMode: 0o644, mtimeMs: 0
                ))
                engine.handleIncomingBulkFrame(msgType: .fileChunkData, streamId: sid, payload: FileChunkCodec.encode(entryId: entryId, data: bytes))
                let sha = SHA256.hash(data: bytes).peerHexLowercased
                try sendJSON(.fileStreamEnd, FileStreamEndPayload(
                    transferId: tid, scope: "file", entryId: entryId, ok: true, sha256: sha,
                    totalBytes: UInt64(bytes.count), totalFiles: 1
                ))
            }

            try sendJSON(.fileStreamManifest, FileStreamManifestPayload(
                transferId: tid, ok: true, error: "", manifestFinal: true, totalFiles: 6, totalBytes: 50
            ))
            // 同批顶层大小写撞名
            try sendFile(entryId: 1, relPath: "Report.txt", content: "TOP_UPPER")
            try sendFile(entryId: 2, relPath: "report.txt", content: "TOP_LOWER")
            // 目录内文件大小写撞名 + 兄弟目录大小写撞名
            try sendJSON(.fileTreeEntry, FileTreeEntryPayload(
                transferId: tid, entryId: 3, kind: "dir", relPath: "Docs", sizeBytes: 0, posixMode: 0o755, mtimeMs: 0
            ))
            try sendFile(entryId: 4, relPath: "Docs/README.md", content: "DOC_UPPER")
            try sendFile(entryId: 5, relPath: "Docs/Readme.md", content: "DOC_MIXED")
            try sendJSON(.fileTreeEntry, FileTreeEntryPayload(
                transferId: tid, entryId: 6, kind: "dir", relPath: "Docs/Sub", sizeBytes: 0, posixMode: 0o755, mtimeMs: 0
            ))
            try sendFile(entryId: 7, relPath: "Docs/Sub/one.txt", content: "SUB_ONE")
            try sendJSON(.fileTreeEntry, FileTreeEntryPayload(
                transferId: tid, entryId: 8, kind: "dir", relPath: "Docs/sub", sizeBytes: 0, posixMode: 0o755, mtimeMs: 0
            ))
            try sendFile(entryId: 9, relPath: "Docs/sub/two.txt", content: "SUB_TWO")
            try sendJSON(.fileStreamEnd, FileStreamEndPayload(
                transferId: tid, scope: "transfer", entryId: 0, ok: true, sha256: "", totalBytes: 50, totalFiles: 6
            ))

            try cfExpect(doneSem.wait(timeout: .now() + 5.0) == .success, "rx collision test must finish")
            try cfExpectEqual(finalSnap?.phase, .completed)

            // 全部 6 个文件必须无一丢失、内容完全独立保留！
            try cfExpectEqual(try String(contentsOf: dstRx.appendingPathComponent("Report.txt"), encoding: .utf8), "TOP_UPPER")
            try cfExpectEqual(try String(contentsOf: dstRx.appendingPathComponent("report (1).txt"), encoding: .utf8), "TOP_LOWER")
            let docsDir = dstRx.appendingPathComponent("Docs", isDirectory: true)
            try cfExpectEqual(try String(contentsOf: docsDir.appendingPathComponent("README.md"), encoding: .utf8), "DOC_UPPER")
            try cfExpectEqual(try String(contentsOf: docsDir.appendingPathComponent("Readme (1).md"), encoding: .utf8), "DOC_MIXED")
            try cfExpectEqual(try String(contentsOf: docsDir.appendingPathComponent("Sub/one.txt"), encoding: .utf8), "SUB_ONE")
            try cfExpectEqual(try String(contentsOf: docsDir.appendingPathComponent("sub (1)/two.txt"), encoding: .utf8), "SUB_TWO")
        }
    }

    // 15. 脱敏 [XFER #<id>] 全生命周期日志（零明文文件名、5s 周期吞吐、暂停/继续、扩展名统计、撞名计数与失败原因码）
    test("脱敏 [XFER #<id>] 全生命周期日志：严禁明文文件名，覆盖 start/manifest/progress/pause/resume/complete/fail") {
        // 15a. 扩展名脱敏提取与 Top 统计
        try cfExpectEqual(FileStreamEngine.safeExtensionKey(fromRelativePath: "SecretDir/Payroll_2026.PDF"), ".pdf")
        try cfExpectEqual(FileStreamEngine.safeExtensionKey(fromRelativePath: "Makefile"), "(none)")
        try cfExpectEqual(FileStreamEngine.safeExtensionKey(fromRelativePath: "weird.thisextensioniswaytoolong"), "(other)")
        try cfExpectEqual(
            FileStreamEngine.formatTopExtensions([".json": 15, ".ts": 120, ".md": 15]),
            ".ts:120,.json:15,.md:15"
        )

        let fm = FileManager.default
        let tmp = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-xfer-log-test-\(UUID().uuidString)", isDirectory: true)
        let srcDir = tmp.appendingPathComponent("src", isDirectory: true)
        let secretFolder = srcDir.appendingPathComponent("SecretClientFolder", isDirectory: true)
        let dstDir = tmp.appendingPathComponent("dst", isDirectory: true)
        try fm.createDirectory(at: secretFolder, withIntermediateDirectories: true)
        try fm.createDirectory(at: dstDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: tmp) }

        // 构造包含敏感文件名且跨多 chunk 的测试文件（>512KB）
        let secretPdf = secretFolder.appendingPathComponent("TopSecretSalary2026.pdf")
        let secretTs = secretFolder.appendingPathComponent("PrivateCredentialsMap.ts")
        try Data(repeating: 0x5A, count: 600_000).write(to: secretPdf)
        try Data("export const ok = true;\n".utf8).write(to: secretTs)

        let logLock = NSLock()
        var capturedLogs: [(AppLogLevel, String)] = []
        let clockLock = NSLock()
        var mockNow: TimeInterval = 1000.0
        let nowProvider: () -> TimeInterval = {
            clockLock.lock()
            defer { clockLock.unlock() }
            return mockNow
        }

        let txA = LoopbackSynergyTransport()
        let txB = LoopbackSynergyTransport()
        let hostA = ClipboardSyncEngine(localHostId: "host-A", transport: txA, clockProvider: nowProvider)
        let hostB = ClipboardSyncEngine(localHostId: "host-B", transport: txB, clockProvider: nowProvider)
        txA.peerEngine = hostB
        txB.peerEngine = hostA

        // 每次发送 chunk 时推进虚拟时钟 +3s，确保触发 >= 5s 周期吞吐快照
        txA.bulkPayloadInterceptor = { msgType, _, payload in
            if msgType == .fileChunkData {
                clockLock.lock()
                mockNow += 3.0
                clockLock.unlock()
            }
            return payload
        }

        hostA.fileStream.onXferLog = { level, msg in
            logLock.lock(); capturedLogs.append((level, msg)); logLock.unlock()
        }
        hostB.fileStream.onXferLog = { level, msg in
            logLock.lock(); capturedLogs.append((level, msg)); logLock.unlock()
        }

        let doneSem = DispatchSemaphore(value: 0)
        let senderSem = DispatchSemaphore(value: 0)
        hostB.fileStream.onProgressUpdate = { s in if s.phase.isTerminal { doneSem.signal() } }
        hostA.fileStream.onProgressUpdate = { s in if s.phase.isTerminal { senderSem.signal() } }

        _ = hostA.handleLocalCopy(changeCount: 1, pasteboardTypes: ["public.file-url"], payload: .fileURLs([secretFolder]))
        guard let tid = hostB.pullArmedRemoteFiles(to: dstDir, targetOs: "macos") else {
            throw ClipFileTestError(description: "pull failed to start")
        }
        try cfExpect(doneSem.wait(timeout: .now() + 5.0) == .success)
        try cfExpect(senderSem.wait(timeout: .now() + 5.0) == .success)

        // 再触发一次失败（过期/非法 token）验证 fail 原因码日志
        let badIdx = RemoteFileIndexPayload(
            clock: 99, originHostId: "host-A", cleared: false, token: "invalid-token-999",
            itemCount: 1, hasDirectories: false, knownBytes: 10,
            items: [RemoteFileIndexItem(name: "NeverLogThisFilename.docx", isDir: false, sizeBytes: 10)]
        )
        let failSem = DispatchSemaphore(value: 0)
        _ = hostB.fileStream.startPull(index: badIdx, destinationDir: dstDir) { _ in failSem.signal() }
        try cfExpect(failSem.wait(timeout: .now() + 3.0) == .success)

        logLock.lock()
        let logs = capturedLogs.map(\.1)
        logLock.unlock()

        let joined = logs.joined(separator: "\n")
        // 严禁泄露任何用户真实文件名/目录名明文！
        for forbidden in ["SecretClientFolder", "TopSecretSalary2026", "PrivateCredentialsMap", "NeverLogThisFilename"] {
            try cfExpect(!joined.contains(forbidden), "XFER log MUST NOT contain plaintext filename '\(forbidden)':\n\(joined)")
        }

        try cfExpect(logs.contains(where: { $0.contains("[XFER #\(tid)] start dir=rx") }), "missing rx start log")
        try cfExpect(logs.contains(where: { $0.contains("[XFER #\(tid)] start dir=tx") }), "missing tx start log")
        try cfExpect(logs.contains(where: { $0.contains("[XFER #\(tid)] manifest dir=rx") }), "missing rx manifest log")
        try cfExpect(logs.contains(where: { $0.contains("[XFER #\(tid)] progress dir=tx") && $0.contains("MB/s") }), "missing 5s tx progress log")
        try cfExpect(logs.contains(where: { $0.contains("[XFER #\(tid)] progress dir=rx") && $0.contains("MB/s") }), "missing 5s rx progress log")
        try cfExpect(
            logs.contains(where: { $0.contains("[XFER #\(tid)] complete dir=rx") && $0.contains("elapsed_ms=") && $0.contains("avg=") && $0.contains("renames=0") && $0.contains(".pdf:1") && $0.contains(".ts:1") }),
            "missing rx complete summary log:\n\(joined)"
        )
        try cfExpect(
            logs.contains(where: { $0.contains("[XFER #\(tid)] complete dir=tx") && $0.contains("elapsed_ms=") && $0.contains(".pdf:1") }),
            "missing tx complete summary log:\n\(joined)"
        )
        try cfExpect(
            logs.contains(where: { $0.contains("fail dir=tx reason=invalid_or_expired_token") }),
            "missing fail reason code log:\n\(joined)"
        )
    }

    if failed > 0 {
        fputs("❌ Clipboard & File Sync 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("  (\(passed) 项 Clipboard & File Sync 核心测试通过)")
}
