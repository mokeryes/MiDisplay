import AppKit
import MiDisplayCoreFFI

extension DisplaySession {
  struct Level: Encodable, Equatable {
    let label: String, value: Int, volume: Bool, muted: Bool, detail: String?
    init(label: String, value: Int, volume: Bool, muted: Bool, detail: String? = nil) {
      self.label = label
      self.value = value
      self.volume = volume
      self.muted = muted
      self.detail = detail
    }
  }
  struct Banner: Encodable, Equatable {
    let kind: Int, title: String, detail: String, page: Int, screen: UInt32
  }
  struct WheelPreferences: Encodable, Equatable {
    let reverse: Bool, trackpadReverse: Bool, smooth: Bool, natural: Bool
  }
  struct EngineDiagnosticsDTO: Encodable, Equatable {
    let abiVersion: String
    let audioBackend: String
    let kvmBackend: String
    let transferBackend: String
    let transferProtocol: String
    let kvmPollingHz: UInt32
    let peerRttUs: Int32
  }
  struct Preferences: Encodable, Equatable {
    let login: Bool, dock: Bool, brightness: Bool, debug: Bool, hud: Bool, files: Bool,
      devices: Bool
    let approval: Bool, loginError: String, access: Bool, bluetooth: Bool, network: String,
      tap: Bool
    let version: String, update: String, action: String, size: String, feedback: String
    let targets: [Choice], selected: UInt32
    let wheel: WheelPreferences
    let level: Level?, banner: Banner?
    let engine: EngineDiagnosticsDTO?
  }
  func preference(_ name: String) -> Bool {
    UserDefaults.standard.object(forKey: "gpui." + name) as? Bool ?? true
  }
  func presentLevel(
    _ label: String, _ value: Int, _ volume: Bool, _ muted: Bool, _ screen: CGDirectDisplayID?,
    detail: String? = nil
  ) {
    guard !state.screenCalibration.isActive, !locked, state.showScreenHudOverlay else { return }
    displayPreview(label, value, volume, muted, screen, detail: detail)
  }
  func displayPreview(
    _ label: String, _ value: Int, _ volume: Bool, _ muted: Bool, _ screen: CGDirectDisplayID?,
    detail: String? = nil
  ) {
    guard !stopped else { return }
    targetScreen = screen
    level = Level(
      label: label, value: min(100, max(0, value)), volume: volume, muted: muted, detail: detail)
    perfTelemetry.recordTrigger(source: .force)
    publish(force: true)
    send(3)
  }
  func dismissLevel() {
    send(8)
    level = nil
    targetScreen = nil
    publish()
  }
  func notify(_ kind: Int, _ title: String, _ detail: String, page: Int, screen: UInt32 = 0) {
    guard !locked, !stopped,
      (kind != 0 || preference("files")) && (kind != 1 || preference("devices"))
    else { return }
    let next = Banner(
      kind: kind, title: String(title.unicodeScalars.prefix(96)),
      detail: String(detail.unicodeScalars.prefix(128)), page: page, screen: screen)
    if state.screenCalibration.isActive {
      deferredNotice = next
      return
    }
    let now = ProcessInfo.processInfo.systemUptime
    if banner == next && now - noticeTime < 1.0 { return }
    banner = next
    noticeTime = now
    perfTelemetry.recordTrigger(source: .force)
    publish(force: true)
    send(16)
  }
  func detectEvents(_ peers: Collaboration) {
    guard let previous = lastCollaboration else { return }
    if let active = peers.active.first, !active.link.isEmpty,
      previous.active.first?.id != active.id || previous.active.first?.link.isEmpty == true
    {
      later(0) { [weak self] in self?.notify(1, active.title + " 已连接", active.detail, page: 3) }
    }
    for t in peers.transfers
    where t.actions.contains("reveal")
      && !previous.transfers.contains(where: { $0.id == t.id && $0.actions.contains("reveal") })
    {
      later(0) { [weak self] in self?.notify(0, "已收到文件", t.title, page: 6) }
      break
    }
  }
  var brightnessTargets: [(UUID, String)] {
    state.controllers.map { ($0.id, state.resolvedMonitorName(for: $0)) }
      + state.externalControllers.map { ($0.id, $0.displayName) }
  }
  func preferences() -> Preferences {
    let permission = state.permissionSnapshot
    var action = "check"
    var update = "检查是否有新版本"
    switch state.updateState {
    case .idle: break
    case .checking:
      update = "正在检查更新"
      action = ""
    case .upToDate(let version): update = "已是最新版本 · " + version
    case .available(let version, _, _, _, _):
      update = "可用版本 · " + version
      action = "install"
    case .downloading(let version, let progress):
      update = "正在下载 \(version) · \(Int(progress*100))%"
      action = "cancel"
    case .verifying(let version):
      update = "正在校验 " + version
      action = ""
    case .installing(let version):
      update = "正在安装 " + version
      action = ""
    case .failed(let message, _): update = message
    }
    var targets = [choice("target/cursor", "跟随鼠标"), choice("target/selected", "跟随面板")]
    targets += brightnessTargets.map { choice("target/" + $0.0.uuidString, $0.1) }
    let selected: UInt32
    switch state.brightnessKeyTarget {
    case .cursor: selected = targets[0].id
    case .selected: selected = targets[1].id
    case .monitor(let id): selected = choice("target/" + id.uuidString, "").id
    }
    let abi = md_core_abi_version()
    let abiVersion = String(format: "%u.%u (0x%08X)", abi >> 16, abi & 0xFFFF, abi)
    let pod = state.softKvm.readCoreSnapshotPod() ?? state.audioMixer.readCoreSnapshotPod()
    let audioBackend: String
    switch state.audioMixer.audioBackend {
    case .rustSyncV3: audioBackend = "rustSyncV3"
    case .legacy: audioBackend = "legacy"
    }
    let kvmBackend: String
    switch state.softKvm.kvmEngineBackend {
    case .rustCoreV3: kvmBackend = "rustCoreV3"
    case .legacy: kvmBackend = "legacy"
    }
    let transferBackend: String
    switch state.clipboardSync.transferEngineBackend {
    case .rustCoreV3: transferBackend = "rustCoreV3"
    case .legacy: transferBackend = "legacy"
    }
    let transferProtocol: String
    switch state.clipboardSync.negotiatedTransferProtocol {
    case .v3RustBlake3Lz4: transferProtocol = "v3-blake3-lz4"
    case .v2Legacy, .unknown: transferProtocol = "v2-legacy"
    }
    let podPolling = pod.map { UInt32($0.header.kvm_polling_rate_hz) } ?? 0
    let kvmPollingHz = podPolling > 0 ? podPolling : UInt32(max(0, state.softKvm.effectiveMousePollingHz))
    let peerRttUs: Int32
    if state.peerLink.isConnected {
      let podRtt = pod?.header.min_peer_rtt_us ?? -1
      if podRtt > 0 {
        peerRttUs = podRtt
      } else {
        let diag = state.peerLink.linkDiagnostics
        if let minClockRtt = diag.clockSyncMinRttUs, minClockRtt > 0 {
          peerRttUs = Int32(clamping: minClockRtt)
        } else if diag.rttStats.sampleCount > 0 && diag.rttStats.medianMs > 0 {
          peerRttUs = Int32(clamping: diag.rttStats.medianMs * 1000)
        } else if diag.rttStats.sampleCount > 0 && diag.rttStats.latestMs > 0 {
          peerRttUs = Int32(clamping: diag.rttStats.latestMs * 1000)
        } else {
          peerRttUs = podRtt >= 0 ? podRtt : 0
        }
      }
    } else {
      peerRttUs = -1
    }
    let engine = EngineDiagnosticsDTO(
      abiVersion: abiVersion,
      audioBackend: audioBackend,
      kvmBackend: kvmBackend,
      transferBackend: transferBackend,
      transferProtocol: transferProtocol,
      kvmPollingHz: kvmPollingHz,
      peerRttUs: peerRttUs)
    let wheel = state.softKvm.wheelSettings
    return Preferences(
      login: state.launchAtLoginEnabled, dock: state.showDockIcon,
      brightness: state.captureBrightnessKeys, debug: state.debugLoggingEnabled,
      hud: state.showScreenHudOverlay, files: preference("files"), devices: preference("devices"),
      approval: state.launchAtLoginStatus.requiresApproval,
      loginError: state.launchAtLoginError ?? "", access: permission.accessibility,
      bluetooth: permission.bluetooth == .allowed,
      network: permission.localNetwork == .granted
        ? "已授权" : permission.localNetwork == .checking ? "检测中" : "需要授权", tap: state.volumeTapActive,
      version: state.currentAppVersion, update: update, action: action,
      size: state.logSizeDescription, feedback: state.diagnosticLogNotice ?? "", targets: targets,
      selected: selected,
      wheel: WheelPreferences(
        reverse: wheel.options.reverse, trackpadReverse: wheel.options.trackpadReverse,
        smooth: wheel.options.smooth, natural: wheel.natural),
      level: level, banner: banner, engine: engine)
  }
  func configure(_ cmd: Command) -> Bool {
    let on = cmd.value == 1
    switch cmd.op {
    case "pref.refresh":
      state.refreshSystemPermissions(reprobeLocalNetwork: true)
      state.refreshLaunchAtLoginStatus()
      state.refreshLogSize()
      state.refreshVolumeKeyCapture()
    case "pref.login": state.setLaunchAtLogin(on)
    case "pref.approval": state.openLoginItemsSettings()
    case "pref.dock": state.showDockIcon = on
    case "pref.wheelReverse": state.softKvm.setWheelReverseEnabled(on)
    case "pref.trackpadReverse": state.softKvm.setTrackpadReverseEnabled(on)
    case "pref.wheelSmooth": state.softKvm.setWheelSmoothEnabled(on)
    case "pref.brightness": state.captureBrightnessKeys = on
    case "pref.target":
      if cmd.value == choice("target/cursor", "").id {
        state.brightnessKeyTarget = .cursor
      } else if cmd.value == choice("target/selected", "").id {
        state.brightnessKeyTarget = .selected
      } else if let t = brightnessTargets.first(where: {
        choice("target/" + $0.0.uuidString, "").id == cmd.value
      }) {
        state.brightnessKeyTarget = .monitor(t.0)
      } else {
        return false
      }
    case "pref.hud": state.showScreenHudOverlay = on
    case "pref.files", "pref.devices":
      UserDefaults.standard.set(on, forKey: "gpui." + cmd.op.dropFirst(5))
    case "pref.access": state.openAccessibilitySettings()
    case "pref.bluetooth": state.openBluetoothSettings()
    case "pref.network": state.openLocalNetworkSettings()
    case "pref.debug": state.debugLoggingEnabled = on
    case "pref.logs": state.openLogsInFinder()
    case "pref.export": state.exportDiagnosticLog()
    case "pref.clear":
      if NativePrompt.ask("清空诊断日志", "清空后无法恢复。", accept: "清空") != nil { state.clearLogs() }
    case "pref.check": if !state.isUpdateBusy { state.checkForUpdates() }
    case "pref.install":
      guard case .available(let version, _, _, _, _) = state.updateState else { return false }
      if NativePrompt.ask("下载并安装 " + version, "将替换当前应用并自动重启。", accept: "继续") != nil,
        case .available(let current, _, _, _, _) = state.updateState, current == version
      {
        state.installAvailableUpdate()
      }
    case "pref.cancel": state.cancelUpdateDownload()
    case "pref.preview":
      targetScreen = nil
      level = Level(label: "亮度预览", value: 72, volume: false, muted: false, detail: nil)
      perfTelemetry.recordTrigger(source: .force)
      publish(force: true)
      send(3)
    case "pref.test":
      banner = nil
      perfTelemetry.recordTrigger(source: .force)
      publish(force: true)
      send(16)
    default: return false
    }
    return true
  }
}
