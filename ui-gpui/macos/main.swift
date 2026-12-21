import AppKit

// GPUI must create NSApplication and own its delegate. No NSApp access before ready.
let start = DispatchTime.now().uptimeNanoseconds
func log(_ text: String) {
  FileHandle.standardError.write(
    Data("G1 \((DispatchTime.now().uptimeNanoseconds-start)/1000)us \(text)\n".utf8))
}
func send(_ command: UInt32, _ argument: UInt32 = 0) {
  if !md_request(command, argument) { log("rejected \(command)") }
}
func later(_ delay: Double, _ f: @escaping () -> Void) {
  DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: f)
}
let mode = CommandLine.arguments.dropFirst().first ?? "--manual"
let automatic = mode != "--manual"
guard ["--manual", "--bench", "--cold", "--smoke", "--idle", "--cycles"].contains(mode) else {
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
  func startHost(_ count: Int) {
    expected = count
    if !automatic || mode == "--smoke" || mode == "--idle" {
      let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
      status = item
      item.button?.title = "G1"
      item.button?.target = self
      item.button?.action = #selector(toggle)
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
    send(mode == "--smoke" ? 2 : 1)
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
        win.setContentSize(NSSize(width: min(388, safe.width), height: min(620, safe.height)))
      }
      if let button = status?.button, let anchor = button.window, let screen = anchor.screen {
        let r = anchor.convertToScreen(button.convert(button.bounds, to: nil))
        let safe = screen.visibleFrame
        win.setFrameTopLeftPoint(
          NSPoint(
            x: max(safe.minX, min(safe.maxX - win.frame.width, r.midX - win.frame.width / 2)),
            y: safe.maxY - 4))
      }
    case 2: center = win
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
    if !automatic && role == 2 {
      NSApp.activate(ignoringOtherApps: true)
      win.makeKeyAndOrderFront(nil)
    } else if mode != "--bench" && mode != "--cold" && mode != "--cycles" {
      win.orderFrontRegardless()
    }
    log(
      "window=\(role) size=\(win.frame.size) scale=\(win.backingScaleFactor) visible=\(win.isVisible) key=\(win.isKeyWindow) passthrough=\(win.ignoresMouseEvents)"
    )
  }
  func groupReady(_ role: UInt32) {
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
    case 103:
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
if automatic {
  later(mode == "--idle" ? 605 : 40) {
    host.check(false, "watchdog")
    send(6)
  }
}
md_run(bridge)
