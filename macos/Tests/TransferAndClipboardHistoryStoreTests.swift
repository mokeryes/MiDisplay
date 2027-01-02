import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

private struct HistoryStoreTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func hsExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw HistoryStoreTestFailure(description: message)
    }
}

private func hsExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw HistoryStoreTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

/// Pumps the main RunLoop briefly until `condition()` returns true or timeout expires.
/// Safe on the main thread because `@MainActor` continuations execute while `RunLoop.main` spins.
@MainActor
private func waitOnMainRunLoop(timeout: TimeInterval = 5.0, until condition: () -> Bool) -> Bool {
    let deadline = Date().addingTimeInterval(timeout)
    while !condition() && Date() < deadline {
        RunLoop.main.run(mode: .default, before: Date().addingTimeInterval(0.01))
    }
    return condition()
}

/// Generates a real RGBA PNG image in memory (optionally embedding EXIF metadata to verify stripping).
private func makeSyntheticPNGData(width: Int = 200, height: Int = 140, includeExif: Bool = false) throws -> Data {
    let colorSpace = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(
        data: nil,
        width: width,
        height: height,
        bitsPerComponent: 8,
        bytesPerRow: width * 4,
        space: colorSpace,
        bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    ) else {
        throw HistoryStoreTestFailure(description: "Failed to create CGContext for test PNG")
    }
    ctx.setFillColor(red: 0.14, green: 0.56, blue: 0.42, alpha: 1.0)
    ctx.fill(CGRect(x: 0, y: 0, width: width, height: height))
    ctx.setFillColor(red: 0.92, green: 0.95, blue: 0.94, alpha: 1.0)
    ctx.fill(CGRect(x: 24, y: 24, width: width - 48, height: height - 48))

    guard let cgImage = ctx.makeImage() else {
        throw HistoryStoreTestFailure(description: "Failed to create CGImage")
    }
    let out = NSMutableData()
    guard let dest = CGImageDestinationCreateWithData(out, UTType.png.identifier as CFString, 1, nil) else {
        throw HistoryStoreTestFailure(description: "Failed to create PNG CGImageDestination")
    }
    var properties: [CFString: Any] = [:]
    if includeExif {
        properties[kCGImagePropertyExifDictionary] = [
            kCGImagePropertyExifUserComment: "SECRET_EXIF_MARKER_DO_NOT_LEAK",
        ]
        properties[kCGImagePropertyGPSDictionary] = [
            kCGImagePropertyGPSLatitude: 37.3349,
            kCGImagePropertyGPSLongitude: 122.0090,
        ]
    }
    CGImageDestinationAddImage(dest, cgImage, properties as CFDictionary)
    guard CGImageDestinationFinalize(dest), out.length > 0 else {
        throw HistoryStoreTestFailure(description: "Failed to finalize synthetic PNG")
    }
    return out as Data
}

private func makePeerContext(
    isEnabled: Bool = true,
    localHostId: String = "MAC00001",
    localHostName: String = "MacBook Pro",
    pairedPeerHostId: String? = "WIN00002",
    pairedPeerHostName: String? = "Workstation",
    pairedPeerOs: String? = "windows",
    connectedPeerHostId: String? = "WIN00002",
    connectedPeerHostName: String? = "Workstation",
    connectedPeerOs: String? = "windows"
) -> ClipboardHistoryPeerContext {
    ClipboardHistoryPeerContext(
        isEnabled: isEnabled,
        localHostId: localHostId,
        localHostName: localHostName,
        pairedPeerHostId: pairedPeerHostId,
        pairedPeerHostName: pairedPeerHostName,
        pairedPeerOs: pairedPeerOs,
        connectedPeerHostId: connectedPeerHostId,
        connectedPeerHostName: connectedPeerHostName,
        connectedPeerOs: connectedPeerOs
    )
}

private func makeTransferSnapshot(
    id: String,
    direction: TransferDirection = .receiving,
    title: String = "report.pdf",
    phase: TransferPhase = .completed,
    startedAtUptime: TimeInterval = 100.0,
    itemCount: Int = 1,
    finalizedURLs: [URL] = [],
    destinationURL: URL? = nil
) -> TransferProgressSnapshot {
    TransferProgressSnapshot(
        transferId: id,
        direction: direction,
        title: title,
        itemCount: itemCount,
        completedFiles: phase == .completed ? itemCount : 0,
        totalFiles: itemCount,
        bytesDone: phase == .completed ? 4096 : 1024,
        totalBytes: 4096,
        manifestFinal: true,
        speedBytesPerSec: 1024 * 1024,
        etaSeconds: phase == .completed ? 0 : 2.0,
        phase: phase,
        destinationURL: destinationURL,
        finalizedURLs: finalizedURLs,
        startedAtUptime: startedAtUptime
    )
}

func runTransferAndClipboardHistoryStoreTests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func test(_ name: String, _ body: @MainActor () throws -> Void) {
        total += 1
        do {
            try MainActor.assumeIsolated {
                try body()
            }
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("TransferAndClipboardHistoryStore:")

    // 1. Clipboard history 10-item cap, ordering, truncation & payload limit
    test("剪贴板历史严格限制 10 条（最新在前）、稳定 clip:<id> 寻址与 2 MiB 可复用负载上限") {
        var fakeUptime: TimeInterval = 100.0
        var fakeEpoch: TimeInterval = 1_700_000_000.0
        let store = TransferAndClipboardHistoryStore(
            uptimeProvider: { fakeUptime },
            dateProvider: {
                fakeEpoch += 1.0
                return Date(timeIntervalSince1970: fakeEpoch)
            }
        )
        let ctx = makePeerContext()

        for i in 1...15 {
            let item = store.recordReceivedText("clip-item-\(i)", context: ctx)
            try hsExpect(item != nil, "item \(i) should be recorded")
        }

        try hsExpectEqual(store.clipboardItems.count, 10, "clipboard history cap must be 10")
        try hsExpectEqual(store.clipboardItems.first?.title, "clip-item-15", "newest item must be first")
        try hsExpectEqual(store.clipboardItems.last?.title, "clip-item-6", "oldest 5 items must be evicted")
        try hsExpectEqual(store.clipboardItems.first?.entryId, "clip:15")
        try hsExpectEqual(store.clipboardItems.first?.host, 0, "remote windows peer host should be 0")
        try hsExpectEqual(store.clipboardItems.first?.canCopy, true)

        // Lookup by canonical clip:<id> and bare numeric id
        try hsExpectEqual(store.clipboardItem(byEntryId: "clip:15")?.title, "clip-item-15")
        try hsExpectEqual(store.clipboardItem(byEntryId: "15")?.title, "clip-item-15")
        try hsExpect(store.clipboardItem(byEntryId: "clip:1") == nil, "evicted item must not resolve")

        // Local copy gets host=1 and truncates long titles to 96 scalars
        let longText = String(repeating: "A", count: 140)
        let localItem = store.recordLocalCopy(.plainText(longText), context: ctx)
        try hsExpect(localItem != nil, "local copy should be recorded")
        try hsExpectEqual(localItem?.host, 1, "local copy host should be 1")
        try hsExpectEqual(localItem?.title.unicodeScalars.count, 96, "title must be capped at 96 scalars")
        try hsExpectEqual(localItem?.text, longText, "copyable payload within 2 MiB must remain intact")

        // Oversized text > 2 MiB keeps history row metadata but drops copyable payload
        let oversizedText = String(repeating: "B", count: ClipboardPreview.payloadLimit + 64)
        let hugeItem = store.recordReceivedText(oversizedText, context: ctx)
        try hsExpect(hugeItem != nil, "oversized item metadata should still be recorded")
        try hsExpectEqual(hugeItem?.canCopy, false, "payload > 2 MiB must not retain copyable text")
        try hsExpect(hugeItem?.text == nil, "oversized text must be nil")
        try hsExpectEqual(store.clipboardItems.count, 10, "count stays capped at 10")
        fakeUptime += 1
    }

    // 2. Completed transfer archive 20-item cap, ongoing merge & dismiss tombstone
    test("传输完成归档严格限制 20 条（按 startedAtUptime 降序）、不归档进行中与旧作用域任务、dismiss 防复活") {
        var fakeUptime: TimeInterval = 500.0
        let store = TransferAndClipboardHistoryStore(uptimeProvider: { fakeUptime })
        _ = store.syncOwner(isEnabled: true, pairedPeerHostId: "WIN00002")

        // Pre-owner snapshot (startedAtUptime < historyStartUptime) must be ignored
        let stalePreOwner = makeTransferSnapshot(id: "stale-old", phase: .completed, startedAtUptime: 499.0)
        // Ongoing snapshot must NOT enter finishedTransfers
        let ongoing = makeTransferSnapshot(id: "live-1", phase: .active, startedAtUptime: 505.0)
        var batch: [TransferProgressSnapshot] = [stalePreOwner, ongoing]
        for i in 1...25 {
            let phase: TransferPhase = (i % 7 == 0) ? .failed("network error") : .completed
            batch.append(makeTransferSnapshot(
                id: "xfer-\(i)",
                direction: i % 2 == 0 ? .sending : .receiving,
                title: "file-\(i).bin",
                phase: phase,
                startedAtUptime: 500.0 + Double(i)
            ))
        }

        let archived = store.archiveTransfers(batch, isEnabled: true, pairedPeerHostId: "WIN00002")
        try hsExpectEqual(archived, true)
        try hsExpectEqual(store.finishedTransfers.count, 20, "transfer archive cap must be 20")
        try hsExpectEqual(store.finishedTransfers.first?.transferId, "xfer-25", "newest transfer first")
        try hsExpectEqual(store.finishedTransfers.last?.transferId, "xfer-6", "oldest 5 transfers evicted")
        try hsExpect(!store.finishedTransfers.contains(where: { $0.transferId == "stale-old" }), "pre-owner transfer excluded")
        try hsExpect(!store.finishedTransfers.contains(where: { $0.transferId == "live-1" }), "ongoing transfer excluded")

        // combinedTransfers places ongoing before archived
        let combined = store.combinedTransfers(liveTransfers: [ongoing], includeFinished: true)
        try hsExpectEqual(combined.count, 21)
        try hsExpectEqual(combined.first?.transferId, "live-1")
        try hsExpectEqual(combined[1].transferId, "xfer-25")

        // Dismiss removes transfer from archive and prevents re-archiving from stale snapshot replay
        let dismissed = store.dismissTransfer(transferId: "xfer:xfer-25")
        try hsExpectEqual(dismissed, true)
        try hsExpectEqual(store.finishedTransfers.count, 19)
        try hsExpect(store.finishedTransfer(byId: "xfer-25") == nil, "dismissed transfer removed")

        let rearchived = store.archiveTransfers([batch.last!], isEnabled: true, pairedPeerHostId: "WIN00002")
        try hsExpectEqual(rearchived, false, "dismissed transfer must not be re-archived")
        try hsExpect(store.finishedTransfer(byId: "xfer-25") == nil, "dismissed transfer stays dismissed")
        fakeUptime += 1
    }

    // 3. Real 4 KiB JPEG thumbnail generation (PNG memory + local file + EXIF strip + symlink rejection)
    test("4 KiB JPEG 缩略图真实生成：尺寸 <= 80px、base64 <= 4 KiB、剥离 EXIF/GPS、拒绝符号链接") {
        let pngData = try makeSyntheticPNGData(width: 240, height: 160, includeExif: true)
        let store = TransferAndClipboardHistoryStore()
        let ctx = makePeerContext()

        var changeCallbacks = 0
        store.onChange = { changeCallbacks += 1 }

        let item = store.recordReceivedImage(pngData, context: ctx)
        try hsExpect(item != nil, "image history item should be recorded")
        try hsExpect(item?.preview != nil, "image history item must create ClipboardPreview")

        let rendered = waitOnMainRunLoop(timeout: 5.0) {
            store.clipboardItems.first?.thumbnailBase64 != nil
        }
        try hsExpect(rendered, "ClipboardPreview should asynchronously render JPEG thumbnail")

        let b64 = try store.clipboardItems.first?.thumbnailBase64 ?? {
            throw HistoryStoreTestFailure(description: "Missing rendered JPEG base64")
        }()
        try hsExpect(b64.utf8.count <= ClipboardPreview.maxThumbnailBase64Bytes,
                     "base64 thumbnail must be <= 4096 bytes (got \(b64.utf8.count))")
        guard let rawJpeg = Data(base64Encoded: b64) else {
            throw HistoryStoreTestFailure(description: "Thumbnail is not valid base64")
        }
        try hsExpect(rawJpeg.count <= ClipboardPreview.maxThumbnailRawBytes,
                     "raw JPEG bytes must be <= 3072 (got \(rawJpeg.count))")
        try hsExpect(rawJpeg.count >= 2 && rawJpeg[0] == 0xFF && rawJpeg[1] == 0xD8,
                     "thumbnail must be valid JPEG SOI header")
        // Verify decoded thumbnail dimensions and EXIF stripping
        guard let imgSource = CGImageSourceCreateWithData(rawJpeg as CFData, nil),
              let props = CGImageSourceCopyPropertiesAtIndex(imgSource, 0, nil) as? [CFString: Any],
              let w = props[kCGImagePropertyPixelWidth] as? Int,
              let h = props[kCGImagePropertyPixelHeight] as? Int else {
            throw HistoryStoreTestFailure(description: "Failed to inspect rendered JPEG metadata")
        }
        try hsExpect(max(w, h) <= 80, "thumbnail edge must be <= 80px (got \(w)x\(h))")
        try hsExpect(props[kCGImagePropertyGPSDictionary] == nil, "GPS metadata must be stripped")
        let exifText = String(data: rawJpeg, encoding: .isoLatin1) ?? ""
        try hsExpect(!exifText.contains("SECRET_EXIF_MARKER_DO_NOT_LEAK"), "EXIF user comment must be stripped")
        try hsExpect(changeCallbacks >= 2, "onChange should fire on insert and thumbnail completion")

        // File kind classification checks
        try hsExpectEqual(ClipboardPreview.fileKind("photo.png", folder: false, count: 1), "image")
        try hsExpectEqual(ClipboardPreview.fileKind("clip.mp4", folder: false, count: 1), "video")
        try hsExpectEqual(ClipboardPreview.fileKind("docs", folder: true, count: 1), "folder")
        try hsExpectEqual(ClipboardPreview.fileKind("a.png", folder: false, count: 3), "bundle")
        try hsExpectEqual(ClipboardPreview.fileKind("notes.txt", folder: false, count: 1), "file")

        // Local image file rendering + symlink rejection
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-thumb-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let imgFile = tempDir.appendingPathComponent("sample.png")
        try pngData.write(to: imgFile)
        let symFile = tempDir.appendingPathComponent("symlink.png")
        try FileManager.default.createSymbolicLink(at: symFile, withDestinationURL: imgFile)

        var fileRenderDone = false
        var fileResult: (String, String?)?
        var symResult: (String, String?)?
        var dirResult: (String, String?)?
        Task.detached {
            let f = await ClipboardPreview.render(.file(imgFile), kind: "image")
            let s = await ClipboardPreview.render(.file(symFile), kind: "image")
            let d = await ClipboardPreview.render(.file(tempDir), kind: "file")
            await MainActor.run {
                fileResult = f
                symResult = s
                dirResult = d
                fileRenderDone = true
            }
        }
        try hsExpect(waitOnMainRunLoop(timeout: 5.0) { fileRenderDone }, "file render should complete")
        try hsExpectEqual(fileResult?.0, "image")
        try hsExpect(fileResult?.1 != nil, "regular local image file should produce thumbnail")
        try hsExpect(symResult == nil, "symbolic link must be rejected by thumbnail renderer")
        try hsExpectEqual(dirResult?.0, "folder")
        try hsExpect(dirResult?.1 == nil, "directory returns folder kind with nil jpeg")
    }

    // 4. Shared thumbnail between file offer and completed receive transfer + 10-thumbnail cap + 40 KiB budget
    test("接收完成单图共享 offer 与 transfer 缩略图、10 缩略图内存上限与 40 KiB 快照预算裁剪") {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-share-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let receivedImg = tempDir.appendingPathComponent("received.png")
        try makeSyntheticPNGData(width: 160, height: 120).write(to: receivedImg)

        var fakeUptime: TimeInterval = 200.0
        let store = TransferAndClipboardHistoryStore(uptimeProvider: { fakeUptime })
        let ctx = makePeerContext()

        let offer = RemoteFileIndexPayload(
            clock: 777,
            originHostId: "WIN00002",
            cleared: false,
            token: "SECRET_CAPABILITY_TOKEN_NEVER_STORED_IN_HISTORY",
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 2048,
            items: [RemoteFileTopEntry(name: "received.png", isDir: false, sizeBytes: 2048)]
        )
        let offerItem = store.recordReceivedFileIndex(offer, context: ctx)
        try hsExpect(offerItem != nil, "file index offer should be recorded")
        try hsExpectEqual(offerItem?.clock, 777)
        try hsExpectEqual(offerItem?.canCopy, false)

        store.recordFilePaste(transferId: "recv-777", offerClock: 777)

        let completed = makeTransferSnapshot(
            id: "recv-777",
            direction: .receiving,
            title: "received.png",
            phase: .completed,
            startedAtUptime: 205.0,
            itemCount: 1,
            finalizedURLs: [receivedImg],
            destinationURL: tempDir
        )
        _ = store.archiveTransfers([completed], isEnabled: true, pairedPeerHostId: "WIN00002")

        let ready = waitOnMainRunLoop(timeout: 5.0) {
            store.preview(forTransferId: "recv-777")?.jpeg != nil
        }
        try hsExpect(ready, "completed received image should render thumbnail")
        let xferPreview = store.preview(forTransferId: "recv-777")
        let clipPreview = store.clipboardItem(forOfferClock: 777)?.preview
        try hsExpect(xferPreview != nil && clipPreview != nil, "both transfer and offer clip should have preview")
        try hsExpect(xferPreview === clipPreview, "offer clip and completed transfer must share the same preview instance")

        // Verify 10 distinct media thumbnails cap during pruning
        let pruneStore = TransferAndClipboardHistoryStore(uptimeProvider: { 300.0 })
        let pCtx = makePeerContext()
        // Add 6 clips with distinct image previews
        for i in 1...6 {
            let clip = pruneStore.remember(kind: "image", title: "img-\(i)", context: pCtx)!
            pruneStore.attachPreviewForTesting(
                ClipboardPreview(preRenderedKind: "image", jpegBase64: String(repeating: "A", count: 3800)),
                clipEntryId: clip.entryId
            )
        }
        // Archive 8 finished transfers with distinct image previews -> only 4 more media previews fit (6 + 4 = 10)
        var xfers: [TransferProgressSnapshot] = []
        for i in 1...8 {
            xfers.append(makeTransferSnapshot(
                id: "t-\(i)",
                title: "pic-\(i).png",
                phase: .completed,
                startedAtUptime: 300.0 + Double(i)
            ))
        }
        _ = pruneStore.archiveTransfers(xfers, isEnabled: true, pairedPeerHostId: "WIN00002")
        for i in 1...8 {
            pruneStore.attachPreviewForTesting(
                ClipboardPreview(preRenderedKind: "image", jpegBase64: String(repeating: "B", count: 3800)),
                transferId: "t-\(i)"
            )
        }
        let distinctMediaIds = Set(
            pruneStore.clipboardItems.compactMap { $0.preview?.mediaID }
                + pruneStore.transferPreviews.values.compactMap { $0.mediaID }
        )
        try hsExpect(distinctMediaIds.count <= TransferAndClipboardHistoryStore.maxRetainedMediaThumbnails,
                     "distinct retained media thumbnails must be <= 10 (got \(distinctMediaIds.count))")

        // Verify snapshot thumbnail budget cap (e.g. 8000 bytes allows only two 3800-byte thumbnails)
        let budgeted = pruneStore.clipboardHistoryMetadata(
            includeThumbnails: true,
            thumbnailBudgetBytes: 8000
        )
        let nonNilThumbs = budgeted.compactMap(\.thumbnailBase64)
        try hsExpectEqual(nonNilThumbs.count, 2, "8000-byte budget should admit only two 3800-byte thumbnails")
        fakeUptime += 1
    }

    // 5. Headless engine persistence across simulated UI disconnect/reconnect & owner switching
    test("无头引擎持久化：UI 断开/重连完整保留剪贴板历史、传输归档与缩略图，切对端或关闭同步自动清零隔离") {
        let pngData = try makeSyntheticPNGData(width: 120, height: 120)
        var fakeUptime: TimeInterval = 1000.0
        let engineStore = TransferAndClipboardHistoryStore(uptimeProvider: { fakeUptime })
        let ctxA = makePeerContext(pairedPeerHostId: "PEER_AAA", connectedPeerHostId: "PEER_AAA")

        // Phase A: Pure headless (no UI subscriber attached)
        _ = engineStore.recordReceivedText("headless-before-ui-1", context: ctxA)
        _ = engineStore.recordLocalCopy(.pngImage(pngData), context: ctxA)
        _ = engineStore.archiveTransfers(
            [makeTransferSnapshot(id: "headless-xfer-1", title: "deck.pdf", phase: .completed, startedAtUptime: 1005.0)],
            isEnabled: true,
            pairedPeerHostId: "PEER_AAA"
        )
        let thumbReady = waitOnMainRunLoop(timeout: 5.0) {
            engineStore.clipboardItems.first?.thumbnailBase64 != nil
        }
        try hsExpect(thumbReady, "headless engine must render thumbnails even with 0 UI clients")

        // Phase B: UI Client #1 connects and subscribes
        var ui1Notifications = 0
        engineStore.onChange = { ui1Notifications += 1 }
        let ui1Clips = engineStore.clipboardHistoryMetadata()
        let ui1Transfers = engineStore.transferHistoryMetadata(liveTransfers: [])
        try hsExpectEqual(ui1Clips.count, 2, "UI #1 sees both pre-connect headless clips")
        try hsExpectEqual(ui1Clips[0].kind, "image")
        try hsExpect(ui1Clips[0].thumbnailBase64 != nil, "UI #1 receives rendered thumbnail")
        try hsExpectEqual(ui1Clips[1].title, "headless-before-ui-1")
        try hsExpectEqual(ui1Transfers.count, 1)
        try hsExpectEqual(ui1Transfers[0].id, "xfer:headless-xfer-1")

        // Phase C: UI Client #1 disconnects (simulating MiDisplayUI.app quit/crash)
        engineStore.onChange = nil
        let prevNotifs = ui1Notifications

        // While UI is gone, engine continues headless work
        _ = engineStore.recordReceivedText("headless-while-ui-disconnected", context: ctxA)
        _ = engineStore.archiveTransfers(
            [makeTransferSnapshot(id: "headless-xfer-2", title: "archive.zip", phase: .completed, startedAtUptime: 1010.0)],
            isEnabled: true,
            pairedPeerHostId: "PEER_AAA"
        )
        try hsExpectEqual(ui1Notifications, prevNotifs, "disconnected UI #1 must receive zero callbacks")

        // Phase D: UI Client #2 reconnects and immediately sees full accumulated history
        var ui2Notifications = 0
        engineStore.onChange = { ui2Notifications += 1 }
        let ui2Clips = engineStore.clipboardHistoryMetadata()
        let ui2Transfers = engineStore.transferHistoryMetadata(liveTransfers: [])
        try hsExpectEqual(ui2Clips.count, 3, "reconnecting UI #2 sees full pre+during disconnect clipboard history")
        try hsExpectEqual(ui2Clips[0].title, "headless-while-ui-disconnected")
        try hsExpectEqual(ui2Clips[1].kind, "image")
        try hsExpect(ui2Clips[1].thumbnailBase64 != nil, "thumbnail persisted across UI restart")
        try hsExpectEqual(ui2Clips[2].title, "headless-before-ui-1")
        try hsExpectEqual(ui2Transfers.count, 2, "reconnecting UI #2 sees full transfer archive")
        try hsExpectEqual(ui2Transfers[0].transferId, "headless-xfer-2")
        try hsExpectEqual(ui2Transfers[1].transferId, "headless-xfer-1")

        // Phase E: Owner switch (Peer A -> Peer B) or disabling sync must wipe prior owner's history
        let genBeforeSwitch = engineStore.ownerGeneration
        let switched = engineStore.syncOwner(isEnabled: true, pairedPeerHostId: "PEER_BBB")
        try hsExpectEqual(switched, true)
        try hsExpect(engineStore.ownerGeneration != genBeforeSwitch, "ownerGeneration must increment on owner change")
        try hsExpect(engineStore.clipboardItems.isEmpty, "switching paired peer must clear clipboard history")
        try hsExpect(engineStore.finishedTransfers.isEmpty, "switching paired peer must clear transfer archive")
        try hsExpect(engineStore.transferPreviews.isEmpty, "switching paired peer must clear thumbnail cache")
        try hsExpect(ui2Notifications >= 1, "UI #2 should be notified of owner change")

        // Switching off clipboard sync must also clear and ignore new recordings
        let ctxB = makePeerContext(pairedPeerHostId: "PEER_BBB", connectedPeerHostId: "PEER_BBB")
        _ = engineStore.recordReceivedText("peer-b-item", context: ctxB)
        try hsExpectEqual(engineStore.clipboardItems.count, 1)
        _ = engineStore.syncOwner(isEnabled: false, pairedPeerHostId: "PEER_BBB")
        try hsExpect(engineStore.clipboardItems.isEmpty, "disabling clipboard sync must clear history")
        let ctxBDisabled = makePeerContext(isEnabled: false, pairedPeerHostId: "PEER_BBB", connectedPeerHostId: "PEER_BBB")
        try hsExpect(engineStore.recordReceivedText("should-ignore", context: ctxBDisabled) == nil,
                     "disabled sync must not record history")
        fakeUptime += 1
    }

    print("TransferAndClipboardHistoryStore summary: \(total - failed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
