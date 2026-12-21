import AppKit
import SwiftUI

// Transport credentials and LAN addresses stay inside the native editor.
@MainActor final class ConnectionEditor: NSObject, NSWindowDelegate {
  private var window: NSWindow?
  func open(_ state: AppState, display: CGDirectDisplayID?, offline: UUID?) {
    window?.close()
    let editor = SettingsView(state: state, onPaneChange: { _ in }, connectionTarget: (display, offline))
    let w = NSWindow(
      contentRect: NSRect(x: 0, y: 0, width: 856, height: 620),
      styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
    w.title = "连接与修复"
    w.isReleasedWhenClosed = false
    w.minSize = NSSize(width: 780, height: 450)
    w.contentView = NSHostingView(rootView: editor)
    w.delegate = self
    window = w
    w.center()
    w.makeKeyAndOrderFront(nil)
  }
  func close() { window?.close() }
  func windowWillClose(_ notification: Notification) {
    window?.contentView = nil
    window = nil
  }
}

extension DisplaySession {
  struct Detail: Codable, Equatable {
    var kind = "display"
    var main = false
    var smart = false
    var ddc = false
    var connected = false
    var status = ""
    var picture = -1
    var hdr = false
    var dimming = -1
    var contrast = -1
    var probing = false
    var sync = false
    var multi = false
    var swap = false
    var rebuild = false
    var phase = ""
  }
  func detail(_ d: SystemDisplayInfo) -> Detail {
    var x = Detail()
    x.main = d.isMain
    x.sync = state.syncInputSwitchInPanel
    x.multi = state.canSyncSwitchAllDisplays
    x.swap = state.canSwapMonitorDisplayBindings
    x.rebuild = state.showTopologyRebuildControl && !state.isTopologyRebuildBusy
    x.phase = state.isPreparingTopologyRebuild ? "正在准备重建…" : state.topologyRebuildPhase.statusText
    x.smart = d.isSmartMonitor
    x.connected = d.isActive
    if let m = state.resolvedMonitor(for: d.id) {
      x.connected = m.online
      x.picture = PictureMode.allCases.firstIndex(where: { $0 == m.pictureMode }) ?? -1
      x.hdr = m.isHdr
      x.dimming = m.localDimming?.rawValue ?? -1
      x.status = m.statusSummary
    } else if let c = state.externalController(forDisplayId: d.id) {
      x.ddc = true
      x.contrast = c.supportsContrast ? Int(c.contrast.rounded()) : -1
      x.probing = c.isProbing
      x.status = c.isProbing ? "正在检测…" : c.displayName
    }
    return x
  }

  // User labels belong to a physical display and an input, never to a row.
  // They do not override the transport's live lease or the safe-switch anchor.
  func mapped(_ ports: [Port], _ token: String) -> [Port] {
    guard let saved = mappings[token] else { return ports }
    return ports.map { p in
      Port(code: p.code, label: p.label, host: saved[String(p.code)] ?? p.host)
    }
  }
  func mapPort(_ row: Screen, code: UInt32, host: Int) -> Bool {
    guard let token = handles.first(where: { $0.value == row.key })?.key,
      let port = row.ports.first(where: { $0.code == code })
    else { return false }
    var saved = mappings[token] ?? [:]
    if host < 0 {
      saved.removeAll()
    } else if port.host != host {
      if let other = row.ports.first(where: { $0.host == host }) {
        saved[String(other.code)] = port.host
      }
      saved[String(code)] = host
    }
    mappings[token] = saved
    UserDefaults.standard.set(mappings, forKey: "g4-display-maps")
    return true
  }
  func catalogue(rows: inout [Screen]) -> [UInt32: UUID] {
    var profiles = [UInt32: UUID]()
    func handle(_ token: String) -> UInt32 {
      if let key = handles[token] { return key }
      defer { next += 1 }
      handles[token] = next
      return next
    }
    for d in state.systemDisplays where !d.isPhysical && rows.count < 16 {
      let k = handle("virtual-" + String(d.id))
      rows.append(
        Screen(
          key: k, name: d.name, builtin: false, width: d.width, height: d.height,
          hz: d.refreshRateHz ?? 0,
          mmW: 0, mmH: 0, channel: d.isAirPlay ? "随航 / AirPlay" : "虚拟显示器", light: -1, off: false,
          canOff: false, ports: [], input: 0, writable: false,
          detail: Detail(kind: "virtual", main: d.isMain, connected: d.isActive)))
    }
    for m in state.offlineControllers where rows.count < 16 {
      let k = handle("profile-" + m.id.uuidString)
      profiles[k] = m.id
      rows.append(
        Screen(
          key: k, name: state.resolvedMonitorName(for: m), builtin: false, width: 0, height: 0,
          hz: 0,
          mmW: 0, mmH: 0, channel: "未接视频线", light: -1, off: true, canOff: false, ports: [],
          input: 0, writable: false,
          detail: Detail(kind: "offline", smart: true, connected: m.online, status: m.statusSummary)
        ))
    }
    return profiles
  }

  func manage(_ c: Command) -> Bool {
    let id = ids[c.key]
    let row = last.first { $0.key == c.key }
    let m = id.flatMap { state.resolvedMonitor(for: $0) }
    let ext = id.flatMap { state.externalController(forDisplayId: $0) }
    var result = "ok"
    switch c.op {
    case "tools" where c.key == 0 || id != nil || profiles[c.key] != nil:
      editor.open(state, display: id, offline: profiles[c.key])
    case "report":
      _ = state.copySanitizedCompatibilityReportToPasteboard()
      result = "copied"
    case "swap" where state.canSwapMonitorDisplayBindings:
      state.swapMonitorDisplayBindings()
    case "rebuild" where state.showTopologyRebuildControl && !state.isTopologyRebuildBusy:
      state.rebuildDisplayTopology()
    case "sync" where state.canSyncSwitchAllDisplays || c.value == 0:
      state.syncInputSwitchInPanel = c.value == 1
    case "identify" where id != nil:
      if let id { state.identifySystemDisplay(id) }
    case "probe" where ext != nil:
      ext?.startProbe(force: true)
    case "picture"
    where row?.off == false && m?.online == true && Int(c.value) < PictureMode.allCases.count:
      m?.setPictureMode(PictureMode.allCases[Int(c.value)])
    case "dimming" where row?.off == false && m?.online == true && c.value <= 3:
      if let level = LocalDimmingLevel(rawValue: Int(c.value)) { m?.setLocalDimming(level) }
    case "contrast" where ext?.supportsContrast == true && row?.off == false && c.value <= 100:
      ext?.setContrast(Int(c.value))
    case "mac", "win", "auto":
      guard let row, id != nil, !switching.contains(c.key),
        mapPort(row, code: c.value, host: c.op == "auto" ? -1 : (c.op == "mac" ? 1 : 0))
      else {
        publish(c.request, "stale")
        return true
      }
    default: return false
    }
    publish(c.request, result)
    return true
  }
}
