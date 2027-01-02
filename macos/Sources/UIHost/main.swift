import AppKit
import Darwin
import Foundation

// MARK: - MiDisplayUI.app Thin Swift AppKit Shell (Phase 2)
//
// Bundle: `MiDisplay.app/Contents/Helpers/MiDisplayUI.app` (`com.midisplay.ui`)
// - Links ONLY `libmidisplay_gpui.a` (ZERO `core-rs` / `libmidisplay_core.a` / `AppState` symbols!)
// - Bundles `Contents/Frameworks/libMiDisplayGallery.dylib` (loaded dynamically by `ui-gpui/src/gallery.rs`)
// - Auto-starts sibling parent `MiDisplay.app --daemon` via LaunchServices when opened standalone
// - Connects to Engine via `md_ipc_start` / `md_ipc_start_with_endpoint` (JSON-RPC 2.0 over local UDS)
// - Retains native AppKit `NSStatusItem`, `NSMenu` (with "退出界面" vs "完全退出 MiDisplay 服务"),
//   `NSVisualEffectView` Liquid Glass blur behind HUD & Notice, integrated window traffic lights,
//   inline `NSTextField` rename, and `NativePrompt` dialogs.

private let startNs = DispatchTime.now().uptimeNanoseconds

private func uiLog(_ text: String) {
    FileHandle.standardError.write(
        Data("MiDisplayUI \((DispatchTime.now().uptimeNanoseconds - startNs) / 1000)us \(text)\n".utf8)
    )
}

private func later(_ delay: Double, _ body: @escaping () -> Void) {
    DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: body)
}

private func submitCommandData(_ data: Data) {
    data.withUnsafeBytes { raw in
        guard let base = raw.bindMemory(to: UInt8.self).baseAddress else { return }
        _ = md_ipc_submit_command(base, UInt(raw.count))
    }
}

private func send(_ command: UInt32, _ argument: UInt32 = 0) {
    if Thread.isMainThread && command == 12 {
        host.activeCenterPage = Int(argument)
        host.reportUiState()
    }
    if !md_request(command, argument) {
        uiLog("rejected \(command)")
        if command == 6 {
            DispatchQueue.main.async {
                if !md_request(6, 0) {
                    NSApp.terminate(nil)
                }
            }
        }
    }
}

// MARK: - Launch Options

private struct UiHostLaunchOptions {
    static let knownModes: Set<String> = [
        "--manual", "--showcase", "--exercise", "--bench", "--cold", "--smoke",
        "--idle", "--cycles", "--gallery", "--center", "--panel",
    ]
    static let automaticModes: Set<String> = [
        "--bench", "--cold", "--smoke", "--idle", "--cycles", "--gallery",
    ]

    let configDir: String?
    let endpoint: String?
    let surface: String?
    let trayOnly: Bool
    let noAutoStart: Bool
    let mode: String

    var isAutomatic: Bool { Self.automaticModes.contains(mode) }

    func effectiveDataDirectoryURL() -> URL {
        if let configDir, !configDir.isEmpty {
            return URL(fileURLWithPath: configDir, isDirectory: true)
        }
        return FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/MiDisplay", isDirectory: true)
    }

    static func parse(
        arguments: [String] = CommandLine.arguments,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> UiHostLaunchOptions {
        var configDir = normalizeDir(environment["MIDISPLAY_CONFIG_DIR"])
        var endpoint: String? = environment["MIDISPLAY_CONTROL_ENDPOINT"]?.trimmingCharacters(in: .whitespacesAndNewlines)
        if endpoint?.isEmpty == true { endpoint = nil }
        var surface: String?
        var trayOnly = false
        var noAutoStart = false
        var explicitMode: String?

        let args = Array(arguments.dropFirst())
        var i = 0
        while i < args.count {
            let arg = args[i]
            if arg == "--config-dir", i + 1 < args.count {
                configDir = normalizeDir(args[i + 1])
                i += 1
            } else if arg.hasPrefix("--config-dir=") {
                configDir = normalizeDir(String(arg.dropFirst("--config-dir=".count)))
            } else if arg == "--endpoint", i + 1 < args.count {
                endpoint = args[i + 1]
                i += 1
            } else if arg.hasPrefix("--endpoint=") {
                endpoint = String(arg.dropFirst("--endpoint=".count))
            } else if arg == "--surface", i + 1 < args.count {
                surface = args[i + 1].lowercased()
                i += 1
            } else if arg.hasPrefix("--surface=") {
                surface = String(arg.dropFirst("--surface=".count)).lowercased()
            } else if arg == "--tray" {
                trayOnly = true
            } else if arg == "--no-autostart" {
                noAutoStart = true
            } else if explicitMode == nil && knownModes.contains(arg) {
                explicitMode = arg
            }
            i += 1
        }

        let profile = environment["MIDISPLAY_PROFILE"] ?? ""
        let mode: String
        if ["cold", "bench", "cycles", "idle"].contains(profile) {
            mode = "--" + profile
        } else if let explicitMode {
            mode = explicitMode
        } else {
            mode = "--menubar"
        }

        return UiHostLaunchOptions(
            configDir: configDir,
            endpoint: endpoint,
            surface: surface,
            trayOnly: trayOnly,
            noAutoStart: noAutoStart,
            mode: mode
        )
    }

    private static func normalizeDir(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let expanded = (trimmed as NSString).expandingTildeInPath
        return URL(fileURLWithPath: expanded, isDirectory: true).standardizedFileURL.path
    }
}

private let launchOptions = UiHostLaunchOptions.parse()
private let mode = launchOptions.mode
private let automatic = launchOptions.isAutomatic

// MARK: - Single-Instance Lock (Independent from Engine's `instance.lock`)

@_silgen_name("flock")
private func uiPosixFlock(_ fd: Int32, _ operation: Int32) -> Int32

private var uiLockFd: Int32 = -1
private var isShuttingDown = false

private func releaseUiLock() {
    let fd = uiLockFd
    guard fd >= 0 else { return }
    uiLockFd = -1
    _ = uiPosixFlock(fd, LOCK_UN)
    _ = Darwin.close(fd)
}

private func acquireUiSingleInstanceLock() {
    guard !automatic else { return }
    let lockURL = launchOptions.effectiveDataDirectoryURL()
        .appendingPathComponent("ui.lock", isDirectory: false)
    try? FileManager.default.createDirectory(
        at: lockURL.deletingLastPathComponent(),
        withIntermediateDirectories: true
    )

    let fd = Darwin.open(lockURL.path, O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR)
    guard fd >= 0 else { return }

    for attempt in 0...10 {
        if uiPosixFlock(fd, LOCK_EX | LOCK_NB) == 0 {
            _ = Darwin.ftruncate(fd, 0)
            _ = Darwin.lseek(fd, 0, SEEK_SET)
            let bytes = Array("\(getpid())\n".utf8)
            bytes.withUnsafeBytes { raw in
                if let base = raw.baseAddress {
                    _ = Darwin.write(fd, base, raw.count)
                }
            }
            uiLockFd = fd
            Darwin.atexit { releaseUiLock() }
            return
        }
        let err = errno
        if err == EWOULDBLOCK || err == EAGAIN {
            if attempt < 10 {
                Darwin.usleep(80_000)
                continue
            }
            if launchOptions.configDir == nil, let bundleId = Bundle.main.bundleIdentifier {
                let existing = NSRunningApplication.runningApplications(withBundleIdentifier: bundleId)
                    .first { $0.processIdentifier != getpid() && !$0.isTerminated }
                existing?.activate(options: [.activateIgnoringOtherApps])
            }
            uiLog("already running, exiting duplicate MiDisplayUI launch")
            _ = Darwin.close(fd)
            exit(0)
        }
        _ = Darwin.close(fd)
        return
    }
}

// MARK: - Parent Engine Discovery & Standalone Auto-Start

private func resolveParentEngineAppURL() -> URL? {
    // Expected path: MiDisplay.app/Contents/Helpers/MiDisplayUI.app
    let helperApp = Bundle.main.bundleURL.standardizedFileURL
    let helpersDir = helperApp.deletingLastPathComponent()
    let contentsDir = helpersDir.deletingLastPathComponent()
    let parentApp = contentsDir.deletingLastPathComponent()
    if helpersDir.lastPathComponent == "Helpers",
       contentsDir.lastPathComponent == "Contents",
       parentApp.pathExtension == "app",
       FileManager.default.fileExists(atPath: parentApp.appendingPathComponent("Contents/MacOS/MiDisplay").path) {
        return parentApp
    }
    return nil
}

private func ensureParentEngineRunningIfStandalone() {
    guard !launchOptions.noAutoStart, !automatic else { return }
    // If default config dir and com.midisplay.app is already running, skip spawning.
    if launchOptions.configDir == nil {
        let running = NSRunningApplication.runningApplications(withBundleIdentifier: "com.midisplay.app")
            .filter { !$0.isTerminated }
        if !running.isEmpty {
            return
        }
    }
    guard let parentAppURL = resolveParentEngineAppURL() else { return }
    var args = ["--daemon"]
    if let cfg = launchOptions.configDir, !cfg.isEmpty {
        args += ["--config-dir", cfg]
    }
    uiLog("auto-starting parent engine \(parentAppURL.path) \(args.joined(separator: " "))")
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: "/usr/bin/open")
    var openArgs = ["-g", "-j"]
    if let cfg = launchOptions.configDir, !cfg.isEmpty {
        openArgs.append("-n")
    }
    openArgs += ["-a", parentAppURL.path, "--args"] + args
    proc.arguments = openArgs
    try? proc.run()
}

// MARK: - Thin GPUI AppKit Host

final class ThinGPUIHost: NSObject {
    var status: NSStatusItem?
    weak var panel: NSWindow?
    weak var center: NSWindow?
    weak var hud: NSWindow?
    weak var noticeWindow: NSWindow?
    weak var firstRuler: NSWindow?
    private weak var hudContent: NSView?
    private weak var noticeContent: NSView?

    private var softControls = false
    private var darkOverlays = false

    private enum StatusBarIconSignature: Equatable {
        case normal(MenuBarVisualState, Int?)
        case kvmBlinking
    }
    private var kvmBlinkTimer: Timer?
    private var kvmArrowBlinkOn = true
    private var cachedKvmBlinkImages: (on: NSImage, off: NSImage)?
    private var lastStatusBarIconSignature: StatusBarIconSignature?
    private static let kvmBlinkInterval: TimeInterval = 0.7

    var openWindowRoles: UInt32 = 0
    var activeCenterPage: Int = 0
    var lastRustStatus: UInt32 = 0
    var panelOutsideMonitor: Any?
    var windowCloseObservers = [ObjectIdentifier: NSObjectProtocol]()
    let owned = NSHashTable<NSWindow>.weakObjects()
    var monitors = [Any]()
    var modal: UInt32 = 0
    var enteredFull = false
    var noticeToken = 0
    var hudToken = 0
    var signalSources: [DispatchSourceSignal] = []
    let lifecycle = mode == "--smoke" ? NotificationCenter() : NSWorkspace.shared.notificationCenter
    var editor: NSTextField?
    var editingScreen: UInt32 = 0

    deinit {
        stopKvmBlinkTimer()
        cachedKvmBlinkImages = nil
    }

    func reportUiState() {
        let centerOpen = (openWindowRoles & (1 << 2)) != 0
        let pageArg: UInt32 = centerOpen ? UInt32(max(0, activeCenterPage)) : UInt32.max
        md_ipc_report_ui_state(openWindowRoles, pageArg)
    }

    func updateOpenWindowRoles(_ newRoles: UInt32) {
        guard openWindowRoles != newRoles else { return }
        openWindowRoles = newRoles
        reportUiState()
    }

    func installPanelOutsideMonitor() {
        guard !automatic, panelOutsideMonitor == nil else { return }
        panelOutsideMonitor = NSEvent.addGlobalMonitorForEvents(
            matching: [.leftMouseDown, .rightMouseDown]
        ) { [weak self] _ in
            self?.outside()
        }
    }

    func removePanelOutsideMonitor() {
        guard let monitor = panelOutsideMonitor else { return }
        NSEvent.removeMonitor(monitor)
        panelOutsideMonitor = nil
    }

    func openCenterPage(_ page: Int) {
        outside()
        activeCenterPage = page
        send(12, UInt32(page))
        send(2)
    }

    func placeNotice() {
        guard let win = noticeWindow, let screen = win.screen ?? NSScreen.main else { return }
        let safe = screen.visibleFrame
        var x = safe.maxX - win.frame.width
        var y = safe.maxY - win.frame.height
        if let panel, panel.isVisible, panel.screen == screen,
           panel.frame.intersects(NSRect(x: x, y: y, width: win.frame.width, height: win.frame.height)) {
            if panel.frame.minX >= safe.minX + win.frame.width {
                x = panel.frame.minX - win.frame.width
            } else {
                y = max(safe.minY, panel.frame.minY - win.frame.height)
            }
        }
        win.setFrameOrigin(NSPoint(x: x, y: y))
    }

    @objc func handleCenterDidMiniaturize(_ note: Notification) {
        guard let win = note.object as? NSWindow, win === center else { return }
        updateOpenWindowRoles(openWindowRoles & ~(1 << 2))
    }

    @objc func handleCenterDidDeminiaturize(_ note: Notification) {
        guard let win = note.object as? NSWindow, win === center else { return }
        updateOpenWindowRoles(openWindowRoles | (1 << 2))
    }

    func retireNotice(_ token: Int) {
        guard token == noticeToken else { return }
        guard let win = noticeWindow, win.isVisible else {
            updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
            return
        }
        if win.isKeyWindow || win.frame.insetBy(dx: 38, dy: 38).contains(NSEvent.mouseLocation) {
            later(0.5) { [weak self] in self?.retireNotice(token) }
        } else {
            updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
            send(17)
        }
    }

    private func ensureCachedKvmBlinkImages() -> (on: NSImage, off: NSImage) {
        if let cachedKvmBlinkImages { return cachedKvmBlinkImages }
        let pair = (
            on: MenuBarIcon.image(for: .online, transferProgress: nil, kvmCrossingActive: true, kvmArrowVisible: true),
            off: MenuBarIcon.image(for: .online, transferProgress: nil, kvmCrossingActive: true, kvmArrowVisible: false)
        )
        cachedKvmBlinkImages = pair
        return pair
    }

    private func startKvmBlinkTimer() {
        stopKvmBlinkTimer()
        let timer = Timer(timeInterval: Self.kvmBlinkInterval, repeats: true) { [weak self] firedTimer in
            MainActor.assumeIsolated {
                guard let self, self.kvmBlinkTimer === firedTimer, !isShuttingDown else { return }
                guard let button = self.status?.button else {
                    self.stopKvmBlinkTimer()
                    return
                }
                self.kvmArrowBlinkOn.toggle()
                button.alphaValue = self.kvmArrowBlinkOn ? 1.0 : 0.42
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        kvmBlinkTimer = timer
    }

    private func stopKvmBlinkTimer() {
        kvmBlinkTimer?.invalidate()
        kvmBlinkTimer = nil
        kvmArrowBlinkOn = true
        if let button = status?.button, button.alphaValue != 1.0 {
            button.alphaValue = 1.0
        }
    }

    @MainActor
    func refreshStatusBarIcon(rustStatus: UInt32? = nil) {
        if let rustStatus { lastRustStatus = rustStatus }
        guard let b = status?.button else {
            stopKvmBlinkTimer()
            lastStatusBarIconSignature = nil
            return
        }
        let visualState: MenuBarVisualState
        let transferProgress: Double?
        let kvmCrossingActive: Bool

        switch lastRustStatus {
        case 1:
            visualState = .online
            transferProgress = 0.5
            kvmCrossingActive = false
        case 3:
            visualState = .online
            transferProgress = nil
            kvmCrossingActive = true
        case 2, 4:
            visualState = .partial
            transferProgress = nil
            kvmCrossingActive = false
        default:
            visualState = md_ipc_is_connected() ? .online : .offline
            transferProgress = nil
            kvmCrossingActive = false
        }

        if !b.title.isEmpty { b.title = "" }
        if b.imagePosition != .imageOnly { b.imagePosition = .imageOnly }
        if b.toolTip != "MiDisplay" { b.toolTip = "MiDisplay" }

        if kvmCrossingActive && transferProgress == nil && !isShuttingDown {
            let frames = ensureCachedKvmBlinkImages()
            if b.image !== frames.on {
                b.image = frames.on
            }
            lastStatusBarIconSignature = .kvmBlinking
            if kvmBlinkTimer == nil {
                kvmArrowBlinkOn = true
                if b.alphaValue != 1.0 { b.alphaValue = 1.0 }
                startKvmBlinkTimer()
            }
        } else {
            stopKvmBlinkTimer()
            let progressBucket = transferProgress.map { Int((min(max($0, 0.08), 1.0) * 100.0).rounded()) }
            let nextSignature = StatusBarIconSignature.normal(visualState, progressBucket)
            if lastStatusBarIconSignature != nextSignature {
                b.image = MenuBarIcon.image(
                    for: visualState,
                    transferProgress: transferProgress,
                    kvmCrossingActive: false
                )
                lastStatusBarIconSignature = nextSignature
            }
        }
    }

    func updateIcon(_ value: UInt32) {
        MainActor.assumeIsolated { refreshStatusBarIcon(rustStatus: value) }
    }

    func entry(_ label: String, _ selector: Selector, _ key: String = "", tag: Int = 0) -> NSMenuItem {
        let item = NSMenuItem(title: label, action: selector, keyEquivalent: key)
        item.target = self
        item.tag = tag
        return item
    }

    @objc func route(_ sender: NSMenuItem) {
        openCenterPage(sender.tag)
    }

    @objc func quitUiOnly() {
        send(6)
    }

    @objc func quitEngineAndUi() {
        _ = md_ipc_request_daemon_stop()
        later(0.08) { send(6) }
    }

    func contextMenu() -> NSMenu {
        let menu = NSMenu(title: "MiDisplay")
        menu.autoenablesItems = false
        menu.addItem(entry("快捷面板", #selector(toggle), "1"))
        menu.addItem(entry("控制中心", #selector(route(_:)), ","))
        menu.addItem(entry("外观与主题", #selector(route(_:)), tag: 8))
        menu.addItem(entry("关于 MiDisplay", #selector(route(_:)), tag: 11))
        menu.addItem(.separator())
        menu.addItem(entry("退出界面（后台服务继续运行）", #selector(quitUiOnly), "q"))
        menu.addItem(entry("完全退出 MiDisplay 服务", #selector(quitEngineAndUi)))
        return menu
    }

    @objc func editAction(_ sender: NSMenuItem) {
        let actions = ["copy:", "paste:", "selectAll:"]
        NSApp.keyWindow?.firstResponder?.tryToPerform(Selector(actions[sender.tag]), with: sender)
    }

    @objc func closeCurrent() {
        if panel?.isKeyWindow == true { outside() } else { (NSApp.keyWindow ?? center)?.performClose(nil) }
    }

    @objc func minimizeCenter() { center?.performMiniaturize(nil) }

    func configureMenu() {
        let bar = NSMenu()
        bar.autoenablesItems = false
        let appItem = NSMenuItem()
        bar.addItem(appItem)
        appItem.submenu = contextMenu()
        let edit = NSMenu(title: "编辑")
        edit.autoenablesItems = false
        for (tag, pair) in [("复制", "c"), ("粘贴", "v"), ("全选", "a")].enumerated() {
            edit.addItem(entry(pair.0, #selector(editAction(_:)), pair.1, tag: tag))
        }
        let editItem = NSMenuItem()
        bar.addItem(editItem)
        editItem.submenu = edit
        let screens = NSMenu(title: "屏幕")
        screens.autoenablesItems = false
        screens.addItem(entry("显示器选项…", #selector(displayOptions), "d"))
        screens.addItem(entry("连接与修复…", #selector(connectionTools)))
        let screensItem = NSMenuItem()
        bar.addItem(screensItem)
        screensItem.submenu = screens
        let windows = NSMenu(title: "窗口")
        windows.autoenablesItems = false
        windows.addItem(entry("最小化", #selector(minimizeCenter), "m"))
        windows.addItem(entry("关闭", #selector(closeCurrent), "w"))
        let item = NSMenuItem()
        bar.addItem(item)
        item.submenu = windows
        NSApp.mainMenu = bar
    }

    @objc func connectionTools() {
        outside()
        send(2)
        send(22)
    }

    @objc func displayOptions() {
        outside()
        send(2)
        send(21)
    }

    @objc func clickStatus() {
        if let e = NSApp.currentEvent, e.type == .rightMouseUp || e.modifierFlags.contains(.control) {
            outside()
            if let b = status?.button {
                contextMenu().popUp(positioning: nil, at: NSPoint(x: 0, y: b.bounds.maxY), in: b)
            }
        } else {
            toggle()
        }
    }

    private func startIpcAdapter() {
        let cfg = launchOptions.configDir
        let ep = launchOptions.endpoint
        if let ep, !ep.isEmpty {
            let ok: Bool = ep.withCString { epPtr in
                if let cfg, !cfg.isEmpty {
                    return cfg.withCString { cfgPtr in md_ipc_start_with_endpoint(cfgPtr, epPtr) }
                }
                return md_ipc_start_with_endpoint(nil, epPtr)
            }
            uiLog("md_ipc_start_with_endpoint ok=\(ok)")
        } else {
            let ok: Bool
            if let cfg, !cfg.isEmpty {
                ok = cfg.withCString { cfgPtr in md_ipc_start(cfgPtr) }
            } else {
                ok = md_ipc_start(nil)
            }
            uiLog("md_ipc_start ok=\(ok)")
        }
    }

    func startHost(_ count: Int) {
        NSWorkspace.shared.notificationCenter.addObserver(
            self,
            selector: #selector(syncOverlayMaterials),
            name: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification,
            object: nil
        )

        if !automatic {
            installSignalHandlers()
            ensureParentEngineRunningIfStandalone()
            startIpcAdapter()
        }

        if !automatic || mode == "--smoke" || mode == "--idle" {
            let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
            status = item
            updateIcon(0)
            if !automatic {
                configureMenu()
            }
            item.button?.sendAction(on: [.leftMouseUp, .rightMouseUp])
            item.button?.target = self
            item.button?.action = #selector(clickStatus)
            if let m = NSEvent.addLocalMonitorForEvents(
                matching: [.leftMouseDown, .rightMouseDown, .keyDown],
                handler: { [weak self] e in
                    guard let self else { return e }
                    if e.type == .keyDown {
                        if let window = e.window, window != self.center && window != self.panel && !self.owned.contains(window) {
                            return e
                        }
                        if e.modifierFlags.contains(.command) && e.charactersIgnoringModifiers == "1" {
                            self.toggle()
                            return nil
                        }
                        if e.keyCode == 53 && self.modal == 30 { send(18, 0); return nil }
                        if e.keyCode == 53, let window = e.window, window == self.panel, self.modal == 0 {
                            return e
                        }
                        if e.keyCode == 53, let window = e.window, window == self.center,
                           (self.activeCenterPage == 1 || self.activeCenterPage == 7),
                           self.modal == 0, self.panel?.isVisible != true {
                            return e
                        }
                        if e.keyCode == 53 {
                            send(18, 0)
                            self.outside()
                            send(9)
                            return nil
                        }
                        if e.modifierFlags.contains(.command) && e.charactersIgnoringModifiers == "q" {
                            send(6)
                            return nil
                        }
                    } else if e.window != self.panel && e.window != self.status?.button?.window {
                        self.outside()
                    }
                    return e
                }
            ) {
                monitors.append(m)
            }
            lifecycle.addObserver(
                self, selector: #selector(suspend), name: NSWorkspace.willSleepNotification, object: nil
            )
            lifecycle.addObserver(
                self, selector: #selector(suspend), name: NSWorkspace.activeSpaceDidChangeNotification, object: nil
            )
        }

        uiLog("ready displays=\(count) surface=\(launchOptions.surface ?? "default") trayOnly=\(launchOptions.trayOnly)")

        if let surface = launchOptions.surface {
            switch surface {
            case "panel": send(1)
            case "synergy": openCenterPage(3)
            case "audio": openCenterPage(7)
            case "preferences": openCenterPage(10)
            default: send(2)
            }
            return
        }
        if launchOptions.trayOnly {
            return
        }
        if mode == "--center" || ["--smoke", "--gallery", "--showcase", "--exercise"].contains(mode) {
            send(2)
        } else if mode == "--panel" || ["--bench", "--cold", "--cycles", "--idle"].contains(mode) {
            send(1)
        } else {
            // Direct user launch of MiDisplayUI.app opens Control Center immediately.
            send(2)
        }
    }

    @objc func suspend() {
        hudToken += 1
        removePanelOutsideMonitor()
        send(5)
    }

    func outside() {
        removePanelOutsideMonitor()
        if panel?.isVisible == true { send(7) }
    }

    @objc func toggle() {
        if panel?.isVisible == true { outside() } else { send(1) }
    }

    func rename(_ name: String, _ screenKey: UInt32) {
        guard let win = center, let parent = win.contentView else { return }
        editor?.removeFromSuperview()
        let field = NSTextField(frame: NSRect(
            x: parent.bounds.midX - 184,
            y: parent.bounds.midY - 35,
            width: 286,
            height: 26
        ))
        field.autoresizingMask = [.minXMargin, .maxXMargin, .minYMargin, .maxYMargin]
        field.isBordered = false
        field.drawsBackground = false
        field.focusRingType = .none
        field.usesSingleLineMode = true
        field.font = NSFont.systemFont(ofSize: 14)
        field.textColor = darkOverlays ? .white : .black
        field.stringValue = name
        field.target = self
        field.action = #selector(saveName)
        editingScreen = screenKey
        editor = field
        parent.addSubview(field)
        win.makeFirstResponder(field)
        field.selectText(nil)
    }

    @objc func saveName() {
        guard let field = editor else { return }
        let trimmed = field.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed.count <= 16 else {
            NSSound.beep()
            field.selectText(nil)
            return
        }
        MainActor.assumeIsolated {
            if let json = NativeUiCommandEnricher.makeRenameCommandJson(key: editingScreen, name: trimmed) {
                submitCommandData(json)
            }
        }
        send(18, 0)
    }

    @objc func syncLights() {
        guard let win = center, !win.styleMask.contains(.fullScreen) else { return }
        for (i, t) in [NSWindow.ButtonType.closeButton, .miniaturizeButton, .zoomButton].enumerated() {
            guard let b = win.standardWindowButton(t), let parent = b.superview else { continue }
            let pos = parent.convert(
                NSPoint(x: CGFloat(29 + 20 * i), y: win.frame.height - 25), from: nil
            )
            b.setFrameOrigin(NSPoint(x: pos.x - b.frame.width / 2, y: pos.y - b.frame.height / 2))
        }
    }

    private func setOverlayAppearance(_ value: UInt32) {
        let soft = (value & 128) != 0
        let dark = (value & 256) != 0
        guard softControls != soft || darkOverlays != dark else { return }
        softControls = soft
        darkOverlays = dark
        syncOverlayMaterials()
    }

    @objc private func syncOverlayMaterials() {
        if let view = hudContent { syncOverlayMaterial(3, view) }
        if let view = noticeContent { syncOverlayMaterial(16, view) }
    }

    private func syncOverlayMaterial(_ role: UInt32, _ view: NSView) {
        guard let parent = view.superview else { return }
        let existing = parent.subviews.first { $0.identifier?.rawValue == "MiDisplayGlass" }
        let display = NSWorkspace.shared
        guard !softControls, !display.accessibilityDisplayShouldReduceTransparency,
              !display.accessibilityDisplayShouldIncreaseContrast else {
            existing?.removeFromSuperview()
            return
        }
        let appearance = NSAppearance(named: darkOverlays ? .darkAqua : .aqua)
        if let existing {
            existing.appearance = appearance
            return
        }
        let size = role == 3 ? NSSize(width: 356, height: 68) : NSSize(width: 347, height: 77)
        let blur = NSVisualEffectView(frame: NSRect(
            x: view.frame.midX - size.width / 2,
            y: view.frame.midY - size.height / 2,
            width: size.width,
            height: size.height
        ))
        blur.identifier = NSUserInterfaceItemIdentifier("MiDisplayGlass")
        blur.appearance = appearance
        blur.material = role == 3 ? .hudWindow : .popover
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.wantsLayer = true
        blur.layer?.cornerRadius = role == 3 ? 34 : 21
        blur.layer?.masksToBounds = true
        parent.addSubview(blur, positioned: .below, relativeTo: view)
    }

    func configure(_ role: UInt32, _ view: NSView, _ index: UInt32) {
        guard let win = view.window else { return }
        owned.add(win)
        let winId = ObjectIdentifier(win)
        if windowCloseObservers[winId] == nil {
            let token = NotificationCenter.default.addObserver(
                forName: NSWindow.willCloseNotification,
                object: win,
                queue: .main
            ) { [weak self] note in
                guard let self else { return }
                if let obs = self.windowCloseObservers.removeValue(forKey: winId) {
                    NotificationCenter.default.removeObserver(obs)
                }
                if role == 1 {
                    self.removePanelOutsideMonitor()
                } else if role == 2, let closedWin = note.object as? NSWindow {
                    NotificationCenter.default.removeObserver(self, name: NSWindow.didResizeNotification, object: closedWin)
                    NotificationCenter.default.removeObserver(self, name: NSWindow.didMiniaturizeNotification, object: closedWin)
                    NotificationCenter.default.removeObserver(self, name: NSWindow.didDeminiaturizeNotification, object: closedWin)
                }
                self.updateOpenWindowRoles(self.openWindowRoles & ~(1 << role))
            }
            windowCloseObservers[winId] = token
        }
        updateOpenWindowRoles(openWindowRoles | (1 << role))

        if role != 2 {
            win.isOpaque = false
            win.backgroundColor = .clear
            win.hasShadow = role == 1
            win.hidesOnDeactivate = false
            win.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        }
        if role == 3 || role == 16 {
            if role == 3 { hudContent = view } else { noticeContent = view }
            syncOverlayMaterial(role, view)
        }
        switch role {
        case 1:
            panel = win
            installPanelOutsideMonitor()
            if let safe = win.screen?.visibleFrame {
                win.setContentSize(NSSize(width: min(348, safe.width), height: min(556, safe.height - 4)))
            }
            if let button = status?.button, let anchor = button.window, let screen = anchor.screen {
                let r = anchor.convertToScreen(button.convert(button.bounds, to: nil))
                let safe = screen.visibleFrame
                win.setFrameTopLeftPoint(NSPoint(
                    x: max(safe.minX, min(safe.maxX - win.frame.width, r.midX - win.frame.width / 2)),
                    y: safe.maxY - 4
                ))
            }
        case 2:
            if center !== win {
                NotificationCenter.default.addObserver(
                    self, selector: #selector(syncLights), name: NSWindow.didResizeNotification, object: win
                )
                NotificationCenter.default.addObserver(
                    self, selector: #selector(handleCenterDidMiniaturize(_:)), name: NSWindow.didMiniaturizeNotification, object: win
                )
                NotificationCenter.default.addObserver(
                    self, selector: #selector(handleCenterDidDeminiaturize(_:)), name: NSWindow.didDeminiaturizeNotification, object: win
                )
            }
            center = win
            syncLights()
            win.titlebarAppearsTransparent = true
            win.titleVisibility = .hidden
            win.titlebarSeparatorStyle = .none
            win.minSize = NSSize(width: 962, height: 570)
            later(0.12) { [weak self] in self?.syncLights() }
            if !automatic {
                outside()
                if win.isMiniaturized { win.deminiaturize(nil) }
            }
        case 16:
            noticeWindow = win
            placeNotice()
            noticeToken += 1
            let token = noticeToken
            later(4.8) { [weak self] in self?.retireNotice(token) }
        case 3:
            let fallbackScreen = NSScreen.screens.first {
                NSMouseInRect(NSEvent.mouseLocation, $0.frame, false)
            } ?? NSScreen.main ?? NSScreen.screens.first
            if let screen = fallbackScreen {
                let frame = screen.visibleFrame
                win.setFrameOrigin(NSPoint(
                    x: round(frame.midX - win.frame.width / 2),
                    y: round(frame.minY + 108 - win.frame.height / 2)
                ))
            }
            hud = win
            win.ignoresMouseEvents = true
            hudToken += 1
            let token = hudToken
            later(1.55) { [weak self] in
                if self?.hudToken == token {
                    send(8)
                }
            }
        case 4:
            if index == 0 { firstRuler = win }
            win.ignoresMouseEvents = automatic
            if let screen = win.screen {
                win.setFrame(screen.frame, display: true)
            }
            if !automatic {
                win.level = .screenSaver
                win.makeKeyAndOrderFront(nil)
            }
        default:
            break
        }
        if !automatic && (role == 2 || role == 1) {
            NSApp.activate(ignoringOtherApps: true)
            win.makeKeyAndOrderFront(nil)
            if role == 1 { placeNotice() }
        } else if mode != "--bench" && mode != "--cold" && mode != "--cycles" && mode != "--gallery" {
            win.orderFrontRegardless()
        }
    }

    func event(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
        switch event {
        case 100:
            startHost(Int(value))
        case 101:
            isShuttingDown = true
            for source in signalSources { source.cancel() }
            signalSources.removeAll()
            stopKvmBlinkTimer()
            cachedKvmBlinkImages = nil
            md_ipc_stop()
            releaseUiLock()
            removePanelOutsideMonitor()
            windowCloseObservers.values.forEach { NotificationCenter.default.removeObserver($0) }
            windowCloseObservers.removeAll()
            openWindowRoles = 0
            lifecycle.removeObserver(self)
            monitors.forEach(NSEvent.removeMonitor)
            monitors.removeAll()
            if let status {
                NSStatusBar.system.removeStatusItem(status)
                self.status = nil
            }
            uiLog("quit")
        case 102:
            switch value {
            case 5:
                removePanelOutsideMonitor()
                updateOpenWindowRoles(0)
            case 7:
                removePanelOutsideMonitor()
                updateOpenWindowRoles(openWindowRoles & ~(1 << 1))
            case 8:
                updateOpenWindowRoles(openWindowRoles & ~(1 << 3))
            case 9:
                updateOpenWindowRoles(openWindowRoles & ~(1 << 4))
            case 17:
                updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
            default:
                break
            }
            if value == 9 && !automatic { center?.makeKeyAndOrderFront(nil) }
        case 110:
            if let win = center {
                if value == 1 && !win.styleMask.contains(.fullScreen) {
                    enteredFull = true
                    win.toggleFullScreen(nil)
                }
                if value == 0 && enteredFull {
                    enteredFull = false
                    if win.styleMask.contains(.fullScreen) { win.toggleFullScreen(nil) }
                }
            }
        case 113:
            saveName()
        case 111:
            modal = value
            if value != 30, let field = editor {
                field.removeFromSuperview()
                editor = nil
                center?.makeFirstResponder(center?.contentView?.subviews.first)
            }
        case 106:
            setOverlayAppearance(value)
            if !automatic {
                _ = md_ipc_save_prefs(value)
            }
        case 107:
            updateIcon(value)
        case 114:
            let newPage = Int(value)
            if activeCenterPage != newPage {
                activeCenterPage = newPage
                reportUiState()
            }
        default:
            break
        }
    }

    private func installSignalHandlers() {
        for sig in [SIGINT, SIGTERM, SIGHUP] {
            signal(sig, SIG_IGN)
            let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
            source.setEventHandler {
                send(6)
            }
            source.resume()
            signalSources.append(source)
        }
    }
}

private let maxCommandJsonBytes: UInt32 = 20 * 1024
private let host = ThinGPUIHost()

private func forwardUrlToEngine(_ url: URL) {
    guard let parentAppURL = resolveParentEngineAppURL() else { return }
    let cfg = NSWorkspace.OpenConfiguration()
    cfg.activates = false
    NSWorkspace.shared.open([url], withApplicationAt: parentAppURL, configuration: cfg)
}

private func bridge(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
    precondition(Thread.isMainThread)
    if event == 122, value > 0, value <= 8192, let p = UnsafeRawPointer(bitPattern: raw) {
        let data = Data(bytes: p, count: Int(value))
        DispatchQueue.main.async {
            guard let s = String(data: data, encoding: .utf8),
                  let url = URL(string: s),
                  let scheme = url.scheme?.lowercased(),
                  ["midisplay", "monitorswitch"].contains(scheme) else { return }
            forwardUrlToEngine(url)
        }
        return
    }
    if event == 120, value > 0, value <= maxCommandJsonBytes, let p = UnsafeRawPointer(bitPattern: raw) {
        let payload = Data(bytes: p, count: Int(value))
        // Dispatch out of Rust's GPUI callback borrow before running any native modal dialog.
        CFRunLoopPerformBlock(CFRunLoopGetMain(), CFRunLoopMode.defaultMode.rawValue) {
            MainActor.assumeIsolated {
                let enriched = NativeUiCommandEnricher.processInteractiveCommand(payload)
                submitCommandData(enriched)
            }
        }
        CFRunLoopWakeUp(CFRunLoopGetMain())
        return
    }
    if event == 109, let ptr = UnsafePointer<CChar>(bitPattern: raw) {
        let name = String(cString: ptr)
        DispatchQueue.main.async { host.rename(name, value) }
        return
    }
    if (1...4).contains(event) || event == 16, let ptr = UnsafeRawPointer(bitPattern: raw) {
        let view = Unmanaged<NSView>.fromOpaque(ptr).takeUnretainedValue()
        DispatchQueue.main.async { host.configure(event, view, value) }
    } else if event == 101 {
        host.event(event, raw, value)
    } else {
        DispatchQueue.main.async { host.event(event, raw, value) }
    }
}

acquireUiSingleInstanceLock()
uiLog("start mode=\(mode) surface=\(launchOptions.surface ?? "default") tray=\(launchOptions.trayOnly)")
md_run(bridge)
