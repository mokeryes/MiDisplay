import Foundation
import os

enum AppLogLevel: Int, Comparable, CaseIterable, Sendable {
    case debug = 0
    case info = 1
    case warning = 2
    case error = 3

    static func < (lhs: AppLogLevel, rhs: AppLogLevel) -> Bool {
        lhs.rawValue < rhs.rawValue
    }

    var tag: String {
        switch self {
        case .debug: return "DEBUG"
        case .info: return "INFO"
        case .warning: return "WARN"
        case .error: return "ERROR"
        }
    }

    var osLogType: OSLogType {
        switch self {
        case .debug: return .debug
        case .info: return .info
        case .warning: return .default
        case .error: return .error
        }
    }
}

enum AppLogCategory: String, CaseIterable, Sendable {
    case app = "App"
    case displayPower = "DisplayPower"
    case topology = "Topology"
    case ble = "BLE"
    case adb = "ADB"
    case input = "Input"
    case hotkey = "Hotkey"
    case updater = "Updater"
    case ddc = "DDC"
    case peer = "Peer"
}

/// 构建指纹信息（版本 + Git Short SHA + 架构 + OS 版本），供启动首行与诊断日志导出复用。
struct AppBuildInfo {
    static let gitCommitInfoPlistKey = "MiDisplayGitCommit"

    static var architecture: String {
        #if arch(arm64)
        return "arm64"
        #elseif arch(x86_64)
        return "x86_64"
        #else
        return "unknown"
        #endif
    }

    static func appVersion(bundle: Bundle = .main) -> String {
        if let raw = bundle.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                return trimmed
            }
        }
        return UpdateChecker.currentAppVersion
    }

    static func gitCommit(bundle: Bundle = .main) -> String {
        if let raw = bundle.object(forInfoDictionaryKey: gitCommitInfoPlistKey) as? String {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                return trimmed
            }
        }
        return "dev"
    }

    static func osDescription() -> String {
        "macOS \(ProcessInfo.processInfo.operatingSystemVersionString)"
    }

    static func startupFingerprintHeader(
        bundle: Bundle = .main,
        versionOverride: String? = nil,
        gitCommitOverride: String? = nil,
        archOverride: String? = nil,
        osOverride: String? = nil
    ) -> String {
        let version = versionOverride ?? appVersion(bundle: bundle)
        let git = gitCommitOverride ?? gitCommit(bundle: bundle)
        let arch = archOverride ?? architecture
        let os = osOverride ?? osDescription()
        return "[BUILD] MiDisplay v\(version) (git=\(git), arch=\(arch), os=\(os))"
    }
}

final class AppLogger: @unchecked Sendable {
    static let shared = AppLogger()
    static let subsystem = "com.midisplay.app"
    static let defaultMaxFileSizeBytes: UInt64 = 2 * 1024 * 1024
    static let defaultMaxBackupCount: Int = 4
    static var defaultMaxTotalSizeBytes: UInt64 {
        defaultMaxFileSizeBytes * UInt64(defaultMaxBackupCount + 1)
    }

    let logDirectoryURL: URL
    let activeLogFileURL: URL

    private let fileName: String
    private let maxFileSizeBytes: UInt64
    private let maxBackupCount: Int
    private let mirrorToOSLog: Bool

    private let stateLock = NSLock()
    private var _isDebugEnabled: Bool

    private let queue: DispatchQueue
    private let dateFormatter: DateFormatter
    private let osLoggers: [AppLogCategory: os.Logger]

    private static let tokenRegex: NSRegularExpression? = {
        let pattern = #"(?i)([a-z0-9_]*token["']?\s*[:=]\s*)(?:Optional\(\s*(?:"([^"\r\n]+)"|'([^'\r\n]+)'|([^\s,;}\]\)&"']+))\s*\)|"([^"\r\n]+)"|'([^'\r\n]+)'|([^\s,;}\]\)&"']+))"#
        return try? NSRegularExpression(pattern: pattern, options: [])
    }()

    init(
        logDirectory: URL? = nil,
        fileName: String = "midisplay.log",
        maxFileSizeBytes: UInt64 = AppLogger.defaultMaxFileSizeBytes,
        maxBackupCount: Int = AppLogger.defaultMaxBackupCount,
        debugEnabled: Bool = Config.debugLoggingEnabled,
        mirrorToOSLog: Bool = true
    ) {
        let resolvedDir: URL
        if let logDirectory {
            resolvedDir = logDirectory
        } else if let libraryURL = FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask).first {
            resolvedDir = libraryURL.appendingPathComponent("Logs/MiDisplay", isDirectory: true)
        } else {
            resolvedDir = URL(fileURLWithPath: "/tmp/MiDisplayLogs", isDirectory: true)
        }

        self.logDirectoryURL = resolvedDir
        self.fileName = fileName
        self.activeLogFileURL = resolvedDir.appendingPathComponent(fileName, isDirectory: false)
        self.maxFileSizeBytes = max(1, maxFileSizeBytes)
        self.maxBackupCount = max(0, maxBackupCount)
        self._isDebugEnabled = debugEnabled
        self.mirrorToOSLog = mirrorToOSLog
        self.queue = DispatchQueue(label: "\(Self.subsystem).logger.\(UUID().uuidString)", qos: .utility)

        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = TimeZone.current
        formatter.dateFormat = "yyyy-MM-dd HH:mm:ss.SSS"
        self.dateFormatter = formatter

        var loggers: [AppLogCategory: os.Logger] = [:]
        for category in AppLogCategory.allCases {
            loggers[category] = os.Logger(subsystem: Self.subsystem, category: category.rawValue)
        }
        self.osLoggers = loggers
    }

    var isDebugEnabled: Bool {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _isDebugEnabled
        }
        set {
            stateLock.lock()
            _isDebugEnabled = newValue
            stateLock.unlock()
        }
    }

    func flush() {
        queue.sync {}
    }

    // MARK: - 写入 API

    func log(_ level: AppLogLevel, category: AppLogCategory, _ message: @autoclosure () -> String) {
        if level == .debug && !isDebugEnabled {
            return
        }

        let timestamp = Date()
        let sanitized = Self.sanitize(message())

        if mirrorToOSLog, let osLogger = osLoggers[category] {
            osLogger.log(level: level.osLogType, "\(sanitized, privacy: .public)")
        }

        queue.async { [self] in
            let line = formatLine(timestamp: timestamp, level: level, category: category, sanitizedMessage: sanitized)
            guard let data = line.data(using: .utf8) else { return }
            appendDataLocked(data)
        }
    }

    func debug(_ message: @autoclosure () -> String, category: AppLogCategory = .app) {
        log(.debug, category: category, message())
    }

    func info(_ message: @autoclosure () -> String, category: AppLogCategory = .app) {
        log(.info, category: category, message())
    }

    func warning(_ message: @autoclosure () -> String, category: AppLogCategory = .app) {
        log(.warning, category: category, message())
    }

    func error(_ message: @autoclosure () -> String, category: AppLogCategory = .app) {
        log(.error, category: category, message())
    }

    // MARK: - 隐私脱敏与格式化

    static func sanitize(_ message: String) -> String {
        guard let regex = tokenRegex, !message.isEmpty else {
            return message
        }

        let nsMessage = message as NSString
        let fullRange = NSRange(location: 0, length: nsMessage.length)
        let matches = regex.matches(in: message, options: [], range: fullRange)
        guard !matches.isEmpty else {
            return message
        }

        let mutable = NSMutableString(string: message)
        for match in matches.reversed() {
            let prefixRange = match.range(at: 1)
            guard prefixRange.location != NSNotFound else { continue }
            let prefix = nsMessage.substring(with: prefixRange)

            let optionalDoubleQuotedRange = match.range(at: 2)
            let optionalSingleQuotedRange = match.range(at: 3)
            let optionalBareRange = match.range(at: 4)
            let doubleQuotedRange = match.range(at: 5)
            let singleQuotedRange = match.range(at: 6)
            let bareRange = match.range(at: 7)

            let replacement: String
            if optionalDoubleQuotedRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: optionalDoubleQuotedRange)
                replacement = "\(prefix)Optional(\"\(maskSecret(rawValue))\")"
            } else if optionalSingleQuotedRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: optionalSingleQuotedRange)
                replacement = "\(prefix)Optional('\(maskSecret(rawValue))')"
            } else if optionalBareRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: optionalBareRange)
                replacement = "\(prefix)Optional(\(maskSecret(rawValue)))"
            } else if doubleQuotedRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: doubleQuotedRange)
                replacement = "\(prefix)\"\(maskSecret(rawValue))\""
            } else if singleQuotedRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: singleQuotedRange)
                replacement = "\(prefix)'\(maskSecret(rawValue))'"
            } else if bareRange.location != NSNotFound {
                let rawValue = nsMessage.substring(with: bareRange)
                replacement = "\(prefix)\(maskSecret(rawValue))"
            } else {
                continue
            }

            mutable.replaceCharacters(in: match.range, with: replacement)
        }

        return mutable as String
    }

    private static func maskSecret(_ value: String) -> String {
        if value.count > 2 {
            return "\(value.prefix(2))****"
        }
        return "****"
    }

    private func formatLine(
        timestamp: Date,
        level: AppLogLevel,
        category: AppLogCategory,
        sanitizedMessage: String
    ) -> String {
        let flattened = sanitizedMessage
            .replacingOccurrences(of: "\r\n", with: " ⏎ ")
            .replacingOccurrences(of: "\r", with: " ⏎ ")
            .replacingOccurrences(of: "\n", with: " ⏎ ")
        let ts = dateFormatter.string(from: timestamp)
        return "\(ts) [\(level.tag)] [\(category.rawValue)] \(flattened)\n"
    }

    // MARK: - 查询、导出与清理 API

    func logFileURLsOldestFirst() -> [URL] {
        queue.sync {
            logFileURLsOldestFirstLocked()
        }
    }

    func totalLogSizeBytes() -> UInt64 {
        queue.sync {
            totalLogSizeBytesLocked()
        }
    }

    static func formattedByteSize(_ bytes: UInt64) -> String {
        if bytes == 0 {
            return "0 KB"
        }
        let oneMB: UInt64 = 1024 * 1024
        if bytes < oneMB {
            let kb = max(1, Int((Double(bytes) / 1024.0).rounded()))
            return "\(kb) KB"
        }
        let mb = Double(bytes) / Double(oneMB)
        return String(format: "%.1f MB", locale: Locale(identifier: "en_US_POSIX"), mb)
    }

    func exportCombinedLog(header: String? = nil, to destinationURL: URL) throws {
        flush()
        try queue.sync {
            let fm = FileManager.default
            let parentDir = destinationURL.deletingLastPathComponent()
            if !fm.fileExists(atPath: parentDir.path) {
                try fm.createDirectory(at: parentDir, withIntermediateDirectories: true)
            }

            var combined = Data()
            let resolvedHeader: String?
            if let header {
                if header.isEmpty {
                    resolvedHeader = nil
                } else if header.contains("[BUILD]") {
                    resolvedHeader = header
                } else {
                    let trimmed = header.hasSuffix("\n") ? String(header.dropLast()) : header
                    resolvedHeader = "\(trimmed)\n\(AppBuildInfo.startupFingerprintHeader())"
                }
            } else {
                resolvedHeader = AppBuildInfo.startupFingerprintHeader()
            }
            if let resolvedHeader, !resolvedHeader.isEmpty {
                var normalizedHeader = resolvedHeader
                if !normalizedHeader.hasSuffix("\n") {
                    normalizedHeader.append("\n")
                }
                if let headerData = normalizedHeader.data(using: .utf8) {
                    combined.append(headerData)
                }
            }

            for fileURL in logFileURLsOldestFirstLocked() {
                if let chunk = try? Data(contentsOf: fileURL) {
                    combined.append(chunk)
                }
            }

            try combined.write(to: destinationURL, options: .atomic)
        }
    }

    func readRecentLines(maxLines: Int = 200) -> [String] {
        guard maxLines > 0 else { return [] }
        return queue.sync {
            let urls = logFileURLsOldestFirstLocked()
            var collected: [String] = []
            for fileURL in urls.reversed() {
                guard let content = try? String(contentsOf: fileURL, encoding: .utf8) else { continue }
                var fileLines = content.components(separatedBy: "\n")
                if fileLines.last == "" {
                    fileLines.removeLast()
                }
                if fileLines.isEmpty { continue }
                collected.insert(contentsOf: fileLines, at: 0)
                if collected.count >= maxLines {
                    return Array(collected.suffix(maxLines))
                }
            }
            return collected
        }
    }

    func clearLogs() {
        queue.sync {
            let fm = FileManager.default
            if fm.fileExists(atPath: activeLogFileURL.path) {
                try? fm.removeItem(at: activeLogFileURL)
            }
            if maxBackupCount > 0 {
                for index in 1...maxBackupCount {
                    let backup = backupFileURL(index: index)
                    if fm.fileExists(atPath: backup.path) {
                        try? fm.removeItem(at: backup)
                    }
                }
            }
            if !fm.fileExists(atPath: logDirectoryURL.path) {
                try? fm.createDirectory(at: logDirectoryURL, withIntermediateDirectories: true)
            }
        }
    }

    // MARK: - 内部文件操作（仅在 queue 内调用）

    private func backupFileURL(index: Int) -> URL {
        logDirectoryURL.appendingPathComponent("\(fileName).\(index)", isDirectory: false)
    }

    private func logFileURLsOldestFirstLocked() -> [URL] {
        let fm = FileManager.default
        var urls: [URL] = []
        if maxBackupCount > 0 {
            for index in stride(from: maxBackupCount, through: 1, by: -1) {
                let candidate = backupFileURL(index: index)
                if fm.fileExists(atPath: candidate.path) {
                    urls.append(candidate)
                }
            }
        }
        if fm.fileExists(atPath: activeLogFileURL.path) {
            urls.append(activeLogFileURL)
        }
        return urls
    }

    private func fileSizeBytesLocked(at url: URL) -> UInt64 {
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: url.path),
              let size = attrs[.size] as? NSNumber else {
            return 0
        }
        return size.uint64Value
    }

    private func totalLogSizeBytesLocked() -> UInt64 {
        logFileURLsOldestFirstLocked().reduce(0) { partial, url in
            partial + fileSizeBytesLocked(at: url)
        }
    }

    private func appendDataLocked(_ data: Data) {
        let fm = FileManager.default
        if !fm.fileExists(atPath: logDirectoryURL.path) {
            try? fm.createDirectory(at: logDirectoryURL, withIntermediateDirectories: true)
        }

        let currentSize = fileSizeBytesLocked(at: activeLogFileURL)
        if currentSize > 0 && currentSize + UInt64(data.count) > maxFileSizeBytes {
            rotateFilesLocked()
        }

        if !fm.fileExists(atPath: activeLogFileURL.path) {
            fm.createFile(atPath: activeLogFileURL.path, contents: nil)
        }

        do {
            let handle = try FileHandle(forWritingTo: activeLogFileURL)
            defer { try? handle.close() }
            try handle.seekToEnd()
            try handle.write(contentsOf: data)
        } catch {
            // 磁盘异常时静默降级，不阻塞主业务流程
        }
    }

    private func rotateFilesLocked() {
        let fm = FileManager.default

        if maxBackupCount == 0 {
            if fm.fileExists(atPath: activeLogFileURL.path) {
                try? fm.removeItem(at: activeLogFileURL)
            }
            return
        }

        let oldestBackup = backupFileURL(index: maxBackupCount)
        if fm.fileExists(atPath: oldestBackup.path) {
            try? fm.removeItem(at: oldestBackup)
        }

        if maxBackupCount >= 2 {
            for index in stride(from: maxBackupCount - 1, through: 1, by: -1) {
                let src = backupFileURL(index: index)
                let dst = backupFileURL(index: index + 1)
                if fm.fileExists(atPath: src.path) {
                    if fm.fileExists(atPath: dst.path) {
                        try? fm.removeItem(at: dst)
                    }
                    try? fm.moveItem(at: src, to: dst)
                }
            }
        }

        let firstBackup = backupFileURL(index: 1)
        if fm.fileExists(atPath: activeLogFileURL.path) {
            if fm.fileExists(atPath: firstBackup.path) {
                try? fm.removeItem(at: firstBackup)
            }
            try? fm.moveItem(at: activeLogFileURL, to: firstBackup)
        }
    }
}
