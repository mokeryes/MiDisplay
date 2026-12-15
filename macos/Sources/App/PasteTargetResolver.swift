import AppKit
import ApplicationServices
import Foundation

// MARK: - 智能粘贴目标解析器（多层 AXUIElement 零弹窗优先 + Finder AppleEvent 权威兜底，适配 macOS 13..27 默认隐藏代理图标与空文件夹）

enum PasteTargetKind: Equatable, Sendable {
    case finderWindow
    case desktop
    case otherApp
}

struct PasteTargetResolution: Equatable, Sendable {
    let directoryURL: URL
    let kind: PasteTargetKind
    let frontmostBundleId: String?
}

enum PasteTargetResolver {
    private static let finderBundleId = "com.apple.finder"
    private static let appleScriptQueue = DispatchQueue(
        label: "com.midisplay.paste.applescript",
        qos: .userInitiated
    )
    private static let finderTargetAppleScriptSource = """
    tell application "Finder"
        if (count of Finder windows) > 0 then
            try
                return POSIX path of (target of front Finder window as alias)
            end try
        end if
        try
            return POSIX path of (insertion location as alias)
        end try
    end tell
    return ""
    """

    /// 仅在 `appleScriptQueue` 串行线程上创建与执行的预编译脚本容器，杜绝跨线程访问 `NSAppleScript` 及阻塞 `@MainActor`
    private final class AppleScriptRunner: @unchecked Sendable {
        static let shared = AppleScriptRunner()
        private var compiledScript: NSAppleScript?

        func queryFinderFolderPathOnSerialQueue() -> String? {
            if compiledScript == nil {
                let script = NSAppleScript(source: PasteTargetResolver.finderTargetAppleScriptSource)
                _ = script?.compileAndReturnError(nil)
                compiledScript = script
            }
            guard let script = compiledScript else { return nil }
            var errInfo: NSDictionary?
            let output = script.executeAndReturnError(&errInfo)
            guard errInfo == nil, let rawPath = output.stringValue, !rawPath.isEmpty else {
                return nil
            }
            return rawPath
        }
    }

    private final class OnceCompletionFlag: @unchecked Sendable {
        private let lock = NSLock()
        private var completed = false

        func tryClaim() -> Bool {
            lock.lock()
            defer { lock.unlock() }
            guard !completed else { return false }
            completed = true
            return true
        }
    }

    /// 异步解析最终接收目录（绝不阻塞 `@MainActor` 与 `CGEventTap`）：
    /// - 前台非访达：同步 `<0.1ms` 返回用户配置的默认接收目录；
    /// - 前台为访达：先在 `<1ms` 内走多层 AXUIElement 零弹窗解析；仅当遇到默认隐藏代理图标 + 隐藏路径栏的纯空文件夹时，
    ///   异步派发至后台串行队列执行 Finder AppleScript（带 `500ms` 超时保护，超时回退 `~/Desktop`）。
    @MainActor
    static func resolveAsync(
        defaultDirectory: URL,
        appleScriptTimeoutSeconds: TimeInterval = 0.5,
        completion: @escaping @MainActor (PasteTargetResolution) -> Void
    ) {
        let frontApp = NSWorkspace.shared.frontmostApplication
        let bundleId = frontApp?.bundleIdentifier

        guard bundleId == finderBundleId, let pid = frontApp?.processIdentifier else {
            let targetDir = defaultDirectory.standardizedFileURL
            try? FileManager.default.createDirectory(at: targetDir, withIntermediateDirectories: true)
            completion(PasteTargetResolution(
                directoryURL: targetDir,
                kind: .otherApp,
                frontmostBundleId: bundleId
            ))
            return
        }

        let desktopURL = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Desktop", isDirectory: true)
            .standardizedFileURL

        switch resolveActiveFinderTargetAXOnly(pid: pid) {
        case .finderFolder(let folderURL):
            let kind: PasteTargetKind = (folderURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
            completion(PasteTargetResolution(
                directoryURL: folderURL,
                kind: kind,
                frontmostBundleId: bundleId
            ))
            return

        case .desktopFocused:
            completion(PasteTargetResolution(
                directoryURL: desktopURL,
                kind: .desktop,
                frontmostBundleId: bundleId
            ))
            return

        case .needsAppleScriptFallback:
            break
        }

        let once = OnceCompletionFlag()
        let deliver: @Sendable (URL) -> Void = { resolvedURL in
            guard once.tryClaim() else { return }
            Task { @MainActor in
                let kind: PasteTargetKind = (resolvedURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                completion(PasteTargetResolution(
                    directoryURL: resolvedURL,
                    kind: kind,
                    frontmostBundleId: bundleId
                ))
            }
        }

        let timeoutSeconds = max(0.05, appleScriptTimeoutSeconds)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + timeoutSeconds) {
            deliver(desktopURL)
        }

        appleScriptQueue.async {
            if let rawPath = AppleScriptRunner.shared.queryFinderFolderPathOnSerialQueue(),
               let folderURL = validatedExistingDirectory(path: rawPath) {
                deliver(folderURL)
            } else {
                deliver(desktopURL)
            }
        }
    }

    /// 实时同步解析接口（仅保留给非热键场景兼容；内部仅走 `<1ms` AX 快速路径，不阻塞主线程执行 AppleEvent）。
    @MainActor
    static func resolve(defaultDirectory: URL) -> PasteTargetResolution {
        let frontApp = NSWorkspace.shared.frontmostApplication
        let bundleId = frontApp?.bundleIdentifier

        if bundleId == finderBundleId, let pid = frontApp?.processIdentifier {
            let desktopURL = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Desktop", isDirectory: true)
                .standardizedFileURL

            switch resolveActiveFinderTargetAXOnly(pid: pid) {
            case .finderFolder(let folderURL):
                let kind: PasteTargetKind = (folderURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                return PasteTargetResolution(
                    directoryURL: folderURL,
                    kind: kind,
                    frontmostBundleId: bundleId
                )
            case .desktopFocused, .needsAppleScriptFallback:
                return PasteTargetResolution(
                    directoryURL: desktopURL,
                    kind: .desktop,
                    frontmostBundleId: bundleId
                )
            }
        }

        let targetDir = defaultDirectory.standardizedFileURL
        try? FileManager.default.createDirectory(at: targetDir, withIntermediateDirectories: true)
        return PasteTargetResolution(
            directoryURL: targetDir,
            kind: .otherApp,
            frontmostBundleId: bundleId
        )
    }

    private enum FinderAXOutcome {
        case finderFolder(URL)
        case desktopFocused
        case needsAppleScriptFallback
    }

    @MainActor
    private static func resolveActiveFinderTargetAXOnly(pid: pid_t) -> FinderAXOutcome {
        if AXIsProcessTrusted() {
            let appElement = AXUIElementCreateApplication(pid)

            // 1. 若当前聚焦窗口明确是桌面（即使后台还开着访达窗口），直接落桌面
            var focusedRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElement, kAXFocusedWindowAttribute as CFString, &focusedRef) == .success,
               let focusedObj = focusedRef,
               CFGetTypeID(focusedObj) == AXUIElementGetTypeID() {
                let focusedWin = focusedObj as! AXUIElement
                if stringAttribute(kAXSubroleAttribute as CFString, of: focusedWin) == "AXDesktopWindow" {
                    return .desktopFocused
                }
            }

            // 2. 收集候选标准访达窗口（跳过 macOS 27 Liquid Glass 非激活附属层与桌面层）
            let windows = candidateFinderWindows(appElement: appElement)
            for win in windows {
                if let dir = extractFolderURLFromFinderWindowAX(win) {
                    return .finderFolder(dir)
                }
            }
        }

        // 3. 针对默认隐藏标题栏代理图标 + 隐藏路径栏的纯空文件夹，交由后台串行队列执行 AppleScript 兜底
        return .needsAppleScriptFallback
    }

    private static func candidateFinderWindows(appElement: AXUIElement) -> [AXUIElement] {
        var result: [AXUIElement] = []
        let singleAttrs: [CFString] = [
            kAXFocusedWindowAttribute as CFString,
            kAXMainWindowAttribute as CFString,
        ]
        for attr in singleAttrs {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElement, attr, &ref) == .success,
               let obj = ref,
               CFGetTypeID(obj) == AXUIElementGetTypeID() {
                let el = obj as! AXUIElement
                if isStandardFinderFolderWindow(el) {
                    result.append(el)
                }
            }
        }

        var listRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElement, kAXWindowsAttribute as CFString, &listRef) == .success,
           let arr = listRef as? [AXUIElement] {
            for el in arr where isStandardFinderFolderWindow(el) {
                if !result.contains(where: { CFEqual($0, el) }) {
                    result.append(el)
                }
            }
        }
        return result
    }

    private static func isStandardFinderFolderWindow(_ windowElement: AXUIElement) -> Bool {
        if let role = stringAttribute(kAXRoleAttribute as CFString, of: windowElement),
           role != (kAXWindowRole as String) {
            return false
        }
        if let subrole = stringAttribute(kAXSubroleAttribute as CFString, of: windowElement) {
            if subrole == "AXDesktopWindow" || subrole == (kAXDialogSubrole as String) || subrole == (kAXSystemDialogSubrole as String) {
                return false
            }
        }
        return true
    }

    private static func extractFolderURLFromFinderWindowAX(_ windowElement: AXUIElement) -> URL? {
        // 2a. 窗口级 AXDocument / AXURL / AXProxy
        if let dir = existingDirectoryURL(fromAXElement: windowElement, attribute: kAXDocumentAttribute as CFString) {
            return dir
        }
        if let dir = existingDirectoryURL(fromAXElement: windowElement, attribute: kAXURLAttribute as CFString) {
            return dir
        }
        var proxyRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(windowElement, kAXProxyAttribute as CFString, &proxyRef) == .success,
           let proxyObj = proxyRef,
           CFGetTypeID(proxyObj) == AXUIElementGetTypeID() {
            let proxyEl = proxyObj as! AXUIElement
            if let dir = existingDirectoryURL(fromAXElement: proxyEl, attribute: kAXURLAttribute as CFString) {
                return dir
            }
            if let filename = stringAttribute(kAXFilenameAttribute as CFString, of: proxyEl),
               let dir = validatedExistingDirectory(path: filename) {
                return dir
            }
        }

        // 2b. 有界 BFS 扫描非侧边栏内容区：
        // - 若开启了路径栏（AXPathControl），直接取末端目录 URL；
        // - 若当前目录已有任意文件/子目录（如刚导出的日志），内容视图（AXOutline / AXList / AXGroup）子项携带的 AXURL 父目录即当前目录！
        var queue: [(element: AXUIElement, depth: Int)] = [(windowElement, 0)]
        var visited = 0
        let maxVisited = 200
        let maxDepth = 7
        var index = 0

        while index < queue.count && visited < maxVisited {
            let (current, depth) = queue[index]
            index += 1
            visited += 1

            let role = stringAttribute(kAXRoleAttribute as CFString, of: current) ?? ""
            let identifier = (stringAttribute(kAXIdentifierAttribute as CFString, of: current) ?? "").lowercased()
            let desc = (stringAttribute(kAXDescriptionAttribute as CFString, of: current) ?? "").lowercased()

            // 严格跳过访达左侧边栏（避免把「个人收藏」中的桌面/下载链接误识别为当前目录）
            if identifier.contains("sidebar") || desc.contains("sidebar") || desc.contains("边栏") {
                continue
            }

            if role == "AXPathControl" {
                if let pathDir = extractDeepestPathBarDirectory(from: current) {
                    return pathDir
                }
                continue
            }

            if role == (kAXOutlineRole as String) || role == (kAXListRole as String) || role == "AXBrowser" {
                if let parentDir = inferParentDirectoryFromContentContainer(current) {
                    return parentDir
                }
            }

            guard depth < maxDepth else { continue }
            var childrenRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(current, kAXChildrenAttribute as CFString, &childrenRef) == .success,
               let children = childrenRef as? [AXUIElement] {
                // 在 AXSplitGroup 中将右侧主内容区排在前面优先扫描，天然规避左侧边栏
                let ordered: [AXUIElement]
                if role == (kAXSplitGroupRole as String), children.count >= 2 {
                    ordered = Array(children.reversed())
                } else {
                    ordered = children
                }
                for child in ordered {
                    queue.append((child, depth + 1))
                }
            }
        }

        return nil
    }

    private static func extractDeepestPathBarDirectory(from pathControl: AXUIElement) -> URL? {
        var childrenRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(pathControl, kAXChildrenAttribute as CFString, &childrenRef) == .success,
              let children = childrenRef as? [AXUIElement] else {
            return existingDirectoryURL(fromAXElement: pathControl, attribute: kAXURLAttribute as CFString)
        }
        for child in children.reversed() {
            if let dir = existingDirectoryURL(fromAXElement: child, attribute: kAXURLAttribute as CFString) {
                return dir
            }
        }
        return nil
    }

    private static func inferParentDirectoryFromContentContainer(_ container: AXUIElement) -> URL? {
        var childrenRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(container, kAXChildrenAttribute as CFString, &childrenRef) == .success,
              let children = childrenRef as? [AXUIElement], !children.isEmpty else {
            return nil
        }

        var inferredParent: URL?
        var checkedItems = 0
        for child in children.prefix(24) {
            for itemURL in collectFileURLs(in: child, maxDepth: 2) {
                let parent = itemURL.standardizedFileURL.deletingLastPathComponent()
                guard let validParent = validatedExistingDirectory(url: parent) else { continue }
                if let existing = inferredParent {
                    if existing != validParent {
                        // 不同行父目录不一致（例如侧边栏或「最近项目」聚合视图），放弃推断改走 AppleScript 权威查询
                        return nil
                    }
                } else {
                    inferredParent = validParent
                }
                checkedItems += 1
                if checkedItems >= 3 {
                    return inferredParent
                }
            }
        }
        return inferredParent
    }

    private static func collectFileURLs(in element: AXUIElement, maxDepth: Int) -> [URL] {
        var urls: [URL] = []
        if let u = rawFileURL(fromAXElement: element, attribute: kAXURLAttribute as CFString) {
            urls.append(u)
            return urls
        }
        guard maxDepth > 0 else { return urls }
        var childrenRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(element, kAXChildrenAttribute as CFString, &childrenRef) == .success,
           let children = childrenRef as? [AXUIElement] {
            for child in children.prefix(8) {
                urls.append(contentsOf: collectFileURLs(in: child, maxDepth: maxDepth - 1))
                if !urls.isEmpty { break }
            }
        }
        return urls
    }

    private static func stringAttribute(_ attribute: CFString, of element: AXUIElement) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, attribute, &ref) == .success,
              let str = ref as? String else {
            return nil
        }
        return str
    }

    private static func rawFileURL(fromAXElement element: AXUIElement, attribute: CFString) -> URL? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, attribute, &ref) == .success,
              let val = ref else {
            return nil
        }
        if let url = val as? URL, url.isFileURL {
            return url
        }
        if let str = val as? String, !str.isEmpty {
            if let url = URL(string: str), url.isFileURL {
                return url
            }
            if str.hasPrefix("/") {
                return URL(fileURLWithPath: str)
            }
        }
        return nil
    }

    private static func existingDirectoryURL(fromAXElement element: AXUIElement, attribute: CFString) -> URL? {
        guard let url = rawFileURL(fromAXElement: element, attribute: attribute) else {
            return nil
        }
        return validatedExistingDirectory(url: url)
    }

    private static func validatedExistingDirectory(path: String) -> URL? {
        validatedExistingDirectory(url: URL(fileURLWithPath: path))
    }

    private static func validatedExistingDirectory(url: URL) -> URL? {
        let standardized = url.standardizedFileURL
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: standardized.path, isDirectory: &isDir), isDir.boolValue else {
            return nil
        }
        return standardized
    }
}
