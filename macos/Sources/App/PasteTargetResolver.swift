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
    let resolutionStage: String

    init(
        directoryURL: URL,
        kind: PasteTargetKind,
        frontmostBundleId: String?,
        source: PasteTargetResolutionSource,
        resolutionStage: String = "legacy"
    ) {
        self.directoryURL = directoryURL
        self.kind = kind
        self.frontmostBundleId = frontmostBundleId
        self.source = source
        self.resolutionStage = resolutionStage
    }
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
        set wins to every Finder window
        repeat with i from 1 to (count of wins)
            set w to item i of wins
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

            let makeFallback: @Sendable (String?, PasteTargetResolutionSource, String) -> PasteTargetResolution = { bundleId, source, stage in
                try? FileManager.default.createDirectory(at: defaultDir, withIntermediateDirectories: true)
                return PasteTargetResolution(
                    directoryURL: defaultDir,
                    kind: .fallbackDefault,
                    frontmostBundleId: bundleId,
                    source: source,
                    resolutionStage: stage
                )
            }

            // 1. 预先采样 CGWindowList 中严格属于常规交互应用层（0 <= layer < dockWindowLevel）的最顶层窗口，
            //    自动排除 screencaptureui(24) / Dock(20) / MenuBar(24) / 悬浮胶囊(>=25) 等常驻全屏点击穿透遮罩层。
            let topInteractive = topmostInteractiveWindow(
                at: cgPoint,
                ownPid: ownPid,
                bundleByPid: pidBundleMap
            )

            // 2. AX 优先精准命中：穿透点击穿透浮标，直接识别真实交互元素（Dock 条、控制中心、桌面小组件、菜单栏、访达窗口/子文件夹、裸桌面）
            var candidateFinderBounds: CGRect?
            var shouldTryFinderBoundsAppleScript = false
            var axHitSucceeded = false

            if AXIsProcessTrusted() {
                let systemWide = AXUIElementCreateSystemWide()
                var hitElement: AXUIElement?
                let err = AXUIElementCopyElementAtPosition(systemWide, Float(cgPoint.x), Float(cgPoint.y), &hitElement)
                if err == .success, let hitEl = hitElement {
                    axHitSucceeded = true
                    var hitPid: pid_t = 0
                    AXUIElementGetPid(hitEl, &hitPid)
                    let hitBundleId = pidBundleMap[hitPid]

                    // 2a. 命中任何非访达应用（含真实可见 Dock 栏、控制中心、桌面小组件、终端、浏览器等）-> 明确回退默认目录
                    if hitBundleId != finderBundleId {
                        deliver(makeFallback(hitBundleId, .otherAppDefault, "ax_other_app"))
                        return
                    }

                    // 2b. 访达前台时落点在顶部菜单栏 -> 绝不误判为桌面
                    if isWithinMenuChrome(hitEl) {
                        deliver(makeFallback(finderBundleId, .otherAppDefault, "ax_menubar"))
                        return
                    }

                    // 2c. 直接落在子文件夹行/图标上（同时覆盖访达窗口内与桌面上的文件夹图标）
                    if let subDir = resolveFinderSubfolderHit(from: hitEl) {
                        let kind: PasteTargetKind = (subDir == desktopURL) ? .desktop : .finderWindow
                        deliver(PasteTargetResolution(
                            directoryURL: subDir,
                            kind: kind,
                            frontmostBundleId: finderBundleId,
                            source: .axWindowDocument,
                            resolutionStage: "ax_subfolder"
                        ))
                        return
                    }

                    // 2d. 桌面判定：同时检查命中元素自身 subrole 与所属窗口 subrole（兼容裸桌面 AXGroup(AXDesktop) -> AXScrollArea(AXDesktop) 与桌面文件图标）
                    let axWindow = enclosingAXWindow(of: hitEl)
                    let hitSubrole = stringAttribute(kAXSubroleAttribute as CFString, of: hitEl)
                    let winSubrole = axWindow.flatMap { stringAttribute(kAXSubroleAttribute as CFString, of: $0) }
                    if PasteTargetPolicy.isDesktopAXSubrole(hitSubrole) || PasteTargetPolicy.isDesktopAXSubrole(winSubrole) {
                        // 交叉校验：防止 AX 盲区应用（全屏游戏/Metal/X11 等位于 0..<dockLevel 层）遮挡桌面却被误判为桌面
                        if let topInteractive, topInteractive.bundleId != finderBundleId {
                            deliver(makeFallback(topInteractive.bundleId, .otherAppDefault, "ax_desktop_occluded"))
                            return
                        }
                        deliver(PasteTargetResolution(
                            directoryURL: desktopURL,
                            kind: .desktop,
                            frontmostBundleId: finderBundleId,
                            source: .axDesktop,
                            resolutionStage: "ax_desktop"
                        ))
                        return
                    }

                    // 2e. 标准访达文件夹窗口：先尝试 <1ms 权威 AX 提取，失败则记录 bounds 进入 Step 4 AppleScript 匹配
                    if let axWindow {
                        guard isStandardFinderFolderWindow(axWindow) else {
                            deliver(makeFallback(finderBundleId, .otherAppDefault, "ax_nonstandard_finder"))
                            return
                        }

                        if let (dir, source) = extractAuthoritativeFolderURLFromFrontWindowAX(axWindow) {
                            let kind: PasteTargetKind = (dir.standardizedFileURL == desktopURL) ? .desktop : .finderWindow
                            deliver(PasteTargetResolution(
                                directoryURL: dir,
                                kind: kind,
                                frontmostBundleId: finderBundleId,
                                source: source,
                                resolutionStage: "ax_finder_window"
                            ))
                            return
                        }

                        candidateFinderBounds = axWindowBounds(axWindow)
                            ?? (topInteractive?.bundleId == finderBundleId ? topInteractive?.bounds : nil)
                        shouldTryFinderBoundsAppleScript = true
                    } else {
                        // 2f. 无所属 AXWindow 的未知访达界面元素：以 CGWindowList 交叉校验，绝不盲猜桌面
                        if let topInteractive {
                            if topInteractive.bundleId == finderBundleId {
                                candidateFinderBounds = topInteractive.bounds
                                shouldTryFinderBoundsAppleScript = true
                            } else {
                                deliver(makeFallback(topInteractive.bundleId, .otherAppDefault, "cgwindow_other_app"))
                                return
                            }
                        } else {
                            deliver(makeFallback(finderBundleId, .otherAppDefault, "ax_unknown_finder"))
                            return
                        }
                    }
                }
            }

            // 3. AX 不可用或命中失败时，回退至严格 0..<dockLevel 的 CGWindowList 判定
            if !axHitSucceeded {
                if let topInteractive {
                    if topInteractive.bundleId != finderBundleId {
                        deliver(makeFallback(topInteractive.bundleId, .otherAppDefault, "cgwindow_other_app"))
                        return
                    }
                    candidateFinderBounds = topInteractive.bounds
                    shouldTryFinderBoundsAppleScript = true
                } else {
                    deliver(PasteTargetResolution(
                        directoryURL: desktopURL,
                        kind: .desktop,
                        frontmostBundleId: finderBundleId,
                        source: .axDesktop,
                        resolutionStage: "cgwindow_desktop"
                    ))
                    return
                }
            }

            guard shouldTryFinderBoundsAppleScript else {
                deliver(makeFallback(finderBundleId, .otherAppDefault, "fallback_guard"))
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
                    let stage = (permissionStatus == .denied) ? "applescript_no_permission" : "applescript_error"
                    deliverOnce(makeFallback(finderBundleId, src, stage))
                    return
                }

                DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + timeoutSeconds) {
                    deliverOnce(makeFallback(finderBundleId, .fallbackDesktopTimeout, "applescript_timeout"))
                }

                guard let rawOutput = AppleScriptRunner.shared.queryFinderWindowsByBoundsOnSerialQueue() else {
                    deliverOnce(makeFallback(finderBundleId, .fallbackDesktopError, "applescript_error"))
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
                        source: .appleScriptFrontWindow,
                        resolutionStage: "applescript_bounds"
                    ))
                case .virtualOrNoMatch:
                    deliverOnce(makeFallback(finderBundleId, .otherAppDefault, "applescript_virtual_or_nomatch"))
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

        let dockLevel = Int(CGWindowLevelForKey(.dockWindow))

        for entry in infoList {
            let alpha = (entry[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1.0
            guard alpha > 0.01 else { continue }

            let layer = (entry[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            // 排除桌面壁纸/图标底层 (<0) 以及 Dock/MenuBar/screencaptureui/本应用悬浮胶囊等系统覆盖层 (>= dockLevel)
            guard PasteTargetPolicy.isInteractiveAppWindowLayer(layer, dockWindowLevel: dockLevel) else { continue }

            let pid = pid_t((entry[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value ?? 0)
            guard pid > 0 else { continue }

            if let ownerName = entry[kCGWindowOwnerName as String] as? String, ownerName == "Window Server" {
                continue
            }

            // 本应用常规设置窗口（layer == 0）作为真实非访达应用保留；悬浮门户/胶囊层（>= 25）已由 < dockLevel 自动排除
            _ = ownPid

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

    /// 沿父链向上最多 6 层检查是否位于系统菜单栏/弹出菜单中（遇 AXWindow/AXApplication 终止）
    private static func isWithinMenuChrome(_ element: AXUIElement) -> Bool {
        var cursor: AXUIElement? = element
        for _ in 0..<6 {
            guard let el = cursor else { break }
            let role = stringAttribute(kAXRoleAttribute as CFString, of: el)
            if PasteTargetPolicy.isMenuChromeAXRole(role) {
                return true
            }
            if role == (kAXWindowRole as String) || role == (kAXApplicationRole as String) {
                break
            }
            cursor = parentAXElement(of: el)
        }
        return false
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
        let windows = PasteTargetPolicy.parseFinderBoundsAppleScriptOutput(rawOutput)
        switch PasteTargetPolicy.matchFinderWindowBounds(
            windows: windows,
            targetWindowBounds: targetWindowBounds,
            dropCGPoint: dropCGPoint
        ) {
        case .matchedPath(let path):
            if let dir = validatedExistingDirectory(path: path) {
                return .directory(dir)
            }
            return .virtualOrNoMatch
        case .virtualView, .noMatch:
            return .virtualOrNoMatch
        }
    }

    private static func validatedNonPackageDirectory(url: URL) -> URL? {
        let resolved = ((url as NSURL).filePathURL ?? url).standardizedFileURL
        var st = stat()
        guard stat(resolved.path, &st) == 0, (st.st_mode & S_IFMT) == S_IFDIR else {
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

        if PasteTargetPolicy.isDesktopAXSubrole(stringAttribute(kAXSubroleAttribute as CFString, of: frontWindow)) {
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
            if PasteTargetPolicy.isDesktopAXSubrole(subrole) || subrole == (kAXDialogSubrole as String) || subrole == (kAXSystemDialogSubrole as String) {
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
