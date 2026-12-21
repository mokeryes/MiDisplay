import AppKit

// GPUI must create NSApplication and own its delegate. No NSApp access before ready.
let start = DispatchTime.now().uptimeNanoseconds
func log(_ text: String) {
  FileHandle.standardError.write(
    Data("\(g3 ? "G9" : "G2") \((DispatchTime.now().uptimeNanoseconds-start)/1000)us \(text)\n".utf8))
}
func send(_ command: UInt32, _ argument: UInt32 = 0) {
  if !md_request(command, argument) { log("rejected \(command)") }
}
func later(_ delay: Double, _ f: @escaping () -> Void) {
  DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: f)
}
#if GPUI_G3
let mode: String = {
  let profile = ProcessInfo.processInfo.environment["MIDISPLAY_PROFILE"] ?? ""
  return ["cold","bench","cycles","idle"].contains(profile) ? "--" + profile : "--showcase"
}()
let bootKey = "gpui.arm64.unfinishedLaunch"
let g3 = true
@MainActor var hardware: DisplaySession?
#else
let g3 = false
let mode = CommandLine.arguments.dropFirst().first ?? "--manual"
#endif
let automatic = mode != "--manual" && mode != "--showcase" && mode != "--exercise"
guard
  [
    "--manual", "--showcase", "--exercise", "--bench", "--cold", "--smoke", "--idle", "--cycles",
    "--gallery",
  ].contains(mode)
else {
  exit(2)
}
final class GPUIHost: NSObject {
  var status: NSStatusItem?
  weak var panel: NSWindow?
  weak var center: NSWindow?
  weak var hud: NSWindow?
  weak var noticeWindow:NSWindow?
  func placeNotice(){
    guard let win=noticeWindow,let screen=win.screen ?? NSScreen.main else{return}
    let safe=screen.visibleFrame
    var x=safe.maxX-win.frame.width
    var y=safe.maxY-win.frame.height
    if let panel, panel.isVisible,panel.screen==screen, panel.frame.intersects(NSRect(x:x,y:y,width:win.frame.width,height:win.frame.height)){
      if panel.frame.minX>=safe.minX+win.frame.width{x=panel.frame.minX-win.frame.width}
      else{y=max(safe.minY,panel.frame.minY-win.frame.height)}
    }
    win.setFrameOrigin(NSPoint(x:x,y:y))
  }
  func retireNotice(_ token:Int){
    guard token==noticeToken,let win=noticeWindow,win.isVisible else{return}
    if win.isKeyWindow || win.frame.insetBy(dx:38,dy:38).contains(NSEvent.mouseLocation) {
      later(0.5){[weak self] in self?.retireNotice(token)}
    }else{send(17)}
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
  func updateIcon(_ value: UInt32) {
    let states = ["在线", "传输中", "已暂停", "跨屏控制", "已锁定"]
    let names = ["display", "arrow.down.circle", "pause.circle", "arrow.left.and.right", "lock"]
    let i = Int(value)
    guard states.indices.contains(i), let b = status?.button else { return }
    b.title = g3 ? " G9" : " G2"
    b.imagePosition = .imageLeft
    b.image = NSImage(systemSymbolName: names[i], accessibilityDescription: states[i])
    b.toolTip = g3 ? "MiDisplay G9" : "MiDisplay G2 · 模拟设备 · " + states[i]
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
    #if GPUI_G3
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath:"/bin/sh")
    proc.arguments = ["-c","while kill -0 $1 2>/dev/null; do sleep .2; done; /usr/bin/open /Applications/MiDisplay.app","fallback",String(getpid())]
    do { try proc.run(); send(6) } catch { NSSound.beep() }
    return
    #else
    let url = URL(fileURLWithPath: "/Applications/MiDisplay.app")
    if NSWorkspace.shared.runningApplications.contains(where: { $0.bundleURL == url }) {
      send(6)
      return
    }
    NSWorkspace.shared.openApplication(at: url, configuration: .init()) { app, error in
      DispatchQueue.main.async { if app != nil { send(6) } else { NSSound.beep() } }
    }
    #endif
  }
  func contextMenu() -> NSMenu {
    let menu = NSMenu(title: g3 ? "MiDisplay G9" : "MiDisplay G2")
    menu.autoenablesItems = false
    menu.addItem(entry("快捷面板", #selector(toggle), "1"))
    menu.addItem(entry("控制中心", #selector(route(_:)), ","))
    menu.addItem(entry("外观与主题", #selector(route(_:)), tag: 8))
    menu.addItem(entry("关于 MiDisplay", #selector(route(_:)), tag: 11))
    menu.addItem(.separator())
    menu.addItem(entry("返回已安装版本", #selector(fallback)))
    menu.addItem(entry(g3 ? "退出 MiDisplay G9" : "退出 MiDisplay G2", #selector(quitPreview), "q"))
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
    #if GPUI_G3
    let screens = NSMenu(title: "屏幕")
    screens.autoenablesItems = false
    screens.addItem(entry("显示器选项…", #selector(displayOptions), "d"))
    screens.addItem(entry("连接与修复…", #selector(connectionTools)))
    screens.addItem(entry("复制兼容性报告", #selector(copyDisplayReport)))
    let screensItem = NSMenuItem()
    bar.addItem(screensItem)
    screensItem.submenu = screens
    #endif
    let windows = NSMenu(title: "窗口")
    windows.autoenablesItems = false
    windows.addItem(entry("最小化", #selector(minimizeCenter), "m"))
    windows.addItem(entry("关闭", #selector(closeCurrent), "w"))
    let item = NSMenuItem()
    bar.addItem(item)
    item.submenu = windows
    NSApp.mainMenu = bar

  }
  #if GPUI_G3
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
  #endif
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
    #if GPUI_G3
    MainActor.assumeIsolated {
      hardware = DisplaySession()
      hardware?.start()
      if ProcessInfo.processInfo.environment["MIDISPLAY_VERIFY_VIEWS"] == "1" {
        later(7) {
          MainActor.assumeIsolated {
            hardware?.displayPreview("亮度预览", 56, false, false, nil)
            hardware?.notify(2,"通知预览","检查显示器连接",page:1)
          }
        }
        later(7.6) { [weak self] in
          self?.check(self?.hud?.ignoresMouseEvents == true && self?.hud?.isKeyWindow == false, "HUD passthrough")
        }
        later(9.2) { [weak self] in
          self?.check(self?.hud?.isVisible != true, "HUD retired")
          send(17)
          send(12,10)
        }
        for (i,page) in [0,1,3,4,5,6,7,8,9,10,11,2].enumerated() {
          later(1.5 + Double(i)*0.4) {
            log("verify page=\(page)")
            send(12,UInt32(page))
          }
        }
      }
    }
    #endif
    if !automatic || mode == "--smoke" || mode == "--idle" {
      let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
      status = item
      updateIcon(g3 ? 0 : 1)
      if !automatic {
        if let url = Bundle.main.url(forResource: "AppLogo-Mac", withExtension: "png") {
          NSApp.applicationIconImage = NSImage(contentsOf: url)
        }
        if let url = Bundle.main.url(forResource: "NotoSansSC-400", withExtension: "ttf") {
          CTFontManagerRegisterFontsForURL(url as CFURL, .process, nil)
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
            #if GPUI_G3
            if e.keyCode == 53 && MainActor.assumeIsolated({
              guard let cal=hardware?.state.screenCalibration, cal.isActive else { return false }
              cal.handleSingleEscapeExit()
              return true
            }) { return nil }
            if e.window == self.center && MainActor.assumeIsolated({ hardware?.recordKey(e) == true }) { return nil }
            #endif
            if let window = e.window, window != self.center && window != self.panel && !self.owned.contains(window) {
              return e
            }
            if e.modifierFlags.contains(.command) && e.charactersIgnoringModifiers == "1" {
              self.toggle()
              return nil
            }
            if e.keyCode == 53 && self.modal == 30 { send(18,0); return nil }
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
    field.font = NSFont(name: "NotoSansSC-Regular", size: 14) ?? .systemFont(ofSize:14)
    field.textColor = (prefs.integer(forKey: "appearance-v1") & 256) != 0 ? .white : .black
    field.stringValue = name
    field.target = self
    field.action = #selector(saveName)
    #if GPUI_G3
    editingGeneration = MainActor.assumeIsolated { hardware?.generation }
    #endif
    editingScreen = i
    editor = field
    parent.addSubview(field)
    win.makeFirstResponder(field)
    field.selectText(nil)
  }
  @objc func saveName() {
    guard let field = editor else { return }
    let value = field.stringValue.trimmingCharacters(in:.whitespacesAndNewlines)
    guard !value.isEmpty && value.count <= 16 && value.utf8.count <= 64 else {
      NSSound.beep(); field.selectText(nil); return
    }
    #if GPUI_G3
    if MainActor.assumeIsolated({ editingGeneration == hardware?.generation && hardware?.rename(editingScreen, value) == true }) {
      send(18, 0)
    } else {
      NSSound.beep()
      field.selectText(nil)
    }
    #else
    Array(value.utf8).withUnsafeBufferPointer { md_name(editingScreen, $0.baseAddress, UInt($0.count)) }
    #endif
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
  func configure(_ role: UInt32, _ view: NSView, _ index: UInt32) {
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
    if (role == 3 || role == 16), let parent = view.superview,
       !parent.subviews.contains(where: { $0.identifier?.rawValue == "MiDisplayGlass" }) {
      let size = role == 3 ? NSSize(width: 316, height: 68) : NSSize(width: 347, height: 77)
      let blur = NSVisualEffectView(frame: NSRect(x: view.frame.midX - size.width / 2,
        y: view.frame.midY - size.height / 2, width: size.width, height: size.height))
      blur.identifier = NSUserInterfaceItemIdentifier("MiDisplayGlass")
      blur.material = role == 3 ? .hudWindow : .popover
      blur.blendingMode = .behindWindow
      blur.state = .active
      blur.wantsLayer = true
      blur.layer?.cornerRadius = role == 3 ? 34 : 21
      blur.layer?.masksToBounds = true
      parent.addSubview(blur, positioned: .below, relativeTo: view)
      log("glass role=\(role) size=\(size)")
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
      if center !== win {
        NotificationCenter.default.addObserver(
          self, selector: #selector(syncLights), name: NSWindow.didResizeNotification, object: win)
      }
      center = win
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
        #if GPUI_G3
        MainActor.assumeIsolated {hardware?.state.applyDockPolicy()}
        #else
        NSApp.setActivationPolicy(.regular)
        #endif
        win.titlebarAppearsTransparent = true
        win.titleVisibility = .hidden
        if win.isMiniaturized { win.deminiaturize(nil) }
      }
    case 16:
      noticeWindow=win
      placeNotice()
      noticeToken += 1
      let token = noticeToken
      later(4.8) { [weak self] in self?.retireNotice(token) }
    case 3:
      #if GPUI_G3
      MainActor.assumeIsolated {
        if let id=hardware?.targetScreen, let screen=NSScreen.screens.first(where:{
          ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value==id
        }) {
          let frame=screen.visibleFrame
          win.setFrameOrigin(NSPoint(x:frame.midX-win.frame.width/2,y:frame.minY+108-win.frame.height/2))
        }
      }
      #endif
      hud = win
      win.ignoresMouseEvents = true
      hudToken += 1
      let token = hudToken
      later(1.55) { [weak self] in if self?.hudToken == token { send(8) } }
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
      if role==1 {placeNotice()}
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
    if mode == "--showcase" && role == 2 && loops == 0 {
      loops += 1
      if CommandLine.arguments.contains("--listen") { send(12, 7); send(15) }
      #if GPUI_G3
      prefs.removeObject(forKey: bootKey)
      #endif
      log("showcase ready")
    }
    if mode == "--exercise" {
      later(0.25) { [self] in
        if role == 4 {
          guard let window = firstRuler else { check(false,"first ruler");send(6);return }
          let box = window.frame
          func mouse(_ type: NSEvent.EventType, _ dy: CGFloat) {
            let p = NSPoint(x: box.width - 29, y: box.height / 2 - dy)
            if let event = NSEvent.mouseEvent(with: type, location: p, modifierFlags: [],
              timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: window.windowNumber,
              context: nil, eventNumber: 1, clickCount: 1, pressure: 1) {
              window.sendEvent(event)
            }
          }
          mouse(.leftMouseDown,0)
          later(0.08) { mouse(.leftMouseDragged,48) }
          later(0.16) { mouse(.leftMouseUp,48) }
          later(0.32) { [self] in
            check(dragObserved,"edge grip drag updates shared layout")
            send(9)
            later(0.22) { [self] in
              check(firstRuler?.isVisible != true && center?.isVisible == true,"calibration closed")
              send(6)
            }
          }
        } else if role == 2 {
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
      #if GPUI_G3
      MainActor.assumeIsolated {hardware?.stop();hardware=nil}
      #endif
      lifecycle.removeObserver(self)
      monitors.forEach(NSEvent.removeMonitor)
      if let status { NSStatusBar.system.removeStatusItem(status) }
      log("quit failures=\(failures)")
    case 102:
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
let host = GPUIHost()
func bridge(_ event: UInt32, _ raw: UInt, _ value: UInt32) {
  precondition(Thread.isMainThread)
  #if GPUI_G3
  if event == 122, value > 0, value <= 8192, let p = UnsafeRawPointer(bitPattern:raw) {
    let data = Data(bytes:p,count:Int(value))
    DispatchQueue.main.async {
      guard let s = String(data:data,encoding:.utf8), let url = URL(string:s),
        let scheme = url.scheme?.lowercased(), ["midisplay","monitorswitch"].contains(scheme) else { return }
      hardware?.state.handleOpenURL(url)
    }
    return
  }
  if event == 120, value > 0, value <= 4096, let p = UnsafeRawPointer(bitPattern: raw) {
    let payload = Data(bytes:p,count:Int(value))
    DispatchQueue.main.async {hardware?.accept(payload)}
    return
  }
  #endif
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

#if GPUI_G3
if let identifier = Bundle.main.bundleIdentifier,
   let existing = NSRunningApplication.runningApplications(withBundleIdentifier: identifier)
    .first(where: { $0.processIdentifier != getpid() && !$0.isTerminated }) {
    existing.activate(options: [.activateIgnoringOtherApps])
    exit(0)
}
if !automatic {
  let defaults = UserDefaults.standard
  let attempts = defaults.integer(forKey: bootKey)
  let installed = URL(fileURLWithPath: "/Applications/MiDisplay.app")
  if attempts >= 2, Bundle.main.bundleURL.standardizedFileURL != installed.standardizedFileURL,
     FileManager.default.isExecutableFile(atPath: installed.appendingPathComponent("Contents/MacOS/MiDisplay").path) {
    defaults.removeObject(forKey: bootKey)
    log("safe startup after two interrupted launches")
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: "/bin/sh")
    proc.arguments = ["-c","while kill -0 $1 2>/dev/null; do sleep .2; done; /usr/bin/open /Applications/MiDisplay.app","fallback",String(getpid())]
    try proc.run()
    exit(0)
  }
  defaults.set(attempts+1,forKey:bootKey)
}
#endif
log("start \(mode)")
if automatic || mode == "--exercise" {
  later(mode == "--idle" ? 605 : 40) {
    host.check(false, "watchdog")
    send(6)
  }
}
md_run(bridge)
