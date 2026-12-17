import Foundation

private struct AppLoggerTestError: Error, CustomStringConvertible {
    let description: String
}

private func alExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw AppLoggerTestError(description: message)
    }
}

private func alExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw AppLoggerTestError(description: "\(prefix)expected \(expected), got \(actual)")
    }
}

private func makeTempLogDir() throws -> URL {
    let dir = FileManager.default.temporaryDirectory
        .appendingPathComponent("MiDisplayAppLoggerTests-\(UUID().uuidString)", isDirectory: true)
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    return dir
}

func runAppLoggerTests() {
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("AppLogger:")

    check("日志单行格式化、换行压平与时间戳/级别/分类格式") {
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }

        let logger = AppLogger(
            logDirectory: dir,
            debugEnabled: true,
            mirrorToOSLog: false
        )
        logger.info("line1\nline2\r\nline3\rline4", category: .displayPower)
        logger.warning("warn msg", category: .topology)
        logger.error("err msg", category: .adb)
        logger.flush()

        let lines = logger.readRecentLines(maxLines: 10)
        try alExpectEqual(lines.count, 3, "应严格输出 3 行日志")

        let regex = try NSRegularExpression(
            pattern: #"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} \[(DEBUG|INFO|WARN|ERROR)\] \[[A-Za-z]+\] .+$"#
        )
        for line in lines {
            let range = NSRange(location: 0, length: (line as NSString).length)
            try alExpect(regex.firstMatch(in: line, range: range) != nil, "行格式不匹配: \(line)")
        }

        try alExpect(lines[0].contains("[INFO] [DisplayPower] line1 ⏎ line2 ⏎ line3 ⏎ line4"), "换行应被压平为 ' ⏎ ': \(lines[0])")
        try alExpect(lines[1].contains("[WARN] [Topology] warn msg"), "应包含 WARN/Topology: \(lines[1])")
        try alExpect(lines[2].contains("[ERROR] [ADB] err msg"), "应包含 ERROR/ADB: \(lines[2])")

        try alExpect(AppLogLevel.debug < AppLogLevel.info, "debug < info")
        try alExpect(AppLogLevel.info < AppLogLevel.warning, "info < warning")
        try alExpect(AppLogLevel.warning < AppLogLevel.error, "warning < error")
    }

    check("debug 级别过滤：关闭时忽略 .debug 仅记高优先级，开启后记录 .debug") {
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }

        let logger = AppLogger(
            logDirectory: dir,
            debugEnabled: false,
            mirrorToOSLog: false
        )
        var evaluatedDebugMessage = false
        func expensiveDebugMessage() -> String {
            evaluatedDebugMessage = true
            return "hidden-debug-lazy"
        }
        logger.debug("hidden-debug-1", category: .ble)
        logger.debug(expensiveDebugMessage(), category: .ble)
        try alExpectEqual(evaluatedDebugMessage, false, "关闭 debug 时 @autoclosure 不得求值")
        logger.info("visible-info", category: .ble)
        logger.warning("visible-warn", category: .input)
        logger.error("visible-error", category: .hotkey)
        logger.flush()

        let linesBefore = logger.readRecentLines(maxLines: 20)
        try alExpectEqual(linesBefore.count, 3, "关闭 debug 时不应写入 debug 日志")
        try alExpect(!linesBefore.joined(separator: "\n").contains("hidden-debug-1"), "不应出现 hidden-debug-1")

        logger.isDebugEnabled = true
        logger.debug("visible-debug-2", category: .ble)
        logger.flush()

        let linesAfter = logger.readRecentLines(maxLines: 20)
        try alExpectEqual(linesAfter.count, 4, "开启 debug 后应记录 debug 日志")
        try alExpect(linesAfter.last?.contains("[DEBUG] [BLE] visible-debug-2") == true, "末行应为 debug 日志")
    }

    check("AppLogger.sanitize 对多种 token 格式精准脱敏且不误伤普通文本") {
        try alExpectEqual(
            AppLogger.sanitize("auth token=13663747 ok"),
            "auth token=13**** ok"
        )
        try alExpectEqual(
            AppLogger.sanitize("BLE header token: abcdef, device=651A"),
            "BLE header token: ab****, device=651A"
        )
        try alExpectEqual(
            AppLogger.sanitize(#"payload {"token":"MonitorSwitchBLE","id":1}"#),
            #"payload {"token":"Mo****","id":1}"#
        )
        try alExpectEqual(
            AppLogger.sanitize(#"JSON {"TOKEN": "Secret999"}"#),
            #"JSON {"TOKEN": "Se****"}"#
        )
        try alExpectEqual(
            AppLogger.sanitize("short token=ab and token=x"),
            "short token=**** and token=****"
        )
        try alExpectEqual(
            AppLogger.sanitize("ble_token='MySecretToken'"),
            "ble_token='My****'"
        )
        try alExpectEqual(
            AppLogger.sanitize(#"auth token: Optional("abcdef") ok"#),
            #"auth token: Optional("ab****") ok"#
        )
        try alExpectEqual(
            AppLogger.sanitize(#"pair token=Optional("13663747")"#),
            #"pair token=Optional("13****")"#
        )
        try alExpectEqual(
            AppLogger.sanitize("ble_token=Optional(13663747) short_token=Optional('ab')"),
            "ble_token=Optional(13****) short_token=Optional('****')"
        )
        let normal = "Display 2 brightness=80, volume=45, token count is 3, tokenizer=fast"
        try alExpectEqual(AppLogger.sanitize(normal), normal, "普通文本不应被误伤")

        // 写入磁盘时也必须经过脱敏，不留原文
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }
        let logger = AppLogger(logDirectory: dir, debugEnabled: true, mirrorToOSLog: false)
        logger.info("pair token=13663747", category: .ble)
        logger.flush()
        let content = try String(contentsOf: logger.activeLogFileURL, encoding: .utf8)
        try alExpect(!content.contains("13663747"), "落盘日志不得包含明文 token")
        try alExpect(content.contains("token=13****"), "落盘日志应包含脱敏后的 token")
    }

    check("文件轮转：超过阈值滚动生成 .1/.2 且总文件数不超过 maxBackupCount + 1") {
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }

        let logger = AppLogger(
            logDirectory: dir,
            fileName: "test.log",
            maxFileSizeBytes: 256,
            maxBackupCount: 2,
            debugEnabled: true,
            mirrorToOSLog: false
        )

        for i in 1...30 {
            logger.info("rotation-entry-\(String(format: "%02d", i))-abcdefghijklmnopqrstuvwxyz", category: .app)
        }
        logger.flush()

        let files = logger.logFileURLsOldestFirst()
        try alExpect(files.count <= 3, "活跃文件 + 最多 2 份归档，总数不得超过 3，实际 \(files.count)")
        try alExpectEqual(files.count, 3, "写入 30 条长日志后应填满 .2 / .1 / 活跃文件")
        try alExpectEqual(files.map(\.lastPathComponent), ["test.log.2", "test.log.1", "test.log"])

        let backup3 = dir.appendingPathComponent("test.log.3")
        try alExpect(!FileManager.default.fileExists(atPath: backup3.path), "不应存在超出上限的 test.log.3")

        // 校验 readRecentLines 跨文件按时间顺序返回最新 N 行
        let recent = logger.readRecentLines(maxLines: 5)
        try alExpectEqual(recent.count, 5)
        try alExpect(recent.last?.contains("rotation-entry-30") == true, "最新行应为 entry-30")
    }

    check("exportCombinedLog 按从旧到新顺序合并归档并包含自定义诊断头部") {
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }

        let logger = AppLogger(
            logDirectory: dir,
            fileName: "export.log",
            maxFileSizeBytes: 180,
            maxBackupCount: 2,
            debugEnabled: true,
            mirrorToOSLog: false
        )

        for i in 1...12 {
            logger.info("seq-\(String(format: "%02d", i))-payload-0123456789abcdef", category: .updater)
        }
        logger.flush()

        let exportURL = dir.appendingPathComponent("exported/diagnostic.log")
        let header = "=== MiDisplay Diagnostics ===\nmacOS: 15.0\nDisplays: 2"
        try logger.exportCombinedLog(header: header, to: exportURL)

        let exported = try String(contentsOf: exportURL, encoding: .utf8)
        try alExpect(exported.hasPrefix(header + "\n"), "导出文件必须以自定义诊断头部开头")

        let files = logger.logFileURLsOldestFirst()
        try alExpect(files.count >= 2, "应已触发至少一次轮转")

        // 提取导出文本中的所有 seq-XX 编号，验证严格递增（从旧到新）
        let lines = exported.components(separatedBy: "\n").filter { $0.contains("seq-") }
        try alExpect(lines.count >= 4, "应包含多条导出日志")
        var previousSeq = 0
        for line in lines {
            if let range = line.range(of: "seq-") {
                let numStart = range.upperBound
                let numEnd = line.index(numStart, offsetBy: 2)
                if let seq = Int(line[numStart..<numEnd]) {
                    try alExpect(seq > previousSeq, "导出顺序必须从旧到新递增: prev=\(previousSeq), cur=\(seq)")
                    previousSeq = seq
                }
            }
        }
        try alExpectEqual(previousSeq, 12, "最后一条应为 seq-12")
    }

    check("totalLogSizeBytes、formattedByteSize 与 clearLogs 清空验证") {
        try alExpectEqual(AppLogger.formattedByteSize(0), "0 KB")
        try alExpectEqual(AppLogger.formattedByteSize(512), "1 KB")
        try alExpectEqual(AppLogger.formattedByteSize(48 * 1024), "48 KB")
        try alExpectEqual(AppLogger.formattedByteSize(1_468_006), "1.4 MB")
        try alExpectEqual(AppLogger.formattedByteSize(2 * 1024 * 1024), "2.0 MB")
        try alExpectEqual(
            AppLogger.defaultMaxTotalSizeBytes,
            AppLogger.defaultMaxFileSizeBytes * UInt64(AppLogger.defaultMaxBackupCount + 1)
        )
        try alExpectEqual(AppLogger.formattedByteSize(AppLogger.defaultMaxTotalSizeBytes), "10.0 MB")

        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }

        let logger = AppLogger(
            logDirectory: dir,
            fileName: "clear.log",
            maxFileSizeBytes: 150,
            maxBackupCount: 2,
            debugEnabled: true,
            mirrorToOSLog: false
        )
        try alExpectEqual(logger.totalLogSizeBytes(), 0)

        for i in 1...10 {
            logger.info("clear-check-\(i)-0123456789abcdef", category: .app)
        }
        logger.flush()

        try alExpect(logger.totalLogSizeBytes() > 0, "写入后总大小应大于 0")
        try alExpect(!logger.logFileURLsOldestFirst().isEmpty, "写入后应存在日志文件")

        logger.clearLogs()
        try alExpectEqual(logger.totalLogSizeBytes(), 0, "清空后总大小应为 0")
        try alExpectEqual(logger.logFileURLsOldestFirst().count, 0, "清空后不应残留日志文件")
        try alExpect(FileManager.default.fileExists(atPath: dir.path), "清空后日志目录应保持存在")
    }

    check("Config.debugLoggingEnabled 使用独立 UserDefaults 套件验证默认值 false 与读写往返") {
        let suiteName = "com.midisplay.tests.debugLogging.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw AppLoggerTestError(description: "无法创建测试 UserDefaults 套件")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        try alExpectEqual(Config.debugLoggingEnabledKey, "MiDisplay.diagnostics.debugLoggingEnabled")
        try alExpectEqual(Config.debugLoggingEnabled(in: defaults), false, "默认应为 false")

        Config.setDebugLoggingEnabled(true, in: defaults)
        try alExpectEqual(Config.debugLoggingEnabled(in: defaults), true, "写入 true 后应读回 true")

        Config.setDebugLoggingEnabled(false, in: defaults)
        try alExpectEqual(Config.debugLoggingEnabled(in: defaults), false, "写回 false 后应读回 false")
    }

    check("AppBuildInfo.startupFingerprintHeader 与日志导出自动携带 [BUILD] 指纹头") {
        // 非 .app 单元测试环境下优雅回退 git=dev
        let defaultHeader = AppBuildInfo.startupFingerprintHeader()
        try alExpect(defaultHeader.hasPrefix("[BUILD] MiDisplay v"), "应以 [BUILD] MiDisplay v 开头: \(defaultHeader)")
        try alExpect(defaultHeader.contains("git=dev"), "测试环境下应回退 git=dev: \(defaultHeader)")
        try alExpect(defaultHeader.contains("arch=\(AppBuildInfo.architecture)"), "应包含当前架构: \(defaultHeader)")
        try alExpect(defaultHeader.contains("os=macOS "), "应包含 macOS 系统版本: \(defaultHeader)")

        let customHeader = AppBuildInfo.startupFingerprintHeader(
            versionOverride: "2.8.0",
            gitCommitOverride: "2294a7c",
            archOverride: "arm64",
            osOverride: "macOS 26.0 (Build 25A123)"
        )
        try alExpectEqual(
            customHeader,
            "[BUILD] MiDisplay v2.8.0 (git=2294a7c, arch=arm64, os=macOS 26.0 (Build 25A123))"
        )

        // exportCombinedLog(header: nil) 与自定义 header 均自动附带 [BUILD] 指纹
        let dir = try makeTempLogDir()
        defer { try? FileManager.default.removeItem(at: dir) }
        let logger = AppLogger(logDirectory: dir, fileName: "fp.log", debugEnabled: true, mirrorToOSLog: false)
        logger.info("hello-fp", category: .app)
        logger.flush()

        let exportNil = dir.appendingPathComponent("nil-header.log")
        try logger.exportCombinedLog(header: nil, to: exportNil)
        let nilText = try String(contentsOf: exportNil, encoding: .utf8)
        try alExpect(nilText.hasPrefix("[BUILD] MiDisplay v"), "无 header 导出时首行应为 [BUILD] 指纹: \(nilText)")
        try alExpect(nilText.contains("hello-fp"), "应包含日志正文")

        let exportCustom = dir.appendingPathComponent("custom-header.log")
        try logger.exportCombinedLog(header: "=== Diag ===", to: exportCustom)
        let customText = try String(contentsOf: exportCustom, encoding: .utf8)
        try alExpect(customText.hasPrefix("=== Diag ===\n[BUILD] MiDisplay v"), "自定义 header 后应紧跟 [BUILD] 指纹: \(customText)")
    }

    if failed > 0 {
        fputs("❌ AppLoggerTests: \(failed)/\(passed + failed) 项测试失败\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 AppLogger 单元测试通过")
}
