import AppKit

extension DisplaySession {
  struct Detail: Codable, Equatable {
    var tools = Tools()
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
  func detail(_ d: SystemDisplayInfo, _ key: UInt32) -> Detail {
    var x = Detail()
    x.main = d.isMain
    x.sync = state.syncInputSwitchInPanel
    x.multi = state.canSyncSwitchAllDisplays
    x.swap = state.canSwapMonitorDisplayBindings
    x.rebuild = state.showTopologyRebuildControl && !state.isTopologyRebuildBusy
    x.phase = state.isPreparingTopologyRebuild ? "正在准备重建…" : state.topologyRebuildPhase.statusText
    x.smart = d.isSmartMonitor
    x.connected = d.isActive
    if d.isSmartMonitor {
      if let m = state.resolvedMonitor(for: d.id) {
        x.connected = m.online
        x.picture = PictureMode.allCases.firstIndex(where: { $0 == m.pictureMode }) ?? -1
        x.hdr = m.isHdr
        x.dimming = m.localDimming?.rawValue ?? -1
        x.status = m.statusSummary
      } else {
        x.connected = false
        x.ddc = false
        if let c = state.externalController(forDisplayId: d.id) {
          x.probing = c.isProbing
          x.status = c.isProbing ? "正在检测…" : "未配对 · " + c.statusSummary
        }
      }
      x.tools = toolData(key, state.resolvedMonitor(for: d.id), nil)
    } else if let c = state.externalController(forDisplayId: d.id) {
      x.ddc = true
      x.contrast = c.supportsContrast ? Int(c.contrast.rounded()) : -1
      x.probing = c.isProbing
      x.status = c.isProbing ? "正在检测…" : c.displayName
      x.tools = toolData(key, nil, c)
    }
    return x
  }

  // User labels belong to a physical display and an input, never to a row.
  // They do not override the transport's live lease or the safe-switch anchor.
  func mapped(_ ports: [Port], _ token: String) -> [Port] {
    guard let saved = mappings[token] else { return ports }
    return ports.map { p in
      let host = saved[String(p.code)].flatMap { (-1...1).contains($0) ? $0 : nil } ?? p.host
      return Port(code: p.code, label: p.label, host: host)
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
          key: k, name: String(d.name.prefix(256)), builtin: false, width: d.width, height: d.height,
          hz: d.refreshRateHz ?? 0,
          rotation: 0, canRotate: false, modes: [],
          mmW: 0, mmH: 0, channel: d.isAirPlay ? "随航 / AirPlay" : "虚拟显示器", light: -1, off: false,
          canOff: false, ports: [], input: 0, writable: false,
          detail: Detail(kind: "virtual", main: d.isMain, connected: d.isActive)))
    }
    for m in state.offlineControllers where rows.count < 16 {
      let k = handle("profile-" + m.id.uuidString)
      profiles[k] = m.id
      rows.append(
        Screen(
          key: k, name: String(state.resolvedMonitorName(for: m).prefix(256)), builtin: false,
          width: 0, height: 0,
          hz: 0,
          rotation: 0, canRotate: false, modes: [],
          mmW: 0, mmH: 0, channel: "未接视频线", light: -1, off: true, canOff: false, ports: [],
          input: 0, writable: false,
          detail: Detail(
            tools: toolData(k, m, nil), kind: "offline", smart: true, connected: m.online,
            status: m.statusSummary)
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
    case "select":
      guard let id else { return true }
      if let m {
        state.selectPanelMonitor(.smart(m.id))
      } else if let ext {
        state.selectPanelMonitor(.external(ext.displayId))
      } else if row?.builtin == true {
        state.selectPanelMonitor(.builtin(id))
      }
      return true
    case "endDiscovery": state.stopBleDiscovery()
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
    case "rotation":
      guard let id, let row, !row.off, !switching.contains(c.key),
            let sysDisp = state.systemDisplays.first(where: { $0.id == id }),
            sysDisp.isPhysical, sysDisp.isActive, sysDisp.isOnline else {
        publish(c.request, "stale")
        return true
      }
      let deg = Int(c.value)
      guard !row.builtin, row.canRotate, [0, 90, 180, 270].contains(deg) else {
        publish(c.request, "denied")
        return true
      }
      var acked = false
      let requestId = c.request
      let accepted = state.setDisplayRotationFromInspector(displayId: id, degrees: deg) { [weak self] ok in
        guard !acked else { return }
        acked = true
        self?.publish(requestId, ok ? "ok" : "denied", force: true)
      }
      if !accepted && !acked {
        acked = true
        publish(requestId, "denied")
      }
      return true
    case "displayMode":
      guard let id, let row, !row.off, !switching.contains(c.key),
            let sysDisp = state.systemDisplays.first(where: { $0.id == id }),
            sysDisp.isPhysical, sysDisp.isActive, sysDisp.isOnline else {
        publish(c.request, "stale")
        return true
      }
      let unpacked = DisplayModeOptionSnapshot.unpackId(c.value)
      guard unpacked.width > 0, unpacked.height > 0 else {
        publish(c.request, "denied")
        return true
      }
      let applied = state.setDisplayModeFromInspector(displayId: id, packedModeId: c.value)
      publish(c.request, applied ? "ok" : "denied", force: applied)
      return true
    case "refreshRate":
      guard let id, let row, !row.off, !switching.contains(c.key),
            let sysDisp = state.systemDisplays.first(where: { $0.id == id }),
            sysDisp.isPhysical, sysDisp.isActive, sysDisp.isOnline else {
        publish(c.request, "stale")
        return true
      }
      let hz = Int(c.value)
      guard hz > 0 else {
        publish(c.request, "denied")
        return true
      }
      let applied = state.setDisplayRefreshRateFromInspector(displayId: id, hz: hz)
      publish(c.request, applied ? "ok" : "denied", force: applied)
      return true
    case "mac", "win", "auto":
      guard let row, id != nil, !switching.contains(c.key),
        mapPort(row, code: c.value, host: c.op == "auto" ? -1 : (c.op == "mac" ? 1 : 0))
      else {
        publish(c.request, "stale")
        return true
      }
    default:
      if let ext, ddcAction(c, ext) {
      } else if row?.detail.smart == true,
        smartAction(
          c, m ?? state.offlineControllers.first(where: { $0.id == profiles[c.key] }),
          state.systemDisplays.first(where: { $0.id == id }))
      {
      } else {
        return false
      }
    }
    publish(c.request, result)
    return true
  }
}
