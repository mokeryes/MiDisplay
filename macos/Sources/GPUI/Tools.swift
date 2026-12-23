import AppKit

// Sensitive text never enters the UI model. AppKit handles IME, secure fields
// and paste. Commands are revalidated after the modal event loop returns.
// Callers arrive via `MainRunLoopDispatcher.performOnMainRunLoop` (`defaultMode`
// CFRunLoop block rather than `DispatchQueue.main.async`), so `a.runModal()`
// never holds the serial `DispatchQueue.main` lock and Soft KVM 0x32 keepalives
// & main-queue timers continue running smoothly while the dialog is open.
@MainActor enum NativePrompt {
  static func ask(
    _ title: String, _ message: String, fields: [(String, String)] = [],
    secureLast: Bool = false, accept: String = "确认"
  ) -> [String]? {
    let a = NSAlert()
    a.messageText = title
    a.informativeText = message
    a.addButton(withTitle: accept)
    a.addButton(withTitle: "取消")
    let inputs = fields.enumerated().map { i, pair -> NSTextField in
      let f: NSTextField = secureLast && i == fields.count - 1 ? NSSecureTextField() : NSTextField()
      f.placeholderString = pair.0
      f.stringValue = pair.1
      f.setAccessibilityLabel(pair.0)
      f.frame = NSRect(x: 0, y: (fields.count - i - 1) * 34, width: 320, height: 26)
      return f
    }
    if let first = inputs.first {
      let view = NSView(frame: NSRect(x: 0, y: 0, width: 320, height: fields.count * 34))
      inputs.forEach(view.addSubview)
      for (a, b) in zip(inputs, inputs.dropFirst()) { a.nextKeyView = b }
      a.accessoryView = view
      a.window.initialFirstResponder = first
    }
    NSApp.activate(ignoringOtherApps: true)
    guard a.runModal() == .alertFirstButtonReturn else { return nil }
    return inputs.map { $0.stringValue.trimmingCharacters(in: .whitespacesAndNewlines) }
  }
}

extension DisplaySession {
  struct Choice: Codable, Equatable {
    let id: UInt32
    let label: String
  }
  struct Tools: Codable, Equatable {
    var address = "", feedback = "", backend = "", capabilities = "", inches = "", device_id = ""
    var ble = false, paired = false, adb = false, scanning = false, searching = false, busy = false
    var available = false, repair = false, gamma = false, alpha = false, peer = false
    var addresses = [Choice](), devices = [Choice](), ports = [Choice](), candidates = [Choice]()
  }

  func choice(_ token: String, _ label: String) -> Choice {
    if toolTokens[token] == nil {
      toolTokens[token] = next
      next += 1
    }
    return Choice(id: toolTokens[token]!, label: label)
  }
  var freeAddresses: [String] {
    let taken = Set(state.controllers.compactMap { $0.profile.adb.normalizedAddress })
    return Set(
      (state.discoveredAdbDevices + state.lanDiscoveredAddresses).compactMap {
        Config.normalize($0)
      }
    ).subtracting(taken).sorted()
  }
  func toolData(_ key: UInt32, _ m: MonitorController?, _ ext: ExternalDisplayController?) -> Tools
  {
    var t = Tools()
    t.feedback = feedback[key] ?? ""
    t.busy = toolTasks.contains(key)
    if let ext, m == nil {
      t.backend = ext.statusSummary
      t.gamma = ext.settings.forceSoftwareGamma
      t.alpha = ext.settings.forceAlphaOverlay
      let caps = ext.capabilities
      t.capabilities = [
        caps.supportsBrightness ? (caps.isBlindWriteBrightness ? "亮度仅写" : "亮度") : nil,
        ext.supportsContrast ? "对比度" : nil, caps.supportsVolume ? "音量" : nil,
        caps.supportsInputSwitch ? "切源" : nil,
      ].compactMap { $0 }.joined(separator: " · ")
      t.inches =
        state.manualDiagonalInches(forDisplayKey: ext.displayKey).map { String(format: "%.1f", $0) }
        ?? ""
      t.peer =
        state.peerLink.isConnected && state.peerLink.peerMatch(forDisplayKey: ext.displayKey) != nil
      if ext.backendKind == .ddc {
        t.ports = ext.inputOptions.prefix(64).map {
          Choice(
            id: code($0.spec),
            label: $0.label + " · " + $0.spec.displayCodeString
              + ($0.isAnchoredLocal ? " · 本机" : ""))
        }
        t.candidates = ext.inputLearningCandidates.prefix(64).map {
          Choice(id: code($0.spec), label: $0.suggestedLabel + " · " + $0.hexCodeString)
        }
      }
    } else {
      t.address = m?.profile.adb.normalizedAddress ?? ""
      t.adb = m?.profile.adb.enabled ?? false
      t.ble = m?.profile.bluetooth.enabled ?? false
      t.paired = m?.profile.bluetooth.hasPairedCredentials ?? false
      t.device_id = t.paired ? (m?.profile.bluetooth.deviceId ?? "") : ""
      t.searching = state.isScanningBle
      t.scanning = state.isScanningLan
      t.available = state.canProvisionBluetooth
      if let m { t.repair = state.canRepairBluetoothAuthViaAdb(for: m) }
      if let id = ids[key], let d = state.systemDisplays.first(where: { $0.id == id }) {
        t.inches =
          state.manualDiagonalInches(forDisplayKey: d.stableSettingsKey).map {
            String(format: "%.1f", $0)
          } ?? ""
      }
      t.addresses = freeAddresses.prefix(32).map { choice("ip/" + $0, $0) }
      t.devices = state.discoveredBleMonitors.prefix(24).map {
        choice(
          "ble/" + $0.id, $0.name + " · " + ($0.deviceId ?? "蓝牙") + " · " + String($0.rssi) + " dBm"
        )
      }
    }
    return t
  }

  func current(_ c: Command) -> Bool {
    publish()
    return !stopped && generation == c.generation && session == c.session
      && last.contains { $0.key == c.key }
  }
  func finishTool(_ c: Command, _ message: String) {
    toolTasks.remove(c.key)
    if current(c) {
      feedback[c.key] = message
      publish(force: true)
    }
  }

  func ddcAction(_ c: Command, _ ext: ExternalDisplayController) -> Bool {
    func confirm(_ title: String, _ detail: String) -> Bool {
      NativePrompt.ask(title, detail) != nil && current(c)
    }
    switch c.op {
    case "backend":
      switch c.value {
      case 0:
        ext.setForceAlphaOverlay(false)
        ext.setForceSoftwareGamma(false)
        ext.startProbe(force: true)
      case 1:
        ext.setForceSoftwareGamma(true)
        ext.setForceAlphaOverlay(false)
      case 2: ext.setForceAlphaOverlay(true)
      default: return false
      }
    case "inches":
      guard
        let fields = NativePrompt.ask(
          "物理尺寸", "对角线为 5 至 200 英寸，留空恢复自动检测。", fields: [("英寸", toolData(c.key, nil, ext).inches)]),
        current(c)
      else { return true }
      let n = Double(fields[0])
      guard fields[0].isEmpty || n.map({ $0.isFinite && (5...200).contains($0) }) == true else {
        feedback[c.key] = "尺寸无效"
        return true
      }
      state.setManualDiagonalInches(n, forDisplayKey: ext.displayKey)
    case "portAdd", "portEdit":
      let p = ext.inputOptions.first { code($0.spec) == c.value }
      if c.op == "portEdit" && p == nil { return false }
      guard
        let f = NativePrompt.ask(
          p == nil ? "添加输入端口" : "端口名称", p?.spec.displayCodeString ?? "示例 0x1B、0x0F01、0xF4:0x0090",
          fields: p == nil ? [("端口代码", ""), ("名称", "")] : [("名称", p?.label ?? "")]), current(c)
      else { return true }
      guard let spec = p?.spec ?? DdcInputPortSpec.parse(f[0]), spec.value > 0, let label = f.last,
        label.count <= 48
      else {
        feedback[c.key] = "请检查端口代码和名称"
        return true
      }
      ext.addOrUpdateCustomInputPort(spec: spec, label: label)
    case "portRemove":
      guard let p = ext.inputOptions.first(where: { code($0.spec) == c.value }), !p.isAnchoredLocal
      else { return false }
      if confirm("移除输入端口？", p.label) { ext.removeInputPort(spec: p.spec) }
    case "portReset":
      if confirm("恢复默认端口？", "将清除此屏的自定义端口及隐藏设置。") { ext.resetInputPortsToDefault() }
    case "learn", "savePort":
      guard let p = ext.inputLearningCandidates.first(where: { code($0.spec) == c.value }) else {
        return false
      }
      if c.op == "learn" {
        if confirm("试切至 " + p.suggestedLabel + "？", "画面可能暂时中断。请确认可用显示器按键切回本机。"),
          ext.inputLearningCandidates.contains(where: { $0.spec == p.spec })
        {
          state.switchExternalDisplayInput(ext, to: p.spec)
        }
      } else if confirm("保存输入端口？", p.suggestedLabel + " · " + p.hexCodeString) {
        ext.addOrUpdateCustomInputPort(spec: p.spec, label: p.suggestedLabel)
      }
    case "pull":
      if let match = state.peerLink.peerMatch(forDisplayKey: ext.displayKey),
        state.peerLink.isConnected
      {
        state.pullBackDdcMonitorFromPeer(match)
      }
    default: return false
    }
    return true
  }
}

extension DisplaySession {
  func smartAction(_ c: Command, _ m: MonitorController?, _ d: SystemDisplayInfo?) -> Bool {
    let k = c.key
    let address = m?.profile.adb.normalizedAddress
    let name = last.first(where: { $0.key == k })?.name ?? ""
    func ask(_ title: String, _ text: String) -> Bool {
      NativePrompt.ask(title, text) != nil && current(c)
    }
    func update(_ mutate: (inout MonitorProfile) -> Void) {
      if let m {
        var p = m.profile
        mutate(&p)
        state.updateMonitor(p)
      } else if let d, d.isSmartMonitor {
        state.upsertProfile(for: d, mutate: mutate)
      }
    }
    guard !toolTasks.contains(k) else { return false }
    feedback[k] = nil
    switch c.op {
    case "scan":
      state.refreshAdbDevices()
      if !state.isScanningLan { state.scanLanForAdbMonitors() }
    case "permissions": state.openLocalNetworkSettings()
    case "restart":
      if ask("重启 ADB 服务？", "现有 ADB 连接将暂时断开。") {
        state.restartAdbServerAndRefresh()
        feedback[k] = "正在重启 ADB…"
      }
    case "test", "address", "bind":
      var target = address
      if c.op == "address" {
        guard
          let f = NativePrompt.ask(
            "无线 ADB", "输入显示器地址，默认端口为 5555。", fields: [("IP 地址", address ?? "")]), current(c)
        else { return true }
        target = Config.normalize(f[0])
      } else if c.op == "bind" {
        target = freeAddresses.first { toolTokens["ip/" + $0] == c.value }
        guard let target, ask("绑定到" + name + "？", target) else { return true }
      }
      guard let target,
        target.range(of: "^[A-Za-z0-9][A-Za-z0-9.-]*:[0-9]{1,5}$", options: .regularExpression)
          != nil,
        let port = UInt16(target.split(separator: ":").last ?? ""), port > 0
      else {
        feedback[k] = "地址或端口无效"
        return true
      }
      guard
        !state.controllers.contains(where: {
          $0.id != m?.id && $0.profile.adb.normalizedAddress == target
        })
      else {
        feedback[k] = "该地址已有绑定，请拖动已有连接进行转移。"
        return true
      }
      toolTasks.insert(k)
      feedback[k] = "正在测试连接…"
      Task { [weak self] in
        let probe = await Task.detached(priority: .userInitiated) {
          Adb.probeDetailed(address: target)
        }.value
        guard let self else { return }
        defer {
          self.toolTasks.remove(k)
          self.publish(force: true)
        }
        guard self.current(c), m?.profile.adb.normalizedAddress == address else { return }
        if probe.online {
          self.state.permissionManager.reportLocalNetworkGranted()
          if c.op != "test"
            && !self.state.controllers.contains(where: {
              $0.id != m?.id && $0.profile.adb.normalizedAddress == target
            })
          {
            if let m {
              var p = m.profile
              p.adb = AdbConfig(enabled: true, address: target)
              self.state.updateMonitor(p)
            } else if let d {
              self.state.upsertProfile(for: d) {
                $0.adb = AdbConfig(enabled: true, address: target)
              }
            }
          }
          self.feedback[k] = "连接成功"
        } else {
          if probe.needsLocalNetworkPermission {
            self.state.permissionManager.reportLocalNetworkBlocked()
          }
          self.feedback[k] = probe.needsLocalNetworkPermission ? "请允许本地网络访问" : "连接失败，已保留原配置"
        }
      }
    case "move":
      guard let d, d.isSmartMonitor, let source = ids[c.value], source != d.id,
        let src = state.systemDisplays.first(where: { $0.id == source && $0.isSmartMonitor }),
        let ip = state.resolvedMonitor(for: source)?.profile.adb.normalizedAddress
      else { return false }
      if ask(
        address == nil ? "转移连接？" : "互换连接？",
        state.resolvedDisplayName(for: src) + " → " + name + "。ADB 和蓝牙连接将一起移动。"),
        state.resolvedMonitor(for: source)?.profile.adb.normalizedAddress == ip,
        m?.profile.adb.normalizedAddress == address
      {
        state.persistScreenIpDrop(
          sourceDisplay: src, targetDisplay: d, sourceIp: ip, targetIp: address)
      }
    case "unbind":
      if let d, ask("解除无线 ADB 绑定？", name + " 的蓝牙配对将保留。") { state.unbindScreenIp(for: d) }
    case "adb":
      guard address != nil else { return false }
      update { $0.adb.enabled = c.value == 1 }
    case "ble":
      guard m?.profile.bluetooth.hasPairedCredentials == true else { return false }
      update { $0.bluetooth.enabled = c.value == 1 }
    case "discover":
      if state.isScanningBle { state.stopBleDiscovery() } else { state.startBleDiscovery() }
    case "pair":
      let device = state.discoveredBleMonitors.first { toolTokens["ble/" + $0.id] == c.value }
      if c.value != 0 && device == nil { return false }
      guard
        let f = NativePrompt.ask(
          "手动配对 · " + name, "输入设备 ID 和显示器提供的配对令牌。",
          fields: [("设备 ID", device?.deviceId ?? ""), ("配对令牌", "")], secureLast: true,
          accept: "保存配对"), current(c)
      else { return true }
      let id = Config.normalizeDeviceId(f[0])
      guard id != nil || (device != nil && f[0].isEmpty), !f[1].isEmpty,
        (try? BleProtocol.Command.auth(f[1]).encode()) != nil
      else {
        feedback[k] = "设备 ID 或配对令牌无效"
        return true
      }
      update {
        $0.bluetooth = BluetoothConfig(
          enabled: true, token: f[1], deviceId: id,
          peripheralUUID: id == device?.deviceId ? device?.peripheralUUID : nil)
      }
      state.stopBleDiscovery()
    case "deploy", "repair":
      guard let address, state.canProvisionBluetooth, let m,
        ask("为 " + name + " 配置蓝牙？", "通过 ADB 在 " + address + " 安装配套应用、授予所需权限并同步配对令牌。"),
        m.profile.adb.normalizedAddress == address
      else { return true }
      toolTasks.insert(k)
      feedback[k] = "正在配置蓝牙…"
      if c.op == "repair" {
        guard state.canRepairBluetoothAuthViaAdb(for: m), !state.isRepairingBluetoothAuth(for: m.id)
        else {
          toolTasks.remove(k)
          feedback[k] = "当前无法修复"
          return true
        }
        state.repairBluetoothAuthViaAdb(for: m) { [weak self] result in
          switch result {
          case .success: self?.finishTool(c, "已同步蓝牙配对")
          case .failure: self?.finishTool(c, "修复失败，请检查 ADB 连接")
          }
        }
      } else {
        state.provisionBluetooth(
          address: address,
          existingToken: m.profile.bluetooth.hasPairedCredentials ? m.profile.bluetooth.token : nil,
          progress: { [weak self] step in
            self?.feedback[k] = step
            self?.schedule()
          }
        ) { [weak self] result in
          guard let self else { return }
          guard self.current(c), m.profile.adb.normalizedAddress == address else {
            self.toolTasks.remove(k)
            return
          }
          switch result {
          case .success(let pair):
            var p = m.profile
            p.bluetooth = BluetoothConfig(
              enabled: true, token: pair.token, deviceId: pair.deviceId, peripheralUUID: nil)
            self.state.updateMonitor(p)
            self.finishTool(c, "蓝牙已配置")
          case .failure(let err):
            switch err {
            case .apkMissing:
              self.finishTool(c, "未内置显示器端 APK，且显示器尚未安装配套蓝牙服务")
            case .adbMissing:
              self.finishTool(c, "未找到可用的 ADB 工具")
            case .signatureMismatch:
              self.finishTool(c, "显示器端应用签名不一致，请先在显示器上卸载后重试")
            default:
              self.finishTool(c, "配置失败，请检查 ADB 和设备授权")
            }
          }
        }
      }
    case "profileName":
      guard let f = NativePrompt.ask("显示器名称", name, fields: [("名称", name)]), current(c),
        !f[0].isEmpty, f[0].count <= 16
      else { return true }
      update { $0.name = f[0] }
    case "forget":
      if let m, profiles[k] == m.id, ask("删除离线配置？", name + " 的本地配置和配对记录将被删除。") {
        state.removeMonitor(id: m.id)
      }
    default: return false
    }
    return true
  }
}
