import AppKit

// GPUI must create NSApplication and own its delegate. No NSApp access before ready.
let start = DispatchTime.now().uptimeNanoseconds
func log(_ text: String) {
  FileHandle.standardError.write(
    Data("G2 \((DispatchTime.now().uptimeNanoseconds-start)/1000)us \(text)\n".utf8))
}
func send(_ command: UInt32, _ argument: UInt32 = 0) {
  if !md_request(command, argument) { log("rejected \(command)") }
}
func later(_ delay: Double, _ f: @escaping () -> Void) {
  DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: f)
}
let mode = CommandLine.arguments.dropFirst().first ?? "--manual"
let automatic = mode != "--manual" && mode != "--showcase" && mode != "--exercise"
guard
  [
    "--manual", "--showcase", "--exercise", "--bench", "--cold", "--smoke", "--idle", "--cycles",
    "--gallery",
  ].contains(mode)
else {
  exit(2)
}
final class Host: NSObject {
  var status: NSStatusItem?
  weak var panel: NSWindow?
  weak var center: NSWindow?
  weak var hud: NSWindow?
  let owned = NSHashTable<NSWindow>.weakObjects()
  var monitors = [Any]()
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
  func updateIcon(_ value: UInt32) {
    let states = ["在线", "传输中", "已暂停", "跨屏控制", "已锁定"]
    let names = ["display", "arrow.down.circle", "pause.circle", "arrow.left.and.right", "lock"]
    let i = Int(value)
    guard states.indices.contains(i), let b = status?.button else { return }
    b.title = " G2"
    b.imagePosition = .imageLeft
    b.image = NSImage(systemSymbolName: names[i], accessibilityDescription: states[i])
    b.toolTip = "MiDisplay G2 · 模拟设备 · " + states[i]
  }
  func entry(_ label: String, _ selector: Selector, _ key: String = "", tag: Int = 0) -> NSMenuItem
  {
    let i = NSMenuItem(title: label, action: selector, keyEquivalent: key)
    i.target = self
    i.tag = tag
    return i
  }
  @objc func route(_ sender: NSMenuItem) {
    outside()
    send(12, UInt32(sender.tag))
    send(2)
  }
  @objc func quitPreview() { send(6) }
  @objc func fallback() {
    let url = URL(fileURLWithPath: "/Applications/MiDisplay.app")
    if NSWorkspace.shared.runningApplications.contains(where: { $0.bundleURL == url }) {
      send(6)
      return
    }
    NSWorkspace.shared.openApplication(at: url, configuration: .init()) { app, error in
      DispatchQueue.main.async { if app != nil { send(6) } else { NSSound.beep() } }
    }
  }
  func contextMenu() -> NSMenu {
    let menu = NSMenu(title: "MiDisplay G2")
    menu.autoenablesItems = false
    menu.addItem(entry("快捷面板", #selector(toggle), "1"))
    menu.addItem(entry("控制中心", #selector(route(_:)), ","))
    menu.addItem(entry("外观与主题", #selector(route(_:)), tag: 8))
    menu.addItem(entry("关于 MiDisplay", #selector(route(_:)), tag: 11))
    menu.addItem(.separator())
    menu.addItem(entry("返回已安装版本", #selector(fallback)))
    menu.addItem(entry("退出 MiDisplay G2", #selector(quitPreview), "q"))
    return menu
  }
  @objc func editAction(_ sender: NSMenuItem) {
    let actions = ["copy:", "paste:", "selectAll:"]
    NSApp.keyWindow?.firstResponder?.tryToPerform(Selector(actions[sender.tag]), with: sender)
  }
  @objc func closeCurrent() {
    if panel?.isKeyWindow == true { outside() } else { center?.performClose(nil) }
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
    let windows = NSMenu(title: "窗口")
    windows.autoenablesItems = false
    windows.addItem(entry("最小化", #selector(minimizeCenter), "m"))
    windows.addItem(entry("关闭", #selector(closeCurrent), "w"))
    let item = NSMenuItem()
    bar.addItem(item)
    item.submenu = windows
    NSApp.mainMenu = bar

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
    if !automatic || mode == "--smoke" || mode == "--idle" {
      let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
      status = item
      updateIcon(1)
      if !automatic {
        if let url = Bundle.main.url(forResource: "AppLogo-Mac", withExtension: "png") {
          NSApp.applicationIconImage = NSImage(contentsOf: url)
        }
        configureMenu()
        if let v = prefs.object(forKey: "appearance-v1") as? NSNumber { send(13, v.uint32Value) }
      }
      item.button?.sendAction(on: [.leftMouseUp, .rightMouseUp])
      item.button?.target = self
      item.button?.action = #selector(clickStatus)
      if !automatic,
        let m = NSEvent.addGlobalMonitorForEvents(
          matching: [.leftMouseDown, .rightMouseDown],
          handler: { [weak self] _ in
            self?.outside()
          })
      {
        monitors.append(m)
      }
      if let m = NSEvent.addLocalMonitorForEvents(
        matching: [.leftMouseDown, .rightMouseDown, .keyDown],
        handler: { [weak self] e in
          guard let self else { return e }
          if e.type == .keyDown {
            if e.modifierFlags.contains(.command) && e.charactersIgnoringModifiers == "1" {
              self.toggle()
              return nil
            }
            if e.keyCode == 53 {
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
    }
    log("ready displays=\(count) main=\(Thread.isMainThread)")
    focusPID = NSWorkspace.shared.frontmostApplication?.processIdentifier
    if mode == "--idle" {
      send(1)
      return
    }
    send(["--smoke", "--gallery", "--showcase", "--exercise"].contains(mode) ? 2 : 1)
  }
  @objc func suspend() {
    hudToken += 1
    send(5)
  }
  func outside() { if panel?.isVisible == true { send(7) } }
  @objc func toggle() { if panel?.isVisible == true { outside() } else { send(1) } }
  func configure(_ role: UInt32, _ view: NSView) {
    guard let win = view.window else {
      check(false, "native view detached")
      return
    }
    owned.add(win)
    if role != 2 {
      win.isOpaque = false
      win.backgroundColor = .clear
      win.hasShadow = role == 1
      win.hidesOnDeactivate = false
      win.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
    }
    switch role {
    case 1:
      panel = win
      if let safe = win.screen?.visibleFrame {
        win.setContentSize(NSSize(width: min(388, safe.width), height: min(620, safe.height - 4)))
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
      center = win
      win.minSize = NSSize(width: 962, height: 570)
      if !automatic {
        outside()
        NSApp.setActivationPolicy(.regular)
        win.titlebarAppearsTransparent = true
        win.titleVisibility = .hidden
        if win.isMiniaturized { win.deminiaturize(nil) }
      }
    case 3:
      hud = win
      win.ignoresMouseEvents = true
      hudToken += 1
      let token = hudToken
      later(1.55) { [weak self] in if self?.hudToken == token { send(8) } }
    case 4:
      win.ignoresMouseEvents = automatic
      if let screen = win.screen,
        let number = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber
      {
        displays.insert(number.uint32Value)
        win.setFrame(screen.frame, display: true)
        check(win.frame.equalTo(screen.frame), "edge bounds")
      }
      if !automatic { later(10) { [weak win] in if win?.isVisible == true { send(9) } } }
    default: break
    }
    if !automatic && (role == 2 || role == 1) {
      NSApp.activate(ignoringOtherApps: true)
      win.makeKeyAndOrderFront(nil)
    } else if mode != "--bench" && mode != "--cold" && mode != "--cycles" && mode != "--gallery" {
      win.orderFrontRegardless()
    }
    log(
      "window=\(role) size=\(win.frame.size) scale=\(win.backingScaleFactor) visible=\(win.isVisible) key=\(win.isKeyWindow) passthrough=\(win.ignoresMouseEvents)"
    )
  }
  func capture() {
    let n = UInt32(loops)
    if n == 5 { send(15) }
    send(12, n % 12)
    send(14, n % 3)
    send(13, 60 | (15 << 9) | ((n % 4) << 7))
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
    if mode == "--showcase" && role == 2 && loops == 0 {
      loops += 1
      log("showcase ready")
    }
    if mode == "--exercise" {
      later(0.25) { [self] in
        if role == 2 {
          check(center?.isVisible == true, "center visible")
          check(NSApp.mainMenu?.items.count ?? 0 >= 3, "application menu")
          check(status?.button?.toolTip?.contains("传输中") == true, "status label")
          status?.button?.performClick(nil)
        } else {
          check(panel?.isVisible == true, "status opens panel")
          check(panel?.isKeyWindow == true, "panel accepts keyboard")
          testKey("\t", 48)
          later(0.08) { [self] in testKey("\t", 48) }
          later(0.16) { [self] in testKey("\r", 36) }
          later(0.32) { [self] in
            check(activeTab == 1, "keyboard selects collaboration")
            let saved = center
            route(contextMenu().items[2])
            later(0.35) { [self] in
              check(
                center === saved && center?.isVisible == true && panel?.isVisible != true,
                "menu route reuses center")
              send(6)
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
    if mode == "--idle" {
      send(7)
      later(0.25) { log("hidden begin") }
      later(601) {
        log("hidden end")
        send(6)
      }
      return
    }
    if mode == "--cycles" {
      loops += 1
      send(7)
      return
    }
    if mode == "--bench" || mode == "--cold" {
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
      check(panel?.contentView?.bounds.size == NSSize(width: 388, height: 620), "panel dimensions")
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
      lifecycle.removeObserver(self)
      monitors.forEach(NSEvent.removeMonitor)
      if let status { NSStatusBar.system.removeStatusItem(status) }
      log("quit failures=\(failures)")
    case 102:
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
    case 106:
      if !automatic { prefs.set(Int(value), forKey: "appearance-v1") }
    case 107: updateIcon(value)
    case 108: activeTab = value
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
let host = Host()
func bridge(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
  precondition(Thread.isMainThread)
  if (1...4).contains(event), let ptr = UnsafeRawPointer(bitPattern: raw) {
    let view = Unmanaged<NSView>.fromOpaque(ptr).takeUnretainedValue()
    // Window operations may synchronously dispatch events. Defer out of Rust's App borrow.
    DispatchQueue.main.async { host.configure(event, view) }
  } else if event == 101 {
    host.event(event, raw, value)
  } else {
    DispatchQueue.main.async { host.event(event, raw, value) }
  }
}

log("start \(mode)")
if automatic || mode == "--exercise" {
  later(mode == "--idle" ? 605 : 40) {
    host.check(false, "watchdog")
    send(6)
  }
}
md_run(bridge)
