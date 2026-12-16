import AppKit
import ApplicationServices
import Foundation

// MARK: - 智能粘贴目标解析器（单前台窗口权威 AX + 权限预检自适应超时 Finder AppleScript）

enum PasteTargetKind: Equatable, Sendable {
    case finderWindow
    case desktop
    case otherApp

    var logLabel: String {
        switch self {
        case .finderWindow:
            return "finderWindow"
        case .desktop:
            return "desktop"
        case .otherApp:
            return "otherApp"
        }
    }
}

struct PasteTargetResolution: Equatable, Sendable {
    let directoryURL: URL
    let kind: PasteTargetKind
    let frontmostBundleId: String?
    let source: PasteTargetResolutionSource
}

enum PasteTargetResolver {
    private static let finderBundleId = "com.apple.finder"
    private static let appleScriptQueue = DispatchQueue(
        label: "com.midisplay.paste.applescript",
        qos: .userInitiated
    )
    private static let finderTargetAppleScriptSource = """
    tell application "Finder"
        try
            set locPath to POSIX path of (insertion location as alias)
            if locPath is not "" then
                return "insertion:" & locPath
            end if
        end try
        if (count of Finder windows) > 0 then
            try
                set frontWin to front Finder window
                if (visible of frontWin is true) and (collapsed of frontWin is false) then
                    set winPath to POSIX path of (target of frontWin as alias)
                    if winPath is not "" then
                        return "front_window:" & winPath
                    end if
                end if
            end try
        end if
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
            guard errInfo == nil, let rawOutput = output.stringValue, !rawOutput.isEmpty else {
                return nil
            }
            return rawOutput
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
    /// - 前台为访达：先在 `<1ms` 内仅检查唯一当前前台窗口的权威 AX 属性（窗口文档/代理与路径栏）；
    ///   若未命中则派发至后台串行队列先做无弹窗自动化权限预检，再按自适应超时执行 Finder AppleScript（`insertion location` 优先）。
    @MainActor
    static func resolveAsync(
        defaultDirectory: URL,
        appleScriptTimeoutSeconds: TimeInterval = 1.0,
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
                frontmostBundleId: bundleId,
                source: .otherAppDefault
            ))
            return
        }

        let desktopURL = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Desktop", isDirectory: true)
            .standardizedFileURL

        switch resolveActiveFinderTargetAXOnly(pid: pid) {
        case .finderFolder(let folderURL, let source):
            let kind: PasteTargetKind = (folderURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
            completion(PasteTargetResolution(
                directoryURL: folderURL,
                kind: kind,
                frontmostBundleId: bundleId,
                source: source
            ))
            return

        case .desktopFocused:
            completion(PasteTargetResolution(
                directoryURL: desktopURL,
                kind: .desktop,
                frontmostBundleId: bundleId,
                source: .axDesktop
            ))
            return

        case .needsAppleScriptFallback:
            break
        }

        let once = OnceCompletionFlag()
        let deliver: @Sendable (URL, PasteTargetResolutionSource) -> Void = { resolvedURL, source in
            guard once.tryClaim() else { return }
            Task { @MainActor in
                let kind: PasteTargetKind = (resolvedURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                completion(PasteTargetResolution(
                    directoryURL: resolvedURL,
                    kind: kind,
                    frontmostBundleId: bundleId,
                    source: source
                ))
            }
        }

        appleScriptQueue.async {
            let permissionStatus = checkFinderAutomationPermission()
            guard let timeoutSeconds = PasteTargetPolicy.appleScriptTimeoutSeconds(
                for: permissionStatus,
                authorizedDefault: appleScriptTimeoutSeconds
            ) else {
                if permissionStatus == .denied {
                    AppLogger.shared.warning(
                        "缺少控制访达的自动化权限，已回退到桌面。请在「系统设置 → 隐私与安全性 → 自动化」中允许 MiDisplay 控制访达。",
                        category: .peer
                    )
                    deliver(desktopURL, .fallbackDesktopNoPermission)
                } else {
                    deliver(desktopURL, .fallbackDesktopError)
                }
                return
            }

            DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + timeoutSeconds) {
                deliver(desktopURL, .fallbackDesktopTimeout)
            }

            if let rawOutput = AppleScriptRunner.shared.queryFinderFolderPathOnSerialQueue(),
               let parsed = PasteTargetPolicy.parseAppleScriptResult(rawOutput),
               let folderURL = validatedExistingDirectory(path: parsed.path) {
                deliver(folderURL, parsed.source)
            } else {
                deliver(desktopURL, .fallbackDesktopError)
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
            case .finderFolder(let folderURL, let source):
                let kind: PasteTargetKind = (folderURL.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                return PasteTargetResolution(
                    directoryURL: folderURL,
                    kind: kind,
                    frontmostBundleId: bundleId,
                    source: source
                )
            case .desktopFocused:
                return PasteTargetResolution(
                    directoryURL: desktopURL,
                    kind: .desktop,
                    frontmostBundleId: bundleId,
                    source: .axDesktop
                )
            case .needsAppleScriptFallback:
                return PasteTargetResolution(
                    directoryURL: desktopURL,
                    kind: .desktop,
                    frontmostBundleId: bundleId,
                    source: .fallbackDesktopError
                )
            }
        }

        let targetDir = defaultDirectory.standardizedFileURL
        try? FileManager.default.createDirectory(at: targetDir, withIntermediateDirectories: true)
        return PasteTargetResolution(
            directoryURL: targetDir,
            kind: .otherApp,
            frontmostBundleId: bundleId,
            source: .otherAppDefault
        )
    }

    private enum FinderAXOutcome {
        case finderFolder(URL, PasteTargetResolutionSource)
        case desktopFocused
        case needsAppleScriptFallback
    }

    private static func checkFinderAutomationPermission() -> FinderAutomationPermissionStatus {
        var targetDesc = AEAddressDesc()
        let bundleBytes = Array(finderBundleId.utf8)
        let createStatus: OSErr = bundleBytes.withUnsafeBytes { rawBuf in
            guard let baseAddress = rawBuf.baseAddress else {
                return OSErr(paramErr)
            }
            return AECreateDesc(
                DescType(typeApplicationBundleID),
                baseAddress,
                rawBuf.count,
                &targetDesc
            )
        }
        guard createStatus == OSErr(noErr) else {
            return .unknown(Int32(createStatus))
        }
        defer { AEDisposeDesc(&targetDesc) }
        let permStatus: OSStatus = AEDeterminePermissionToAutomateTarget(
            &targetDesc,
            AEEventClass(typeWildCard),
            AEEventID(typeWildCard),
            false
        )
        return FinderAutomationPermissionStatus.from(osStatus: permStatus)
    }

    @MainActor
    private static func resolveActiveFinderTargetAXOnly(pid: pid_t) -> FinderAXOutcome {
        guard AXIsProcessTrusted() else {
            return .needsAppleScriptFallback
        }

        let appElement = AXUIElementCreateApplication(pid)

        // 仅取唯一当前前台窗口（优先 kAXFocusedWindowAttribute，缺失时回退 kAXMainWindowAttribute），绝不遍历后台窗口列表
        guard let frontWindow = activeFrontmostFinderWindow(appElement: appElement) else {
            return .needsAppleScriptFallback
        }

        if stringAttribute(kAXSubroleAttribute as CFString, of: frontWindow) == "AXDesktopWindow" {
            return .desktopFocused
        }

        guard isStandardFinderFolderWindow(frontWindow) else {
            return .needsAppleScriptFallback
        }

        if let (dir, source) = extractAuthoritativeFolderURLFromFrontWindowAX(frontWindow) {
            return .finderFolder(dir, source)
        }

        return .needsAppleScriptFallback
    }

    private static func activeFrontmostFinderWindow(appElement: AXUIElement) -> AXUIElement? {
        let singleAttrs: [CFString] = [
            kAXFocusedWindowAttribute as CFString,
            kAXMainWindowAttribute as CFString,
        ]
        for attr in singleAttrs {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElement, attr, &ref) == .success,
               let obj = ref,
               CFGetTypeID(obj) == AXUIElementGetTypeID() {
                return (obj as! AXUIElement)
            }
        }
        return nil
    }

    private static func isStandardFinderFolderWindow(_ windowElement: AXUIElement) -> Bool {
        guard let role = stringAttribute(kAXRoleAttribute as CFString, of: windowElement),
              role == (kAXWindowRole as String) else {
            return false
        }
        if let subrole = stringAttribute(kAXSubroleAttribute as CFString, of: windowElement) {
            if subrole == "AXDesktopWindow" || subrole == (kAXDialogSubrole as String) || subrole == (kAXSystemDialogSubrole as String) {
                return false
            }
        }
        return true
    }

    private static func extractAuthoritativeFolderURLFromFrontWindowAX(
        _ windowElement: AXUIElement
    ) -> (URL, PasteTargetResolutionSource)? {
        // 1. 窗口级权威属性：AXDocument / AXURL / AXProxy
        if let dir = existingDirectoryURL(fromAXElement: windowElement, attribute: kAXDocumentAttribute as CFString) {
            return (dir, .axWindowDocument)
        }
        if let dir = existingDirectoryURL(fromAXElement: windowElement, attribute: kAXURLAttribute as CFString) {
            return (dir, .axWindowDocument)
        }
        var proxyRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(windowElement, kAXProxyAttribute as CFString, &proxyRef) == .success,
           let proxyObj = proxyRef,
           CFGetTypeID(proxyObj) == AXUIElementGetTypeID() {
            let proxyEl = proxyObj as! AXUIElement
            if let dir = existingDirectoryURL(fromAXElement: proxyEl, attribute: kAXURLAttribute as CFString) {
                return (dir, .axWindowDocument)
            }
            if let filename = stringAttribute(kAXFilenameAttribute as CFString, of: proxyEl),
               let dir = validatedExistingDirectory(path: filename) {
                return (dir, .axWindowDocument)
            }
        }

        // 2. 极浅有界 BFS（maxDepth = 5, maxVisited = 80）仅寻找路径栏 AXPathControl
        var queue: [(element: AXUIElement, depth: Int)] = [(windowElement, 0)]
        var visited = 0
        let maxVisited = 80
        let maxDepth = 5
        var index = 0

        while index < queue.count && visited < maxVisited {
            let (current, depth) = queue[index]
            index += 1
            visited += 1

            let role = stringAttribute(kAXRoleAttribute as CFString, of: current) ?? ""
            let identifier = stringAttribute(kAXIdentifierAttribute as CFString, of: current) ?? ""
            let desc = stringAttribute(kAXDescriptionAttribute as CFString, of: current) ?? ""

            if PasteTargetPolicy.shouldSkipAXSubtree(role: role, identifier: identifier, description: desc) {
                continue
            }

            if role == "AXPathControl" {
                if let pathDir = extractDeepestPathBarDirectory(from: current) {
                    return (pathDir, .axPathBar)
                }
                continue
            }

            guard depth < maxDepth else { continue }
            var childrenRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(current, kAXChildrenAttribute as CFString, &childrenRef) == .success,
               let children = childrenRef as? [AXUIElement] {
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
