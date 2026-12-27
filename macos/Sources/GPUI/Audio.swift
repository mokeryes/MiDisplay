import AppKit

extension DisplaySession {
  struct Track: Encodable, Equatable {
    let id: UInt32, name: String, icon: String, volume: Int, muted: Bool
    var bits = 0, active = false, effective = [Int](), hint = ""
    var local: Bool? = nil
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
    let hint: String
  }
  struct Audio: Encodable, Equatable {
    var hosts = [Track?](repeating: nil, count: 2), outputs = [Track](), inputs = [Track]()
    let dial: Bool, visible: Bool, aec: Bool, processing: Bool, keys: Bool, tap: Bool,
      bridge: String, master: Track
    let micLevel: Float
    let micHint: String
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
      calibration: telemetry.calibration,
      hint: telemetry.hint)
    var model = Audio(
      dial: a.routerViewMode == .dial, visible: state.showAudioMixerInPanel, aec: a.autoSpeakerAec,
      processing: a.aecCurrentlyActive, keys: state.captureVolumeKeys, tap: state.volumeTapActive,
      bridge: a.virtualMicStatus.deviceName,
      master: Track(
        id: 0, name: a.collapsedMasterTargetTitle, icon: "sound",
        volume: min(100, max(0, summary.volume)), muted: summary.muted),
      micLevel: min(1.0, max(0.0, a.micLevel)),
      micHint: a.micHint,
      sync: syncDTO)
    let hosts = [a.hosts.first { !$0.isLocal }, a.hosts.first { $0.isLocal }]
    let localHostId = hosts[1]?.hostId
    let localHasVirtualMic = a.virtualMicStatus.isAvailable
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
        hint: (o.kind != .displaySpeaker && o.isSuspendedByDisconnect) ? "耳机断连保护" : o.hostShortName,
        local: o.isLocal)
      for (i, h) in hosts.enumerated() {
        if let h, o.routedHostIds.contains(h.hostId) { t.bits |= 1 << i }
        t.effective.append(
          h.map { a.effectiveOutputVolume(outputGlobalId: o.globalId, hostId: $0.hostId) } ?? 0)
      }
      model.outputs.append(t)
    }
    let onlineMics = Array(a.mics.filter({ $0.isOnline }).prefix(30))
    let resolvedFocusedMicId: String? = {
      if let focused = a.focusedMicGlobalId,
         onlineMics.contains(where: { $0.globalId == focused }) {
        return focused
      }
      if let active = a.activeMicGlobalId,
         onlineMics.contains(where: { $0.globalId == active }) {
        return active
      }
      return onlineMics.first?.globalId
    }()
    for m in onlineMics {
      let micSt = a.micState(for: m.globalId)
      let isRoutedActive = (m.globalId == a.activeMicGlobalId)
      var micBits = isRoutedActive ? receivers : 0
      if isRoutedActive, let localHostId, m.hostId != localHostId, !localHasVirtualMic {
        micBits &= ~(1 << 1)
      }
      model.inputs.append(
        Track(
          id: audioID("m/" + m.globalId), name: String(m.displayName.prefix(100)), icon: "mic",
          volume: min(100, max(0, micSt.volume)), muted: micSt.muted,
          bits: micBits, active: m.globalId == resolvedFocusedMicId, hint: m.hostShortName))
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
    case "audio.master":
      a.toggleCollapsedMasterMute(showHud: true, hudDisplayId: state.displayIdUnderMouse())
    case "audio.focus":
      if let out {
        a.focusedOutputId = out.globalId
      } else if let mic {
        a.focusedMicGlobalId = mic.globalId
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
          if h.muted { a.toggleHostMute(hostId: h.hostId, showHud: false) }
          a.setOutputHostRoute(outputGlobalId: out.globalId, hostId: h.hostId, connected: true)
        } else {
          a.toggleOutputHostRoute(outputGlobalId: out.globalId, hostId: h.hostId)
        }
      } else if let mic {
        if c.op == "audio.enable" {
          if a.activeMicGlobalId != mic.globalId || !h.receivesActiveMic {
            a.toggleMicReceiver(micGlobalId: mic.globalId, hostId: h.hostId)
          }
        } else {
          a.toggleMicReceiver(micGlobalId: mic.globalId, hostId: h.hostId)
        }
      } else {
        return false
      }
    case "audio.volume", "audio.mute":
      guard v <= 100 else { return false }
      let mute = c.op == "audio.mute"
      let hudDisplayId = state.displayIdUnderMouse()
      if let h = host {
        if mute {
          a.toggleHostMute(hostId: h.hostId, showHud: true, hudDisplayId: hudDisplayId)
        } else {
          a.commitHostVolume(hostId: h.hostId, volume: max(1, v), showHud: true, hudDisplayId: hudDisplayId)
        }
      } else if let out {
        if mute {
          a.toggleOutputMute(globalId: out.globalId, showHud: true, hudDisplayId: hudDisplayId)
        } else {
          a.commitOutputVolume(globalId: out.globalId, volume: v, showHud: true, hudDisplayId: hudDisplayId)
        }
      } else if let mic {
        if mute {
          a.toggleMicMute(globalId: mic.globalId)
        } else {
          a.setMicVolume(globalId: mic.globalId, volume: v)
        }
      } else {
        return false
      }
    default: return false
    }
    return true
  }
}
