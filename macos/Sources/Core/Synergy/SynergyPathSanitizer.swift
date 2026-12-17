import Darwin
import Foundation

// MARK: - 跨系统路径安全校验、文件名清洗、防覆写重命名与磁盘余量检查

enum SynergyPathSanitizer {
    private static let windowsReservedNames: Set<String> = [
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    ]

    private static let illegalWindowsCharacters: Set<Unicode.Scalar> = [
        "<", ">", ":", "\"", "|", "?", "*", "/", "\\"
    ]

    private static let illegalPosixCharacters: Set<Unicode.Scalar> = [
        "/", "\\"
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
    /// - `forWindows == false`（Mac → Mac / POSIX）时无损保留 APFS 合法字符（如 `: * ? " < > |`），仅替换控制字符 `0x01..0x1F` 与路径分隔符；
    /// - `forWindows == true` 时额外替换 `< > : " | ? *`、裁剪尾部空格/点并规避 Windows 保留设备名。
    static func validateAndSplitRelativePath(_ relPath: String, forWindows: Bool = false) -> [String]? {
        guard let rawSegments = validateAndSplitRawSegments(relPath, rejectDriveRelative: forWindows) else {
            return nil
        }
        var sanitized: [String] = []
        sanitized.reserveCapacity(rawSegments.count)
        for seg in rawSegments {
            guard let clean = sanitizeFilenameComponent(seg, forWindows: forWindows) else {
                return nil
            }
            sanitized.append(clean)
        }
        return sanitized
    }

    /// 校验并拆分原始未清洗路径段（与 `validateAndSplitRelativePath` 严格 1:1 对齐，供接收端精确跟踪原始目录前缀映射）。
    static func validateAndSplitRawSegments(_ relPath: String, rejectDriveRelative: Bool = false) -> [String]? {
        guard !relPath.isEmpty else { return nil }
        if relPath.unicodeScalars.contains(where: { $0.value == 0 }) {
            return nil
        }
        // 拒绝绝对路径或 Windows 盘符前缀（如 "C:/foo"、"C:\\foo"、"C:"；Windows 目标亦拒绝 "C:foo"）
        if relPath.hasPrefix("/") || relPath.hasPrefix("\\") {
            return nil
        }
        let scalars = relPath.unicodeScalars
        if scalars.count >= 2 {
            let firstIdx = scalars.startIndex
            let secondIdx = scalars.index(after: firstIdx)
            let first = scalars[firstIdx]
            let second = scalars[secondIdx]
            let isAsciiAlpha = (first.value >= 65 && first.value <= 90) || (first.value >= 97 && first.value <= 122)
            if isAsciiAlpha && second == ":" {
                if rejectDriveRelative || scalars.count == 2 {
                    return nil
                }
                let third = scalars[scalars.index(after: secondIdx)]
                if third == "/" || third == "\\" {
                    return nil
                }
            }
        }

        let normalized = relPath.replacingOccurrences(of: "\\", with: "/")
        let rawSegments = normalized.split(separator: "/", omittingEmptySubsequences: false)
        guard !rawSegments.isEmpty else { return nil }

        var result: [String] = []
        result.reserveCapacity(rawSegments.count)
        for segSub in rawSegments {
            let seg = String(segSub)
            if seg.isEmpty || seg == "." || seg == ".." {
                return nil
            }
            result.append(seg)
        }
        return result
    }

    /// 清洗单个文件名/目录名组件，返回 `nil` 表示该组件非法（为空、含空字节或退化为 `.`/`..`）。
    /// - `forWindows == false`：`Mac → Mac` / POSIX 无损保留 APFS 合法字符（`: * ? " < > |`），仅替换控制字符 `0x01..0x1F` 与 `/`、`\`。
    /// - `forWindows == true`：执行完整 Windows 非法字符、尾随空格/点号与保留设备名清洗。
    static func sanitizeFilenameComponent(_ raw: String, forWindows: Bool = false) -> String? {
        guard !raw.isEmpty else { return nil }
        if raw == "." || raw == ".." {
            return nil
        }

        let illegalSet = forWindows ? illegalWindowsCharacters : illegalPosixCharacters
        var scalars: [Unicode.Scalar] = []
        scalars.reserveCapacity(raw.unicodeScalars.count)
        for scalar in raw.unicodeScalars {
            if scalar.value == 0 {
                return nil
            }
            if scalar.value <= 0x1F || illegalSet.contains(scalar) {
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

    /// 拆分文件名主体与扩展名（目录与 `.env` 类无扩展名隐藏文件整体视为 stem）。
    static func splitStemAndExtension(_ name: String, isDirectory: Bool) -> (stem: String, ext: String) {
        if isDirectory {
            return (name, "")
        }
        let ns = name as NSString
        let parsedExt = ns.pathExtension
        let parsedStem = ns.deletingPathExtension
        if name.hasPrefix(".") && parsedStem == name {
            return (name, "")
        } else if !parsedExt.isEmpty && !parsedStem.isEmpty {
            return (parsedStem, parsedExt)
        } else {
            return (name, "")
        }
    }

    /// 大小写折叠键（兼容 APFS/NTFS 大小写不敏感卷去重）。
    static func caseFoldKey(_ name: String) -> String {
        name.lowercased()
    }

    /// 在已占用的大小写折叠集合（及可选磁盘检查）中分配无冲突名称（`Name.ext` -> `Name (1).ext`，`Folder` -> `Folder (1)`）。
    static func allocateUniqueName(
        preferredName: String,
        isDirectory: Bool,
        usedFoldedNames: inout Set<String>,
        existsOnDisk: ((String) -> Bool)? = nil
    ) -> (name: String, renamed: Bool) {
        let baseFold = caseFoldKey(preferredName)
        if !usedFoldedNames.contains(baseFold) && !(existsOnDisk?(preferredName) ?? false) {
            usedFoldedNames.insert(baseFold)
            return (preferredName, false)
        }

        let (stem, ext) = splitStemAndExtension(preferredName, isDirectory: isDirectory)
        for index in 1...100_000 {
            let candidate = ext.isEmpty ? "\(stem) (\(index))" : "\(stem) (\(index)).\(ext)"
            let fold = caseFoldKey(candidate)
            if !usedFoldedNames.contains(fold) && !(existsOnDisk?(candidate) ?? false) {
                usedFoldedNames.insert(fold)
                return (candidate, true)
            }
        }

        let uniqueSuffix = UUID().uuidString.prefix(8)
        let fallback = ext.isEmpty ? "\(stem) (\(uniqueSuffix))" : "\(stem) (\(uniqueSuffix)).\(ext)"
        usedFoldedNames.insert(caseFoldKey(fallback))
        return (fallback, true)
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

        let (stem, ext) = splitStemAndExtension(preferredName, isDirectory: isDirectory)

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
