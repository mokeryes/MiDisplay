import AppKit
import ApplicationServices
import Darwin
import Foundation

// MARK: - 智能粘贴目标解析器（单前台窗口权威 AX + 权限预检自适应超时 Finder AppleScript + 跨设备拖拽坐标落点解析）

enum PasteTargetKind: Equatable, Sendable {
    case finderWindow
    case desktop
    case otherApp
    case fallbackDefault

    var logLabel: String {
        switch self {
        case .finderWindow:
            return "finderWindow"
        case .desktop:
            return "desktop"
        case .otherApp:
            return "otherApp"
        case .fallbackDefault:
            return "fallbackDefault"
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
    private static let dropResolveQueue = DispatchQueue(
        label: "com.midisplay.drop.resolve",
        qos: .userInitiated
    )
    private static let appleScriptQueue = DispatchQueue(
        label: "com.midisplay.paste.applescript",
        qos: .userInitiated
    )
    private static let finderWindowsByBoundsAppleScriptSource = """
    tell application "Finder"
        set outLines to {}
        repeat with w in (every Finder window)
            try
                if (visible of w is true) and (collapsed of w is false) then
                    set b to bounds of w
                    set bStr to ((item 1 of b as integer) as text) & "," & ((item 2 of b as integer) as text) & "," & ((item 3 of b as integer) as text) & "," & ((item 4 of b as integer) as text)
                    try
                        set p to POSIX path of (target of w as alias)
                        if p is not "" then
                            set end of outLines to bStr & "|path:" & p
                        else
                            set end of outLines to bStr & "|virtual:"
                        end if
                    on error
                        set end of outLines to bStr & "|virtual:"
                    end try
                end if
            end try
        end repeat
        set AppleScript's text item delimiters to linefeed
        return outLines as text
    end tell
    """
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
        private var compiledBoundsScript: NSAppleScript?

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

        func queryFinderWindowsByBoundsOnSerialQueue() -> String? {
            if compiledBoundsScript == nil {
                let script = NSAppleScript(source: PasteTargetResolver.finderWindowsByBoundsAppleScriptSource)
                _ = script?.compileAndReturnError(nil)
                compiledBoundsScript = script
            }
            guard let script = compiledBoundsScript else { return nil }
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

    /// 跨设备拖拽落点坐标 `(x, y)` 精准目录解析（支持穿透点击穿透浮标、识别任意前/后台访达窗口、命中子文件夹、区分非访达应用与虚拟视图并回退默认目录）。
    @MainActor
    static func resolveDropAt(
        cgPoint: CGPoint,
        defaultDirectory: URL,
        appleScriptTimeoutSeconds: TimeInterval = 1.0,
        completion: @escaping @MainActor (PasteTargetResolution) -> Void
    ) {
        let ownPid = ProcessInfo.processInfo.processIdentifier
        let defaultDir = defaultDirectory.standardizedFileURL
        let desktopURL = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Desktop", isDirectory: true)
            .standardizedFileURL

        var bundleByPid: [pid_t: String] = [:]
        for app in NSWorkspace.shared.runningApplications {
            if let bid = app.bundleIdentifier {
                bundleByPid[app.processIdentifier] = bid
            }
        }
        let pidBundleMap = bundleByPid

        dropResolveQueue.async {
            let deliver: @Sendable (PasteTargetResolution) -> Void = { resolution in
                Task { @MainActor in
                    completion(resolution)
                }
            }

            let makeFallback: @Sendable (String?, PasteTargetResolutionSource) -> PasteTargetResolution = { bundleId, source in
                try? FileManager.default.createDirectory(at: defaultDir, withIntermediateDirectories: true)
                return PasteTargetResolution(
                    directoryURL: defaultDir,
                    kind: .fallbackDefault,
                    frontmostBundleId: bundleId,
                    source: source
                )
            }

            // 1. 通过 CGWindowListCopyWindowInfo 识别落点处最顶层可交互应用窗口（排除桌面元素与点击穿透悬浮层）
            let topInteractive = topmostInteractiveWindow(
                at: cgPoint,
                ownPid: ownPid,
                bundleByPid: pidBundleMap
            )

            // 命中非访达应用窗口（浏览器、终端、聊天软件、Dock 等）-> 明确返回 .fallbackDefault，绝不误判为桌面
            if let topInteractive, topInteractive.bundleId != finderBundleId {
                deliver(makeFallback(topInteractive.bundleId, .otherAppDefault))
                return
            }

            // 2. 通过 AXUIElementCopyElementAtPosition 穿透 ignoresMouseEvents 浮标，检测精确命中的访达元素与子文件夹
            var candidateFinderBounds: CGRect? = topInteractive?.bounds
            var shouldTryFinderBoundsAppleScript = (topInteractive?.bundleId == finderBundleId)

            if AXIsProcessTrusted() {
                let systemWide = AXUIElementCreateSystemWide()
                var hitElement: AXUIElement?
                let err = AXUIElementCopyElementAtPosition(systemWide, Float(cgPoint.x), Float(cgPoint.y), &hitElement)
                if err == .success, let hitEl = hitElement {
                    var hitPid: pid_t = 0
                    AXUIElementGetPid(hitEl, &hitPid)
                    let hitBundleId = pidBundleMap[hitPid]

                    if let hitBundleId, hitBundleId != finderBundleId {
                        deliver(makeFallback(hitBundleId, .otherAppDefault))
                        return
                    }

                    if hitBundleId == finderBundleId {
                        // 2a. 先检查是否直接落在子文件夹行/图标上（向上最多 6 层，跳过侧边栏/工具栏，stat 校验目录且排除 .app 包）
                        if let subDir = resolveFinderSubfolderHit(from: hitEl) {
                            let kind: PasteTargetKind = (subDir == desktopURL) ? .desktop : .finderWindow
                            deliver(PasteTargetResolution(
                                directoryURL: subDir,
                                kind: kind,
                                frontmostBundleId: finderBundleId,
                                source: .axWindowDocument
                            ))
                            return
                        }

                        // 2b. 沿 kAXWindowAttribute（或父链）取所属访达窗口
                        if let axWindow = enclosingAXWindow(of: hitEl) {
                            let subrole = stringAttribute(kAXSubroleAttribute as CFString, of: axWindow)
                            if subrole == "AXDesktopWindow" {
                                deliver(PasteTargetResolution(
                                    directoryURL: desktopURL,
                                    kind: .desktop,
                                    frontmostBundleId: finderBundleId,
                                    source: .axDesktop
                                ))
                                return
                            }

                            guard isStandardFinderFolderWindow(axWindow) else {
                                deliver(makeFallback(finderBundleId, .otherAppDefault))
                                return
                            }

                            if let (dir, source) = extractAuthoritativeFolderURLFromFrontWindowAX(axWindow) {
                                let kind: PasteTargetKind = (dir.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                                deliver(PasteTargetResolution(
                                    directoryURL: dir,
                                    kind: kind,
                                    frontmostBundleId: finderBundleId,
                                    source: source
                                ))
                                return
                            }

                            if candidateFinderBounds == nil {
                                candidateFinderBounds = axWindowBounds(axWindow)
                            }
                            shouldTryFinderBoundsAppleScript = true
                        }
                    }
                }
            }

            // 3. 若落点不在任何常规窗口内，判定为桌面
            if !shouldTryFinderBoundsAppleScript {
                deliver(PasteTargetResolution(
                    directoryURL: desktopURL,
                    kind: .desktop,
                    frontmostBundleId: finderBundleId,
                    source: .axDesktop
                ))
                return
            }

            // 4. 命中了访达窗口但 AX 未给出实体路径（可能是前/后台窗口隐藏了路径栏，或「最近使用」虚拟视图）：
            //    异步走 Finder AppleScript 按窗口 bounds 精确匹配，无实体路径则返回 .fallbackDefault。
            let targetBounds = candidateFinderBounds
            let once = OnceCompletionFlag()
            let deliverOnce: @Sendable (PasteTargetResolution) -> Void = { resolution in
                guard once.tryClaim() else { return }
                deliver(resolution)
            }

            appleScriptQueue.async {
                let permissionStatus = checkFinderAutomationPermission()
                guard let timeoutSeconds = PasteTargetPolicy.appleScriptTimeoutSeconds(
                    for: permissionStatus,
                    authorizedDefault: appleScriptTimeoutSeconds
                ) else {
                    let src: PasteTargetResolutionSource = (permissionStatus == .denied)
                        ? .fallbackDesktopNoPermission
                        : .fallbackDesktopError
                    deliverOnce(makeFallback(finderBundleId, src))
                    return
                }

                DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + timeoutSeconds) {
                    deliverOnce(makeFallback(finderBundleId, .fallbackDesktopTimeout))
                }

                guard let rawOutput = AppleScriptRunner.shared.queryFinderWindowsByBoundsOnSerialQueue() else {
                    deliverOnce(makeFallback(finderBundleId, .fallbackDesktopError))
                    return
                }

                switch matchFinderWindowFromAppleScriptBounds(
                    rawOutput: rawOutput,
                    targetWindowBounds: targetBounds,
                    dropCGPoint: cgPoint
                ) {
                case .directory(let dir):
                    let kind: PasteTargetKind = (dir.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                    deliverOnce(PasteTargetResolution(
                        directoryURL: dir,
                        kind: kind,
                        frontmostBundleId: finderBundleId,
                        source: .appleScriptFrontWindow
                    ))
                case .virtualOrNoMatch:
                    deliverOnce(makeFallback(finderBundleId, .otherAppDefault))
                }
            }
        }
    }

    private struct TopmostWindowHit {
        let pid: pid_t
        let bundleId: String?
        let bounds: CGRect
    }

    private static func topmostInteractiveWindow(
        at cgPoint: CGPoint,
        ownPid: pid_t,
        bundleByPid: [pid_t: String]
    ) -> TopmostWindowHit? {
        guard let infoList = CGWindowListCopyWindowInfo(
            [.optionOnScreenOnly, .excludeDesktopElements],
            kCGNullWindowID
        ) as? [[String: Any]] else {
            return nil
        }

        for entry in infoList {
            let alpha = (entry[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1.0
            guard alpha > 0.01 else { continue }

            let layer = (entry[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            // 排除桌面壁纸/图标底层 (<0) 以及拖拽缩略图/屏保点击穿透层 (>=500)
            guard layer >= 0 && layer < 500 else { continue }

            let pid = pid_t((entry[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value ?? 0)
            guard pid > 0 else { continue }

            if let ownerName = entry[kCGWindowOwnerName as String] as? String, ownerName == "Window Server" {
                continue
            }

            // 跳过本应用自身的悬浮胶囊与点击穿透门户层（statusBar=25 及以上）
            if pid == ownPid && layer >= 25 {
                continue
            }

            guard let boundsDict = entry[kCGWindowBounds as String] as? NSDictionary,
                  let bounds = CGRect(dictionaryRepresentation: boundsDict),
                  bounds.width > 1,
                  bounds.height > 1,
                  bounds.contains(cgPoint) else {
                continue
            }

            return TopmostWindowHit(
                pid: pid,
                bundleId: bundleByPid[pid],
                bounds: bounds
            )
        }
        return nil
    }

    /// 沿 `hitElement` 向上最多 6 层检查是否直接落在子文件夹图标/列表行上；
    /// 自动复用 `PasteTargetPolicy.shouldSkipAXSubtree` 跳过侧边栏/工具栏，并通过 `stat` + `isPackageKey != true` 防止误入 `.app` 包。
    private static func resolveFinderSubfolderHit(from hitElement: AXUIElement) -> URL? {
        // 先沿父链向上检查是否位于侧边栏/工具栏等禁止子树内（最多 12 层，遇 AXWindow 终止）
        var chain: [AXUIElement] = []
        var cursor: AXUIElement? = hitElement
        for _ in 0..<12 {
            guard let el = cursor else { break }
            let role = stringAttribute(kAXRoleAttribute as CFString, of: el) ?? ""
            if role == (kAXWindowRole as String) || role == (kAXApplicationRole as String) {
                break
            }
            let identifier = stringAttribute(kAXIdentifierAttribute as CFString, of: el) ?? ""
            let desc = stringAttribute(kAXDescriptionAttribute as CFString, of: el) ?? ""
            if PasteTargetPolicy.shouldSkipAXSubtree(role: role, identifier: identifier, description: desc) {
                return nil
            }
            chain.append(el)
            cursor = parentAXElement(of: el)
        }

        // 在前 6 层中查找具有实体非包目录 URL 的子文件夹元素
        for el in chain.prefix(6) {
            if let rawURL = rawFileURL(fromAXElement: el, attribute: kAXURLAttribute as CFString),
               let dir = validatedNonPackageDirectory(url: rawURL) {
                return dir
            }
            if let filename = stringAttribute(kAXFilenameAttribute as CFString, of: el),
               filename.hasPrefix("/"),
               let dir = validatedNonPackageDirectory(url: URL(fileURLWithPath: filename)) {
                return dir
            }
        }
        return nil
    }

    private static func enclosingAXWindow(of element: AXUIElement) -> AXUIElement? {
        if let role = stringAttribute(kAXRoleAttribute as CFString, of: element),
           role == (kAXWindowRole as String) {
            return element
        }
        var winRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(element, kAXWindowAttribute as CFString, &winRef) == .success,
           let obj = winRef,
           CFGetTypeID(obj) == AXUIElementGetTypeID() {
            return (obj as! AXUIElement)
        }
        var cursor: AXUIElement? = parentAXElement(of: element)
        for _ in 0..<16 {
            guard let el = cursor else { break }
            if let role = stringAttribute(kAXRoleAttribute as CFString, of: el),
               role == (kAXWindowRole as String) {
                return el
            }
            cursor = parentAXElement(of: el)
        }
        return nil
    }

    private static func parentAXElement(of element: AXUIElement) -> AXUIElement? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, kAXParentAttribute as CFString, &ref) == .success,
              let obj = ref,
              CFGetTypeID(obj) == AXUIElementGetTypeID() else {
            return nil
        }
        return (obj as! AXUIElement)
    }

    private static func axWindowBounds(_ windowElement: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(windowElement, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(windowElement, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let posVal = posRef,
              let sizeVal = sizeRef,
              CFGetTypeID(posVal) == AXValueGetTypeID(),
              CFGetTypeID(sizeVal) == AXValueGetTypeID() else {
            return nil
        }
        var pt = CGPoint.zero
        var sz = CGSize.zero
        guard AXValueGetValue(posVal as! AXValue, .cgPoint, &pt),
              AXValueGetValue(sizeVal as! AXValue, .cgSize, &sz) else {
            return nil
        }
        return CGRect(origin: pt, size: sz)
    }

    private enum FinderBoundsMatchResult {
        case directory(URL)
        case virtualOrNoMatch
    }

    private static func matchFinderWindowFromAppleScriptBounds(
        rawOutput: String,
        targetWindowBounds: CGRect?,
        dropCGPoint: CGPoint
    ) -> FinderBoundsMatchResult {
        struct ParsedWin {
            let rect: CGRect
            let path: String?
        }

        var windows: [ParsedWin] = []
        for rawLine in rawOutput.split(whereSeparator: \.isNewline) {
            let line = rawLine.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !line.isEmpty, let pipeIdx = line.firstIndex(of: "|") else { continue }
            let boundsPart = line[..<pipeIdx]
            let targetPart = line[line.index(after: pipeIdx)...]
            let nums = boundsPart.split(separator: ",").compactMap { Double($0.trimmingCharacters(in: .whitespaces)) }
            guard nums.count == 4 else { continue }
            let rect = CGRect(
                x: nums[0],
                y: nums[1],
                width: max(0, nums[2] - nums[0]),
                height: max(0, nums[3] - nums[1])
            )
            let path: String?
            if targetPart.hasPrefix("path:") {
                let p = String(targetPart.dropFirst("path:".count)).trimmingCharacters(in: .whitespacesAndNewlines)
                path = p.hasPrefix("/") ? p : nil
            } else {
                path = nil
            }
            windows.append(ParsedWin(rect: rect, path: path))
        }

        // 优先与 CGWindowList 命中的访达窗口 bounds 精确匹配（防命中前层「最近使用」虚拟窗却误落到后层普通窗）
        if let targetBounds = targetWindowBounds {
            var bestMatch: (win: ParsedWin, score: CGFloat)?
            for win in windows {
                let dMinX = abs(win.rect.minX - targetBounds.minX)
                let dMinY = abs(win.rect.minY - targetBounds.minY)
                let dMaxX = abs(win.rect.maxX - targetBounds.maxX)
                let dMaxY = abs(win.rect.maxY - targetBounds.maxY)
                let maxEdgeDiff = max(max(dMinX, dMinY), max(dMaxX, dMaxY))
                if maxEdgeDiff <= 16.0 {
                    let score = dMinX + dMinY + dMaxX + dMaxY
                    if bestMatch == nil || score < bestMatch!.score {
                        bestMatch = (win, score)
                    }
                }
            }
            if let matched = bestMatch?.win {
                if let p = matched.path, let dir = validatedExistingDirectory(path: p) {
                    return .directory(dir)
                }
                return .virtualOrNoMatch
            }
        }

        // 次选：按 AppleScript 从前到后顺序匹配首个包含 dropCGPoint 的访达窗口
        for win in windows where win.rect.contains(dropCGPoint) {
            if let p = win.path, let dir = validatedExistingDirectory(path: p) {
                return .directory(dir)
            }
            return .virtualOrNoMatch
        }

        return .virtualOrNoMatch
    }

    private static func validatedNonPackageDirectory(url: URL) -> URL? {
        let resolved = ((url as NSURL).filePathURL ?? url).standardizedFileURL
        var st = stat()
        guard Darwin.stat(resolved.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
            return nil
        }
        if let values = try? resolved.resourceValues(forKeys: [.isPackageKey]),
           values.isPackage == true {
            return nil
        }
        return resolved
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
