import Foundation
import MiDisplayCoreFFI

private struct RustClipboardBridgeTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func rcExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw RustClipboardBridgeTestFailure(description: message)
    }
}

private func rcExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw RustClipboardBridgeTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func rcMakeBridge(
    hostSuffix: String = "0001",
    transferEngineV3Enabled: Bool = true
) throws -> RustClipboardFileBridge {
    let tempDir = FileManager.default.temporaryDirectory
        .appendingPathComponent("MiDisplayClipBridgeTest-\(UUID().uuidString)")
        .path
    guard let bridge = RustClipboardFileBridge(
        hostId: "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e\(hostSuffix)",
        hostName: "macOS-Bridge-Test",
        osTag: "macos",
        dataDir: tempDir,
        transferEngineV3Enabled: transferEngineV3Enabled
    ) else {
        throw RustClipboardBridgeTestFailure(description: "Failed to initialize RustClipboardFileBridge")
    }
    return bridge
}

private func rcIsLowerHex64(_ value: String) -> Bool {
    guard value.count == 64 else { return false }
    return value.utf8.allSatisfy { byte in
        (byte >= UInt8(ascii: "0") && byte <= UInt8(ascii: "9"))
            || (byte >= UInt8(ascii: "a") && byte <= UInt8(ascii: "f"))
    }
}

public func runRustClipboardFileBridgeTests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        total += 1
        do {
            try body()
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("RustClipboardFileBridge:")

    check("灰度开关解析：默认值、UserDefaults 键与 MIDISPLAY_TRANSFER_ENGINE 环境变量覆盖") {
        let suiteName = "com.midisplay.test.transferEngine.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw RustClipboardBridgeTestFailure(description: "Unable to create UserDefaults suite")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        // 默认开启 RustCoreV3
        try rcExpectEqual(TransferEngineV3Config.resolve(defaults: defaults, environment: [:]), true, "default v3 enabled")
        try rcExpectEqual(TransferEngineBackend.resolve(defaults: defaults, environment: [:]), .rustCoreV3, "default backend")

        // UserDefaults 主键关闭
        TransferEngineV3Config.setEnabled(false, in: defaults)
        try rcExpectEqual(TransferEngineV3Config.resolve(defaults: defaults, environment: [:]), false, "defaults false")
        try rcExpectEqual(TransferEngineBackend.resolve(defaults: defaults, environment: [:]), .legacy, "backend follows defaults false")
        try rcExpectEqual(Config.transferEngineV3Enabled(in: defaults), false, "Config wrapper reflects false")

        // 环境变量强制覆盖 UserDefaults
        for raw in ["rust", "v3", "rustcorev3", "RUST_CORE_V3"] {
            let env = [TransferEngineBackend.environmentVariableName: raw]
            try rcExpectEqual(TransferEngineBackend.resolve(defaults: defaults, environment: env), .rustCoreV3, "env \(raw) -> rustCoreV3")
            try rcExpectEqual(TransferEngineV3Config.resolve(defaults: defaults, environment: env), true, "env \(raw) -> true")
        }

        // UserDefaults 恢复 true，环境变量切回 legacy
        Config.setTransferEngineV3Enabled(true, in: defaults)
        try rcExpectEqual(TransferEngineV3Config.resolve(defaults: defaults, environment: [:]), true, "Config wrapper true")
        for raw in ["legacy", "v2", "SWIFT"] {
            let env = [TransferEngineBackend.environmentVariableName: raw]
            try rcExpectEqual(TransferEngineBackend.resolve(defaults: defaults, environment: env), .legacy, "env \(raw) -> legacy")
            try rcExpectEqual(TransferEngineV3Config.resolve(defaults: defaults, environment: env), false, "env \(raw) -> false")
        }

        // 兼容旧键 "TransferEngineV3"
        let legacySuiteName = "com.midisplay.test.transferEngineLegacy.\(UUID().uuidString)"
        guard let legacyDefaults = UserDefaults(suiteName: legacySuiteName) else {
            throw RustClipboardBridgeTestFailure(description: "Unable to create legacy UserDefaults suite")
        }
        defer { legacyDefaults.removePersistentDomain(forName: legacySuiteName) }
        legacyDefaults.set(false, forKey: TransferEngineV3Config.legacyUserDefaultsKey)
        try rcExpectEqual(TransferEngineV3Config.resolve(defaults: legacyDefaults, environment: [:]), false, "legacy key false")
        try rcExpectEqual(TransferEngineBackend.resolve(defaults: legacyDefaults, environment: [:]), .legacy, "backend reflects legacy key")
    }

    check("协议协商：V3 与 V2Legacy 自动降级及本地灰度动态切换") {
        let bridge = try rcMakeBridge(hostSuffix: "0002")
        defer { bridge.shutdown() }

        try rcExpectEqual(bridge.isTransferEngineV3Enabled(), true, "initial v3 enabled")
        try rcExpectEqual(
            bridge.negotiateProtocol(peerCapabilityFlags: CAP_FILE_PULL_STREAM | CAP_CLIPBOARD_TEXT_IMAGE),
            .v3RustBlake3Lz4,
            "peer with CAP_FILE_PULL_STREAM negotiates V3"
        )
        try rcExpectEqual(
            bridge.negotiateProtocol(peerCapabilityFlags: CAP_CLIPBOARD_TEXT_IMAGE),
            .v2Legacy,
            "peer without CAP_FILE_PULL_STREAM downgrades to V2Legacy"
        )
        try rcExpectEqual(
            bridge.negotiateProtocol(peerCapabilityFlags: 0),
            .v2Legacy,
            "empty peer caps downgrades to V2Legacy"
        )

        // 本地动态关闭 v3 -> 即使对端支持 CAP_FILE_PULL_STREAM 也回退 V2Legacy
        try rcExpect(bridge.setTransferEngineV3Enabled(false), "disable v3")
        try rcExpectEqual(bridge.isTransferEngineV3Enabled(), false, "v3 disabled")
        try rcExpectEqual(
            bridge.negotiateProtocol(peerCapabilityFlags: CAP_FILE_PULL_STREAM | CAP_CROSS_SCREEN_DRAG),
            .v2Legacy,
            "local v3 disabled forces V2Legacy"
        )

        // 重新开启 v3 -> 恢复 V3 协商
        try rcExpect(bridge.setTransferEngineV3Enabled(true), "re-enable v3")
        try rcExpectEqual(bridge.isTransferEngineV3Enabled(), true, "v3 re-enabled")
        try rcExpectEqual(
            bridge.negotiateProtocol(peerCapabilityFlags: CAP_FILE_PULL_STREAM),
            .v3RustBlake3Lz4,
            "re-enabled v3 negotiates V3"
        )
    }

    check("4 层剪贴板防回环状态机：隐私过滤 / 自写回声守卫 / LWW 时钟 / 三层路由 / 清索引不变量") {
        let bridge = try rcMakeBridge(hostSuffix: "0003")
        defer { bridge.shutdown() }

        // 第 1 层：隐私过滤（ConcealedType 与 1Password 标记）
        let concealed = bridge.observeLocalClipboard(
            formats: ["public.utf8-plain-text", "org.nspasteboard.ConcealedType"],
            payload: .text("super-secret-password"),
            nowMonoUs: 1_000
        )
        try rcExpectEqual(concealed, .ignorePrivacy, "ConcealedType must be blocked")

        let onePass = bridge.observeLocalClipboard(
            formats: ["com.agilebits.onepassword.item", "public.utf8-plain-text"],
            payload: .text("1p-secret"),
            nowMonoUs: 1_500
        )
        try rcExpectEqual(onePass, .ignorePrivacy, "1Password marker must be blocked")

        // 第 2 层：远端文本写入武装自写回声守卫，紧随其后的相同本地变化被抑制一次
        let remoteText = bridge.ingestRemoteClipboard(
            .text(originHostId: "win-peer", logicalClock: 10, text: "hello from windows", expectedChangeCount: 42),
            nowMonoUs: 2_000
        )
        guard let remoteText else {
            throw RustClipboardBridgeTestFailure(description: "ingestRemoteClipboard text returned nil")
        }
        try rcExpectEqual(remoteText.triggersFileReceive, false, "text ingest never triggers file receive")
        try rcExpectEqual(remoteText.echoGuardArmed, true, "echo guard should be armed")
        guard case .applyText(let clock, let origin, let digestHex, let text, let ttl) = remoteText.action else {
            throw RustClipboardBridgeTestFailure(description: "expected applyText, got \(remoteText.action)")
        }
        try rcExpectEqual(clock, 10, "remote text logical clock")
        try rcExpectEqual(origin, "win-peer", "remote text origin")
        try rcExpectEqual(text, "hello from windows", "remote text value")
        try rcExpect(rcIsLowerHex64(digestHex), "digestHex must be 64-char lowercase hex")
        try rcExpect(ttl > 0, "echo TTL must be positive")

        let echo = bridge.observeLocalClipboard(
            formats: ["public.utf8-plain-text"],
            changeCount: 42,
            payload: .text("hello from windows"),
            nowMonoUs: 2_500
        )
        try rcExpectEqual(echo, .ignoreEcho, "immediate self-write echo must be suppressed")

        // 第二次用户主动复制同文本应正常放行（单次消费）
        let genuineText = bridge.observeLocalClipboard(
            formats: ["public.utf8-plain-text"],
            changeCount: 43,
            payload: .text("hello from windows"),
            nowMonoUs: 3_000
        )
        guard case .sendControlText(let localClock, let localDigest, let sentText) = genuineText else {
            throw RustClipboardBridgeTestFailure(description: "expected sendControlText, got \(String(describing: genuineText))")
        }
        try rcExpect(localClock > 10, "local clock must advance past remote clock")
        try rcExpectEqual(sentText, "hello from windows", "sent text")
        try rcExpect(rcIsLowerHex64(localDigest), "local text digest must be 64-char hex")

        // 第 3 层：LWW 逻辑时钟拒绝过期远端更新
        let staleRemote = bridge.ingestRemoteClipboard(
            .text(originHostId: "win-peer", logicalClock: 5, text: "stale text"),
            nowMonoUs: 3_200
        )
        try rcExpectEqual(staleRemote?.action, .ignoredStale, "stale remote update must be ignored")
        try rcExpectEqual(staleRemote?.triggersFileReceive, false, "stale remote never triggers pull")

        // 第 4 层：三层路由 — >768 KiB 文本 & PNG 走 BulkBlob；文件走 FileIndex + 64-hex token 校验
        let largeText = String(repeating: "A", count: 768 * 1024 + 128)
        let largeDecision = bridge.observeLocalClipboard(
            formats: ["public.utf8-plain-text"],
            changeCount: 44,
            payload: .text(largeText),
            nowMonoUs: 3_500
        )
        guard case .sendBulkBlob(_, _, let largeMime, let largeBytes) = largeDecision else {
            throw RustClipboardBridgeTestFailure(description: "expected sendBulkBlob for >768KiB text, got \(String(describing: largeDecision))")
        }
        try rcExpectEqual(largeMime, "text/plain;charset=utf-8", "large text mime")
        try rcExpectEqual(largeBytes, 768 * 1024 + 128, "large text byte count")

        let fakePng = Data([0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x01, 0x02, 0x03, 0x04])
        let pngDecision = bridge.observeLocalClipboard(
            formats: ["public.png"],
            changeCount: 45,
            payload: .imagePng(fakePng),
            nowMonoUs: 4_000
        )
        guard case .sendBulkBlob(_, _, let pngMime, let pngBytes) = pngDecision else {
            throw RustClipboardBridgeTestFailure(description: "expected sendBulkBlob for PNG, got \(String(describing: pngDecision))")
        }
        try rcExpectEqual(pngMime, "image/png", "PNG mime")
        try rcExpectEqual(pngBytes, fakePng.count, "PNG byte count")

        let fileItems = [RustFileIndexItem(name: "deck.pdf", sizeBytes: 4096, isDir: false)]
        let fileDecision = bridge.observeLocalClipboard(
            formats: ["public.file-url"],
            changeCount: 46,
            payload: .files(items: fileItems, sourcePaths: ["/Users/demo/deck.pdf"]),
            nowMonoUs: 4_500
        )
        guard case .sendFileIndex(_, let tokenHex, let itemCount, let knownBytes, _) = fileDecision else {
            throw RustClipboardBridgeTestFailure(description: "expected sendFileIndex, got \(String(describing: fileDecision))")
        }
        try rcExpect(rcIsLowerHex64(tokenHex), "file pull token must be 64 lowercase hex")
        try rcExpectEqual(itemCount, 1, "file item count")
        try rcExpectEqual(knownBytes, 4096, "file known bytes")

        let validToken = bridge.validateFileToken(tokenHex, nowMonoUs: 5_000)
        try rcExpect(validToken != nil, "fresh file token must validate")
        try rcExpectEqual(validToken?.sourcePaths, ["/Users/demo/deck.pdf"], "validated token sourcePaths")
        try rcExpect(bridge.validateFileToken("0000", nowMonoUs: 5_000) == nil, "invalid token must return nil")

        // 清索引不变量：武装远端文件索引 -> clearRemoteFileIndex 更新 POD 且绝不触发拉流
        let remoteIndexToken = String(repeating: "a", count: 64)
        let armResp = bridge.ingestRemoteClipboard(
            .fileIndex(
                originHostId: "win-peer",
                logicalClock: 99,
                tokenHex: remoteIndexToken,
                itemCount: 3,
                totalKnownBytes: 8192,
                items: [RustFileIndexItem(name: "report.pdf", sizeBytes: 8192, isDir: false)],
                issuedMonoUs: 5_000,
                expiresMonoUs: 605_000_000
            ),
            nowMonoUs: 5_100
        )
        try rcExpectEqual(armResp?.triggersFileReceive, false, "arm index never auto-pulls")
        guard let armedPod = bridge.readSnapshotPod() else {
            throw RustClipboardBridgeTestFailure(description: "readSnapshotPod returned nil")
        }
        try rcExpectEqual(armedPod.remote_file_armed, 1, "POD remote_file_armed == 1")
        try rcExpectEqual(armedPod.remote_file_item_count, 3, "POD remote_file_item_count == 3")
        try rcExpectEqual(armedPod.remote_file_known_bytes, 8192, "POD remote_file_known_bytes == 8192")

        let clearResp = bridge.ingestRemoteClipboard(.clearFileIndex, nowMonoUs: 5_200)
        try rcExpectEqual(clearResp?.action, .clearedRemoteFileIndex, "clear action")
        try rcExpectEqual(clearResp?.triggersFileReceive, false, "clear index never pulls")
        guard let clearedPod = bridge.readSnapshotPod() else {
            throw RustClipboardBridgeTestFailure(description: "readSnapshotPod after clear returned nil")
        }
        try rcExpectEqual(clearedPod.remote_file_armed, 0, "POD remote_file_armed == 0 after clear")

        // 再次武装后验证直接 FFI clearRemoteFileIndex 及 ClipboardSetEnabled(false)
        _ = bridge.ingestRemoteClipboard(
            .fileIndex(
                originHostId: "win-peer",
                logicalClock: 100,
                tokenHex: remoteIndexToken,
                itemCount: 1,
                totalKnownBytes: 1024,
                items: [RustFileIndexItem(name: "note.txt", sizeBytes: 1024, isDir: false)],
                issuedMonoUs: 5_300,
                expiresMonoUs: 605_000_000
            ),
            nowMonoUs: 5_350
        )
        try rcExpectEqual(bridge.readSnapshotPod()?.remote_file_armed, 1, "re-armed")
        try rcExpect(bridge.clearRemoteFileIndex(), "clearRemoteFileIndex succeeded")
        try rcExpectEqual(bridge.readSnapshotPod()?.remote_file_armed, 0, "cleared via FFI")

        try rcExpect(bridge.setClipboardSyncEnabled(false), "disable clipboard intent")
        try rcExpectEqual(bridge.readSnapshotPod()?.clipboard_sync_enabled, 0, "clipboard_sync_enabled == 0")
        let disabledObserve = bridge.observeLocalClipboard(
            formats: ["public.utf8-plain-text"],
            changeCount: 47,
            payload: .text("ignored while disabled"),
            nowMonoUs: 5_500
        )
        try rcExpectEqual(disabledObserve, .ignoreDisabled, "disabled clipboard ignores local copy")
    }

    check("4 象限跨屏拖拽隔离：一次性 30s 令牌消费、吊销与剪贴板零污染") {
        let bridge = try rcMakeBridge(hostSuffix: "0004")
        defer { bridge.shutdown() }

        // 先武装远端剪贴板文件索引，确认拖拽全程零污染
        let clipToken = String(repeating: "b", count: 64)
        _ = bridge.ingestRemoteClipboard(
            .fileIndex(
                originHostId: "win-peer",
                logicalClock: 1,
                tokenHex: clipToken,
                itemCount: 2,
                totalKnownBytes: 2048,
                items: [RustFileIndexItem(name: "clip.txt", sizeBytes: 2048, isDir: false)],
                issuedMonoUs: 1_000,
                expiresMonoUs: 601_000_000
            ),
            nowMonoUs: 1_050
        )
        try rcExpectEqual(bridge.readSnapshotPod()?.remote_file_armed, 1, "clipboard index armed before drag")

        // 授权 Mac -> Win 出站拖拽
        let authResp = bridge.authorizeOutboundDrag(
            RustDragAuthorizeOutboundRequest(
                sessionId: 77,
                targetHostId: "win-target",
                targetOs: "windows",
                items: [RustFileIndexItem(name: "archive.zip", sizeBytes: 99_999, isDir: false)],
                sourcePaths: ["/Users/demo/archive.zip"]
            ),
            nowMonoUs: 2_000
        )
        guard let authResp, let dragToken = authResp.dragTokenHex else {
            throw RustClipboardBridgeTestFailure(description: "authorizeOutboundDrag failed to return token")
        }
        try rcExpectEqual(authResp.direction, .macToWin, "drag direction MacToWin")
        try rcExpectEqual(authResp.subType, .enter, "drag subType Enter")
        try rcExpect(rcIsLowerHex64(dragToken), "drag token must be 64 lowercase hex")

        // 第一次消费成功
        let grant = bridge.validateAndConsumeDragToken(dragToken, nowMonoUs: 3_000)
        try rcExpect(grant != nil, "first drag token consume succeeds")
        try rcExpectEqual(grant?.sessionId, 77, "grant sessionId")
        try rcExpectEqual(grant?.direction, .macToWin, "grant direction")
        try rcExpectEqual(grant?.sourcePaths, ["/Users/demo/archive.zip"], "grant sourcePaths")

        // 第二次重复消费必须失败（一次性语义）
        try rcExpect(bridge.validateAndConsumeDragToken(dragToken, nowMonoUs: 3_100) == nil, "second consume must fail")

        // 授权后主动吊销
        let revResp = bridge.authorizeOutboundDrag(
            RustDragAuthorizeOutboundRequest(
                sessionId: 88,
                targetHostId: "mac-target",
                targetOs: "macos",
                items: [RustFileIndexItem(name: "photo.png", sizeBytes: 512, isDir: false)],
                sourcePaths: ["/Users/demo/photo.png"]
            ),
            nowMonoUs: 4_000
        )
        guard let revToken = revResp?.dragTokenHex else {
            throw RustClipboardBridgeTestFailure(description: "second drag auth failed")
        }
        try rcExpectEqual(revResp?.direction, .macToMac, "drag direction MacToMac")
        try rcExpect(bridge.revokeDrag(dragId: "88"), "revoke drag session 88")
        try rcExpect(bridge.validateAndConsumeDragToken(revToken, nowMonoUs: 4_100) == nil, "revoked drag token must fail")

        // 剪贴板已武装文件索引完好无损
        try rcExpectEqual(bridge.readSnapshotPod()?.remote_file_armed, 1, "clipboard index untouched by drag")
        try rcExpectEqual(bridge.readSnapshotPod()?.remote_file_item_count, 2, "clipboard item count untouched")
    }

    check("TCP 49529 DRR 调度器：P0 抢占 P2 与 cancelDrrFlow 取消流") {
        let bridge = try rcMakeBridge(hostSuffix: "0005")
        defer { bridge.shutdown() }

        let p2DataA = Data(repeating: 0x22, count: 64)
        let p2DataB = Data(repeating: 0x33, count: 64)
        let p0Data = Data(repeating: 0x00, count: 32)

        try rcExpect(bridge.enqueueDrrBulk(priority: 2, flowId: 100, data: p2DataA), "enqueue P2 flow 100")
        try rcExpect(bridge.enqueueDrrBulk(priority: 2, flowId: 200, data: p2DataB), "enqueue P2 flow 200")
        try rcExpect(bridge.enqueueDrrBulk(priority: 0, flowId: 999, data: p0Data), "enqueue P0 flow 999")

        // P0 必须抢占 P2 最先出队
        guard let first = bridge.dequeueDrrBulk() else {
            throw RustClipboardBridgeTestFailure(description: "expected P0 frame first")
        }
        try rcExpectEqual(first.priority, 0, "first frame priority P0")
        try rcExpectEqual(first.flowId, 999, "first frame flowId 999")
        try rcExpectEqual(first.data, p0Data, "first frame data")

        // 取消 flow 100，只剩 flow 200
        try rcExpect(bridge.cancelDrrFlow(flowId: 100), "cancel flow 100")
        guard let second = bridge.dequeueDrrBulk() else {
            throw RustClipboardBridgeTestFailure(description: "expected P2 flow 200")
        }
        try rcExpectEqual(second.priority, 2, "second frame priority P2")
        try rcExpectEqual(second.flowId, 200, "flow 100 should have been dropped")
        try rcExpectEqual(second.data, p2DataB, "second frame data")

        try rcExpect(bridge.dequeueDrrBulk() == nil, "DRR queue should now be empty")
    }

    check("传输摘要 upsert/remove 与 cancelTransfer 联动更新 Snapshot POD") {
        let bridge = try rcMakeBridge(hostSuffix: "0006")
        defer { bridge.shutdown() }

        try rcExpectEqual(bridge.readSnapshotPod()?.header.active_transfer_count, 0, "initial transfer count")
        try rcExpect(bridge.upsertTransferSummary(transferId: 1001, itemCount: 2, transferredBytes: 1024, totalBytes: 4096), "upsert 1001")
        try rcExpect(bridge.upsertTransferSummary(transferId: 1002, itemCount: 1, transferredBytes: 512, totalBytes: 2048), "upsert 1002")
        try rcExpectEqual(bridge.readSnapshotPod()?.header.active_transfer_count, 2, "active_transfer_count == 2")

        // 为 flow 1001 排队 DRR 帧，验证 cancelTransfer 同步移除摘要并取消 DRR 流
        try rcExpect(bridge.enqueueDrrBulk(priority: 2, flowId: 1001, data: Data([0x01, 0x02])), "enqueue flow 1001")
        try rcExpect(bridge.cancelTransfer(transferId: 1001), "cancelTransfer 1001")
        try rcExpectEqual(bridge.readSnapshotPod()?.header.active_transfer_count, 1, "active_transfer_count == 1 after cancel")
        try rcExpect(bridge.dequeueDrrBulk() == nil, "DRR flow 1001 cancelled with transfer")

        try rcExpect(bridge.removeTransferSummary(transferId: 1002), "removeTransferSummary 1002")
        try rcExpectEqual(bridge.readSnapshotPod()?.header.active_transfer_count, 0, "active_transfer_count == 0 after remove")
    }

    check("路径安全校验 sanitizeRelativePath 与防覆写原子提交 commitStagingNoOverwrite") {
        // 非法路径拒绝
        for bad in ["../evil", "a/../../evil", "C:\\Windows\\foo", "CON.txt", "a\0b", "/etc/passwd", ""] {
            try rcExpect(
                RustClipboardFileBridge.sanitizeRelativePath(bad) == nil,
                "must reject unsafe path: \(bad.debugDescription)"
            )
        }
        // 合法路径接受
        try rcExpectEqual(
            RustClipboardFileBridge.sanitizeRelativePath("docs/report.pdf"),
            "docs/report.pdf",
            "valid relative path"
        )
        try rcExpectEqual(
            RustClipboardFileBridge.sanitizeRelativePath("docs\\sub\\notes.txt"),
            "docs/sub/notes.txt",
            "backslash normalized to slash"
        )

        // 防覆写原子提交：重复提交与并发提交 a.txt 均不覆写既有内容
        let rootDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("MiDisplayCommitNoOverwrite-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: rootDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: rootDir) }

        func makeStaging(_ content: String, tag: String) throws -> URL {
            let url = rootDir.appendingPathComponent(".staging-\(tag).part")
            try Data(content.utf8).write(to: url)
            return url
        }

        let s1 = try makeStaging("first", tag: "1")
        let s2 = try makeStaging("second", tag: "2")
        let p1 = RustClipboardFileBridge.commitStagingNoOverwrite(
            stagingPath: s1.path,
            destDir: rootDir.path,
            desiredName: "a.txt"
        )
        let p2 = RustClipboardFileBridge.commitStagingNoOverwrite(
            stagingPath: s2.path,
            destDir: rootDir.path,
            desiredName: "a.txt"
        )
        try rcExpectEqual(p1.map { URL(fileURLWithPath: $0).lastPathComponent }, "a.txt", "first commit name")
        try rcExpectEqual(p2.map { URL(fileURLWithPath: $0).lastPathComponent }, "a (1).txt", "second commit name")
        try rcExpectEqual(try String(contentsOfFile: try rcUnwrap(p1), encoding: .utf8), "first", "first file preserved")
        try rcExpectEqual(try String(contentsOfFile: try rcUnwrap(p2), encoding: .utf8), "second", "second file preserved")

        // 并发提交 6 份同名文件，所有文件内容须完整且路径互不重复
        let concurrencyCount = 6
        let group = DispatchGroup()
        let queue = DispatchQueue(label: "com.midisplay.test.commit", attributes: .concurrent)
        let lock = NSLock()
        var committedPaths: [String] = []
        var stagingErrors: [Error] = []

        for idx in 0..<concurrencyCount {
            let payload = "concurrent-\(idx)"
            let staging = try makeStaging(payload, tag: "c\(idx)")
            group.enter()
            queue.async {
                defer { group.leave() }
                if let committed = RustClipboardFileBridge.commitStagingNoOverwrite(
                    stagingPath: staging.path,
                    destDir: rootDir.path,
                    desiredName: "a.txt"
                ) {
                    lock.lock()
                    committedPaths.append(committed)
                    lock.unlock()
                } else {
                    lock.lock()
                    stagingErrors.append(RustClipboardBridgeTestFailure(description: "concurrent commit \(idx) returned nil"))
                    lock.unlock()
                }
            }
        }
        group.wait()

        try rcExpect(stagingErrors.isEmpty, "all concurrent commits must succeed: \(stagingErrors)")
        try rcExpectEqual(Set(committedPaths).count, concurrencyCount, "all concurrent committed paths must be unique")
        var observedPayloads = Set<String>()
        for path in committedPaths {
            observedPayloads.insert(try String(contentsOfFile: path, encoding: .utf8))
        }
        let expectedPayloads = Set((0..<concurrencyCount).map { "concurrent-\($0)" })
        try rcExpectEqual(observedPayloads, expectedPayloads, "no concurrent payload overwritten or lost")
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustClipboardFileBridge 测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustClipboardFileBridge 测试失败\n", stderr)
        exit(1)
    }
}

private func rcUnwrap<T>(_ value: T?) throws -> T {
    guard let value else {
        throw RustClipboardBridgeTestFailure(description: "Unexpected nil value")
    }
    return value
}
