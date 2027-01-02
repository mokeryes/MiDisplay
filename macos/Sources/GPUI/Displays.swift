import AppKit
import Combine

/// One native owner. The UI only sees session-scoped numeric handles, never addresses or serials.
@MainActor final class DisplaySession {
  typealias DisplayModeOption = DisplayModeOptionSnapshot
  struct Port: Codable, Equatable {
    let code: UInt32
    let label: String
    let host: Int
  }
  struct Screen: Codable, Equatable {
    let key: UInt32, name: String, builtin: Bool, width: Int, height: Int, hz: Int
    let rotation: Int, canRotate: Bool, modes: [DisplayModeOption]
    let mmW: Int, mmH: Int, channel: String, light: Int, off: Bool, canOff: Bool
    let ports: [Port], input: UInt32, writable: Bool
    let detail: Detail
  }
  struct Hardware: Encodable, Equatable {
    struct Panel: Encodable, Equatable {
      let id: UInt32, name: String, input: UInt32, online: Bool, ports: [UInt32], rebuildPorts: [UInt32]
    }
    let panels: [Panel], busy: Bool, cancelId: UInt32, status: String

    let rebuildSupported: Bool, rebuildHint: String

    init(_ state: HandoffSession, offer: RebuildProxyOffer) {
      rebuildSupported = offer.supported
      rebuildHint = offer.hint
      panels = state.panels.map {
        Panel(id: $0.key, name: $0.name, input: $0.source, online: $0.online,
              ports: $0.inputs, rebuildPorts: offer.ports[$0.key] ?? [])
      }
      busy = state.transaction != nil
      cancelId = state.cancelId
      status = state.status
    }
  }
  struct Snapshot: Encodable {
    let version = 1
    let hardware: Hardware
    let session: UInt32, generation: UInt32, displays: [Screen], overflow: Bool
    let ack: UInt64, result: String, collaboration: Collaboration, audio: Audio,
      layout: Arrangement, preferences: Preferences
  }
  struct Command: Decodable {
    struct IdentifyLabel: Decodable {
      let monitor: UInt32, screen: UInt32, number: Int, name: String
    }
    struct LayoutMove: Decodable {
      let id: UInt32
      let x: Int
      let y: Int
    }
    let version: Int, session: UInt32, generation: UInt32, key: UInt32, request: UInt64
    let op: String, value: UInt32
    let identify: [IdentifyLabel]?
    let moves: [LayoutMove]?
  }
  let state = AppState(
    deferStartupServices: true,
    disableLanBind: launchOptions.noLanBind,
    configDirURL: launchOptions.configDirURL
  )
  var peerHandles = [String: UInt32]()
  var peerKeys = Set<String>()
  var toolTokens = [String: UInt32]()
  var feedback = [UInt32: String]()
  var toolTasks = Set<UInt32>()
  var profiles = [UInt32: UUID]()
  var bindings = [UInt32: UUID]()
  var mappings: [String: [String: Int]] = {
    guard
      let raw = UserDefaults.standard.dictionary(forKey: "g4-display-maps")
        as? [String: [String: Int]]
    else { return [:] }
    return raw.mapValues { $0.filter { (-1...1).contains($0.value) } }
  }()
  let session = UInt32.random(in: 1...UInt32.max)
  var handles = [String: UInt32]()
  var aliases =
    UserDefaults.standard.dictionary(forKey: "g3-display-aliases") as? [String: String] ?? [:]
  func rename(_ key: UInt32, _ rawName: String) -> Bool {
    let topologyFlag: UInt32 = 0x8000_0000
    let detached = key & topologyFlag != 0
    let monitors = lastLayout?.topology?.monitors ?? []
    let candidates = monitors.filter { detached ? $0.id == (key & ~topologyFlag) : $0.displayKey == key }
    let monitor = candidates.first
    guard candidates.count <= 1, let name = PhysicalMergedGroup.normalizedName(rawName),
      !last.contains(where: { $0.key != key && $0.name == name }),
      !monitors.contains(where: { $0.id != monitor?.id && $0.name == name })
    else { return false }
    if detached || monitor?.merged == true {
      guard let monitor, monitor.connectedLocally, !monitor.builtin,
        !detached || monitor.displayKey == 0,
        let stable = topoMonitorKeyById[monitor.id] else { return false }
      let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
      let current = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
      guard let panel = current.monitors.first(where: { $0.stableKey == stable }),
        state.peerLink.participatesInDisplayIdentify(panel) else { return false }
      if stable.hasPrefix("grp:") {
        guard state.peerLink.renameSharedMonitor(panel, name: name) else { return false }
        perfTelemetry.recordTrigger(source: .force)
        publish(force: true)
        return true
      }
      if detached {
        // Implicit matches have no agreed persistent group. Keep a local label.
        let token = localEndpointKey(panel) ?? "topology:" + stable
        aliases["topology:" + stable] = nil
        aliases[token] = name
        UserDefaults.standard.set(aliases, forKey: "g3-display-aliases")
        perfTelemetry.recordTrigger(source: .force)
        publish(force: true)
        return true
      }
    }
    guard let token = handles.first(where: { $0.value == key })?.key,
      let id = ids[key], let d = state.systemDisplays.first(where: { $0.id == id }) else {
      return false
    }
    if let monitor, let stable = topoMonitorKeyById[monitor.id] { aliases["topology:" + stable] = nil }
    if let smart = state.resolvedMonitor(for: id) {
      var profile = smart.profile
      profile.name = name
      state.updateMonitor(profile)
      aliases[token] = nil
    } else if let ext = state.externalController(forDisplayId: id) {
      ext.setCustomName(name)
      aliases[token] = nil
    } else if d.isSmartMonitor {
      state.upsertProfile(for: d) { $0.name = name }
      aliases[token] = nil
    } else {
      aliases[token] = name
    }
    UserDefaults.standard.set(aliases, forKey: "g3-display-aliases")
    perfTelemetry.recordTrigger(source: .force)
    publish(force: true)
    return true
  }
  var next: UInt32 = 1
  var generation: UInt32 = 0
  var ids = [UInt32: CGDirectDisplayID]()
  var last = [Screen]()
  var observers = Set<AnyCancellable>()
  var observed = [ObjectIdentifier]()
  var scheduled = false
  var stopped = false
  var newest = [UInt32: UInt64]()
  var switching = Set<UInt32>()
  var jobs = [UInt32: Task<Void, Never>]()
  var readback = [UInt32: (value: Int, expected: Int)]()
  var inputReads = [UInt32: (value: UInt32, expected: UInt32)]()
  var lastRequest = [UInt32: UInt64]()
  var targetScreen: CGDirectDisplayID?
  var signals = [DispatchSourceSignal]()
  var placements = [UnifiedDisplayPlacement]()
  var tileIDs = [UInt32]()
  var topoMonitorHandles = [String: UInt32]()
  var topoPortHandles = [String: UInt32]()
  var topoMonitorKeyById = [UInt32: String]()
  var topoPortRefById = [UInt32: (monitorKey: String, portId: String, label: String)]()
  var undoBefore: [UnifiedDisplayPlacement]?, undoAfter: [UnifiedDisplayPlacement]?
  var lastLayout: Arrangement?
  var lastPreferences: Preferences?
  var level: Level?
  var banner: Banner?
  var deferredNotice: Banner?
  var noticeTime: TimeInterval = 0
  var locked = false
  var lockObservers = [NSObjectProtocol]()
  var lastAudio: Audio?
  var lastCollaboration: Collaboration?
  var lastHistoryOwnerGeneration: UInt64 = 0
  var recording: NSObjectProtocol?
  var recordingHint = ""
  var lastOverflow = false
  var lastHardware: Hardware?
  var hardwareSession: UInt64 = 0
  private var hardwareIdentity: [HandoffPanel] = []
  private var hardwareBusy = false
  private var rebuildOffer: RebuildProxyOffer?
  let perfTelemetry = GpuiPerfTelemetryTracker()
  private(set) var openWindowRoles: UInt32 = 0
  private var needsPublishOnPresent = false
  private var lastMenuBarSignature: (MenuBarVisualState, Int, Bool, Bool)?
  var cachedMacMouseSpeedScale: Double = 1.0
  var lastMacMouseSpeedReadUptime: TimeInterval = -10.0
  private var controlRuntime: MacControlServiceRuntime?

  func setOpenWindowRoles(_ roles: UInt32) {
    let wasHidden = openWindowRoles == 0
    openWindowRoles = roles
    if wasHidden && roles != 0 {
      publishIfPending()
    }
  }

  func publishIfPending() {
    guard needsPublishOnPresent, !stopped else { return }
    needsPublishOnPresent = false
    perfTelemetry.recordTrigger(source: .windowPresent)
    publish(force: true)
  }

  private func updateMenuBarIconIfNeeded() {
    let visualState = state.menuBarVisualState
    let progressBucket: Int
    if let active = state.clipboardSync.activeTransfer, active.phase.isOngoing {
      progressBucket = max(0, min(100, active.percentageInt))
    } else {
      progressBucket = -1
    }
    let kvmActive = state.softKvm.isCrossingActive
    let kvmLockedOnPeer = state.softKvm.isCursorLockedOnPeer
    let signature = (visualState, progressBucket, kvmActive, kvmLockedOnPeer)
    if let last = lastMenuBarSignature, last == signature { return }
    lastMenuBarSignature = signature
    host.refreshStatusBarIcon()
  }

  func start() {
    state.peerLink.onIncomingDisplayIdentify = { [weak self] targets in
      guard let self, !self.stopped, !self.locked else { return }
      self.showPeerIdentifiers(targets)
    }
    state.onOpenControlCenterPage = { page in host.openCenterPage(page) }
    state.onDismissQuickPanel = { host.outside() }
    state.onRequestGracefulQuit = { send(6) }
    state.onNotifyUser = { [weak self] kind, title, detail, page in
      self?.notify(kind, title, detail, page: page)
    }
    VolumeHUDController.shared.onPresentExternalHud = { [weak self] label, percent, isVolume, isMuted, targetDisplayId, detail in
      self?.presentLevel(label, percent, isVolume, isMuted, targetDisplayId, detail: detail)
    }
    VolumeHUDController.shared.onDismissExternalHud = { [weak self] in
      self?.dismissLevel()
    }
    InputSwitchHUD.shared.onPresentExternalNotice = { [weak self] kind, title, detail, page in
      self?.notify(kind, title, detail, page: page)
    }
    state.clipboardSync.onOpenFilesPanel = { host.openCenterPage(6) }
    state.peerLink.isSynergyPageVisibleProvider = {
      // Only the visible Devices page has the inline approval controls.
      guard (host.openWindowRoles & (1 << 2)) != 0, host.activeCenterPage == 3,
            let center = host.center else { return false }
      return center.isKeyWindow && center.isVisible && !center.isMiniaturized
        && center.occlusionState.contains(.visible)
    }
    state.displayManager.onDisplayCapabilityCacheUpdated = { [weak self] in
      MainActor.assumeIsolated { self?.schedule(source: .capabilityCache) }
    }
    state.audioMixer.isMicLevelUiVisibleProvider = { [weak self] in
      guard let self else { return false }
      let panelShowingMixer = (self.openWindowRoles & (1 << 1)) != 0 && self.state.showAudioMixerInPanel
      let centerShowingAudio = (self.openWindowRoles & (1 << 2)) != 0
        && host.activeCenterPage == 7
        && host.center?.isVisible == true
        && host.center?.isMiniaturized == false
      return panelShowingMixer || centerShowingAudio
    }
    state.peerLink.isLinkDiagnosticsUiVisibleProvider = { [weak self] in
      guard let self else { return false }
      guard (self.openWindowRoles & (1 << 2)) != 0,
            let center = host.center,
            center.isVisible, !center.isMiniaturized else { return false }
      return host.activeCenterPage == 3 || host.activeCenterPage == 4
        || host.activeCenterPage == 10 || host.activeCenterPage == 11
    }
    state.softKvm.onCrossedSessionTelemetryStarted = { [weak self] in
      guard let self else { return }
      self.perfTelemetry.beginSessionWindow(
        displayBaseline: self.state.displayManager.perfTelemetrySnapshot()
      )
    }
    state.softKvm.onBuildGpuiPerfSessionDeltaLine = { [weak self] in
      guard let self else { return nil }
      return self.perfTelemetry.buildSessionDeltaLine(
        currentDisplay: self.state.displayManager.perfTelemetrySnapshot()
      )
    }
    state.gpuiPerfTelemetrySummaryProvider = { [weak self] in
      guard let self else { return "" }
      return self.perfTelemetry.formatDiagnosticHeaderBlock(
        display: self.state.displayManager.perfTelemetrySnapshot()
      )
    }
    bindCollaboration()
    for name in ["com.apple.screenIsLocked", "com.apple.screenIsUnlocked"] {
      let token = DistributedNotificationCenter.default().addObserver(
        forName: Notification.Name(name), object: nil, queue: .main
      ) { [weak self] _ in
        MainActor.assumeIsolated {
          guard let self else { return }
          self.locked = name.hasSuffix("Locked")
          if self.locked {
            self.banner = nil
            self.level = nil
            self.deferredNotice = nil
            send(17)
            send(8)
            send(7)
          }
          self.schedule(source: .appState)
        }
      }
      lockObservers.append(token)
    }
    for sig in [SIGINT, SIGTERM, SIGHUP] {
      signal(sig, SIG_IGN)
      let channel = DispatchSource.makeSignalSource(signal: sig, queue: .main)
      channel.setEventHandler { send(6) }
      channel.resume()
      signals.append(channel)
    }
    // Phase 1 默认 GUI 进程同步开放双通道控制面 UDS（自动基准模式除外，避免与常驻引擎争抢默认 socket）
    if !launchOptions.isAutomaticGuiMode || launchOptions.isIsolatedConfigDir {
      controlRuntime = MacControlServiceRuntime(
        state: state,
        options: launchOptions,
        uiConnectedProvider: { true },
        onStopRequested: { _, _ in send(6) }
      )
    }
    state.refreshBuiltinDisplayBrightness()
    perfTelemetry.recordTrigger(source: .force)
    publish(force: true)
  }

  func observe() {
    let objects =
      state.controllers.map(ObjectIdentifier.init)
      + state.externalControllers.map(ObjectIdentifier.init)
    if observed == objects && !observers.isEmpty { return }
    observed = objects
    observers.removeAll()
    state.objectWillChange.sink { [weak self] in
      guard let self, !self.state.isForwardingSubcontrollerChange else { return }
      DispatchQueue.main.async { self.schedule(source: .appState) }
    }.store(in: &self.observers)
    let watch: (ObservableObjectPublisher, GpuiPublishTriggerSource) -> Void = { [weak self] pub, source in
      guard let self else { return }
      pub.sink { [weak self] in
        DispatchQueue.main.async { self?.schedule(source: source) }
      }.store(in: &self.observers)
    }
    watch(state.audioMixer.objectWillChange, .audioMixer)
    watch(state.peerLink.objectWillChange, .peerLink)
    watch(state.softKvm.objectWillChange, .softKvm)
    watch(state.clipboardSync.objectWillChange, .clipboardSync)
    for item in state.controllers { watch(item.objectWillChange, .monitor) }
    for item in state.externalControllers { watch(item.objectWillChange, .externalDisplay) }
  }
  func schedule(source: GpuiPublishTriggerSource = .command) {
    guard !stopped else { return }
    perfTelemetry.recordTrigger(source: source)
    syncOwner()
    updateMenuBarIconIfNeeded()
    if openWindowRoles == 0 && level == nil && banner == nil {
      perfTelemetry.recordDeferredNoWindow()
      needsPublishOnPresent = true
      return
    }
    guard !scheduled else { return }
    scheduled = true
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.045) { [weak self] in
      self?.scheduled = false
      self?.publish()
    }
  }
  func code(_ spec: DdcInputPortSpec) -> UInt32 {
    UInt32(spec.vcpOpcode) << 16 | UInt32(spec.value)
  }
  func describe(_ d: SystemDisplayInfo, key: UInt32, token: String, names: inout [UInt32: String]) -> Screen {
    let off = state.displayManager.isTrackedDisabled(d.id) || !d.isActive
    let endpoint = PhysicalTopologyConfig.endpointKey(
      hostId: state.peerLink.localHostId, displayKey: d.stableSettingsKey)
    let sharedName = d.isBuiltin ? nil : state.peerLink.physicalTopology.sharedName(forEndpoint: endpoint)
    var customName = sharedName ?? aliases[token]
    var channel = "不可用"
    var light = -1
    var ports = [Port]()
    var input: UInt32 = 0
    var writable = false
    if d.isBuiltin {
      channel = "内置亮度"
      if !off, let value = state.builtinBrightnessByDisplayId[d.id] {
        light = min(100, max(0, value))
      }
    } else if let smart = state.resolvedMonitor(for: d.id) {
      customName = customName ?? smart.profile.customName
      channel = "智能背光"
      light = smart.online ? min(100, max(0, Int(smart.backlight.rounded()))) : -1
      input = UInt32(clamping: smart.currentSource ?? 0)
      writable = smart.online
      for item in smart.availableSourceItems.filter({ $0.id > 0 }).prefix(32) {
        let host = smart.portHosts[item.id]
        ports.append(
          Port(
            code: UInt32(item.id), label: item.name,
            host: host == .win ? 0 : (host == .mac || smart.effectiveLocalPort == item.id ? 1 : -1))
        )
      }
    } else if let ext = state.externalController(forDisplayId: d.id) {
      if !ext.settings.customName.isEmpty { customName = customName ?? ext.settings.customName }
      switch ext.controlTier {
      case .builtinDisplayServices: channel = "原生亮度"
      case .hardwareDdc: channel = ext.capabilities.isBrightnessReadable ? "DDC/CI" : "DDC/CI · 仅写"
      case .softwareGamma: channel = "软件亮度 · Gamma"
      case .alphaOverlay: channel = "软件亮度 · 遮罩"
      case .smartMonitor: channel = "智能背光"
      }
      if ext.hasProbedOnce && !off { light = min(100, max(0, Int(ext.brightness.rounded()))) }
      if !d.isSmartMonitor && ext.controlTier == .hardwareDdc && ext.capabilities.supportsInputSwitch {
        input = ext.currentInputSpec.map(code) ?? 0
        let peer = state.peerLink.peerMatch(forDisplayKey: ext.displayKey)
        writable = d.isActive || peer != nil
        ports = ext.inputOptions.prefix(32).map {
          Port(
            code: code($0.spec), label: $0.label,
            host: $0.isAnchoredLocal
              ? 1 : ($0.spec.isStandardInputVcp && peer?.peerAnchoredVcp60 == $0.code ? 0 : -1))
        }
      }
    }
    if let r = readback[key], r.expected == light {
      light = r.value >= 0 ? min(100, max(0, r.value)) : -1
    } else {
      readback[key] = nil
    }
    if let r = inputReads[key], r.expected == input {
      input = r.value
    } else {
      inputReads[key] = nil
    }
    let mode = CGDisplayCopyDisplayMode(d.id)
    let w = mode?.pixelWidth ?? d.width
    let h = mode?.pixelHeight ?? d.height
    let isLocalOnlineActivePhysical = d.isPhysical && d.isActive && d.isOnline && !off
    let rotation = d.normalizedRotation
    let canRotate = isLocalOnlineActivePhysical && !d.isBuiltin && state.displayManager.canRotateDisplay(d.id)
    let modes: [DisplayModeOption] = isLocalOnlineActivePhysical
      ? state.displayManager.enumerateCuratedDisplayModes(for: d.id)
      : []
    let rawName =
      customName ?? state.externalController(forDisplayId: d.id)?.displayName
      ?? state.resolvedDisplayName(for: d)
    if d.isBuiltin || customName != nil { names[key] = String(rawName.prefix(256)) }
    return Screen(
      key: key,
      name: String(rawName.prefix(256)), builtin: d.isBuiltin, width: w, height: h,
      hz: d.refreshRateHz ?? 0,
      rotation: rotation, canRotate: canRotate, modes: modes,
      mmW: Int(d.widthMm.rounded()), mmH: Int(d.heightMm.rounded()), channel: channel, light: light,
      off: off,
      canOff: state.canDisableSystemDisplay(d.id), ports: mapped(ports, token), input: input,
      writable: writable, detail: detail(d, key))
  }
  func publish(_ ack: UInt64 = 0, _ result: String = "", force: Bool = false, retry: Int = 0) {
    guard !stopped else { return }
    observe()
    updateMenuBarIconIfNeeded()
    if openWindowRoles == 0 && level == nil && banner == nil && !force && ack == 0 {
      perfTelemetry.recordDeferredNoWindow()
      needsPublishOnPresent = true
      return
    }
    needsPublishOnPresent = false
    let publishStartNs = DispatchTime.now().uptimeNanoseconds
    var emittedSnapshot = false
    defer {
      let elapsedMs = Double(DispatchTime.now().uptimeNanoseconds &- publishStartNs) / 1_000_000.0
      perfTelemetry.recordPublish(durationMs: elapsedMs, emitted: emittedSnapshot)
    }
    // DisplayPowerPolicy already removes empty pipelines and disconnected displays.
    // Keep physical screens it retained for recovery even when there is no active mode.
    let all = state.systemDisplays.filter(\.isPhysical).sorted { a, b in
      a.isBuiltin != b.isBuiltin
        ? !a.isBuiltin
        : a.bounds.minX != b.bounds.minX ? a.bounds.minX < b.bounds.minX : a.id < b.id
    }
    var map = [UInt32: CGDirectDisplayID]()
    var localDisplayKeys = [String: UInt32]()
    var localDisplayNames = [UInt32: String]()
    var rows = [Screen]()
    for d in all.prefix(16) {
      let identity = d.displayUUID ?? d.stableSettingsKey
      let unique = all.filter { ($0.displayUUID ?? $0.stableSettingsKey) == identity }.count == 1
      let token = unique ? identity : identity + "-" + String(d.id)
      if handles[token] == nil {
        handles[token] = next
        next += 1
      }
      guard let key = handles[token] else { continue }
      map[key] = d.id
      if localDisplayKeys[d.stableSettingsKey] == nil {
        localDisplayKeys[d.stableSettingsKey] = key
      }
      if let uuid = d.displayUUID?.uppercased(), !uuid.isEmpty, localDisplayKeys[uuid] == nil {
        localDisplayKeys[uuid] = key
      }
      rows.append(describe(d, key: key, token: token, names: &localDisplayNames))
    }
    let newProfiles = catalogue(rows: &rows)
    let newBindings = map.compactMapValues { state.resolvedMonitor(for: $0)?.id }
    let overflow =
      all.count + state.offlineControllers.count
      + state.systemDisplays.filter({ !$0.isPhysical }).count > 16
    let topology =
      profiles != newProfiles || bindings != newBindings || ids != map
      || last.map(\.key) != rows.map(\.key)
      || last.map { $0.ports.map(\.code) } != rows.map { $0.ports.map(\.code) }
    peerKeys.removeAll(keepingCapacity: true)
    let peers = collaboration()
    if peerHandles.count > peerKeys.count + 32 {
      peerHandles = peerHandles.filter { peerKeys.contains($0.key) }
    }
    let audio = audioSnapshot()
    let layout = arrangement(
      localDisplayKeys: localDisplayKeys, localDisplayNames: localDisplayNames)
    if layout.active && lastLayout?.active != true {
      send(7)
      send(8)
      send(17)
    } else if !layout.active, let event = deferredNotice {
      deferredNotice = nil
      later(0) { [weak self] in
        self?.notify(event.kind, event.title, event.detail, page: event.page, screen: event.screen)
      }
    }
    let pref = preferences()
    let offer = state.peerLink.rebuildOffer
    let hardware = Hardware(state.peerLink.handoff, offer: offer)
    // Only bump GPUI generation when the control session, panel handle set, or
    // rebuild offer ports actually change—never on ordinary source/online ticks.
    let busy = hardware.busy || state.peerLink.localRebuildBusy()
    let targetsChanged = !hardwareBusy && !busy
      && (hardwareIdentity.map(\.key) != state.peerLink.handoff.panels.map(\.key)
        || rebuildOffer?.holder?.key != offer.holder?.key
        || rebuildOffer?.ports != offer.ports)
    let sessionChanged = hardwareSession != state.peerLink.handoff.generation || targetsChanged
    guard
      pref != lastPreferences || layout != lastLayout || audio != lastAudio
        || peers != lastCollaboration || force || topology || last != rows || ack != 0
        || lastOverflow != overflow || lastHardware != hardware || sessionChanged
    else { return }
    if topology || generation == 0 || sessionChanged {
      jobs.values.forEach { $0.cancel() }
      if ids != map || bindings != newBindings {
        readback.removeAll()
        inputReads.removeAll()
      }
      generation &+= 1
    }
    profiles = newProfiles
    bindings = newBindings
    ids = map
    last = rows
    lastOverflow = overflow
    hardwareSession = state.peerLink.handoff.generation
    hardwareIdentity = state.peerLink.handoff.panels
    hardwareBusy = busy
    rebuildOffer = offer
    lastHardware = hardware
    let snapshot = Snapshot(
      hardware: hardware, session: session, generation: generation, displays: rows, overflow: overflow, ack: ack,
      result: result, collaboration: peers, audio: audio, layout: layout, preferences: pref)
    detectEvents(peers)
    lastPreferences = pref
    lastLayout = layout
    lastAudio = audio
    lastCollaboration = peers
    guard let data = try? JSONEncoder().encode(snapshot) else { return }
    emittedSnapshot = true
    let sent = data.withUnsafeBytes { raw in
      md_live_snapshot(raw.bindMemory(to: UInt8.self).baseAddress, UInt(raw.count))
    }
    if !sent && data.count <= 524288 && retry < 5 {
      DispatchQueue.main.asyncAfter(deadline: .now() + 0.035) { [weak self] in
        self?.publish(ack, result, force: true, retry: retry + 1)
      }
    }
    if !sent && (retry == 5 || data.count > 524288) {
      log("snapshot delivery failed bytes=\(data.count)")
    }
    if topology || force || ack != 0 {
      log(
        "MiDisplay generation=\(generation) displays=\(rows.count) physical=\(all.count) builtins=\(all.filter(\.isBuiltin).count) tiles=\(layout.tiles.count) outputs=\(audio.outputs.count) inputs=\(audio.inputs.count) channels=\(rows.map(\.channel)) levels=\(rows.map(\.light)) ack=\(ack) result=\(result)"
      )
    }
  }
  func valid(_ c: Command) -> Bool {
    !stopped && newest[c.key] == c.request && c.generation == generation && ids[c.key] != nil
  }
  func accept(_ data: Data) {
    guard !stopped, let c = try? JSONDecoder().decode(Command.self, from: data),
      data.count <= 4096 || c.op == "layout.identify",
      c.version == 1, c.session == session, c.request > (lastRequest[c.key] ?? 0)
    else { return }
    lastRequest[c.key] = c.request
    perfTelemetry.recordTrigger(source: .command)
    publish()
    if c.op == "refresh" {
      readback.removeAll()
      inputReads.removeAll()
      state.refreshSystemDisplays()
      state.refreshBuiltinDisplayBrightness()
      state.externalControllers.forEach { $0.refresh() }
      state.controllers.forEach { $0.refresh() }
      publish(c.request, "refresh")
      return
    }
    guard c.generation == generation else {
      publish(c.request, "stale")
      return
    }
    if c.op == "hw.input" || c.op == "hw.cancel" || c.op == "hw.rebuild" {
      let allowed = !locked && hardwareSession == state.peerLink.handoff.generation
      let accepted: Bool
      switch c.op {
      case "hw.input":
        accepted = allowed && switching.isEmpty && state.peerLink.requestHardwareInput(key: c.key, source: c.value)
      case "hw.rebuild":
        accepted = allowed && switching.isEmpty && hardwareIdentity == state.peerLink.handoff.panels
          && rebuildOffer == state.peerLink.rebuildOffer && rebuildOffer?.ports[c.key]?.contains(c.value) == true
          && state.peerLink.requestRebuildViaWindows(key: c.key, source: c.value)
      default:
        accepted = allowed && c.value == 0 && state.peerLink.cancelHardwareInput(c.key)
      }
      publish(c.request, accepted ? "ok" : "denied")
      return
    }
    // Reject callbacks queued before the busy snapshot reached GPUI. They
    // must not race the temporary HPD lease or invalidate its return port.
    if state.peerLink.handoff.transaction != nil,
       c.op == "input" || c.op == "power" || c.op == "all" || c.op == "layout.start"
       || c.op == "layout.move" || c.op == "layout.commit" || c.op == "layout.undo"
       || c.op == "rotation" || c.op == "displayMode" || c.op == "refreshRate"
       || c.op.hasPrefix("layout.topo.") {
      publish(c.request, "denied")
      return
    }
    if c.op == "swap" || c.op == "rebuild" {
      guard switching.isEmpty && !state.isTopologyRebuildBusy else {
        publish(c.request, "denied")
        return
      }
    }
    if c.op.hasPrefix("pref.") {
      publish(c.request, configure(c) ? "ok" : "stale")
      return
    }
    if c.op.hasPrefix("layout.") {
      publish(c.request, routeLayout(c))
      return
    }
    if c.op.hasPrefix("audio.") {
      publish(c.request, routeAudio(c) ? "ok" : "stale")
      return
    }
    if c.op.hasPrefix("peer.") {
      publish(c.request, routePeer(c) ? "ok" : "stale")
      return
    }
    if manage(c) { return }
    if c.op == "all" {
      state.enableAllSystemDisplays()
      publish(c.request, "restore")
      return
    }
    guard let id = ids[c.key], let row = last.first(where: { $0.key == c.key }),
      !switching.contains(c.key)
    else {
      publish(c.request, "stale")
      return
    }
    let smart = state.resolvedMonitor(for: id)
    let ext = state.externalController(forDisplayId: id)
    newest[c.key] = c.request
    jobs[c.key]?.cancel()
    switch c.op {
    case "light" where c.value <= 100 && (!row.off || smart?.online == true) && row.light >= 0:
      let v = max(1, Int(c.value))
      level = nil
      readback[c.key] = nil
      let sysDisp = state.systemDisplays.first(where: { $0.id == id })
      let topoMon = sysDisp.flatMap { state.resolvedMonitor(forLocalDisplay: $0) }
      if let topoMon, topoMon.merged && !topoMon.activeOnLocal {
        // 画面当前归属对端：若本机直连已配对在线智能屏则本机写 BLE 并向对端发 0x17（本机不弹 HUD），否则发 0x16 给对端执行
        let peerKey = state.peerDisplayKey(for: topoMon) ?? ""
        let groupId = topoMon.groupId ?? topoMon.stableKey
        if let smart, smart.online {
          smart.setBacklight(v)
          state.schedulePeerTopologyBrightnessSync()
          if state.peerLink.isConnected {
            _ = state.peerLink.sendDisplayBrightnessHud(PeerDisplayBrightnessHud(
              senderHostId: state.peerLink.localHostId,
              targetDisplayKey: peerKey,
              physicalGroupId: groupId,
              monitorName: row.name,
              percent: v
            ))
          }
        } else if state.peerLink.isConnected && !peerKey.isEmpty {
          _ = state.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
            senderHostId: state.peerLink.localHostId,
            direction: 0,
            isRepeat: false,
            released: false,
            targetDisplayKey: peerKey,
            physicalGroupId: groupId,
            targetPercent: v,
            relayExecutionOnly: false
          ))
          publish(c.request, "ok")
          return
        } else {
          publish(c.request, "denied")
          return
        }
      } else {
        targetScreen = id
        if state.showScreenHudOverlay && !row.off { presentLevel(row.name, v, false, false, id) }
        if row.builtin {
          state.setBuiltinDisplayBrightness(v, for: id)
        } else if let smart, smart.online {
          smart.setBacklight(v)
          state.schedulePeerTopologyBrightnessSync()
        } else if let topoMon, let relay = state.peerSmartRelayTarget(for: topoMon) {
          _ = state.peerLink.sendDisplayBrightnessStep(PeerDisplayBrightnessStep(
            senderHostId: state.peerLink.localHostId,
            direction: 0,
            isRepeat: false,
            released: false,
            targetDisplayKey: relay.peerDisplayKey,
            physicalGroupId: relay.groupId,
            targetPercent: v,
            relayExecutionOnly: true
          ))
          publish(c.request, "ok")
          return
        } else if let ext {
          ext.setBrightness(v)
          state.schedulePeerTopologyBrightnessSync()
        } else {
          publish(c.request, "denied")
          return
        }
      }
      jobs[c.key] = Task { [weak self] in
        try? await Task.sleep(nanoseconds: row.builtin ? 120_000_000 : 750_000_000)
        guard let self, !Task.isCancelled, self.valid(c) else { return }
        var got: Int?
        if row.builtin || ext?.controlTier == .builtinDisplayServices {
          got = BuiltinDisplayServicesDriver.shared.readBrightnessPercent(for: id)
          if row.builtin { self.state.refreshBuiltinDisplayBrightness() }
        } else if let smart {
          for _ in 0..<4 {
            guard !Task.isCancelled, self.valid(c) else { return }
            got = await smart.gpuiObservedValue(source: false)
            if got == v { break }
            try? await Task.sleep(nanoseconds: 500_000_000)
          }
        } else if let ext, ext.controlTier == .hardwareDdc {
          guard ext.capabilities.isBrightnessReadable else {
            self.publish(c.request, "blind")
            return
          }
          got = await ext.gpuiRead(DdcVcpCode.luminance)?.percent
        } else if let ext {
          self.publish(c.request, ext.lastError == nil ? "software" : "failed")
          return
        }
        guard !Task.isCancelled, self.valid(c) else { return }
        if let got { self.readback[c.key] = (got, Int(ext?.brightness.rounded() ?? Double(v))) }
        self.publish(c.request, got.map { abs($0 - v) <= 1 ? "ok" : "mismatch" } ?? "unconfirmed")
      }
    case "power" where c.value <= 1:
      let enable = c.value == 1
      guard row.off == enable, enable || state.canDisableSystemDisplay(id) else {
        publish(c.request, "protected")
        return
      }
      state.setSystemDisplayEnabled(id, enabled: enable)
      state.refreshSystemDisplays()
      publish(c.request, state.displayPowerError == nil ? "ok" : "failed")
    case "input" where row.writable && row.ports.contains(where: { $0.code == c.value }):
      inputReads[c.key] = nil
      if let smart, smart.online,
        let input = InputSource.allCases.first(where: { $0.sourceId == Int(c.value) })
      {
        state.setInputFromPanel(input, for: smart)
        publish(c.request, "ok")
        return
      } else if let ext, let option = ext.inputOptions.first(where: { code($0.spec) == c.value }) {
        if state.syncInputSwitchInPanel && state.canSyncSwitchAllDisplays {
          state.syncSwitchAllDisplays(initiatedBy: ext, to: option.spec)
        } else {
          state.switchExternalDisplayInput(ext, to: option.spec)
        }
      } else {
        publish(c.request, "denied")
        return
      }
      switching.insert(c.key)
      jobs[c.key] = Task { [weak self] in
        guard let self else { return }
        defer { self.switching.remove(c.key) }
        for _ in 0..<4 {
          try? await Task.sleep(nanoseconds: 1_200_000_000)
          guard !Task.isCancelled, self.valid(c) else {
            self.publish(c.request, "ok")
            return
          }
          if let ext, let reading = await ext.gpuiRead(UInt8(c.value >> 16)), self.valid(c) {
            let opcode = UInt8(c.value >> 16)
            if opcode == DdcVcpCode.inputSource && ext.display.isActive && reading.raw != 0 {
              self.state.persistAnchoredVcp60IfNeeded(for: ext.display, inputCode: reading.raw)
            }
            let observed = (c.value & 0xff0000) | UInt32(reading.raw)
            self.inputReads[c.key] = (observed, ext.currentInputSpec.map(self.code) ?? 0)
            if observed == c.value {
              self.publish(c.request, "ok")
              return
            }
          }
        }
        self.publish(c.request, "unconfirmed")
        self.notify(2, "信号源尚未确认", row.name + " · 请检查接口映射", page: 1, screen: c.key)
      }
    default: publish(c.request, "denied")
    }
  }
  func stop() {
    stopped = true
    controlRuntime?.stop()
    controlRuntime = nil
    lockObservers.forEach { DistributedNotificationCenter.default().removeObserver($0) }
    endRecording()
    state.stopBleDiscovery()
    signals.forEach { $0.cancel() }
    observers.removeAll()
    VolumeHUDController.shared.onPresentExternalHud = nil
    VolumeHUDController.shared.onDismissExternalHud = nil
    InputSwitchHUD.shared.onPresentExternalNotice = nil
    lastCollaboration = nil
    jobs.values.forEach { $0.cancel() }
    state.restoreSystemDisplaysBeforeExit()
    AppLogger.shared.flush()
  }
}
