import AppKit

extension DisplaySession {
  struct Tile: Encodable, Equatable {
    let id: UInt32, name: String, host: Int, x: Int, y: Int, w: Int, h: Int
  }
  struct TopoPort: Encodable, Equatable {
    let id: UInt32
    let label: String
    let kind: String
    let host: Int32
    let confirmed: Bool
    let active: Bool
    let detected: Bool
    let canActivate: Bool
  }
  struct TopoMonitor: Encodable, Equatable {
    let id: UInt32
    let name: String
    let pnp: String
    let week: UInt32
    let year: UInt32
    let mmW: UInt32
    let mmH: UInt32
    let pxW: UInt32
    let pxH: UInt32
    let hz: UInt32
    let displayKey: UInt32
    let portrait: Bool
    let builtin: Bool
    let merged: Bool
    let needsActiveChoice: Bool
    let off: Bool
    let offline: Bool
    let activeOnLocal: Bool
    let connectedLocally: Bool
    let hardwareSwitchKind: String
    let needsSmartPairing: Bool
    let remoteLight: Int32
    let desktopUm: [Int32]?  // x, y, width, height in µm, oriented and calibrated.
    let suspectGroup: UInt32
    let suspectHint: String
    let ports: [TopoPort]
  }
  struct TopoHost: Encodable, Equatable {
    let id: UInt32
    let name: String
    let local: Bool
    let online: Bool
  }
  struct Topology: Encodable, Equatable {
    let monitors: [TopoMonitor]
    let hosts: [TopoHost]
    let suspectCount: UInt32
    let undoMergeId: UInt32
  }
  struct Arrangement: Encodable, Equatable {
    let tiles: [Tile], warp: Bool, recommended: Bool, active: Bool, initiator: Bool,
      available: Bool, undo: Bool, topology: Topology?
  }

  private func internTopoMonitorId(for stableKey: String) -> UInt32 {
    if let existing = topoMonitorHandles[stableKey] {
      return existing
    }
    let allocated = next
    next += 1
    topoMonitorHandles[stableKey] = allocated
    return allocated
  }

  private func internTopoPortId(monitorKey: String, portId: String) -> UInt32 {
    let composite = "\(monitorKey)#\(portId)"
    if let existing = topoPortHandles[composite] {
      return existing
    }
    let allocated = next
    next += 1
    topoPortHandles[composite] = allocated
    return allocated
  }

  func localEndpointKey(_ monitor: ResolvedPhysicalMonitor) -> String? {
    let keys = monitor.endpointKeys.compactMap { PhysicalTopologyConfig.parseEndpointKey($0) }
      .filter { $0.hostId == state.peerLink.localHostId }
    return keys.count == 1 ? keys.first?.displayKey : nil
  }

  private func buildTopologySnapshot(
    localDisplayKeys: [String: UInt32],
    localDisplayNames: [UInt32: String],
    endpointNames: inout [String: String]
  ) -> Topology? {
    let activeLocalPhysicalCount = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
    let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)

    var lowerLocalDisplayKeys = [String: UInt32]()
    lowerLocalDisplayKeys.reserveCapacity(localDisplayKeys.count)
    for (k, v) in localDisplayKeys {
      let lower = k.lowercased()
      if lowerLocalDisplayKeys[lower] == nil {
        lowerLocalDisplayKeys[lower] = v
      }
    }

    var monKeyById = [UInt32: String]()
    var monIdByKey = [String: UInt32]()
    var portRefById = [UInt32: (monitorKey: String, portId: String, label: String)]()
    var activeMonKeys = Set<String>()
    var activePortKeys = Set<String>()

    // Tile and monitor handles are independent. Resolve endpoints here, where the
    // stable keys are available, and send only the calibrated geometry to Rust.
    let positions = Dictionary(grouping: placements) {
      PhysicalTopologyConfig.endpointKey(hostId: $0.hostId, displayKey: $0.displayKey)
    }
    // Switching inputs can remove the sender's OS display. Only use a saved
    // name for an exact, unambiguous local endpoint of the merged panel.
    var savedNames: [String: String]?
    func savedName(_ mon: ResolvedPhysicalMonitor) -> String? {
      guard let key = localEndpointKey(mon) else { return nil }
      if let name = aliases[key] { return name }
      if savedNames == nil {
        var names = [String: String]()
        for settings in DdcSettingsStore.shared.allSettings() where !settings.customName.isEmpty {
          names[settings.displayKey] = settings.customName
        }
        for controller in state.controllers {
          if let uuid = controller.profile.linkedDisplayUUID, let name = controller.profile.customName {
            names[uuid] = name
          }
        }
        savedNames = names
      }
      return savedNames?[key]
    }
    func geometry(_ mon: ResolvedPhysicalMonitor) -> [Int32]? {
      func frame(_ key: String) -> [Int32]? {
        guard let matches = positions[key], matches.count == 1, let d = matches.first,
          abs(d.xMm) <= 1_000_000, abs(d.yMm) <= 1_000_000,
          (0.001...100_000).contains(d.widthMm), (0.001...100_000).contains(d.heightMm)
        else { return nil }
        return [d.xMm, d.yMm, d.widthMm, d.heightMm].map { Int32(($0 * 1000).rounded()) }
      }
      if let key = mon.ports.first(where: { $0.active })?.endpointKey,
        mon.endpointKeys.contains(key), let active = frame(key) { return active }
      let candidates = Set(mon.endpointKeys.compactMap(frame))
      return candidates.count == 1 ? candidates.first : nil
    }

    let monitors: [TopoMonitor] = resolved.monitors.prefix(PhysicalTopologyEngine.maxMonitors).map { mon in
      activeMonKeys.insert(mon.stableKey)
      let monId = internTopoMonitorId(for: mon.stableKey)
      monKeyById[monId] = mon.stableKey
      monIdByKey[mon.stableKey] = monId
      let displayKey: UInt32 = mon.localDisplayKey.flatMap { rawKey in
        localDisplayKeys[rawKey] ?? lowerLocalDisplayKeys[rawKey.lowercased()]
      } ?? 0
      let ports: [TopoPort] = mon.ports.prefix(PhysicalTopologyEngine.maxPortsPerMonitor).map { port in
        let composite = "\(mon.stableKey)#\(port.portId)"
        activePortKeys.insert(composite)
        let portId = internTopoPortId(monitorKey: mon.stableKey, portId: port.portId)
        portRefById[portId] = (monitorKey: mon.stableKey, portId: port.portId, label: port.label)
        return TopoPort(
          id: portId,
          label: port.label,
          kind: port.kind,
          host: port.host,
          confirmed: port.confirmed,
          active: port.active,
          detected: port.detected,
          canActivate: port.canActivate
        )
      }
      let overrideName = state.peerLink.physicalTopology.sharedName(for: mon)
        ?? aliases["topology:" + mon.stableKey]
        ?? (displayKey == 0 ? savedName(mon) : localDisplayNames[displayKey])
      let resolvedName = overrideName.map { String($0.prefix(64)) } ?? mon.name
      if overrideName != nil {
        for endpoint in mon.endpointKeys { endpointNames[endpoint] = resolvedName }
      }
      let remoteSmart = state.peerLink.remoteController(for: mon)?.online == true
      return TopoMonitor(
        id: monId,
        name: resolvedName,
        pnp: mon.pnp,
        week: mon.week,
        year: mon.year,
        mmW: mon.mmW,
        mmH: mon.mmH,
        pxW: mon.pxW,
        pxH: mon.pxH,
        hz: mon.hz,
        displayKey: displayKey,
        portrait: mon.portrait,
        builtin: mon.builtin,
        merged: mon.merged,
        needsActiveChoice: mon.needsActiveChoice,
        off: mon.off,
        offline: mon.offline,
        activeOnLocal: mon.activeOnLocal,
        connectedLocally: state.peerLink.participatesInDisplayIdentify(mon),
        hardwareSwitchKind: remoteSmart ? HardwareSwitchKind.smart.rawValue : mon.hardwareSwitchKind.rawValue,
        needsSmartPairing: !remoteSmart && mon.needsSmartPairing,
        remoteLight: mon.remoteLight,
        desktopUm: geometry(mon),
        suspectGroup: mon.suspectGroup,
        suspectHint: mon.suspectHint,
        ports: ports
      )
    }

    topoMonitorKeyById = monKeyById
    topoPortRefById = portRefById
    if topoMonitorHandles.count > activeMonKeys.count + 64 {
      topoMonitorHandles = topoMonitorHandles.filter { activeMonKeys.contains($0.key) }
    }
    if topoPortHandles.count > activePortKeys.count + 128 {
      topoPortHandles = topoPortHandles.filter { activePortKeys.contains($0.key) }
    }

    let undoMergeId = PhysicalTopologyEngine.resolveUndoMergeMonitorId(
      lastMergedGroupId: state.peerLink.lastMergedTopologyGroupId,
      in: resolved,
      monitorIdForStableKey: { monIdByKey[$0] ?? 0 }
    )

    let hosts: [TopoHost] = resolved.hosts.prefix(PhysicalTopologyEngine.maxHosts).map { h in
      TopoHost(id: h.id, name: h.name, local: h.local, online: h.online)
    }
    return Topology(
      monitors: monitors,
      hosts: hosts,
      suspectCount: resolved.suspectCount,
      undoMergeId: undoMergeId
    )
  }

  func arrangement(
    localDisplayKeys: [String: UInt32] = [:],
    localDisplayNames: [UInt32: String] = [:]
  ) -> Arrangement {
    let p = state.peerLink
    let cal = state.screenCalibration
    var inactiveIds = Set<String>()
    if let lt = p.localTopology {
      for d in lt.displays where !d.isActive {
        inactiveIds.insert("\(lt.hostId)#\(d.displayKey)")
      }
    }
    if let pt = p.peerTopology {
      for d in pt.displays where !d.isActive {
        inactiveIds.insert("\(pt.hostId)#\(d.displayKey)")
      }
    }
    let incoming = (p.unifiedLayout?.displays ?? []).filter { !inactiveIds.contains($0.id) }
    let valid =
      incoming.count <= 32
      && incoming.allSatisfy {
        abs($0.xMm) <= 1_000_000 && abs($0.yMm) <= 1_000_000
          && (0...100_000).contains($0.widthMm) && (0...100_000).contains($0.heightMm)
      }
    let list = valid ? incoming : []
    if placements != list {
      placements = list
      tileIDs = list.map { _ in
        defer { next += 1 }
        return next
      }
      if undoAfter != list {
        undoBefore = nil
        undoAfter = nil
      }
    }
    // Keep saved coordinates, tile IDs and undo state independent of aliases.
    var endpointNames = [String: String]()
    for (displayKey, handle) in localDisplayKeys {
      if let name = localDisplayNames[handle] {
        endpointNames[PhysicalTopologyConfig.endpointKey(hostId: p.localHostId, displayKey: displayKey)] = name
      }
    }
    let topology = buildTopologySnapshot(
      localDisplayKeys: localDisplayKeys, localDisplayNames: localDisplayNames, endpointNames: &endpointNames)
    let tiles = zip(tileIDs, list).prefix(32).map { id, d in
      let endpoint = PhysicalTopologyConfig.endpointKey(hostId: d.hostId, displayKey: d.displayKey)
      return Tile(
        id: id, name: String((endpointNames[endpoint] ?? d.name).prefix(64)),
        host: d.hostOs.lowercased().contains("win") ? 0 : 1, x: Int(d.xMm.rounded()),
        y: Int(d.yMm.rounded()), w: max(1, Int(d.widthMm.rounded())),
        h: max(1, Int(d.heightMm.rounded())))
    }
    return Arrangement(
      tiles: tiles, warp: state.localSeamWarpEnabled, recommended: state.isLocalSeamWarpRecommended,
      active: cal.isActive, initiator: cal.isInitiator, available: valid && cal.canStartCalibration,
      undo: undoBefore != nil,
      topology: topology)
  }

  func showPeerIdentifiers(_ targets: [PeerDisplayIdentifyTarget]) {
    let displays = state.systemDisplays.filter { $0.isActive && $0.isPhysicalExternal }
    var titles = [CGDirectDisplayID: String]()
    for target in targets {
      let matches = displays.filter { $0.stableSettingsKey == target.displayKey }
      guard matches.count == 1, let match = matches.first else { continue }
      titles[match.id] = "#\(target.number) \(target.name)"
    }
    state.showDisplayIdentifiers(titles)
  }

  private func identifyDisplays(_ labels: [Command.IdentifyLabel]) -> String {
    let peer = state.peerLink
    let active = state.systemDisplays.filter { $0.isPhysical && $0.isActive }
    let resolved = peer.resolvedPhysicalTopology(activeLocalPhysicalCount: active.count)
    var titles = [CGDirectDisplayID: String]()
    var targets = [(monitor: ResolvedPhysicalMonitor, number: Int, name: String)]()
    var numbers = Set<Int>()
    for label in labels {
      guard (1...32).contains(label.number), numbers.insert(label.number).inserted,
        PeerDisplayIdentifyTarget.validText(label.name, maxBytes: 256) else { return "layoutDenied" }
      let id = ids[label.screen]
      if label.monitor != 0 {
        guard let key = topoMonitorKeyById[label.monitor],
          let monitor = resolved.monitors.first(where: { $0.stableKey == key }),
          lastLayout?.topology?.monitors.first(where: { $0.id == label.monitor })?.displayKey == label.screen
        else { return "stale" }
        if !monitor.builtin && peer.participatesInDisplayIdentify(monitor) {
          targets.append((monitor, label.number, label.name))
        }
      }
      if let id, active.contains(where: { $0.id == id }) {
        titles[id] = "#\(label.number) \(label.name)"
      }
    }
    // Local hardware can be visible to the OS before the next topology hello.
    // Include it without guessing which remote monitor it might correspond to.
    for screen in active where titles[screen.id] == nil {
      guard let n = (1...32).first(where: { !numbers.contains($0) }) else { break }
      numbers.insert(n)
      let name = last.first(where: { ids[$0.key] == screen.id })?.name ?? screen.name
      titles[screen.id] = "#\(n) \(name)"
    }
    let relayed = peer.sendDisplayIdentify(targets)
    state.showDisplayIdentifiers(titles)
    for target in targets where !relayed.contains(target.number) {
      if target.monitor.ports.contains(where: {
        $0.active && $0.hostId.map { !$0.isEmpty && $0 != peer.localHostId } == true
      }) { return "identifyPeerUnavailable" }
    }
    return !titles.isEmpty || !relayed.isEmpty ? "ok" : "stale"
  }

  func routeLayout(_ c: Command) -> String {
    let p = state.peerLink
    let cal = state.screenCalibration
    let activeLocalPhysicalCount = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
    switch c.op {
    case "layout.identify":
      guard !locked, let labels = c.identify, labels.count <= 32 else { return "layoutDenied" }
      return identifyDisplays(labels)
    case "layout.warp": state.localSeamWarpEnabled = c.value == 1
    case "layout.start":
      guard !cal.isActive, cal.canStartCalibration, switching.isEmpty else { return "layoutDenied" }
      cal.startCalibrationFromLocal()
    case "layout.finish", "layout.cancel":
      guard cal.isActive, cal.isInitiator else { return "layoutDenied" }
      if c.op == "layout.cancel" {
        cal.handleSingleEscapeExit()
      } else {
        cal.commitAndFinishCalibration()
      }
    case "layout.move", "layout.commit", "layout.undo":
      guard !cal.isActive, var layout = p.unifiedLayout, layout.displays == placements else {
        return "layoutDenied"
      }
      var list = placements
      if c.op == "layout.undo" {
        guard let old = undoBefore, undoAfter == placements else { return "layoutDenied" }
        list = old
      } else if c.op == "layout.commit" {
        guard let moves = c.moves, !moves.isEmpty, moves.count == list.count, list.count <= 32,
          tileIDs.count == list.count
        else { return "layoutDenied" }
        var indexById = [UInt32: Int](minimumCapacity: tileIDs.count)
        for (index, tileId) in tileIDs.enumerated() {
          indexById[tileId] = index
        }
        var seen = Set<Int>(minimumCapacity: moves.count)
        var targetMoves = [Command.LayoutMove?](repeating: nil, count: list.count)
        for move in moves {
          guard (-1_000_000...1_000_000).contains(move.x),
            (-1_000_000...1_000_000).contains(move.y),
            let index = indexById[move.id], seen.insert(index).inserted
          else { return "layoutDenied" }
          targetMoves[index] = move
        }
        guard seen.count == list.count else { return "layoutDenied" }
        for i in list.indices {
          guard let move = targetMoves[i],
            list[i].xMm.isFinite, list[i].yMm.isFinite,
            abs(list[i].xMm) <= 1_000_000, abs(list[i].yMm) <= 1_000_000
          else { return "layoutDenied" }
          if Int(list[i].xMm.rounded()) == move.x && Int(list[i].yMm.rounded()) == move.y {
            continue
          }
          list[i].xMm = Double(move.x)
          list[i].yMm = Double(move.y)
        }
        func overlapsFixed(
          _ candX: Double, _ candY: Double, _ idx: Int, _ fixed: [Int],
          _ list: [UnifiedDisplayPlacement]
        ) -> Bool {
          let d = list[idx]
          return fixed.contains { f in
            let n = list[f]
            return min(candX + d.widthMm, n.maxXMm) - max(candX, n.xMm) > 0.01
              && min(candY + d.heightMm, n.maxYMm) - max(candY, n.yMm) > 0.01
          }
        }
        let order = list.indices.sorted { a, b in
          if list[a].xMm != list[b].xMm { return list[a].xMm < list[b].xMm }
          if list[a].yMm != list[b].yMm { return list[a].yMm < list[b].yMm }
          return a < b
        }
        var fixed = [Int]()
        fixed.reserveCapacity(list.count)
        for idx in order {
          if !fixed.isEmpty {
            let d = list[idx]
            let origX = d.xMm
            let origY = d.yMm
            var bestDx = 12.0
            var bestDy = 12.0
            var snappedX = origX
            var snappedY = origY
            for f in fixed {
              let n = list[f]
              for t in [
                n.maxXMm, n.xMm - d.widthMm, n.xMm, n.maxXMm - d.widthMm,
                n.midXMm - d.widthMm / 2.0,
              ] where abs(t - origX) < bestDx {
                bestDx = abs(t - origX)
                snappedX = t
              }
              for t in [
                n.maxYMm, n.yMm - d.heightMm, n.yMm, n.maxYMm - d.heightMm,
                n.midYMm - d.heightMm / 2.0,
              ] where abs(t - origY) < bestDy {
                bestDy = abs(t - origY)
                snappedY = t
              }
            }
            if !overlapsFixed(snappedX, snappedY, idx, fixed, list) {
              list[idx].xMm = snappedX
              list[idx].yMm = snappedY
            } else if !overlapsFixed(snappedX, origY, idx, fixed, list) {
              list[idx].xMm = snappedX
              list[idx].yMm = origY
            } else if !overlapsFixed(origX, snappedY, idx, fixed, list) {
              list[idx].xMm = origX
              list[idx].yMm = snappedY
            } else if !overlapsFixed(origX, origY, idx, fixed, list) {
              list[idx].xMm = origX
              list[idx].yMm = origY
            } else {
              list[idx].xMm = snappedX
              list[idx].yMm = snappedY
            }
          }
          fixed.append(idx)
        }
        for d in list {
          guard d.xMm.isFinite, d.yMm.isFinite,
            abs(d.xMm) <= 1_000_000, abs(d.yMm) <= 1_000_000
          else { return "layoutDenied" }
        }
        for i in 0..<list.count {
          let a = list[i]
          for j in (i + 1)..<list.count {
            let b = list[j]
            guard
              !(min(a.maxXMm, b.maxXMm) - max(a.xMm, b.xMm) > 0.01
                && min(a.maxYMm, b.maxYMm) - max(a.yMm, b.yMm) > 0.01)
            else { return "layoutDenied" }
          }
        }
      } else {
        guard let index = tileIDs.firstIndex(of: c.key) else { return "layoutDenied" }
        let dx = Double(Int16(truncatingIfNeeded: c.value >> 16))
        let dy = Double(Int16(truncatingIfNeeded: c.value))
        var d = list[index]
        d.xMm += dx
        d.yMm += dy
        let neighbors = list.filter { $0.id != d.id }
        var bx = 12.0
        var by = 12.0
        var x = d.xMm
        var y = d.yMm
        for n in neighbors {
          for t in [
            n.maxXMm, n.xMm - d.widthMm, n.xMm, n.maxXMm - d.widthMm, n.midXMm - d.widthMm / 2,
          ] where abs(t - d.xMm) < bx {
            bx = abs(t - d.xMm)
            x = t
          }
          for t in [
            n.maxYMm, n.yMm - d.heightMm, n.yMm, n.maxYMm - d.heightMm, n.midYMm - d.heightMm / 2,
          ] where abs(t - d.yMm) < by {
            by = abs(t - d.yMm)
            y = t
          }
        }
        d.xMm = x
        d.yMm = y
        guard
          !neighbors.contains(where: {
            min(d.maxXMm, $0.maxXMm) - max(x, $0.xMm) > 0.01
              && min(d.maxYMm, $0.maxYMm) - max(y, $0.yMm) > 0.01
          })
        else { return "layoutDenied" }
        list[index] = d
      }
      guard list != placements else { return "ok" }
      layout.displays = list
      layout.updatedAtMs = p.canonicalNowMs()
      layout.updatedByHostId = p.localHostId
      layout.applyToSystem = true
      let local = list.filter { $0.hostId == p.localHostId }
      guard local.count == list.count || p.isConnected else { return "layoutDenied" }
      if local.count > 1 && local != placements.filter({ $0.hostId == p.localHostId }) {
        guard p.applyUnifiedLayoutToLocalSystem(layout, forceApplyEvenIfUnchanged: true) != nil
        else { return "layoutDenied" }
      }
      undoBefore = c.op == "layout.undo" ? nil : placements
      undoAfter = list
      p.commitCalibrationUnifiedLayout(layout, broadcastToPeer: p.isConnected)
      state.refreshSystemDisplays()

    case "layout.topo.merge":
      let ok: Bool
      if c.value == 0 {
        ok = p.mergePhysicalTopologySuspect(
          suspectGroupId: c.key,
          activeLocalPhysicalCount: activeLocalPhysicalCount
        )
      } else {
        guard let monA = topoMonitorKeyById[c.key],
              let monB = topoMonitorKeyById[c.value] else {
          return "layoutDenied"
        }
        ok = p.mergePhysicalTopologyMonitors(
          monitorKeyA: monA,
          monitorKeyB: monB,
          activeLocalPhysicalCount: activeLocalPhysicalCount
        )
      }
      return ok ? "ok" : "layoutDenied"

    case "layout.topo.separate":
      guard c.key > 0 else { return "layoutDenied" }
      return p.separatePhysicalTopologySuspect(
        suspectGroupId: c.key,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    case "layout.topo.split":
      guard let monKey = topoMonitorKeyById[c.key] else { return "layoutDenied" }
      return p.splitPhysicalTopologyMonitor(
        monitorKey: monKey,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    case "layout.topo.wire":
      guard c.value <= 1 || c.value == PhysicalTopologyEngine.unwireHostValue,
            let ref = topoPortRefById[c.key] else {
        return "layoutDenied"
      }
      return p.wirePhysicalTopologyPort(
        monitorKey: ref.monitorKey,
        portId: ref.portId,
        targetHostUiId: c.value,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    case "layout.topo.activate":
      guard (c.value == 1 || c.value == 2), let ref = topoPortRefById[c.key] else {
        return "layoutDenied"
      }
      let manualMarkOnly = (c.value == 2)
      switch p.activatePhysicalTopologyPort(
        monitorKey: ref.monitorKey,
        portId: ref.portId,
        activeLocalPhysicalCount: activeLocalPhysicalCount,
        manualMarkOnly: manualMarkOnly
      ) {
      case .applied, .protected:
        return "ok"
      case .switchUnavailable(let needsSmartPairing):
        let detail = needsSmartPairing
          ? "需先配对智能显示器（BLE / 无线 ADB）以启用硬件切源"
          : "显示器未开启 DDC/CI，请在显示器 OSD 开启后重试"
        later(0) { [weak self] in
          self?.notify(2, "无法切换输入源", detail, page: 1)
        }
        return "switchUnavailable"
      case .denied:
        return "layoutDenied"
      }

    case "layout.topo.light":
      guard c.value <= 100, let monKey = topoMonitorKeyById[c.key] else {
        return "denied"
      }
      let resolved = p.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
      guard let mon = resolved.monitors.first(where: { $0.stableKey == monKey }) else {
        return "denied"
      }
      return state.applyTopologySliderBrightness(monitor: mon, percent: Int(c.value)) ? "ok" : "denied"

    case "layout.topo.portLabel":
      guard let ref = topoPortRefById[c.key] else { return "layoutDenied" }
      let label: String
      if c.value == 0 {
        guard let entered = NativePrompt.ask(
          "编辑接口标签",
          "请输入接口显示名称（如 DP 1、HDMI 2、USB-C）：",
          fields: [("接口名称", ref.label)],
          accept: "保存"
        ) else {
          return "ok"
        }
        guard let first = entered.first, !first.isEmpty else { return "layoutDenied" }
        label = first
      } else {
        guard let preset = PhysicalTopologyEngine.presetPortLabel(for: c.value) else {
          return "layoutDenied"
        }
        label = preset
      }
      return p.setPhysicalTopologyPortLabel(
        monitorKey: ref.monitorKey,
        portId: ref.portId,
        label: label,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    case "layout.topo.portAdd":
      guard (1...3).contains(c.value), let monKey = topoMonitorKeyById[c.key] else {
        return "layoutDenied"
      }
      return p.addPhysicalTopologyManualPort(
        monitorKey: monKey,
        kindCode: c.value,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    case "layout.topo.portRemove":
      guard let ref = topoPortRefById[c.key] else { return "layoutDenied" }
      return p.removePhysicalTopologyManualPort(
        monitorKey: ref.monitorKey,
        portId: ref.portId,
        activeLocalPhysicalCount: activeLocalPhysicalCount
      ) ? "ok" : "layoutDenied"

    default: return "layoutDenied"
    }
    return "ok"
  }
}
