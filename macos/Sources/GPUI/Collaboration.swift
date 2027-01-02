import AppKit
import Combine

extension DisplaySession {
  struct PeerRow: Encodable, Equatable {
    let id: UInt32, title: String, detail: String, host: Int, link: String, actions: [String]
    var enabled: Bool?
    var progress: Int?
    var thumbnail: String?
    var kind: String?
    var stamp: UInt64?
    var device: UInt32?
  }
  struct Collaboration: Encodable, Equatable {
    var active = [PeerRow](), nearby = [PeerRow](), trusted = [PeerRow](), relay = [PeerRow]()
    var keyboard = [PeerRow](), sharing = [PeerRow](), pending = [PeerRow]()
    var clipboard = [PeerRow](), transfers = [PeerRow](), directory = [PeerRow]()
    var scanning = false, status = ""
    var mouseSpeed: Int? = nil
    var sourceMouseSpeed: Int? = nil

    enum CodingKeys: String, CodingKey {
      case active, nearby, trusted, relay, keyboard, sharing, pending, clipboard, transfers, directory
      case scanning, status
      case mouseSpeed = "mouse_speed"
      case sourceMouseSpeed = "source_mouse_speed"
    }
  }

  func bindCollaboration() {
    // History items (10), completed transfer archive (20), and 4 KiB JPEG thumbnails
    // are owned by `state.clipboardSync.historyStore` inside the Engine so headless runs
    // preserve full history across UI disconnects/restarts.
    syncOwner()
  }

  func syncOwner() {
    state.clipboardSync.syncHistoryOwner()
    let gen = state.clipboardSync.historyStore.ownerGeneration
    guard lastHistoryOwnerGeneration != gen else { return }
    lastHistoryOwnerGeneration = gen
    // Even with every window hidden, drop any cached rendering of the previous owner.
    lastCollaboration?.clipboard.removeAll()
    lastCollaboration?.transfers.removeAll()
    lastCollaboration?.sharing.removeAll { $0.actions.contains("paste") }
  }
  func peerID(_ token: String) -> UInt32 {
    peerKeys.insert(token)
    if let id = peerHandles[token] { return id }
    let id = next
    next += 1
    peerHandles[token] = id
    return id
  }
  private func cachedLocalMouseSpeedScale() -> Double {
    let now = ProcessInfo.processInfo.systemUptime
    if (now - lastMacMouseSpeedReadUptime) >= 1.0 {
      cachedMacMouseSpeedScale = KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
      lastMacMouseSpeedReadUptime = now
    }
    return cachedMacMouseSpeedScale
  }

  func collaboration() -> Collaboration {
    syncOwner()
    let p = state.peerLink
    let k = state.softKvm
    let c = state.clipboardSync
    var model = Collaboration()
    model.mouseSpeed = p.isPeerRawUnscaledMouseDeltaSupported ? p.crossMouseSpeed.percent : nil
    let isPeerMouseSource = p.isConnected && (k.currentState.isControlledByPeer || k.isPeerLeaseHoldingLocalCursor)
    if isPeerMouseSource {
      if let peerTopo = p.peerTopology, peerTopo.hostId == p.pairedPeer?.peerHostId {
        model.sourceMouseSpeed = CrossMouseSpeed.mouseSpeedMarker(peerTopo.systemMouseSpeedScale)
      } else {
        model.sourceMouseSpeed = nil
      }
    } else {
      model.sourceMouseSpeed = CrossMouseSpeed.mouseSpeedMarker(cachedLocalMouseSpeedScale())
    }
    func row(
      _ token: String, _ title: String, _ detail: String, _ actions: [String], _ os: String = "",
      _ link: String = "", on: Bool? = nil, device: String? = nil
    ) -> PeerRow {
      PeerRow(
        id: peerID(token), title: String(title.unicodeScalars.prefix(96)),
        detail: String(detail.unicodeScalars.prefix(150)),
        host: os.isEmpty ? -1 : (os.lowercased() == "windows" ? 0 : 1), link: link,
        actions: actions, enabled: on, device: device.map { peerID("host/" + $0) })
    }
    model.scanning = p.isScanning
    model.status = String(
      (p.connectionError ?? p.lastRelayNotice ?? p.connectionStatusText).prefix(128))
    let owner = p.pairedPeer?.peerHostId ?? ""
    if let a = p.pairedPeer {
      let link = p.linkDiagnostics.transport
      model.active.append(
        row(
          "active/" + owner, a.peerHostName,
          p.isConnected
            ? (p.linkDiagnostics.connectionMetadataLine ?? p.connectionStatusText)
            : p.connectionStatusText,
          p.isConnected ? ["disconnect"] : ["reconnect", "disconnect"], a.peerOs,
          p.isConnected ? (link == .wired ? "ethernet" : link == .wifi ? "wifi" : "unknown") : "",
          device: owner))
    }
    if let t = p.pendingTrustRequest {
      model.pending.append(
        row(
          "trust/\(t.hostId)/\(t.receivedAtMs)", t.hostName, "请求连接 · " + t.ip,
          ["reject", "approve"], t.os))
    }
    for a in state.trustedPeerSlots.prefix(20) {
      model.trusted.append(
        row(
          "slot/" + a.peerHostId, a.peerHostName, a.peerHostId == owner ? "当前设备" : "已信任",
          a.peerHostId == owner ? ["forget"] : ["forget", "resumeSlot"], a.peerOs,
          device: a.peerHostId))
    }
    for a in p.discoveredHosts.filter({ $0.hostId != owner }).prefix(24) {
      model.nearby.append(
        row(
          "host/" + a.hostId, a.hostName, a.isDirectLinkLocal ? "有线直连" : "局域网",
          p.isConnecting ? [] : ["connect"], a.os, a.isWired ? "ethernet" : "wifi",
          device: a.hostId))
    }
    for a in p.matchedDdcMonitors.prefix(16) {
      model.relay.append(
        row(
          "relay/" + owner + a.local.displayKey, a.local.displayName, a.peerHostName,
          a.canPullBackViaPeerRelay
            ? ["pull"]
            : (a.local.isCurrentlyActiveLocally && a.peerAnchoredVcp60 != nil ? ["push"] : [])))
    }
    model.keyboard = [
      row(
        "cross", "跨屏会话", k.lastStatusNotice ?? "鼠标采样率 · \(k.effectiveMousePollingHz) Hz", ["cross"],
        // Locking keeps the negotiated KVM session alive but stops free crossing.
        on: k.isCrossingActive && !k.isCursorLockedOnPeer),
      row(
        "cursor", "指针控制", k.isCursorLockedOnPeer ? "已锁定在当前屏幕" : "在相邻屏幕间移动指针",
        k.currentState.isPooled
          ? [k.isCursorLockedOnPeer ? "unlock" : "lock", "reclaim"] : ["reclaim"]),
      row(
        "shortcut", "跨屏快捷键", recording == nil ? k.toggleHotkey.displayString : recordingHint,
        recording == nil ? ["resetKey", "record"] : ["stopKey"]),
      row("follow", "切源跟随焦点", "切换显示器信号源时同步键鼠焦点", ["follow"], on: k.switchFocusFollow),
      row(
        "mapping", "按键映射",
        p.pairedPeer?.peerOs == "windows"
          ? "Windows 与 Alt 键对应 Mac 的 Option 与 Command 键" : "按当前系统键位发送", []),
      row(
        "permission", "设备控制和数据访问",
        k.isAccessibilityTrusted ? (k.isTapActive ? "已授权 · 输入监听中" : "已授权") : "需要授权以共享键鼠",
        k.isAccessibilityTrusted ? ["check"] : ["permission", "check"]),
    ]
    model.sharing = [row("sync", "剪贴板与文件同步", "文字、图片、文件和文件夹共用此开关", ["sync"], on: c.isEnabled)]
    model.directory = [
      row("directory", "默认接收目录", c.displayDefaultPasteDirectoryPath, ["open", "choose"])
    ]
    guard c.isEnabled, !locked, let peer = p.pairedPeer else { return model }
    let store = c.historyStore
    let clips = store.clipboardItems
    var budget = TransferAndClipboardHistoryStore.maxSnapshotThumbnailBudgetBytes
    func decorate(_ entry: inout PeerRow, _ kind: String, _ time: Date?, _ preview: ClipboardPreview?) {
      entry.kind = preview?.kind ?? kind
      if let time { entry.stamp = UInt64(max(0, time.timeIntervalSince1970)) }
      if let jpeg = preview?.jpeg, jpeg.utf8.count <= budget {
        entry.thumbnail = jpeg
        budget -= jpeg.utf8.count
      }
    }
    let remote = p.connectedPeerHostName ?? peer.peerHostName
    let remoteOS = (p.connectedPeerOs ?? peer.peerOs).lowercased() == "windows" ? "windows" : "macos"
    var pendingEntryId: String?
    if let files = c.armedRemoteFileIndex, !files.cleared, files.originHostId == owner,
      let first = files.items.first
    {
      let clip = store.clipboardItem(forOfferClock: files.clock)
      pendingEntryId = clip?.entryId
      var detail = clip?.source ?? remote
      if let clip { detail += " · " + clip.time.formatted(date: .omitted, time: .shortened) }
      var item = row(
        "index/\(files.token)", TransferAndClipboardHistoryStore.sanitizedFileName(files.primaryDisplayTitle),
        detail + " · 待粘贴", ["discard", "paste"], remoteOS)
      let kind = ClipboardPreview.fileKind(first.name, folder: first.isDir, count: files.itemCount)
      decorate(&item, kind, clip?.time, clip?.preview)
      model.sharing.append(item)
    }
    for clip in clips where clip.entryId != pendingEntryId {
      var item = PeerRow(
        id: peerID("clip/" + clip.entryId), title: clip.title,
        detail: clip.source + " · " + clip.time.formatted(date: .omitted, time: .shortened),
        host: clip.host, link: "", actions: clip.canCopy ? ["copy"] : [])
      decorate(&item, clip.kind, clip.time, clip.preview)
      model.clipboard.append(item)
    }
    let transfers = store.combinedTransfers(liveTransfers: c.transfers, includeFinished: true).prefix(40)
    let local = transfers.contains { $0.direction == .sending } ? p.localHostName : ""
    for t in transfers {
      let sending = t.direction == .sending
      let started = Date(
        timeIntervalSinceNow: t.startedAtUptime - ProcessInfo.processInfo.systemUptime)
      var info = [
        sending ? local : remote, started.formatted(date: .omitted, time: .shortened),
        sending ? "发送" : "接收", t.sizeSummaryText,
      ]
      var actions = ["dismiss"]
      switch t.phase {
      case .active, .preparing, .paused:
        info += [t.phase.isPaused ? "已暂停" : "\(t.percentageInt)%", t.speedText, t.etaText]
          .compactMap { $0 }
        actions = [t.phase.isPaused ? "resume" : "pause", "cancel"]
      case .completed:
        info.append("已完成")
        if !sending { actions.append("reveal") }
      case .failed: info.append("失败")
      case .cancelled: info.append("已取消")
      }
      if t.isDropFallbackToDefault { info.append("已回退到默认目录") }
      var name = TransferAndClipboardHistoryStore.sanitizedFileName(t.title)
      if t.totalFiles > 1 || t.itemCount > 1 {
        let total = max(t.totalFiles, t.itemCount)
        name += " (\(min(t.completedFiles, total))/\(total))"
      }
      var item = row(
        "file/" + t.transferId, name, info.joined(separator: " · "), actions,
        sending ? "macos" : remoteOS)
      if t.phase.isOngoing { item.progress = t.percentageInt }
      let kind = ClipboardPreview.fileKind(t.title, folder: t.totalFiles > 1, count: t.itemCount)
      decorate(&item, kind, started, store.preview(forTransferId: t.transferId))
      model.transfers.append(item)
    }
    return model
  }
  func endRecording() {
    guard let recording else { return }
    NotificationCenter.default.removeObserver(recording)
    self.recording = nil
    state.softKvm.isRecordingCustomTrigger = false
  }
  func recordKey(_ e: NSEvent) -> Bool {
    guard recording != nil else { return false }
    defer { publish() }
    if e.keyCode == 53 {
      endRecording()
      return true
    }
    let flags = KvmShortcutRules.cgEventFlags(from: e.modifierFlags).rawValue
    let check = SoftKvmToggleHotkeyConfig.validate(keyCode: e.keyCode, modifierFlagsRaw: flags)
    let candidate = SoftKvmToggleHotkeyConfig(keyCode: e.keyCode, modifierFlagsRaw: flags)
    if !check.isValid {
      recordingHint = check.errorMessage ?? "无效组合"
    } else if let message = KvmShortcutRules.detectConflict(for: candidate) {
      recordingHint = message
    } else {
      state.softKvm.toggleHotkey = candidate
      endRecording()
    }
    return true
  }

  func routePeer(_ cmd: Command) -> Bool {
    syncOwner()
    let id = cmd.value
    let p = state.peerLink
    let k = state.softKvm
    let c = state.clipboardSync
    let op = String(cmd.op.dropFirst(5))
    if op == "mouse_speed" {
      guard !stopped, cmd.key == 0, (25...200).contains(cmd.value) else { return false }
      return k.setCrossMouseSpeedPercentFromUI(Int(cmd.value))
    }
    func allowed() -> Bool {
      guard !stopped, let m = lastCollaboration else { return false }
      let groups = [
        m.active, m.pending, m.trusted, m.nearby, m.relay, m.keyboard, m.sharing, m.clipboard,
        m.transfers, m.directory,
      ]
      return groups.contains { $0.contains { $0.id == id && $0.actions.contains(op) } }
    }
    if id != 0 && !allowed() { return false }
    if id == 0 && !["scan", "manual", "network", "clear"].contains(op) { return false }
    switch op {
    case "scan":
      p.scanNow()
      p.refreshLinkDiagnostics()
      k.refreshAccessibilityStatus()
    case "manual":
      if let ip = NativePrompt.ask(
        "手动连接", "输入对端的 IPv4 或 IPv6 地址", fields: [("IP 地址", "")], accept: "连接")?.first, !stopped
      {
        p.connectToManualIP(ip)
      }
    case "network": state.openLocalNetworkSettings()
    case "connect":
      guard let a = p.discoveredHosts.first(where: { peerID("host/" + $0.hostId) == id }) else {
        return false
      }
      p.connect(to: a)
    case "approve": p.approvePendingTrustRequest()
    case "reject": p.rejectPendingTrustRequest()
    case "disconnect": state.disconnectActivePeerKeepingSlot()
    case "reconnect": p.reconnectNow()
    case "resumeSlot", "forget":
      guard
        let slot = state.trustedPeerSlots.first(where: { peerID("slot/" + $0.peerHostId) == id })
      else { return false }
      if op == "resumeSlot" {
        state.connectToTrustedPeerSlot(slot)
      } else if NativePrompt.ask("移除信任记录", slot.peerHostName, accept: "移除") != nil, allowed() {
        state.removeTrustedPeerSlot(slot)
      }
    case "pull", "push":
      guard NativePrompt.ask("切换共享显示器", op == "pull" ? "切回本机" : "切换至对端") != nil else { return true }
      guard allowed(),
        let a = p.matchedDdcMonitors.first(where: {
          peerID("relay/" + (p.pairedPeer?.peerHostId ?? "") + $0.local.displayKey) == id
        })
      else { return false }
      if op == "pull" && a.canPullBackViaPeerRelay {
        state.pullBackDdcMonitorFromPeer(a)
      } else if op == "push", a.local.isCurrentlyActiveLocally, let code = a.peerAnchoredVcp60,
        let ext = state.externalControllers.first(where: { $0.displayKey == a.local.displayKey })
      {
        state.switchExternalDisplayInput(ext, to: code)
      } else {
        return false
      }
    case "cross": k.toggleCrossingModeFromUI()
    case "lock", "unlock": k.toggleCursorLock()
    case "reclaim": k.reclaimCursorFromUI()
    case "permission": k.requestAccessibilityPermission()
    case "check": k.refreshAccessibilityStatus()
    case "follow": k.switchFocusFollow.toggle()
    case "resetKey": k.toggleHotkey = .defaultToggle
    case "record":
      guard let window = NSApp.keyWindow else { return false }
      k.isRecordingCustomTrigger = true
      recordingHint = "请按下快捷键 · Esc 取消"
      recording = NotificationCenter.default.addObserver(
        forName: NSWindow.didResignKeyNotification, object: window, queue: .main
      ) { [weak self] _ in
        MainActor.assumeIsolated {
          self?.endRecording()
          self?.publish()
        }
      }
      let token = recording
      later(15) { [weak self] in
        guard let self, self.recording === token else { return }
        self.endRecording()
        self.publish()
      }
    case "stopKey": endRecording()
    case "sync": c.isEnabled.toggle()
    case "paste", "discard":
      guard c.isEnabled, !locked, let files = c.armedRemoteFileIndex,
        files.originHostId == c.historyStore.ownerHostId, peerHandles["index/\(files.token)"] == id
      else { return false }
      if op == "paste" { c.pasteArmedFilesToDefaultDirectory() }
      else { c.clearArmedRemoteFiles() }
    case "open": c.openDefaultPasteDirectory()
    case "choose": c.chooseDefaultPasteDirectory()
    case "clear":
      c.clearClipboardHistory()
    case "copy":
      guard c.isEnabled, !locked,
        let a = c.historyStore.clipboardItems.first(where: { peerHandles["clip/" + $0.entryId] == id }),
        a.canCopy else { return false }
      _ = c.copyHistoryItem(entryId: a.entryId)
    case "pause", "resume", "cancel", "dismiss", "reveal":
      let allTransfers = c.historyStore.combinedTransfers(liveTransfers: c.transfers, includeFinished: true)
      guard let t = allTransfers.first(where: { peerHandles["file/" + $0.transferId] == id })
      else { return false }
      switch op {
      case "pause": c.pauseTransfer(transferId: t.transferId)
      case "resume": c.resumeTransfer(transferId: t.transferId)
      case "cancel": c.cancelTransfer(transferId: t.transferId)
      case "dismiss":
        c.dismissTransfer(transferId: t.transferId, removeFromArchive: true)
      default:
        _ = c.revealCompletedFilesInFinder(transferId: t.transferId)
      }
    default: return false
    }
    return true
  }
}
