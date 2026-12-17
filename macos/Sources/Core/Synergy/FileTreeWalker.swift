import Darwin
import Foundation
import Security

// MARK: - 顶层索引构建（<0.2ms 无递归）与安全递归目录遍历器（符号链接环路/越界防护）

struct AuthorizedFileRoot: Equatable, Sendable {
    let indexName: String
    let localURL: URL
    let isDirectory: Bool
    let knownSizeBytes: UInt64
}

struct TopLevelIndexBuildResult: Equatable, Sendable {
    let payload: RemoteFileIndexPayload
    let roots: [AuthorizedFileRoot]
}

struct WalkedFileEntry: Equatable, Sendable {
    let relPath: String
    let localURL: URL
    let isDirectory: Bool
    let sizeBytes: UInt64
    let posixMode: UInt32
    let mtimeMs: Int64
}

private struct PosixDirIdentity: Hashable {
    let dev: UInt64
    let ino: UInt64
}

enum FileTreeWalker {
    /// 生成 64 位小写十六进制随机能力令牌（32 字节密码学安全随机数）。
    static func generateCapabilityToken() -> String {
        var bytes = [UInt8](repeating: 0, count: 32)
        let rc = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        if rc != errSecSuccess {
            for i in 0..<bytes.count {
                bytes[i] = UInt8.random(in: 0...255)
            }
        }
        return Data(bytes).peerHexLowercased
    }

    /// `< 0.2ms` 顶层索引构建：仅 `stat` 顶层条目，绝不读文件内容、绝不递归遍历子目录。
    static func buildTopLevelIndex(
        urls: [URL],
        clock: UInt64,
        originHostId: String,
        explicitToken: String? = nil
    ) -> TopLevelIndexBuildResult? {
        var roots: [AuthorizedFileRoot] = []
        var items: [RemoteFileIndexItem] = []
        var usedNames = Set<String>()
        var hasDirectories = false
        var knownBytes: UInt64 = 0

        for rawURL in urls {
            guard rawURL.isFileURL else { continue }
            let path = rawURL.path
            var st = stat()
            guard stat(path, &st) == 0 else { continue }

            let modeType = st.st_mode & S_IFMT
            let isDir = (modeType == S_IFDIR)
            let isReg = (modeType == S_IFREG)
            guard isDir || isReg else { continue }

            let rawBaseName = rawURL.lastPathComponent
            let cleanBase = SynergyPathSanitizer.sanitizeFilenameComponent(rawBaseName, forWindows: false) ?? "Item"
            let (uniqueName, _) = SynergyPathSanitizer.allocateUniqueName(
                preferredName: cleanBase,
                isDirectory: isDir,
                usedFoldedNames: &usedNames
            )

            let sizeBytes: UInt64 = isDir ? 0 : UInt64(max(0, st.st_size))
            if isDir {
                hasDirectories = true
            } else {
                knownBytes &+= sizeBytes
            }

            roots.append(AuthorizedFileRoot(
                indexName: uniqueName,
                localURL: rawURL.standardizedFileURL,
                isDirectory: isDir,
                knownSizeBytes: sizeBytes
            ))
            items.append(RemoteFileIndexItem(
                name: uniqueName,
                isDir: isDir,
                sizeBytes: sizeBytes
            ))
        }

        guard !items.isEmpty else { return nil }
        let token = explicitToken ?? generateCapabilityToken()
        let payload = RemoteFileIndexPayload(
            clock: clock,
            originHostId: originHostId,
            cleared: false,
            token: token,
            itemCount: items.count,
            hasDirectories: hasDirectories,
            knownBytes: knownBytes,
            items: items
        )
        return TopLevelIndexBuildResult(payload: payload, roots: roots)
    }

    /// 快速统计多文件/目录树的总文件数与总字节数（与 `walkEntries` 采用完全一致的过滤与符号链接规则）。
    static func computeTotals(
        roots: [AuthorizedFileRoot],
        targetOs: String,
        isCancelled: () -> Bool = { false }
    ) -> (totalFiles: Int, totalBytes: UInt64) {
        var totalFiles = 0
        var totalBytes: UInt64 = 0
        walkEntries(roots: roots, targetOs: targetOs, isCancelled: isCancelled) { entry in
            if !entry.isDirectory {
                totalFiles += 1
                totalBytes &+= entry.sizeBytes
            }
            return true
        }
        return (totalFiles, totalBytes)
    }

    /// 递归遍历全部授权根条目：
    /// - 保留空目录（先发射父目录，再有序发射子项）；
    /// - 对端为 Windows 时自动跳过 `.DS_Store`；
    /// - 通过 `(st_dev, st_ino)` 拦截符号链接目录环路；
    /// - 通过规范路径前缀校验拦截逃逸至授权根目录之外的符号链接。
    static func walkEntries(
        roots: [AuthorizedFileRoot],
        targetOs: String,
        isCancelled: () -> Bool = { false },
        onEntry: (WalkedFileEntry) -> Bool
    ) {
        let fm = FileManager.default
        let forWindows = (targetOs.lowercased() != "macos")
        var usedRootNames = Set<String>()
        for root in roots {
            if isCancelled() { return }
            var st = stat()
            guard stat(root.localURL.path, &st) == 0 else { continue }
            let modeType = st.st_mode & S_IFMT

            if modeType == S_IFREG {
                let sanitizedRoot = SynergyPathSanitizer.sanitizeFilenameComponent(root.indexName, forWindows: forWindows) ?? "Item"
                let (uniqueRootName, _) = SynergyPathSanitizer.allocateUniqueName(
                    preferredName: sanitizedRoot,
                    isDirectory: false,
                    usedFoldedNames: &usedRootNames
                )
                let entry = WalkedFileEntry(
                    relPath: uniqueRootName,
                    localURL: root.localURL,
                    isDirectory: false,
                    sizeBytes: UInt64(max(0, st.st_size)),
                    posixMode: UInt32(st.st_mode & 0o7777),
                    mtimeMs: mtimeMilliseconds(from: st)
                )
                if !onEntry(entry) { return }
            } else if modeType == S_IFDIR {
                guard let canonicalRootPath = canonicalRealPath(root.localURL.path) else { continue }
                let sanitizedRoot = SynergyPathSanitizer.sanitizeFilenameComponent(root.indexName, forWindows: forWindows) ?? "Folder"
                let (uniqueRootName, _) = SynergyPathSanitizer.allocateUniqueName(
                    preferredName: sanitizedRoot,
                    isDirectory: true,
                    usedFoldedNames: &usedRootNames
                )
                var visitedDirs = Set<PosixDirIdentity>()
                visitedDirs.insert(PosixDirIdentity(dev: UInt64(st.st_dev), ino: UInt64(st.st_ino)))

                let rootDirEntry = WalkedFileEntry(
                    relPath: uniqueRootName,
                    localURL: root.localURL,
                    isDirectory: true,
                    sizeBytes: 0,
                    posixMode: UInt32(st.st_mode & 0o7777),
                    mtimeMs: mtimeMilliseconds(from: st)
                )
                if !onEntry(rootDirEntry) { return }

                let keepGoing = walkDirectory(
                    dirURL: root.localURL,
                    relPrefix: uniqueRootName,
                    canonicalRootPath: canonicalRootPath,
                    targetOs: targetOs,
                    visitedDirs: &visitedDirs,
                    fileManager: fm,
                    isCancelled: isCancelled,
                    onEntry: onEntry
                )
                if !keepGoing { return }
            }
        }
    }

    private static func walkDirectory(
        dirURL: URL,
        relPrefix: String,
        canonicalRootPath: String,
        targetOs: String,
        visitedDirs: inout Set<PosixDirIdentity>,
        fileManager: FileManager,
        isCancelled: () -> Bool,
        onEntry: (WalkedFileEntry) -> Bool
    ) -> Bool {
        if isCancelled() { return false }
        guard let childNames = try? fileManager.contentsOfDirectory(atPath: dirURL.path) else {
            return true
        }
        let sortedNames = childNames.sorted()
        let rootBoundaryPrefix = canonicalRootPath.hasSuffix("/") ? canonicalRootPath : (canonicalRootPath + "/")
        let forWindows = (targetOs.lowercased() != "macos")
        var usedChildNames = Set<String>()

        for childName in sortedNames {
            if isCancelled() { return false }
            if SynergyPathSanitizer.shouldSkipEntry(name: childName, targetOs: targetOs) {
                continue
            }
            guard let safeChildName = SynergyPathSanitizer.sanitizeFilenameComponent(childName, forWindows: forWindows) else {
                continue
            }

            let childURL = dirURL.appendingPathComponent(childName)
            var lst = stat()
            guard Darwin.lstat(childURL.path, &lst) == 0 else { continue }
            let lModeType = lst.st_mode & S_IFMT

            if lModeType == S_IFLNK {
                // 符号链接安全防护：禁止越界到授权根目录之外，禁止目录环路
                guard let resolvedPath = canonicalRealPath(childURL.path) else { continue }
                let insideRoot = (resolvedPath == canonicalRootPath) || resolvedPath.hasPrefix(rootBoundaryPrefix)
                guard insideRoot else {
                    continue
                }
                var targetStat = stat()
                guard stat(resolvedPath, &targetStat) == 0 else { continue }
                let tMode = targetStat.st_mode & S_IFMT
                if tMode == S_IFDIR {
                    let identity = PosixDirIdentity(dev: UInt64(targetStat.st_dev), ino: UInt64(targetStat.st_ino))
                    guard visitedDirs.insert(identity).inserted else {
                        // 检测到符号链接目录环路，跳过
                        continue
                    }
                    let (uniqueChildName, _) = SynergyPathSanitizer.allocateUniqueName(
                        preferredName: safeChildName,
                        isDirectory: true,
                        usedFoldedNames: &usedChildNames
                    )
                    let childRelPath = "\(relPrefix)/\(uniqueChildName)"
                    let dirEntry = WalkedFileEntry(
                        relPath: childRelPath,
                        localURL: URL(fileURLWithPath: resolvedPath, isDirectory: true),
                        isDirectory: true,
                        sizeBytes: 0,
                        posixMode: UInt32(targetStat.st_mode & 0o7777),
                        mtimeMs: mtimeMilliseconds(from: targetStat)
                    )
                    if !onEntry(dirEntry) { return false }
                    if !walkDirectory(
                        dirURL: URL(fileURLWithPath: resolvedPath, isDirectory: true),
                        relPrefix: childRelPath,
                        canonicalRootPath: canonicalRootPath,
                        targetOs: targetOs,
                        visitedDirs: &visitedDirs,
                        fileManager: fileManager,
                        isCancelled: isCancelled,
                        onEntry: onEntry
                    ) {
                        return false
                    }
                } else if tMode == S_IFREG {
                    let (uniqueChildName, _) = SynergyPathSanitizer.allocateUniqueName(
                        preferredName: safeChildName,
                        isDirectory: false,
                        usedFoldedNames: &usedChildNames
                    )
                    let childRelPath = "\(relPrefix)/\(uniqueChildName)"
                    let fileEntry = WalkedFileEntry(
                        relPath: childRelPath,
                        localURL: URL(fileURLWithPath: resolvedPath, isDirectory: false),
                        isDirectory: false,
                        sizeBytes: UInt64(max(0, targetStat.st_size)),
                        posixMode: UInt32(targetStat.st_mode & 0o7777),
                        mtimeMs: mtimeMilliseconds(from: targetStat)
                    )
                    if !onEntry(fileEntry) { return false }
                }
            } else if lModeType == S_IFDIR {
                let identity = PosixDirIdentity(dev: UInt64(lst.st_dev), ino: UInt64(lst.st_ino))
                guard visitedDirs.insert(identity).inserted else {
                    continue
                }
                let (uniqueChildName, _) = SynergyPathSanitizer.allocateUniqueName(
                    preferredName: safeChildName,
                    isDirectory: true,
                    usedFoldedNames: &usedChildNames
                )
                let childRelPath = "\(relPrefix)/\(uniqueChildName)"
                let dirEntry = WalkedFileEntry(
                    relPath: childRelPath,
                    localURL: childURL,
                    isDirectory: true,
                    sizeBytes: 0,
                    posixMode: UInt32(lst.st_mode & 0o7777),
                    mtimeMs: mtimeMilliseconds(from: lst)
                )
                if !onEntry(dirEntry) { return false }
                if !walkDirectory(
                    dirURL: childURL,
                    relPrefix: childRelPath,
                    canonicalRootPath: canonicalRootPath,
                    targetOs: targetOs,
                    visitedDirs: &visitedDirs,
                    fileManager: fileManager,
                    isCancelled: isCancelled,
                    onEntry: onEntry
                ) {
                    return false
                }
            } else if lModeType == S_IFREG {
                let (uniqueChildName, _) = SynergyPathSanitizer.allocateUniqueName(
                    preferredName: safeChildName,
                    isDirectory: false,
                    usedFoldedNames: &usedChildNames
                )
                let childRelPath = "\(relPrefix)/\(uniqueChildName)"
                let fileEntry = WalkedFileEntry(
                    relPath: childRelPath,
                    localURL: childURL,
                    isDirectory: false,
                    sizeBytes: UInt64(max(0, lst.st_size)),
                    posixMode: UInt32(lst.st_mode & 0o7777),
                    mtimeMs: mtimeMilliseconds(from: lst)
                )
                if !onEntry(fileEntry) { return false }
            }
        }
        return true
    }

    private static func canonicalRealPath(_ path: String) -> String? {
        guard let cPath = Darwin.realpath(path, nil) else { return nil }
        defer { Darwin.free(cPath) }
        return String(cString: cPath)
    }

    private static func mtimeMilliseconds(from st: stat) -> Int64 {
        let sec = Int64(st.st_mtimespec.tv_sec)
        let nsec = Int64(st.st_mtimespec.tv_nsec)
        return sec * 1000 + (nsec / 1_000_000)
    }
}
