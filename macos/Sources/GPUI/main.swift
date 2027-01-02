import AppKit
import Darwin

// GPUI must create NSApplication and own its delegate. No NSApp access before ready.
let start = DispatchTime.now().uptimeNanoseconds
func log(_ text: String) {
  FileHandle.standardError.write(
    Data("MiDisplay \((DispatchTime.now().uptimeNanoseconds - start) / 1000)us \(text)\n".utf8))
}
func send(_ command: UInt32, _ argument: UInt32 = 0) {
  if Thread.isMainThread {
    if command == 12 {
      host.activeCenterPage = Int(argument)
    }
    if command == 1 || command == 2 {
      MainActor.assumeIsolated { hardware?.publishIfPending() }
    }
  }
  if !md_request(command, argument) {
    log("rejected \(command)")
    if command == 6 {
      DispatchQueue.main.async {
        if !md_request(6, 0) {
          NSApp.terminate(nil)
        }
      }
    }
  }
}
func later(_ delay: Double, _ f: @escaping () -> Void) {
  DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: f)
}

let launchOptions: DaemonLaunchOptions = {
  do {
    return try DaemonLaunchOptions.parse(
      arguments: CommandLine.arguments,
      environment: ProcessInfo.processInfo.environment
    )
  } catch {
    FileHandle.standardError.write(Data("MiDisplay 启动参数错误: \(error)\n".utf8))
    exit(2)
  }
}()
let mode: String = launchOptions.guiMode
let automatic = launchOptions.isAutomaticGuiMode
let bootKey = "gpui.arm64.unfinishedLaunch"
let launchedKey = "MiDisplay.hasLaunchedBefore"
@MainActor var hardware: DisplaySession?

@_silgen_name("flock")
private func posixFlock(_ fd: Int32, _ operation: Int32) -> Int32

var instanceLockFd: Int32 = -1
var isShuttingDown = false

func releaseInstanceLock() {
  let fd = instanceLockFd
  guard fd >= 0 else { return }
  instanceLockFd = -1
  _ = posixFlock(fd, LOCK_UN)
  _ = Darwin.close(fd)
}

func acquireSingleInstanceLock(options: DaemonLaunchOptions = launchOptions) {
  _ = AppLogger.shared
  let lockURL = options.instanceLockURL()
  let lockDir = lockURL.deletingLastPathComponent()
  try? FileManager.default.createDirectory(at: lockDir, withIntermediateDirectories: true)
  let lockPath = lockURL.path

  let fd = Darwin.open(lockPath, O_CREAT | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR)
  guard fd >= 0 else {
    AppLogger.shared.warning("无法打开单实例锁文件 \(lockPath) (errno=\(errno))，继续启动")
    return
  }

  for attempt in 0...15 {
    if posixFlock(fd, LOCK_EX | LOCK_NB) == 0 {
      _ = Darwin.ftruncate(fd, 0)
      _ = Darwin.lseek(fd, 0, SEEK_SET)
      let pidBytes = Array("\(getpid())\n".utf8)
      pidBytes.withUnsafeBytes { raw in
        if let base = raw.baseAddress {
          _ = Darwin.write(fd, base, raw.count)
        }
      }
      instanceLockFd = fd
      Darwin.atexit { releaseInstanceLock() }
      return
    }

    let err = errno
    if err == EWOULDBLOCK || err == EAGAIN {
      if attempt < 15 {
        Darwin.usleep(100_000)
        continue
      }
      _ = Darwin.lseek(fd, 0, SEEK_SET)
      var buffer = [UInt8](repeating: 0, count: 64)
      let readCount = Darwin.read(fd, &buffer, buffer.count - 1)
      let existingPid: pid_t
      if readCount > 0,
         let text = String(bytes: buffer.prefix(readCount), encoding: .utf8)?
           .trimmingCharacters(in: .whitespacesAndNewlines),
         let parsed = pid_t(text)
      {
        existingPid = parsed
      } else {
        existingPid = 0
      }

      // 纯无头 --daemon 或隔离 --config-dir 实例绝不激活其他 GUI 实例，避免干扰桌面焦点
      if !options.isDaemon && !options.isIsolatedConfigDir {
        if let identifier = Bundle.main.bundleIdentifier {
          let running = NSRunningApplication.runningApplications(withBundleIdentifier: identifier)
            .filter { $0.processIdentifier != getpid() && !$0.isTerminated }
          let target = running.first(where: { $0.processIdentifier == existingPid }) ?? running.first
          target?.activate(options: [.activateIgnoringOtherApps])
        } else if existingPid > 0, existingPid != getpid() {
          NSRunningApplication(processIdentifier: existingPid)?
            .activate(options: [.activateIgnoringOtherApps])
        }
      }

      AppLogger.shared.info("检测到已有运行中实例 (pid=\(existingPid), daemon=\(options.isDaemon))，退出重复启动")
      AppLogger.shared.flush()
      _ = Darwin.close(fd)
      exit(0)
    }

    AppLogger.shared.warning("尝试获取单实例锁异常 (errno=\(err))，继续启动")
    _ = Darwin.close(fd)
    return
  }
}

final class GPUIHost: NSObject {
  var status: NSStatusItem?
  weak var panel: NSWindow?
  weak var center: NSWindow?
  weak var hud: NSWindow?
  weak var noticeWindow: NSWindow?
  private weak var hudContent: NSView?
  private weak var noticeContent: NSView?
  // Mirror Model::prefs bits 7 and 8, including changes while a popup is visible.
  private var softControls = false
  private var darkOverlays = false
  private enum StatusBarIconSignature: Equatable {
    case normal(MenuBarVisualState, Int?)
    case kvmSteadyOn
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

  deinit {
    stopKvmBlinkTimer()
    cachedKvmBlinkImages = nil
  }

  func updateOpenWindowRoles(_ newRoles: UInt32) {
    guard openWindowRoles != newRoles else { return }
    openWindowRoles = newRoles
    MainActor.assumeIsolated {
      hardware?.setOpenWindowRoles(newRoles)
      refreshDiscoveryVisibility()
    }
  }

  // Stop the UI-only discovery boost while the center is hidden or covered.
  // Scans and paired-device discovery have their own independent policy.
  @objc func refreshDiscoveryVisibility() {
    let visible = (openWindowRoles & (1 << 2)) != 0 && center?.isVisible == true
      && center?.isMiniaturized == false && center?.occlusionState.contains(.visible) == true
    MainActor.assumeIsolated { hardware?.state.peerLink.setDiscoveryActiveForUi(visible) }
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
    MainActor.assumeIsolated { hardware?.publishIfPending() }
    send(12, UInt32(page))
    send(2)
  }

  func placeNotice() {
    guard let win = noticeWindow, let screen = win.screen ?? NSScreen.main else { return }
    let safe = screen.visibleFrame
    var x = safe.maxX - win.frame.width
    var y = safe.maxY - win.frame.height
    if let panel, panel.isVisible, panel.screen == screen,
       panel.frame.intersects(NSRect(x: x, y: y, width: win.frame.width, height: win.frame.height))
    {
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
    MainActor.assumeIsolated { hardware?.publishIfPending() }
  }

  func retireNotice(_ token: Int) {
    guard token == noticeToken else { return }
    guard let win = noticeWindow, win.isVisible else {
      MainActor.assumeIsolated { hardware?.banner = nil }
      updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
      return
    }
    if win.isKeyWindow || win.frame.insetBy(dx: 38, dy: 38).contains(NSEvent.mouseLocation) {
      later(0.5) { [weak self] in self?.retireNotice(token) }
    } else {
      MainActor.assumeIsolated { hardware?.banner = nil }
      updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
      send(17)
    }
  }
  weak var firstRuler: NSWindow?
  var dragObserved = false
  let owned = NSHashTable<NSWindow>.weakObjects()
  var monitors = [Any]()
  var modal: UInt32 = 0
  var editingGeneration: UInt32?
  var enteredFull = false
  var noticeToken = 0
  var hudToken = 0
  let lifecycle = mode == "--smoke" ? NotificationCenter() : NSWorkspace.shared.notificationCenter
  var resumed = false
  var testedOutside = false
  var waitingForDismissal = false
  var loops = 0
  var displays = Set<CGDirectDisplayID>()
  var focusPID: pid_t?
  var expected = 0
  var failures = 0
  func check(_ ok: Bool, _ label: String) {
    if !ok { failures += 1 }
    log("\(ok ? "pass" : "FAIL") \(label)")
  }
  let prefs = UserDefaults.standard

  private func ensureCachedKvmBlinkImages() -> (on: NSImage, off: NSImage) {
    if let cachedKvmBlinkImages {
      return cachedKvmBlinkImages
    }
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
    let kvmCursorLockedOnPeer: Bool

    if let state = hardware?.state {
      visualState = state.menuBarVisualState
      if let active = state.clipboardSync.activeTransfer, active.phase.isOngoing {
        transferProgress = active.fraction
      } else if lastRustStatus == 1 {
        transferProgress = 0.5
      } else {
        transferProgress = nil
      }
      kvmCrossingActive = state.softKvm.isCrossingActive || lastRustStatus == 3
      kvmCursorLockedOnPeer = state.softKvm.isCursorLockedOnPeer
    } else {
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
        visualState = .online
        transferProgress = nil
        kvmCrossingActive = false
      }
      kvmCursorLockedOnPeer = false
    }

    if !b.title.isEmpty { b.title = "" }
    if b.imagePosition != .imageOnly { b.imagePosition = .imageOnly }
    if b.toolTip != "MiDisplay" { b.toolTip = "MiDisplay" }

    if kvmCrossingActive && kvmCursorLockedOnPeer && transferProgress == nil && !isShuttingDown {
      stopKvmBlinkTimer()
      if b.alphaValue != 1.0 { b.alphaValue = 1.0 }
      let frames = ensureCachedKvmBlinkImages()
      if b.image !== frames.on {
        b.image = frames.on
      }
      lastStatusBarIconSignature = .kvmSteadyOn
    } else if kvmCrossingActive && !kvmCursorLockedOnPeer && transferProgress == nil && !isShuttingDown {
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

  func entry(_ label: String, _ selector: Selector, _ key: String = "", tag: Int = 0) -> NSMenuItem
  {
    let i = NSMenuItem(title: label, action: selector, keyEquivalent: key)
    i.target = self
    i.tag = tag
    return i
  }
  @objc func route(_ sender: NSMenuItem) {
    openCenterPage(sender.tag)
  }
  @objc func quitApp() { send(6) }

  func contextMenu() -> NSMenu {
    let menu = NSMenu(title: "MiDisplay")
    menu.autoenablesItems = false
    menu.addItem(entry("快捷面板", #selector(toggle), "1"))
    menu.addItem(entry("控制中心", #selector(route(_:)), ","))
    menu.addItem(entry("外观与主题", #selector(route(_:)), tag: 8))
    menu.addItem(entry("关于 MiDisplay", #selector(route(_:)), tag: 11))
    menu.addItem(.separator())
    menu.addItem(entry("退出 MiDisplay", #selector(quitApp), "q"))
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
    // Untargeted menu items can reenter GPUI's menu validator with no registered action.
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
    screens.addItem(entry("复制兼容性报告", #selector(copyDisplayReport)))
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
  @MainActor @objc func connectionTools() {
    outside()
    send(2)
    send(22)
  }
  @MainActor @objc func copyDisplayReport() {
    _ = hardware?.state.copySanitizedCompatibilityReportToPasteboard()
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
  func startHost(_ count: Int) {
    expected = count
    NSWorkspace.shared.notificationCenter.addObserver(
      self, selector: #selector(syncOverlayMaterials),
      name: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification, object: nil)
    MainActor.assumeIsolated {
      hardware = DisplaySession()
      hardware?.start()
      if ProcessInfo.processInfo.environment["MIDISPLAY_VERIFY_VIEWS"] == "1" {
        later(7) {
          MainActor.assumeIsolated {
            hardware?.displayPreview("亮度预览", 56, false, false, nil)
            hardware?.notify(2, "通知预览", "检查显示器连接", page: 1)
          }
        }
        later(7.6) { [weak self] in
          self?.check(self?.hud?.ignoresMouseEvents == true && self?.hud?.isKeyWindow == false, "HUD passthrough")
        }
        later(9.2) { [weak self] in
          self?.check(self?.hud?.isVisible != true, "HUD retired")
          send(17)
          send(12, 10)
        }
        for (i, page) in [0, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 2].enumerated() {
          later(1.5 + Double(i) * 0.4) {
            log("verify page=\(page)")
            send(12, UInt32(page))
          }
        }
      }
    }
    if !automatic || mode == "--smoke" || mode == "--idle" {
      let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
      status = item
      updateIcon(0)
      prefs.removeObject(forKey: bootKey)
      if !automatic {
        configureMenu()
        if let v = prefs.object(forKey: "appearance-v1") as? NSNumber {
          setOverlayAppearance(v.uint32Value)
          send(13, v.uint32Value)
        }
      }
      item.button?.sendAction(on: [.leftMouseUp, .rightMouseUp])
      item.button?.target = self
      item.button?.action = #selector(clickStatus)
      if let m = NSEvent.addLocalMonitorForEvents(
        matching: [.leftMouseDown, .rightMouseDown, .keyDown],
        handler: { [weak self] e in
          guard let self else { return e }
          if e.type == .keyDown {
            if e.keyCode == 53 && MainActor.assumeIsolated({
              guard let cal = hardware?.state.screenCalibration, cal.isActive else { return false }
              cal.handleSingleEscapeExit()
              return true
            }) { return nil }
            if e.window == self.center && MainActor.assumeIsolated({ hardware?.recordKey(e) == true }) { return nil }
            if let window = e.window, window != self.center && window != self.panel && !self.owned.contains(window) {
              return e
            }
            if e.modifierFlags.contains(.command) && e.charactersIgnoringModifiers == "1" {
              self.toggle()
              return nil
            }
            if e.keyCode == 53 && self.modal == 30 { send(18, 0); return nil }
            // Let the tray close its own popover before dismissing the window.
            if e.keyCode == 53, let window = e.window, window == self.panel, self.modal == 0 {
              return e
            }
            // GPUI dismisses the topmost display/audio menu or inspector
            // first. With no overlay it handles the ordinary Escape path.
            if e.keyCode == 53, let window = e.window, window == self.center,
              (self.activeCenterPage == 1 || self.activeCenterPage == 7),
              self.modal == 0, self.panel?.isVisible != true
            {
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
        })
      {
        monitors.append(m)
      }
      lifecycle.addObserver(
        self, selector: #selector(suspend), name: NSWorkspace.willSleepNotification, object: nil)
      lifecycle.addObserver(
        self, selector: #selector(suspend), name: NSWorkspace.activeSpaceDidChangeNotification,
        object: nil)
    } else {
      prefs.removeObject(forKey: bootKey)
    }

    Task { @MainActor in
      hardware?.state.startDeferredServices()
    }

    log("ready displays=\(count) main=\(Thread.isMainThread)")
    focusPID = NSWorkspace.shared.frontmostApplication?.processIdentifier
    if mode == "--idle" {
      send(1)
      return
    }
    if mode == "--center" || ["--smoke", "--gallery", "--showcase", "--exercise"].contains(mode) {
      send(2)
      return
    }
    if mode == "--panel" || ["--bench", "--cold", "--cycles"].contains(mode) {
      send(1)
      return
    }
    // 默认无参生产启动：静默驻留菜单栏，仅首次安装且无既有显示器配置时弹一次引导窗口
    let hasLaunchedBefore = prefs.bool(forKey: launchedKey)
    let hasExistingDisplays = MainActor.assumeIsolated {
      guard let st = hardware?.state else { return false }
      return !st.controllers.isEmpty || !st.externalControllers.isEmpty
    }
    if !hasLaunchedBefore {
      prefs.set(true, forKey: launchedKey)
      if !hasExistingDisplays {
        send(2)
      }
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
  @objc func toggle() { if panel?.isVisible == true { outside() } else { send(1) } }
  var editor: NSTextField?
  var editingScreen: UInt32 = 0
  func rename(_ name: String, _ i: UInt32) {
    guard let win = center, let parent = win.contentView else { return }
    editor?.removeFromSuperview()
    let field = NSTextField(frame: NSRect(x: parent.bounds.midX - 184, y: parent.bounds.midY - 35,
                                         width: 286, height: 26))
    field.autoresizingMask = [.minXMargin, .maxXMargin, .minYMargin, .maxYMargin]
    field.isBordered = false
    field.drawsBackground = false
    field.focusRingType = .none
    field.usesSingleLineMode = true
    field.font = NSFont.systemFont(ofSize: 14)
    field.textColor = (prefs.integer(forKey: "appearance-v1") & 256) != 0 ? .white : .black
    field.stringValue = name
    field.target = self
    field.action = #selector(saveName)
    editingGeneration = MainActor.assumeIsolated { hardware?.generation }
    editingScreen = i
    editor = field
    parent.addSubview(field)
    win.makeFirstResponder(field)
    field.selectText(nil)
  }
  @objc func saveName() {
    guard let field = editor else { return }
    let value = field.stringValue
    if MainActor.assumeIsolated({ editingGeneration == hardware?.generation && hardware?.rename(editingScreen, value) == true }) {
      send(18, 0)
    } else {
      NSSound.beep()
      field.selectText(nil)
    }
  }
  @objc func syncLights() {
    guard let win = center, !win.styleMask.contains(.fullScreen) else { return }
    for (i, t) in [NSWindow.ButtonType.closeButton, .miniaturizeButton, .zoomButton].enumerated() {
      guard let b = win.standardWindowButton(t), let parent = b.superview else { continue }
      let pos = parent.convert(
        NSPoint(x: CGFloat(29 + 20 * i), y: win.frame.height - 25), from: nil)
      b.setFrameOrigin(NSPoint(x: pos.x - b.frame.width / 2, y: pos.y - b.frame.height / 2))
    }
  }
  private func setOverlayAppearance(_ value: UInt32) {
    let soft = value & 128 != 0
    let dark = value & 256 != 0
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
    let blur = NSVisualEffectView(frame: NSRect(x: view.frame.midX - size.width / 2,
      y: view.frame.midY - size.height / 2, width: size.width, height: size.height))
    blur.identifier = NSUserInterfaceItemIdentifier("MiDisplayGlass")
    blur.appearance = appearance
    blur.material = role == 3 ? .hudWindow : .popover
    blur.blendingMode = .behindWindow
    blur.state = .active
    blur.wantsLayer = true
    blur.layer?.cornerRadius = role == 3 ? 34 : 21
    blur.layer?.masksToBounds = true
    parent.addSubview(blur, positioned: .below, relativeTo: view)
    log("glass role=\(role) size=\(size)")
  }

  func configure(_ role: UInt32, _ view: NSView, _ index: UInt32) {
    guard let win = view.window else {
      check(false, "native view detached")
      return
    }
    MainActor.assumeIsolated { hardware?.publishIfPending() }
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
          NotificationCenter.default.removeObserver(
            self, name: NSWindow.didChangeOcclusionStateNotification, object: closedWin)
          NotificationCenter.default.removeObserver(self, name: NSWindow.didMiniaturizeNotification, object: closedWin)
          NotificationCenter.default.removeObserver(
            self, name: NSWindow.didDeminiaturizeNotification, object: closedWin)
        } else if role == 3 {
          MainActor.assumeIsolated {
            hardware?.level = nil
            hardware?.targetScreen = nil
          }
        } else if role == 16 {
          MainActor.assumeIsolated {
            hardware?.banner = nil
          }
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
        win.setFrameTopLeftPoint(
          NSPoint(
            x: max(safe.minX, min(safe.maxX - win.frame.width, r.midX - win.frame.width / 2)),
            y: safe.maxY - 4))
      }
    case 2:
      if center !== win {
        NotificationCenter.default.addObserver(
          self, selector: #selector(syncLights), name: NSWindow.didResizeNotification, object: win)
        NotificationCenter.default.addObserver(
          self, selector: #selector(refreshDiscoveryVisibility),
          name: NSWindow.didChangeOcclusionStateNotification, object: win)
        NotificationCenter.default.addObserver(
          self, selector: #selector(handleCenterDidMiniaturize(_:)),
          name: NSWindow.didMiniaturizeNotification, object: win)
        NotificationCenter.default.addObserver(
          self, selector: #selector(handleCenterDidDeminiaturize(_:)),
          name: NSWindow.didDeminiaturizeNotification, object: win)
      }
      center = win
      refreshDiscoveryVisibility()
      syncLights()
      win.titlebarAppearsTransparent = true
      win.titleVisibility = .hidden
      win.titlebarSeparatorStyle = .none
      later(0.12) { [weak win] in
        guard let win, let content = win.contentView else { return }
        self.syncLights()
        let buttons = [NSWindow.ButtonType.closeButton, .miniaturizeButton, .zoomButton].compactMap
        { win.standardWindowButton($0) }.map { v -> String in
          let rect = v.convert(v.bounds, to: nil)
          return String(format: "%.1f,%.1f", rect.midX, win.frame.height - rect.midY)
        }
        log(
          "integrated=\(win.styleMask.contains(.fullSizeContentView)) content=\(content.bounds.size) lights=\(buttons)"
        )
      }
      win.minSize = NSSize(width: 962, height: 570)
      if !automatic {
        outside()
        MainActor.assumeIsolated { hardware?.state.applyDockPolicy() }
        win.titlebarAppearsTransparent = true
        win.titleVisibility = .hidden
        if win.isMiniaturized { win.deminiaturize(nil) }
      }
    case 16:
      noticeWindow = win
      placeNotice()
      noticeToken += 1
      let token = noticeToken
      later(4.8) { [weak self] in self?.retireNotice(token) }
    case 3:
      MainActor.assumeIsolated {
        let matchedScreen: NSScreen? = hardware?.targetScreen.flatMap { id in
          NSScreen.screens.first {
            ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == id
          }
        }
        let fallbackScreen = NSScreen.screens.first {
          NSMouseInRect(NSEvent.mouseLocation, $0.frame, false)
        } ?? NSScreen.main ?? NSScreen.screens.first
        if let screen = matchedScreen ?? fallbackScreen {
          let frame = screen.visibleFrame
          win.setFrameOrigin(NSPoint(
            x: round(frame.midX - win.frame.width / 2),
            y: round(frame.minY + 108 - win.frame.height / 2)
          ))
        }
      }
      hud = win
      win.ignoresMouseEvents = true
      hudToken += 1
      let token = hudToken
      later(1.55) { [weak self] in
        if self?.hudToken == token {
          MainActor.assumeIsolated {
            hardware?.level = nil
            hardware?.targetScreen = nil
          }
          send(8)
        }
      }
    case 4:
      if index == 0 { firstRuler = win }
      win.ignoresMouseEvents = automatic
      if let screen = win.screen,
        let number = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber
      {
        displays.insert(number.uint32Value)
        win.setFrame(screen.frame, display: true)
        check(win.frame.equalTo(screen.frame), "edge bounds")
      }
      if !automatic {
        win.level = mode == "--exercise" ? .floating : .screenSaver
        win.makeKeyAndOrderFront(nil)
      }
    default: break
    }
    if !automatic && (role == 2 || role == 1) {
      NSApp.activate(ignoringOtherApps: true)
      win.makeKeyAndOrderFront(nil)
      if role == 1 { placeNotice() }
    } else if mode != "--bench" && mode != "--cold" && mode != "--cycles" && mode != "--gallery" {
      win.orderFrontRegardless()
    }
    log(
      "window=\(role) size=\(win.frame.size) scale=\(win.backingScaleFactor) visible=\(win.isVisible) key=\(win.isKeyWindow) passthrough=\(win.ignoresMouseEvents)"
    )
  }
  func capture() {
    let n = UInt32(loops)
    let flat = ProcessInfo.processInfo.environment["MIDISPLAY_G2_FLAT"] == "1"
    if n == 5 || (flat && n == 6) { send(15) }
    send(12, n % 12)
    send(14, n % 3)
    send(13, 60 | (15 << 9) | (flat ? 0 : ((n % 4) << 7)))
    later(0.18) { send(10, n + 1) }
  }
  var activeTab: UInt32 = 0
  func testKey(_ key: String, _ code: UInt16) {
    guard let panel else { return }
    for kind in [NSEvent.EventType.keyDown, .keyUp] {
      if let e = NSEvent.keyEvent(
        with: kind, location: .zero, modifierFlags: [],
        timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: panel.windowNumber,
        context: nil, characters: key, charactersIgnoringModifiers: key, isARepeat: false,
        keyCode: code)
      {
        panel.sendEvent(e)
      }
    }
  }
  func groupReady(_ role: UInt32) {
    if (mode == "--showcase" || mode == "--center") && role == 2 && loops == 0 {
      loops += 1
      if CommandLine.arguments.contains("--listen") { send(12, 7); send(15) }
      log("showcase ready")
    }
    if mode == "--exercise" {
      later(0.25) { [self] in
        if role == 4 {
          guard let window = firstRuler else { check(false, "first ruler"); send(6); return }
          let box = window.frame
          func mouse(_ type: NSEvent.EventType, _ dy: CGFloat) {
            let p = NSPoint(x: box.width - 29, y: box.height / 2 - dy)
            if let event = NSEvent.mouseEvent(with: type, location: p, modifierFlags: [],
              timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber,
              context: nil, eventNumber: 1, clickCount: 1, pressure: 1) {
              window.sendEvent(event)
            }
          }
          mouse(.leftMouseDown, 0)
          later(0.08) { mouse(.leftMouseDragged, 48) }
          later(0.16) { mouse(.leftMouseUp, 48) }
          later(0.32) { [self] in
            check(dragObserved, "edge grip drag updates shared layout")
            send(9)
            later(0.22) { [self] in
              check(firstRuler?.isVisible != true && center?.isVisible == true, "calibration closed")
              send(6)
            }
          }
        } else if role == 2 {
          check(center?.isVisible == true, "center visible")
          check(NSApp.mainMenu?.items.count ?? 0 >= 3, "application menu")
          check(status?.button?.toolTip == "MiDisplay", "status label")
          updateIcon(3)
          check(
            kvmBlinkTimer != nil && kvmArrowBlinkOn
              && cachedKvmBlinkImages != nil
              && status?.button?.image === cachedKvmBlinkImages?.on,
            "kvm blink starts on crossing"
          )
          updateIcon(1)
          check(kvmBlinkTimer == nil, "kvm blink pauses on transfer")
          updateIcon(3)
          check(
            kvmBlinkTimer != nil && kvmArrowBlinkOn,
            "kvm blink resumes after transfer"
          )
          updateIcon(0)
          check(
            kvmBlinkTimer == nil && kvmArrowBlinkOn,
            "kvm blink stops when idle"
          )
          status?.button?.performClick(nil)
        } else {
          check(panel?.isVisible == true, "status opens panel")
          check(panel?.isKeyWindow == true, "panel accepts keyboard")
          testKey("\t", 48)
          later(0.08) { [self] in testKey("\t", 48) }
          later(0.16) { [self] in testKey("\t", 48) }
          later(0.24) { [self] in testKey("\r", 36) }
          later(0.40) { [self] in
            check(activeTab == 1, "keyboard selects clipboard")
            let saved = center
            route(contextMenu().items[2])
            later(0.35) { [self] in
              check(
                center === saved && center?.isVisible == true && panel?.isVisible != true,
                "menu route reuses center")
              guard let window = center else { send(6); return }
              window.setContentSize(NSSize(width: 1000, height: 700))
              later(0.18) { [self] in
                let buttons = [NSWindow.ButtonType.closeButton, .miniaturizeButton, .zoomButton]
                  .compactMap { window.standardWindowButton($0) }
                let aligned = buttons.enumerated().allSatisfy { index, button in
                  let r = button.convert(button.bounds, to: nil)
                  return abs(r.midX - CGFloat(29 + 20 * index)) < 0.5
                    && abs(window.frame.height - r.midY - 25) < 0.5
                }
                check(buttons.count == 3 && aligned && window.titlebarAppearsTransparent
                  && window.contentView?.bounds.size == window.frame.size,
                  "integrated traffic lights after resize")
                send(4)
              }
            }
          }
        }
      }
      return
    }
    if mode == "--gallery" {
      if role == 2 { send(1) } else { capture() }
      return
    }
    if mode == "--idle" && role == 1 {
      send(7)
      later(0.25) { log("hidden begin") }
      later(601) {
        log("hidden end")
        send(6)
      }
      return
    }
    if mode == "--cycles" && role == 1 {
      loops += 1
      send(7)
      return
    }
    if role == 1 && (mode == "--bench" || mode == "--cold") {
      loops += 1
      if loops < (mode == "--cold" ? 1 : 100) {
        send(7)
        send(1)
      } else {
        send(5)
        later(0.1) { send(6) }
      }
      return
    }
    guard mode == "--smoke" else { return }
    switch role {
    case 2: send(1)
    case 1:
      if resumed {
        check(panel?.isVisible == true, "menu action after simulated sleep")
        send(5)
        return
      }
      if !testedOutside {
        testedOutside = true
        waitingForDismissal = true
        outside()
        return
      }
      check(panel?.contentView?.bounds.size == NSSize(width: 348, height: 556), "panel dimensions")
      send(3)
    case 3:
      check(hud?.ignoresMouseEvents == true && hud?.isKeyWindow == false, "HUD passthrough")
      send(4)
    case 4:
      check(
        displays.count == expected && expected >= 2,
        "distinct screens \(displays.count)/\(expected)")
      check(
        NSWorkspace.shared.frontmostApplication?.processIdentifier == focusPID,
        "no foreground change")
      later(0.22) { send(10) }
    default: break
    }
  }
  func event(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
    switch event {
    case 100: startHost(Int(value))
    case 101:
      isShuttingDown = true
      stopKvmBlinkTimer()
      cachedKvmBlinkImages = nil
      releaseInstanceLock()
      removePanelOutsideMonitor()
      windowCloseObservers.values.forEach { NotificationCenter.default.removeObserver($0) }
      windowCloseObservers.removeAll()
      openWindowRoles = 0
      MainActor.assumeIsolated {
        hardware?.stop()
        hardware = nil
      }
      lifecycle.removeObserver(self)
      monitors.forEach(NSEvent.removeMonitor)
      monitors.removeAll()
      if let status {
        NSStatusBar.system.removeStatusItem(status)
        self.status = nil
      }
      log("quit failures=\(failures)")
    case 102:
      switch value {
      case 5:
        removePanelOutsideMonitor()
        updateOpenWindowRoles(0)
        MainActor.assumeIsolated {
          hardware?.level = nil
          hardware?.targetScreen = nil
          hardware?.banner = nil
        }
      case 7:
        removePanelOutsideMonitor()
        updateOpenWindowRoles(openWindowRoles & ~(1 << 1))
      case 8:
        updateOpenWindowRoles(openWindowRoles & ~(1 << 3))
        MainActor.assumeIsolated {
          hardware?.level = nil
          hardware?.targetScreen = nil
        }
      case 9:
        updateOpenWindowRoles(openWindowRoles & ~(1 << 4))
      case 17:
        updateOpenWindowRoles(openWindowRoles & ~(1 << 16))
        MainActor.assumeIsolated {
          hardware?.banner = nil
        }
      default:
        break
      }
      if value == 9 && !automatic { center?.makeKeyAndOrderFront(nil) }
      if mode == "--cycles" && value == 7 {
        if loops % 25 == 0 {
          later(1) { [self] in
            let count = owned.allObjects.count
            log("settled cycles=\(loops) retained=\(count)")
            later(0.25) { [self] in send(loops == 100 ? 6 : 1) }
          }
        } else {
          send(1)
        }
      }
      if mode == "--smoke" && value == 7 && waitingForDismissal {
        waitingForDismissal = false
        later(0.06) { [self] in
          check(panel?.isVisible != true, "outside dismissal handler")
          toggle()
        }
      }
      if mode == "--smoke" && value == 5 {
        later(0.15) { [self] in
          check(owned.allObjects.allSatisfy { !$0.isVisible }, "windows retired")
          if !resumed {
            resumed = true
            toggle()
            return
          }
          log("smoke failures=\(failures)")
          send(6)
        }
      }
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
    case 112: dragObserved = value != 0
    case 113: saveName()
    case 111:
      modal = value
      if value != 30, let field = editor {
        field.removeFromSuperview()
        editor = nil
        center?.makeFirstResponder(center?.contentView?.subviews.first)
      }
    case 106:
      setOverlayAppearance(value)
      if !automatic { prefs.set(Int(value), forKey: "appearance-v1") }
    case 107: updateIcon(value)
    case 108:
      activeTab = value
    case 114:
      let newPage = Int(value)
      let changed = activeCenterPage != newPage
      activeCenterPage = newPage
      if changed && (newPage == 7 || newPage == 3 || newPage == 4 || newPage == 10 || newPage == 11) {
        MainActor.assumeIsolated { hardware?.schedule(source: .windowPresent) }
      }
    case 103:
      if mode == "--gallery" {
        loops += 1
        if loops < 12 { capture() } else { send(6) }
        return
      }
      send(9)
      send(7)
      later(1.65) { [self] in
        check(hud?.isVisible != true && center?.isVisible == true, "HUD timeout preserves center")
        // Exercise only this host's notification observer. Never put the computer to sleep.
        lifecycle.post(name: NSWorkspace.willSleepNotification, object: nil)
      }
    case 104:
      check(false, "open \(value)")
      send(6)
    case 105: groupReady(value)
    default: break
    }
  }
}
// A full set of 32 display labels can exceed the usual 4 KiB command limit.
private let maxCommandJsonBytes: UInt32 = 20 * 1024
let host = GPUIHost()
func bridge(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
  precondition(Thread.isMainThread)
  if event == 122, value > 0, value <= 8192, let p = UnsafeRawPointer(bitPattern: raw) {
    let data = Data(bytes: p, count: Int(value))
    MainRunLoopDispatcher.performOnMainRunLoop {
      guard let s = String(data: data, encoding: .utf8), let url = URL(string: s),
        let scheme = url.scheme?.lowercased(), ["midisplay", "monitorswitch"].contains(scheme)
      else { return }
      hardware?.state.handleOpenURL(url)
    }
    return
  }
  if event == 120, value > 0, value <= maxCommandJsonBytes, let p = UnsafeRawPointer(bitPattern: raw) {
    let payload = Data(bytes: p, count: Int(value))
    MainRunLoopDispatcher.performOnMainRunLoop { hardware?.accept(payload) }
    return
  }
  if event == 109, let ptr = UnsafePointer<CChar>(bitPattern: raw) {
    let name = String(cString: ptr)
    DispatchQueue.main.async { host.rename(name, value) }
    return
  }
  if (1...4).contains(event) || event == 16, let ptr = UnsafeRawPointer(bitPattern: raw) {
    let view = Unmanaged<NSView>.fromOpaque(ptr).takeUnretainedValue()
    // Window operations may synchronously dispatch events. Defer out of Rust's App borrow.
    DispatchQueue.main.async { host.configure(event, view, value) }
  } else if event == 101 {
    host.event(event, raw, value)
  } else {
    DispatchQueue.main.async { host.event(event, raw, value) }
  }
}

acquireSingleInstanceLock(options: launchOptions)
if launchOptions.isDaemon {
  log("start --daemon noLanBind=\(launchOptions.noLanBind) configDir=\(launchOptions.configDir ?? "default")")
  MainActor.assumeIsolated {
    HeadlessDaemonHost.run(options: launchOptions, releaseLock: releaseInstanceLock)
  }
  exit(0)
}
if !automatic {
  let defaults = UserDefaults.standard
  let attempts = defaults.integer(forKey: bootKey)
  if attempts >= 2 {
    AppLogger.shared.warning("检测到连续 \(attempts) 次未完成启动，继续正常初始化")
  }
  defaults.set(attempts + 1, forKey: bootKey)
}
log("start \(mode)")
if automatic || mode == "--exercise" {
  later(mode == "--idle" ? 605 : 40) {
    host.check(false, "watchdog")
    send(6)
  }
}
md_run(bridge)
