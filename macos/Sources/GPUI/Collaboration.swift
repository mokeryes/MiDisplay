import AppKit
import Combine

extension DisplaySession {
  struct HistoryItem {
    let id: UInt32, text: String?, png: Data?, time: Date
    let title: String, source: String, kind: String, host: Int
    // Only an incoming file offer has a clock. Never retain its capability in a history item.
    let clock: UInt64?
    var preview: ClipboardPreview?
  }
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
    let c = state.clipboardSync
    syncOwner()
    c.receivedContent = { [weak self] text, png in
      if let text { self?.remember("text", title: text, text: text) }
      else if let png { self?.remember("image", title: "图片", png: png) }
    }
    c.sharedCopyForHistory = { [weak self] payload in
      switch payload {
      case .plainText(let text): self?.remember("text", title: text, local: true, text: text)
      case .pngImage(let data): self?.remember("image", title: "图片", local: true, png: data)
      case .fileURLs(let urls):
        guard let first = urls.first else { return }
        let name = Self.fileName(first.lastPathComponent)
        let kind = ClipboardPreview.fileKind(name, folder: first.hasDirectoryPath, count: urls.count)
        self?.remember(
          kind, title: urls.count > 1 ? "\(name) 等 \(urls.count) 个项目" : name, local: true,
          file: urls.count == 1 ? first : nil)
      }
    }
    c.receivedIndexForHistory = { [weak self] index in
      guard let self, !index.cleared, let first = index.items.first,
        index.originHostId == self.state.peerLink.connectedPeerHostId else { return }
      self.remember(
        ClipboardPreview.fileKind(first.name, folder: first.isDir, count: index.itemCount),
        title: Self.fileName(index.primaryDisplayTitle), clock: index.clock)
    }
    c.filePasteForHistory = { [weak self] transfer, clock in
      guard let self, self.clips.contains(where: { $0.clock == clock }) else { return }
      self.pastedClocks[transfer] = clock
    }
    // Terminal transfers can disappear before the panel reopens. Observe their normal
    // progress stream, without requesting a file just to obtain a preview.
    historySubscription = c.$transfers.sink { [weak self] in self?.archiveTransfers($0) }
  }

  private static func fileName(_ value: String) -> String {
    let name = value.replacingOccurrences(of: "\\", with: "/").split(separator: "/").last
    return name.map(String.init) ?? "文件"
  }

  private func remember(
    _ kind: String, title: String, local: Bool = false, text: String? = nil, png: Data? = nil,
    file: URL? = nil, clock: UInt64? = nil
  ) {
    let p = state.peerLink
    guard !stopped, state.clipboardSync.isEnabled, let peer = p.pairedPeer,
      p.connectedPeerHostId == peer.peerHostId
    else { return }
    syncOwner()
    let source = local ? p.localHostName : (p.connectedPeerHostName ?? peer.peerHostName)
    let windows = (p.connectedPeerOs ?? peer.peerOs).lowercased() == "windows"
    let host = local || !windows ? 1 : 0
    // Larger copies still have a source and preview. Only retain a payload
    // when it fits the existing per-item limit for the Copy action.
    let reusable = (text?.utf8.count ?? png?.count ?? 0) <= ClipboardPreview.payloadLimit
    var item = HistoryItem(
      id: next, text: reusable ? text : nil, png: reusable ? png : nil, time: Date(),
      title: String(title.unicodeScalars.prefix(96)),
      source: String(source.unicodeScalars.prefix(96)), kind: kind, host: host, clock: clock)
    if let input = png.map(ClipboardPreview.Source.png) ?? file.map(ClipboardPreview.Source.file) {
      item.preview = ClipboardPreview(input, kind: kind) { [weak self] in self?.schedule() }
    }
    clips.insert(item, at: 0)
    next += 1
    clips = Array(clips.prefix(10))
    prunePreviews()
    schedule()
  }

  private func archiveTransfers(_ snapshots: [TransferProgressSnapshot]) {
    guard !stopped else { return }
    syncOwner()
    guard historyOwner != nil, state.clipboardSync.isEnabled else { return }
    var changed = false
    for t in snapshots where t.phase.isTerminal && t.startedAtUptime >= historyStart {
      guard !finished.contains(where: { $0.transferId == t.transferId }) else { continue }
      changed = true
      finished.append(t)
      let clock = pastedClocks.removeValue(forKey: t.transferId)
      guard t.phase == .completed, t.direction == .receiving, t.itemCount == 1,
        t.finalizedURLs.count == 1, let file = t.finalizedURLs.first else { continue }
      let kind = ClipboardPreview.fileKind(file.lastPathComponent, folder: file.hasDirectoryPath, count: 1)
      let preview = ClipboardPreview(.file(file), kind: kind) { [weak self] in self?.schedule() }
      transferPreviews[t.transferId] = preview
      if let clock, let i = clips.firstIndex(where: { $0.clock == clock }) {
        clips[i].preview = preview
      }
    }
    guard changed else { return }
    finished = Array(finished.sorted { $0.startedAtUptime > $1.startedAtUptime }.prefix(20))
    prunePreviews()
  }

  private func prunePreviews() {
    // Each entry can own at most one 4 KiB thumbnail. Keep at most ten, sharing
    // a completed download's thumbnail between its offer and transfer row.
    var kept = Set(clips.compactMap { $0.preview?.mediaID })
    var current = [String: ClipboardPreview]()
    for t in finished {
      guard let preview = transferPreviews[t.transferId] else { continue }
      if let key = preview.mediaID {
        guard kept.count < 10 || kept.contains(key) else { continue }
        kept.insert(key)
      }
      current[t.transferId] = preview
    }
    transferPreviews = current
  }

  func syncOwner() {
    let owner = state.clipboardSync.isEnabled ? state.peerLink.pairedPeer?.peerHostId : nil
    guard historyOwner != owner else { return }
    clips.removeAll()
    finished.removeAll()
    transferPreviews.removeAll()
    pastedClocks.removeAll()
    historyStart = ProcessInfo.processInfo.systemUptime
    historyOwner = owner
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
    var budget = 40 * 1024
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
    var pendingID: UInt32?
    if let files = c.armedRemoteFileIndex, !files.cleared, files.originHostId == owner,
      let first = files.items.first
    {
      let clip = clips.first { $0.clock == files.clock }
      pendingID = clip?.id
      var detail = clip?.source ?? remote
      if let clip { detail += " · " + clip.time.formatted(date: .omitted, time: .shortened) }
      var item = row(
        "index/\(files.token)", Self.fileName(files.primaryDisplayTitle), detail + " · 待粘贴",
        ["discard", "paste"], remoteOS)
      let kind = ClipboardPreview.fileKind(first.name, folder: first.isDir, count: files.itemCount)
      decorate(&item, kind, clip?.time, clip?.preview)
      model.sharing.append(item)
    }
    for clip in clips where clip.id != pendingID {
      var item = PeerRow(
        id: clip.id, title: clip.title,
        detail: clip.source + " · " + clip.time.formatted(date: .omitted, time: .shortened),
        host: clip.host, link: "", actions: clip.text != nil || clip.png != nil ? ["copy"] : [])
      decorate(&item, clip.kind, clip.time, clip.preview)
      model.clipboard.append(item)
    }
    let ongoing = c.transfers.filter { $0.phase.isOngoing && $0.startedAtUptime >= historyStart }
    let transfers = (ongoing + finished).prefix(40)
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
      var name = Self.fileName(t.title)
      if t.totalFiles > 1 || t.itemCount > 1 {
        let total = max(t.totalFiles, t.itemCount)
        name += " (\(min(t.completedFiles, total))/\(total))"
      }
      var item = row(
        "file/" + t.transferId, name, info.joined(separator: " · "), actions,
        sending ? "macos" : remoteOS)
      if t.phase.isOngoing { item.progress = t.percentageInt }
      let kind = ClipboardPreview.fileKind(t.title, folder: t.totalFiles > 1, count: t.itemCount)
      decorate(&item, kind, started, transferPreviews[t.transferId])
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
        files.originHostId == historyOwner, peerHandles["index/\(files.token)"] == id
      else { return false }
      if op == "paste" { c.pasteArmedFilesToDefaultDirectory() }
      else { c.clearArmedRemoteFiles() }
    case "open": c.openDefaultPasteDirectory()
    case "choose": c.chooseDefaultPasteDirectory()
    case "clear":
      clips.removeAll()
      pastedClocks.removeAll()
    case "copy":
      guard c.isEnabled, !locked, let a = clips.first(where: { $0.id == id }),
        a.text != nil || a.png != nil else { return false }
      c.copyReceived(a.text, a.png)
    case "pause", "resume", "cancel", "dismiss", "reveal":
      guard let t = (c.transfers + finished).first(where: { peerID("file/" + $0.transferId) == id })
      else { return false }
      switch op {
      case "pause": c.pauseTransfer(transferId: t.transferId)
      case "resume": c.resumeTransfer(transferId: t.transferId)
      case "cancel": c.cancelTransfer(transferId: t.transferId)
      case "dismiss":
        c.dismissTransfer(transferId: t.transferId)
        finished.removeAll { $0.transferId == t.transferId }
        transferPreviews[t.transferId] = nil
      default:
        if !t.finalizedURLs.isEmpty {
          NSWorkspace.shared.activateFileViewerSelecting(t.finalizedURLs)
        } else if let url = t.destinationURL {
          NSWorkspace.shared.activateFileViewerSelecting([url])
        }
      }
    default: return false
    }
    return true
  }
}
