import AppKit

extension DisplaySession {
  struct Tile: Encodable, Equatable {
    let id: UInt32, name: String, host: Int, x: Int, y: Int, w: Int, h: Int
  }
  struct Arrangement: Encodable, Equatable {
    let tiles: [Tile], warp: Bool, recommended: Bool, active: Bool, initiator: Bool,
      available: Bool, undo: Bool
  }
  func arrangement() -> Arrangement {
    let p = state.peerLink
    let cal = state.screenCalibration
    let incoming = p.unifiedLayout?.displays ?? []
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
    let tiles = zip(tileIDs, list).prefix(32).map { id, d in
      Tile(
        id: id, name: String(d.name.prefix(64)),
        host: d.hostOs.lowercased().contains("win") ? 0 : 1, x: Int(d.xMm.rounded()),
        y: Int(d.yMm.rounded()), w: max(1, Int(d.widthMm.rounded())),
        h: max(1, Int(d.heightMm.rounded())))
    }
    return Arrangement(
      tiles: tiles, warp: state.localSeamWarpEnabled, recommended: state.isLocalSeamWarpRecommended,
      active: cal.isActive, initiator: cal.isInitiator, available: valid && cal.canStartCalibration,
      undo: undoBefore != nil)
  }
  func routeLayout(_ c: Command) -> Bool {
    let p = state.peerLink
    let cal = state.screenCalibration
    switch c.op {
    case "layout.identify": state.identifyAllScreens()
    case "layout.warp": state.localSeamWarpEnabled = c.value == 1
    case "layout.start":
      guard !cal.isActive, cal.canStartCalibration, switching.isEmpty else { return false }
      cal.startCalibrationFromLocal()
    case "layout.finish", "layout.cancel":
      guard cal.isActive, cal.isInitiator else { return false }
      if c.op == "layout.cancel" {
        cal.handleSingleEscapeExit()
      } else {
        cal.commitAndFinishCalibration()
      }
    case "layout.move", "layout.undo":
      guard !cal.isActive, var layout = p.unifiedLayout, layout.displays == placements else {
        return false
      }
      var list = placements
      if c.op == "layout.undo" {
        guard let old = undoBefore, undoAfter == placements else { return false }
        list = old
      } else {
        guard let index = tileIDs.firstIndex(of: c.key) else { return false }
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
        else { return false }
        list[index] = d
      }
      guard list != placements else { return true }
      layout.displays = list
      layout.updatedAtMs = p.canonicalNowMs()
      layout.updatedByHostId = p.localHostId
      layout.applyToSystem = true
      let local = list.filter { $0.hostId == p.localHostId }
      guard local.count == list.count || p.isConnected else { return false }
      if local.count > 1 && local != placements.filter({ $0.hostId == p.localHostId }) {
        guard p.applyUnifiedLayoutToLocalSystem(layout, forceApplyEvenIfUnchanged: true) != nil
        else { return false }
      }
      undoBefore = c.op == "layout.undo" ? nil : placements
      undoAfter = list
      p.commitCalibrationUnifiedLayout(layout, broadcastToPeer: p.isConnected)
      state.refreshSystemDisplays()
    default: return false
    }
    return true
  }
}
