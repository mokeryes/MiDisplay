import AppKit

extension DisplaySession {
  struct Received {
    let id: UInt32, text: String?, png: Data?, time: Date
  }
  struct PeerRow: Encodable, Equatable {
    let id: UInt32, title: String, detail: String, host: Int, link: String, actions: [String]
    var enabled: Bool?
    var progress: Int?
  }
  struct Collaboration: Encodable, Equatable {
    var active = [PeerRow](), nearby = [PeerRow](), trusted = [PeerRow](), relay = [PeerRow]()
    var keyboard = [PeerRow](), sharing = [PeerRow](), pending = [PeerRow]()
    var clipboard = [PeerRow](), transfers = [PeerRow](), directory = [PeerRow]()
    var scanning = false, status = ""
  }

  func bindCollaboration() {
    state.clipboardSync.receivedContent = { [weak self] text, png in
      guard let self, self.state.clipboardSync.isEnabled, self.state.peerLink.isConnected,
        (text?.utf8.count ?? png?.count ?? 0) <= 2_097_152
      else { return }
      self.syncOwner()
      self.clips.insert(Received(id: self.next, text: text, png: png, time: Date()), at: 0)
      self.next += 1
      self.clips = Array(self.clips.prefix(10))
      self.publish()
    }
  }

  func syncOwner() {
    let owner = state.peerLink.pairedPeer?.peerHostId
    if historyOwner != owner || !state.clipboardSync.isEnabled {
      clips.removeAll()
      finished.removeAll()
      historyOwner = owner
    }
  }
  func peerID(_ token: String) -> UInt32 {
    peerKeys.insert(token)
    if let id = peerHandles[token] { return id }
    let id = next
    next += 1
    peerHandles[token] = id
    return id
  }
  func collaboration() -> Collaboration {
    syncOwner()
    let p = state.peerLink
    let k = state.softKvm
    let c = state.clipboardSync
    var model = Collaboration()
    func row(
      _ token: String, _ title: String, _ detail: String, _ actions: [String], _ os: String = "",
      _ link: String = "", on: Bool? = nil
    ) -> PeerRow {
      PeerRow(
        id: peerID(token), title: String(title.unicodeScalars.prefix(96)),
        detail: String(detail.unicodeScalars.prefix(150)),
        host: os.isEmpty ? -1 : (os.lowercased() == "windows" ? 0 : 1), link: link,
        actions: actions, enabled: on)
    }
    model.scanning = p.isScanning
    model.status = String(
      (p.connectionError ?? p.lastRelayNotice ?? p.connectionStatusText).prefix(128))
    let owner = historyOwner ?? ""
    if let a = p.pairedPeer {
      let link = p.linkDiagnostics.transport
      model.active.append(
        row(
          "active/" + owner, a.peerHostName,
          p.isConnected
            ? (p.linkDiagnostics.connectionMetadataLine ?? p.connectionStatusText)
            : p.connectionStatusText,
          p.isConnected ? ["disconnect"] : ["reconnect", "disconnect"], a.peerOs,
          p.isConnected ? (link == .wired ? "ethernet" : link == .wifi ? "wifi" : "unknown") : ""))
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
          a.peerHostId == owner ? ["forget"] : ["forget", "resumeSlot"], a.peerOs))
    }
    for a in p.discoveredHosts.filter({ $0.hostId != owner }).prefix(24) {
      model.nearby.append(
        row(
          "host/" + a.hostId, a.hostName, a.isDirectLinkLocal ? "有线直连" : "局域网",
          p.isConnecting ? [] : ["connect"], a.os, a.isWired ? "ethernet" : "wifi"))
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
    if let files = c.armedRemoteFileIndex {
      model.sharing.append(
        row(
          "index/\(files.token)", files.items.first?.name ?? "待接收文件",
          "共 \(files.itemCount) 项 · 待粘贴", ["discard", "paste"]))
    }
    model.directory = [
      row("directory", "默认接收目录", c.displayDefaultPasteDirectoryPath, ["open", "choose"])
    ]
    for clip in clips {
      model.clipboard.append(
        PeerRow(
          id: clip.id, title: clip.text.map { String($0.unicodeScalars.prefix(96)) } ?? "图片",
          detail: (p.pairedPeer?.peerHostName ?? "") + " · "
            + clip.time.formatted(date: .omitted, time: .shortened), host: -1, link: "",
          actions: ["copy"]))
    }
    for t in c.transfers where t.phase.isTerminal && c.isEnabled {
      finished.removeAll { $0.transferId == t.transferId }
      finished.insert(t, at: 0)
    }
    finished = Array(finished.sorted { $0.startedAtUptime > $1.startedAtUptime }.prefix(20))
    for t in (c.transfers.filter { $0.phase.isOngoing } + finished).prefix(40) {
      var info = [t.direction == .sending ? "发送" : "接收", t.sizeSummaryText]
      var actions = ["dismiss"]
      switch t.phase {
      case .active, .preparing, .paused:
        info += [t.phase.isPaused ? "已暂停" : "\(t.percentageInt)%", t.speedText, t.etaText]
          .compactMap { $0 }
        actions = [t.phase.isPaused ? "resume" : "pause", "cancel"]
      case .completed:
        info.append("已完成")
        if t.direction == .receiving { actions.append("reveal") }
      case .failed(let reason): info.append("失败 · " + reason)
      case .cancelled: info.append("已取消")
      }
      if t.isDropFallbackToDefault { info.insert(t.fallbackNoticePathSummary ?? "已回退到默认目录", at: 0) }
      let started = Date(
        timeIntervalSinceNow: t.startedAtUptime - ProcessInfo.processInfo.systemUptime)
      info.append(
        (p.pairedPeer?.peerHostName ?? "") + " · "
          + started.formatted(date: .omitted, time: .shortened))
      var item = row(
        "file/" + t.transferId, t.displayTitleWithCount, info.joined(separator: " · "), actions)
      if t.phase.isOngoing { item.progress = t.percentageInt }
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
    let id = cmd.value
    let p = state.peerLink
    let k = state.softKvm
    let c = state.clipboardSync
    let op = String(cmd.op.dropFirst(5))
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
    case "paste": c.pasteArmedFilesToDefaultDirectory()
    case "discard": c.clearArmedRemoteFiles()
    case "open": c.openDefaultPasteDirectory()
    case "choose": c.chooseDefaultPasteDirectory()
    case "clear": clips.removeAll()
    case "copy":
      guard let a = clips.first(where: { $0.id == id }) else { return false }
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
