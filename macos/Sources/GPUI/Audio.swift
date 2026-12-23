import AppKit

extension DisplaySession {
  struct Track: Encodable, Equatable {
    let id: UInt32, name: String, icon: String, volume: Int, muted: Bool
    var bits = 0, active = false, effective = [Int](), hint = ""
  }
  struct AudioSyncTelemetryDTO: Encodable, Equatable {
    let backend: String
    let mode: String
    let codec: String
    let secure: Bool
    let clockSynced: Bool
    let clockOffsetUs: Int64
    let syncErrorUs: Int32
    let calibration: String
  }
  struct Audio: Encodable, Equatable {
    var hosts = [Track?](repeating: nil, count: 2), outputs = [Track](), inputs = [Track]()
    let dial: Bool, visible: Bool, aec: Bool, processing: Bool, keys: Bool, tap: Bool,
      bridge: String, master: Track
    let sync: AudioSyncTelemetryDTO?
  }
  func audioID(_ key: String) -> UInt32 { choice("audio/" + key, "").id }
  func audioSnapshot() -> Audio {
    let a = state.audioMixer
    let summary = a.collapsedMasterSummary
    let telemetry = a.currentSyncTelemetry()
    let syncDTO = AudioSyncTelemetryDTO(
      backend: telemetry.backend,
      mode: telemetry.mode,
      codec: telemetry.codec,
      secure: telemetry.secure,
      clockSynced: telemetry.clockSynced,
      clockOffsetUs: telemetry.clockOffsetUs,
      syncErrorUs: telemetry.syncErrorUs,
      calibration: telemetry.calibration)
    var model = Audio(
      dial: a.routerViewMode == .dial, visible: state.showAudioMixerInPanel, aec: a.autoSpeakerAec,
      processing: a.aecCurrentlyActive, keys: state.captureVolumeKeys, tap: state.volumeTapActive,
      bridge: a.virtualMicStatus.deviceName,
      master: Track(
        id: 0, name: a.collapsedMasterTargetTitle, icon: "sound",
        volume: min(100, max(0, summary.volume)), muted: summary.muted),
      sync: syncDTO)
    let hosts = [a.hosts.first { !$0.isLocal }, a.hosts.first { $0.isLocal }]
    var receivers = 0
    for (i, h) in hosts.enumerated() {
      guard let host = h else { continue }
      if host.receivesActiveMic { receivers |= 1 << i }
      model.hosts[i] = Track(
        id: audioID("h/" + host.hostId), name: host.name,
        icon: host.osLabel.contains("Win") ? "win" : "mac",
        volume: min(100, max(1, host.volume)), muted: false,
        hint: host.captureUnavailableHint ?? host.osLabel)
    }
    for o in a.outputs.filter({ $0.isOnline }).prefix(30) {
      var t = Track(
        id: audioID("o/" + o.globalId), name: String(o.displayName.prefix(100)),
        icon: o.kind == .headphones
          ? "ear"
          : o.kind == .displaySpeaker
            ? "monitor" : o.kind == .builtInSpeaker ? "laptop" : "speaker",
        volume: min(100, max(0, o.volume)),
        muted: o.muted, active: a.focusedOutputId == o.globalId,
        hint: (o.kind != .displaySpeaker && o.isSuspendedByDisconnect) ? "耳机断连保护" : o.hostShortName)
      for (i, h) in hosts.enumerated() {
        if let h, o.routedHostIds.contains(h.hostId) { t.bits |= 1 << i }
        t.effective.append(
          h.map { a.effectiveOutputVolume(outputGlobalId: o.globalId, hostId: $0.hostId) } ?? 0)
      }
      model.outputs.append(t)
    }
    for m in a.mics.filter({ $0.isOnline }).prefix(30) {
      let active = m.globalId == a.activeMicGlobalId
      model.inputs.append(
        Track(
          id: audioID("m/" + m.globalId), name: String(m.displayName.prefix(100)), icon: "mic",
          volume: min(100, max(0, active ? a.micVolume : 0)), muted: active && a.micMuted,
          bits: active ? receivers : 0, active: active, hint: m.hostShortName))
    }
    return model
  }
  func routeAudio(_ c: Command) -> Bool {
    let a = state.audioMixer
    let v = Int(c.value)
    let host = a.hosts.first { audioID("h/" + $0.hostId) == c.key }
    let out = a.outputs.first { $0.isOnline && audioID("o/" + $0.globalId) == c.key }
    let mic = a.mics.first { $0.isOnline && audioID("m/" + $0.globalId) == c.key }
    switch c.op {
    case "audio.dial": a.routerViewMode = v == 1 ? .dial : .matrix
    case "audio.aec": a.autoSpeakerAec = v == 1
    case "audio.keys":
      state.captureVolumeKeys = v == 1
      state.refreshVolumeKeyCapture()
    case "audio.show": state.showAudioMixerInPanel = v == 1
    case "audio.rescan":
      a.rescanVirtualMic()
      a.refreshDisplaysBinding()
      state.refreshVolumeKeyCapture()
    case "audio.calibrate":
      guard c.value == 0 else { return false }
      if c.key != 0 && out == nil { return false }
      a.triggerAcousticChirpCalibration(outputGlobalId: out?.globalId)
    case "audio.disconnect":
      guard let out, !out.routedHostIds.isEmpty else { return false }
      a.disconnectAllOutputRoutes(outputGlobalId: out.globalId)
    case "audio.master": a.toggleCollapsedMasterMute()
    case "audio.focus":
      if let out {
        a.focusedOutputId = out.globalId
      } else if let mic {
        if a.activeMicGlobalId != mic.globalId { a.selectActiveMic(globalId: mic.globalId) }
      } else {
        return false
      }
    case "audio.route", "audio.enable":
      guard let h = a.hosts.first(where: { audioID("h/" + $0.hostId) == c.value }) else {
        return false
      }
      if let out {
        a.focusedOutputId = out.globalId
        if c.op == "audio.enable" {
          if h.muted { a.toggleHostMute(hostId: h.hostId) }
          a.setOutputHostRoute(outputGlobalId: out.globalId, hostId: h.hostId, connected: true)
        } else {
          a.toggleOutputHostRoute(outputGlobalId: out.globalId, hostId: h.hostId)
        }
      } else if let mic {
        let previous = a.activeMicGlobalId
        if previous != mic.globalId { a.selectActiveMic(globalId: mic.globalId) }
        guard a.activeMicGlobalId == mic.globalId else { return false }
        if previous == mic.globalId
          || a.hosts.first(where: { $0.hostId == h.hostId })?.receivesActiveMic != true
        {
          a.toggleMicReceiver(hostId: h.hostId)
        }
      } else {
        return false
      }
    case "audio.volume", "audio.mute":
      guard v <= 100 else { return false }
      let mute = c.op == "audio.mute"
      if let h = host {
        if mute {
          a.toggleHostMute(hostId: h.hostId)
        } else {
          a.commitHostVolume(hostId: h.hostId, volume: max(1, v))
        }
      } else if let out {
        if mute {
          a.toggleOutputMute(globalId: out.globalId)
        } else {
          a.commitOutputVolume(globalId: out.globalId, volume: v)
        }
      } else if let mic {
        if a.activeMicGlobalId != mic.globalId {
          a.selectActiveMic(globalId: mic.globalId)
          if mute { return true }
        }
        guard a.activeMicGlobalId == mic.globalId else { return false }
        if mute { a.toggleActiveMicMute() } else { a.commitActiveMicVolume(v) }
      } else {
        return false
      }
    default: return false
    }
    return true
  }
}
