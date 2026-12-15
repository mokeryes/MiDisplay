import Darwin
import Foundation

// MARK: - 跨系统路径安全校验、文件名清洗、防覆写重命名与磁盘余量检查

enum SynergyPathSanitizer {
    private static let windowsReservedNames: Set<String> = [
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    ]

    private static let illegalCrossOSCharacters: Set<Unicode.Scalar> = [
        "<", ">", ":", "\"", "|", "?", "*", "/", "\\"
    ]

    /// 源端跳过系统噪声文件（对端为 Windows 时跳过 `.DS_Store`）。
    static func shouldSkipEntry(name: String, targetOs: String) -> Bool {
        if targetOs.lowercased() == "windows" && name == ".DS_Store" {
            return true
        }
        return false
    }

    /// 校验并拆分相对路径：
    /// - 拒绝空串、空字节、绝对路径（`/` 或 `\` 或 Windows 盘符 `C:`）、包含 `.` 或 `..` 的路径穿越段；
    /// - 对每段执行跨 OS 非法字符清洗（`< > : " | ? *` 及控制字符 `0x00..0x1F` 替换为 `_`）；
    /// - `forWindows == true` 时额外裁剪尾部空格/点并规避 Windows 保留设备名。
    static func validateAndSplitRelativePath(_ relPath: String, forWindows: Bool = false) -> [String]? {
        guard !relPath.isEmpty else { return nil }
        if relPath.unicodeScalars.contains(where: { $0.value == 0 }) {
            return nil
        }
        // 拒绝绝对路径或 Windows 盘符前缀（如 "C:/foo" 或 "\\server\share"）
        if relPath.hasPrefix("/") || relPath.hasPrefix("\\") {
            return nil
        }
        if relPath.count >= 2 {
            let first = relPath.unicodeScalars[relPath.startIndex]
            let second = relPath.unicodeScalars[relPath.unicodeScalars.index(after: relPath.startIndex)]
            let isAsciiAlpha = (first.value >= 65 && first.value <= 90) || (first.value >= 97 && first.value <= 122)
            if isAsciiAlpha && second == ":" {
                return nil
            }
        }

        let normalized = relPath.replacingOccurrences(of: "\\", with: "/")
        let rawSegments = normalized.split(separator: "/", omittingEmptySubsequences: false)
        guard !rawSegments.isEmpty else { return nil }

        var sanitized: [String] = []
        sanitized.reserveCapacity(rawSegments.count)
        for segSub in rawSegments {
            let seg = String(segSub)
            if seg.isEmpty || seg == "." || seg == ".." {
                return nil
            }
            guard let clean = sanitizeFilenameComponent(seg, forWindows: forWindows) else {
                return nil
            }
            sanitized.append(clean)
        }
        return sanitized
    }

    /// 清洗单个文件名/目录名组件，返回 `nil` 表示该组件非法（为空或退化为 `.`/`..`）。
    static func sanitizeFilenameComponent(_ raw: String, forWindows: Bool = false) -> String? {
        guard !raw.isEmpty else { return nil }
        if raw == "." || raw == ".." {
            return nil
        }

        var scalars: [Unicode.Scalar] = []
        scalars.reserveCapacity(raw.unicodeScalars.count)
        for scalar in raw.unicodeScalars {
            if scalar.value == 0 {
                return nil
            }
            if scalar.value <= 0x1F || illegalCrossOSCharacters.contains(scalar) {
                scalars.append("_")
            } else {
                scalars.append(scalar)
            }
        }

        var result = String(String.UnicodeScalarView(scalars))
        if forWindows {
            while result.hasSuffix(" ") || result.hasSuffix(".") {
                result.removeLast()
            }
            if result.isEmpty || result == "." || result == ".." {
                return nil
            }
            let baseName: String
            if let dotIdx = result.firstIndex(of: ".") {
                baseName = String(result[..<dotIdx])
            } else {
                baseName = result
            }
            if windowsReservedNames.contains(baseName.uppercased()) {
                result = "_" + result
            }
        }

        if result.isEmpty || result == "." || result == ".." {
            return nil
        }
        return result
    }

    /// 构造绝不覆盖既有用户文件/文件夹的最终目标路径（`Name.ext` -> `Name (1).ext`，`Folder` -> `Folder (1)`）。
    static func resolveCollisionFreeURL(
        in directory: URL,
        preferredName: String,
        isDirectory: Bool,
        fileManager: FileManager = .default
    ) -> URL {
        let baseCandidate = directory.appendingPathComponent(preferredName, isDirectory: isDirectory)
        if !fileManager.fileExists(atPath: baseCandidate.path) {
            return baseCandidate
        }

        let stem: String
        let ext: String
        if isDirectory {
            stem = preferredName
            ext = ""
        } else {
            let ns = preferredName as NSString
            let parsedExt = ns.pathExtension
            let parsedStem = ns.deletingPathExtension
            // 隐藏无扩展名文件（如 ".env"）不拆扩展名
            if preferredName.hasPrefix(".") && parsedStem == preferredName {
                stem = preferredName
                ext = ""
            } else if !parsedExt.isEmpty && !parsedStem.isEmpty {
                stem = parsedStem
                ext = parsedExt
            } else {
                stem = preferredName
                ext = ""
            }
        }

        for index in 1...10_000 {
            let name = ext.isEmpty ? "\(stem) (\(index))" : "\(stem) (\(index)).\(ext)"
            let candidate = directory.appendingPathComponent(name, isDirectory: isDirectory)
            if !fileManager.fileExists(atPath: candidate.path) {
                return candidate
            }
        }

        let uniqueSuffix = UUID().uuidString.prefix(8)
        let fallbackName = ext.isEmpty ? "\(stem) (\(uniqueSuffix))" : "\(stem) (\(uniqueSuffix)).\(ext)"
        return directory.appendingPathComponent(fallbackName, isDirectory: isDirectory)
    }

    /// 构造同目录暂存路径：`<.Name>.<transferId>.midisplay-part`
    static func stagingURL(in directory: URL, rootName: String, transferId: String, isDirectory: Bool) -> URL {
        let safeTransfer = transferId.replacingOccurrences(of: "/", with: "_")
        return directory.appendingPathComponent(".\(rootName).\(safeTransfer).midisplay-part", isDirectory: isDirectory)
    }

    /// 通过 `statvfs` 查询目标目录（或其最近已存在父目录）的可用磁盘字节数。
    static func availableDiskSpaceBytes(at directoryURL: URL) -> UInt64? {
        var probe = directoryURL.standardizedFileURL
        let fm = FileManager.default
        while !fm.fileExists(atPath: probe.path) {
            let parent = probe.deletingLastPathComponent()
            if parent.path == probe.path {
                break
            }
            probe = parent
        }
        var statBuf = statvfs()
        guard statvfs(probe.path, &statBuf) == 0 else {
            return nil
        }
        let blockSize = statBuf.f_frsize > 0 ? UInt64(statBuf.f_frsize) : UInt64(statBuf.f_bsize)
        return UInt64(statBuf.f_bavail) &* blockSize
    }
}
