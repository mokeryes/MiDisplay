import Foundation

// MARK: - Cross-Device Audio Mixer Domain Models (Pure Core, Zero AppKit/SwiftUI)

public enum AudioEndpointKind: String, Codable, Equatable, Hashable, CaseIterable, Sendable {
    case builtInMic
    case headsetMic          // AirPods / Bluetooth headset mic / wired headset mic
    case externalMic         // USB condenser mic / audio interface input
    case builtInSpeaker
    case headphones          // AirPods / Bluetooth headphones / 3.5mm / USB headphones (disconnect guard)
    case externalSpeaker     // USB DAC / desktop speakers
    case displaySpeaker      // HDMI / DP / Thunderbolt monitor speakers (DDC 0x62 or Redmi BLE/ADB)

    public var isPersonalHeadphoneOutput: Bool {
        self == .headphones
    }

    public var isLoudspeakerOutput: Bool {
        switch self {
        case .builtInSpeaker, .externalSpeaker, .displaySpeaker:
            return true
        case .builtInMic, .headsetMic, .externalMic, .headphones:
            return false
        }
    }

    public var isMicInput: Bool {
        switch self {
        case .builtInMic, .headsetMic, .externalMic:
            return true
        case .builtInSpeaker, .headphones, .externalSpeaker, .displaySpeaker:
            return false
        }
    }
}

public enum OutputGainControlMode: String, Codable, Equatable, Hashable, CaseIterable, Sendable {
    case osEndpointHardware  // CoreAudio VirtualMainVolume / WASAPI IAudioEndpointVolume
    case smartMonitorBleAdb  // Redmi G Pro 27U BLE "VOLUME" / ADB VolDirectTool
    case ddcHardwareVcp62    // DDC/CI VCP 0x62 + 0x8D
    case pureSoftwareDigital // HDMI/DP monitor without hardware volume, full software multiplication
}

public struct AudioEndpointDescriptor: Codable, Equatable, Identifiable, Sendable {
    public var id: String { globalId }
    public let globalId: String             // "<hostId>::<platformUid>"
    public let hostId: String               // 36-char lowercase Peer Synergy UUID
    public let hostShortName: String        // "MacBook" / "Windows"
    public let platformUid: String          // CoreAudio DeviceUID / WASAPI Endpoint ID
    public let displayName: String          // "AirPods Pro" / "Redmi 27U"
    public let isInput: Bool
    public let kind: AudioEndpointKind
    public let gainMode: OutputGainControlMode
    public let linkedDisplayKey: String?    // Linked PeerDisplayDescriptor.displayKey or SmartMonitor UUID
    public var isOnline: Bool
    public var isSuspendedByDisconnect: Bool

    public var isPersonalHeadphoneOutput: Bool { kind.isPersonalHeadphoneOutput }
    public var isLoudspeakerOutput: Bool { kind.isLoudspeakerOutput }

    public static func makeGlobalId(hostId: String, platformUid: String) -> String {
        "\(hostId)::\(platformUid)"
    }

    public init(
        globalId: String? = nil,
        hostId: String,
        hostShortName: String,
        platformUid: String,
        displayName: String,
        isInput: Bool,
        kind: AudioEndpointKind,
        gainMode: OutputGainControlMode = .osEndpointHardware,
        linkedDisplayKey: String? = nil,
        isOnline: Bool = true,
        isSuspendedByDisconnect: Bool = false
    ) {
        self.globalId = globalId ?? Self.makeGlobalId(hostId: hostId, platformUid: platformUid)
        self.hostId = hostId
        self.hostShortName = hostShortName
        self.platformUid = platformUid
        self.displayName = displayName
        self.isInput = isInput
        self.kind = kind
        self.gainMode = gainMode
        self.linkedDisplayKey = linkedDisplayKey
        self.isOnline = isOnline
        self.isSuspendedByDisconnect = isSuspendedByDisconnect
    }
}

public struct EntityVersionStamp: Codable, Comparable, Equatable, Hashable, Sendable {
    public var lamportSeq: UInt64
    public var writerHostId: String

    public static let zero = EntityVersionStamp(lamportSeq: 0, writerHostId: "")

    public init(lamportSeq: UInt64 = 0, writerHostId: String = "") {
        self.lamportSeq = lamportSeq
        self.writerHostId = writerHostId
    }

    public static func < (lhs: Self, rhs: Self) -> Bool {
        if lhs.lamportSeq != rhs.lamportSeq {
            return lhs.lamportSeq < rhs.lamportSeq
        }
        return lhs.writerHostId < rhs.writerHostId
    }
}

public struct VolumeMuteState: Codable, Equatable, Sendable {
    public var volume: Int                  // 0...100
    public var preMuteVolume: Int           // 0...100 (0 = unset; 1...100 = saved unmute restore level)
    public var muted: Bool
    public var stamp: EntityVersionStamp

    public init(
        volume: Int,
        preMuteVolume: Int? = nil,
        muted: Bool = false,
        stamp: EntityVersionStamp = .zero
    ) {
        let clampedVol = max(0, min(100, volume))
        let resolvedPreMute = preMuteVolume ?? clampedVol
        self.volume = clampedVol
        self.preMuteVolume = max(0, min(100, resolvedPreMute))
        self.muted = muted
        self.stamp = stamp
    }
}

public struct DistributedAudioMixerState: Codable, Equatable, Sendable {
    public var activeMicGlobalId: String?
    public var activeMicSelectionStamp: EntityVersionStamp
    public var micStates: [String: VolumeMuteState]        // key: mic globalId
    public var micReceivers: [String: Bool]                // key: hostId -> receives active mic
    public var micReceiverStamps: [String: EntityVersionStamp]
    public var hostSources: [String: VolumeMuteState]      // key: hostId
    public var outputDevices: [String: VolumeMuteState]    // key: output globalId

    public init(
        activeMicGlobalId: String? = nil,
        activeMicSelectionStamp: EntityVersionStamp = .zero,
        micStates: [String: VolumeMuteState] = [:],
        micReceivers: [String: Bool] = [:],
        micReceiverStamps: [String: EntityVersionStamp] = [:],
        hostSources: [String: VolumeMuteState] = [:],
        outputDevices: [String: VolumeMuteState] = [:]
    ) {
        self.activeMicGlobalId = activeMicGlobalId
        self.activeMicSelectionStamp = activeMicSelectionStamp
        self.micStates = micStates
        self.micReceivers = micReceivers
        self.micReceiverStamps = micReceiverStamps
        self.hostSources = hostSources
        self.outputDevices = outputDevices
    }
}

// MARK: - Cascade Gain Calculator (Hardware vs Digital Gain Split Invariant)

public struct AudioGainSplitResult: Equatable, Sendable {
    public let effectiveAcousticGain: Float
    public let effectiveAcousticPercent: Double
    public let hardwareTargetPercent: Int?
    public let digitalStreamMultiplier: Float

    public init(
        effectiveAcousticGain: Float,
        effectiveAcousticPercent: Double,
        hardwareTargetPercent: Int?,
        digitalStreamMultiplier: Float
    ) {
        self.effectiveAcousticGain = effectiveAcousticGain
        self.effectiveAcousticPercent = effectiveAcousticPercent
        self.hardwareTargetPercent = hardwareTargetPercent
        self.digitalStreamMultiplier = digitalStreamMultiplier
    }
}

public enum AudioCascadeGainCalculator {
    public static func compute(
        hostVolume: Int,
        hostMuted: Bool,
        outputVolume: Int,
        outputMuted: Bool,
        gainMode: OutputGainControlMode
    ) -> AudioGainSplitResult {
        let clampedHost = max(0, min(100, hostVolume))
        let clampedOutput = max(0, min(100, outputVolume))
        let silent = hostMuted || outputMuted

        let hostScalar: Float = hostMuted ? 0.0 : Float(clampedHost) / 100.0
        let outputScalar: Float = outputMuted ? 0.0 : Float(clampedOutput) / 100.0
        let effectiveGain: Float = silent ? 0.0 : hostScalar * outputScalar
        let effectivePercent: Double = silent ? 0.0 : (Double(clampedHost) * Double(clampedOutput)) / 100.0

        switch gainMode {
        case .osEndpointHardware, .smartMonitorBleAdb, .ddcHardwareVcp62:
            let hwTarget = outputMuted ? 0 : clampedOutput
            // Hardware stage applies outputVolume; digital PCM bus MUST ONLY apply hostVolume
            // to prevent double quadratic attenuation (Vol(H) * Vol(O)^2).
            let digitalMult: Float = silent ? 0.0 : Float(clampedHost) / 100.0
            return AudioGainSplitResult(
                effectiveAcousticGain: effectiveGain,
                effectiveAcousticPercent: effectivePercent,
                hardwareTargetPercent: hwTarget,
                digitalStreamMultiplier: digitalMult
            )
        case .pureSoftwareDigital:
            return AudioGainSplitResult(
                effectiveAcousticGain: effectiveGain,
                effectiveAcousticPercent: effectivePercent,
                hardwareTargetPercent: nil,
                digitalStreamMultiplier: effectiveGain
            )
        }
    }
}

// MARK: - Per-Entity LWW State Reducer & Safety Policies

public enum AudioEntityCategory: String, Codable, Equatable, Sendable {
    case mic
    case host
    case output

    public var defaultRecoveryVolume: Int {
        switch self {
        case .mic: return 70
        case .host: return 60
        case .output: return 40
        }
    }
}

public struct SelectActiveMicResult: Equatable, Sendable {
    public let activeMicGlobalId: String
    public let previousMicGlobalId: String?
    public let micRevealed: Bool
    public let restoredDefaultVolume: Bool
    public let applied: Bool
}

public enum GlobalVolumeAction: String, Codable, Equatable, Sendable {
    case up
    case down
    case mute
}

public struct GlobalVolumeStepResult: Equatable, Sendable {
    public let updatedOutputIds: [String]
    public let lastActiveOutputSet: [String]
    public let averagePercent: Int
    public let allMuted: Bool
}

public struct EndpointDisconnectGuardResult: Equatable, Sendable {
    public let disconnectedGlobalId: String
    public let wasPersonalHeadphone: Bool
    public let suspendedByDisconnect: Bool
    public let shouldEngageLocalMuteGuard: Bool
    public let remainingActiveLocalOutputIds: [String]
}

public enum AudioMixerStateReducer {
    public static let micDefaultVolume: Int = 70
    public static let hostDefaultVolume: Int = 60
    public static let outputDefaultVolume: Int = 40

    @discardableResult
    public static func selectActiveMic(
        state: inout DistributedAudioMixerState,
        globalId: String,
        nowStamp: EntityVersionStamp
    ) -> SelectActiveMicResult {
        let previous = state.activeMicGlobalId
        guard nowStamp > state.activeMicSelectionStamp || state.activeMicGlobalId == nil else {
            return SelectActiveMicResult(
                activeMicGlobalId: state.activeMicGlobalId ?? globalId,
                previousMicGlobalId: previous,
                micRevealed: true,
                restoredDefaultVolume: false,
                applied: false
            )
        }

        state.activeMicGlobalId = globalId
        state.activeMicSelectionStamp = nowStamp

        var restoredDefault = false
        if var existing = state.micStates[globalId] {
            if existing.volume == 0 {
                existing.volume = micDefaultVolume
                if existing.preMuteVolume == 0 {
                    existing.preMuteVolume = micDefaultVolume
                }
                restoredDefault = true
            }
            existing.muted = false
            if nowStamp > existing.stamp {
                existing.stamp = nowStamp
            }
            state.micStates[globalId] = existing
        } else {
            state.micStates[globalId] = VolumeMuteState(
                volume: micDefaultVolume,
                preMuteVolume: micDefaultVolume,
                muted: false,
                stamp: nowStamp
            )
            restoredDefault = true
        }

        return SelectActiveMicResult(
            activeMicGlobalId: globalId,
            previousMicGlobalId: previous,
            micRevealed: true,
            restoredDefaultVolume: restoredDefault,
            applied: true
        )
    }

    @discardableResult
    public static func toggleMute(
        state: inout DistributedAudioMixerState,
        category: AudioEntityCategory,
        entityId: String,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        let fallback = category.defaultRecoveryVolume
        var current = readVolumeState(from: state, category: category, entityId: entityId)
            ?? VolumeMuteState(volume: fallback, preMuteVolume: fallback, muted: true, stamp: .zero)

        if current.muted {
            if current.volume == 0 {
                let restored = current.preMuteVolume > 0 ? current.preMuteVolume : fallback
                current.volume = restored
                current.preMuteVolume = restored
            } else {
                current.preMuteVolume = current.volume
            }
            current.muted = false
        } else {
            if current.volume > 0 {
                current.preMuteVolume = current.volume
            } else if current.preMuteVolume == 0 {
                current.preMuteVolume = fallback
            }
            current.muted = true
        }
        current.stamp = nowStamp
        writeVolumeState(current, into: &state, category: category, entityId: entityId)
        return current
    }

    @discardableResult
    public static func setVolume(
        state: inout DistributedAudioMixerState,
        category: AudioEntityCategory,
        entityId: String,
        volume: Int,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        let clamped = max(0, min(100, volume))
        let existing = readVolumeState(from: state, category: category, entityId: entityId)
        let savedPreMute: Int
        if clamped > 0 {
            savedPreMute = clamped
        } else {
            savedPreMute = existing?.preMuteVolume ?? 0
        }
        let updated = VolumeMuteState(
            volume: clamped,
            preMuteVolume: savedPreMute,
            muted: clamped == 0,
            stamp: nowStamp
        )
        writeVolumeState(updated, into: &state, category: category, entityId: entityId)
        return updated
    }

    @discardableResult
    public static func setMicReceiver(
        state: inout DistributedAudioMixerState,
        hostId: String,
        enabled: Bool,
        nowStamp: EntityVersionStamp
    ) -> Bool {
        let currentStamp = state.micReceiverStamps[hostId] ?? .zero
        guard nowStamp > currentStamp || state.micReceivers[hostId] == nil else {
            return false
        }
        state.micReceivers[hostId] = enabled
        state.micReceiverStamps[hostId] = nowStamp
        return true
    }

    /// 统一解析指定主机是否接收全局麦克风：缺失一律默认 `true`，避免各调用点 `?? false` / `?? true` 语义分裂。
    public static func resolveMicReceiveEnabled(
        micReceivers: [String: Bool],
        hostId: String
    ) -> Bool {
        micReceivers[hostId] ?? true
    }

    /// 判定是否应对本机物理麦克风施加硬件静音：
    /// - 全局闭麦必静音；
    /// - 本机收音、对端已有 `0x45(wantMic=true)` 订阅，或对端已连接且处于收音状态（防 `0x45` 尚未到达瞬间的竞态硬静音）均不静音。
    public static func shouldSilenceLocalMicHardware(
        micMuted: Bool,
        localReceivesMic: Bool,
        anyRemoteWantsActiveMic: Bool,
        peerConnected: Bool,
        peerReceivesMic: Bool
    ) -> Bool {
        if micMuted { return true }
        if localReceivesMic || anyRemoteWantsActiveMic { return false }
        if peerConnected && peerReceivesMic { return false }
        return true
    }

    @discardableResult
    public static func applyRemoteMutation(
        state: inout DistributedAudioMixerState,
        mutation: AudioTileMutationPacket
    ) -> Bool {
        let incomingStamp = EntityVersionStamp(
            lamportSeq: mutation.lamportSeq,
            writerHostId: mutation.writerHostId
        )
        switch mutation.entityKind {
        case "mic":
            let localStamp = state.micStates[mutation.entityId]?.stamp ?? .zero
            guard state.micStates[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.micStates[mutation.entityId] = VolumeMuteState(
                volume: mutation.volume,
                preMuteVolume: mutation.preMuteVolume,
                muted: mutation.muted,
                stamp: incomingStamp
            )
            return true

        case "host":
            let localStamp = state.hostSources[mutation.entityId]?.stamp ?? .zero
            guard state.hostSources[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.hostSources[mutation.entityId] = VolumeMuteState(
                volume: mutation.volume,
                preMuteVolume: mutation.preMuteVolume,
                muted: mutation.muted,
                stamp: incomingStamp
            )
            return true

        case "output":
            let localStamp = state.outputDevices[mutation.entityId]?.stamp ?? .zero
            guard state.outputDevices[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.outputDevices[mutation.entityId] = VolumeMuteState(
                volume: mutation.volume,
                preMuteVolume: mutation.preMuteVolume,
                muted: mutation.muted,
                stamp: incomingStamp
            )
            return true

        case "micReceiver":
            let localStamp = state.micReceiverStamps[mutation.entityId] ?? .zero
            guard state.micReceiverStamps[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.micReceivers[mutation.entityId] = mutation.enabled ?? !mutation.muted
            state.micReceiverStamps[mutation.entityId] = incomingStamp
            return true

        default:
            return false
        }
    }

    @discardableResult
    public static func mergeRemoteState(
        local: inout DistributedAudioMixerState,
        remote: DistributedAudioMixerState
    ) -> Bool {
        var changed = false

        if remote.activeMicSelectionStamp > local.activeMicSelectionStamp {
            local.activeMicGlobalId = remote.activeMicGlobalId
            local.activeMicSelectionStamp = remote.activeMicSelectionStamp
            changed = true
        }

        for (key, remoteVal) in remote.micStates {
            if let localVal = local.micStates[key] {
                if remoteVal.stamp > localVal.stamp {
                    local.micStates[key] = remoteVal
                    changed = true
                }
            } else {
                local.micStates[key] = remoteVal
                changed = true
            }
        }

        for (key, remoteStamp) in remote.micReceiverStamps {
            let remoteEnabled = remote.micReceivers[key] ?? false
            if let localStamp = local.micReceiverStamps[key] {
                if remoteStamp > localStamp {
                    local.micReceivers[key] = remoteEnabled
                    local.micReceiverStamps[key] = remoteStamp
                    changed = true
                }
            } else {
                local.micReceivers[key] = remoteEnabled
                local.micReceiverStamps[key] = remoteStamp
                changed = true
            }
        }

        // 兜底合并远端缺失 stamp 的 micReceivers 条目（仅当本地尚无该 hostId 记录时接纳，与 Windows 对称）
        for (key, remoteEnabled) in remote.micReceivers where remote.micReceiverStamps[key] == nil {
            if local.micReceivers[key] == nil {
                local.micReceivers[key] = remoteEnabled
                changed = true
            }
        }

        for (key, remoteVal) in remote.hostSources {
            if let localVal = local.hostSources[key] {
                if remoteVal.stamp > localVal.stamp {
                    local.hostSources[key] = remoteVal
                    changed = true
                }
            } else {
                local.hostSources[key] = remoteVal
                changed = true
            }
        }

        for (key, remoteVal) in remote.outputDevices {
            if let localVal = local.outputDevices[key] {
                if remoteVal.stamp > localVal.stamp {
                    local.outputDevices[key] = remoteVal
                    changed = true
                }
            } else {
                local.outputDevices[key] = remoteVal
                changed = true
            }
        }

        return changed
    }

    @discardableResult
    public static func mergeRemoteStatePacket(
        local: inout DistributedAudioMixerState,
        packet: AudioMixerStateSyncPacket
    ) -> Bool {
        var remote = DistributedAudioMixerState(
            activeMicGlobalId: packet.activeMicId,
            activeMicSelectionStamp: packet.activeMicSelectionStamp,
            micStates: packet.micStates,
            micReceivers: packet.micReceivers,
            micReceiverStamps: packet.micReceiverStamps,
            hostSources: packet.hostStates,
            outputDevices: packet.outputStates
        )
        if let activeId = packet.activeMicId, remote.micStates[activeId] == nil {
            remote.micStates[activeId] = VolumeMuteState(
                volume: packet.micVolume,
                preMuteVolume: packet.micVolume > 0 ? packet.micVolume : micDefaultVolume,
                muted: packet.micMuted,
                stamp: packet.activeMicSelectionStamp
            )
        }
        return mergeRemoteState(local: &local, remote: remote)
    }

    public static func applyGlobalVolumeStep(
        state: inout DistributedAudioMixerState,
        action: GlobalVolumeAction,
        deltaPct: Int,
        activeOutputIds: [String],
        lastActiveOutputSet: [String],
        nowStamp: EntityVersionStamp
    ) -> GlobalVolumeStepResult {
        switch action {
        case .mute:
            if !activeOutputIds.isEmpty {
                for id in activeOutputIds {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: outputDefaultVolume,
                        preMuteVolume: outputDefaultVolume,
                        muted: false,
                        stamp: .zero
                    )
                    if current.volume > 0 {
                        current.preMuteVolume = current.volume
                    } else if current.preMuteVolume == 0 {
                        current.preMuteVolume = outputDefaultVolume
                    }
                    current.muted = true
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                }
                return GlobalVolumeStepResult(
                    updatedOutputIds: activeOutputIds,
                    lastActiveOutputSet: activeOutputIds,
                    averagePercent: 0,
                    allMuted: true
                )
            } else if !lastActiveOutputSet.isEmpty {
                var sum = 0
                for id in lastActiveOutputSet {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: outputDefaultVolume,
                        preMuteVolume: outputDefaultVolume,
                        muted: true,
                        stamp: .zero
                    )
                    if current.volume == 0 {
                        let restored = current.preMuteVolume > 0 ? current.preMuteVolume : outputDefaultVolume
                        current.volume = restored
                        current.preMuteVolume = restored
                    }
                    current.muted = false
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                    sum += current.volume
                }
                let avg = Int((Double(sum) / Double(lastActiveOutputSet.count)).rounded())
                return GlobalVolumeStepResult(
                    updatedOutputIds: lastActiveOutputSet,
                    lastActiveOutputSet: lastActiveOutputSet,
                    averagePercent: avg,
                    allMuted: false
                )
            } else {
                return GlobalVolumeStepResult(
                    updatedOutputIds: [],
                    lastActiveOutputSet: [],
                    averagePercent: 0,
                    allMuted: true
                )
            }

        case .up, .down:
            let signedDelta = (action == .up) ? abs(deltaPct) : -abs(deltaPct)
            let targets = activeOutputIds
            guard !targets.isEmpty else {
                return GlobalVolumeStepResult(
                    updatedOutputIds: [],
                    lastActiveOutputSet: lastActiveOutputSet,
                    averagePercent: 0,
                    allMuted: true
                )
            }
            var sum = 0
            var anyUnmuted = false
            for id in targets {
                var current = state.outputDevices[id] ?? VolumeMuteState(
                    volume: outputDefaultVolume,
                    preMuteVolume: outputDefaultVolume,
                    muted: false,
                    stamp: .zero
                )
                let nextVol = max(0, min(100, current.volume + signedDelta))
                if nextVol > 0 {
                    current.preMuteVolume = nextVol
                    current.muted = false
                    anyUnmuted = true
                } else {
                    if current.volume > 0 {
                        current.preMuteVolume = current.volume
                    }
                    current.muted = true
                }
                current.volume = nextVol
                current.stamp = nowStamp
                state.outputDevices[id] = current
                sum += nextVol
            }
            let avg = Int((Double(sum) / Double(targets.count)).rounded())
            return GlobalVolumeStepResult(
                updatedOutputIds: targets,
                lastActiveOutputSet: lastActiveOutputSet,
                averagePercent: avg,
                allMuted: !anyUnmuted
            )
        }
    }

    public static func handleEndpointDisconnected(
        state: inout DistributedAudioMixerState,
        catalog: inout [AudioEndpointDescriptor],
        globalId: String,
        localHostId: String,
        nowStamp: EntityVersionStamp
    ) -> EndpointDisconnectGuardResult {
        var wasHeadphone = false
        var suspended = false

        if let idx = catalog.firstIndex(where: { $0.globalId == globalId }) {
            catalog[idx].isOnline = false
            if catalog[idx].kind.isPersonalHeadphoneOutput {
                wasHeadphone = true
                suspended = true
                catalog[idx].isSuspendedByDisconnect = true
            }
        }

        // Force disconnected output to muted=true. NEVER auto-unmute builtInSpeaker or other outputs.
        var devState = state.outputDevices[globalId] ?? VolumeMuteState(
            volume: outputDefaultVolume,
            preMuteVolume: outputDefaultVolume,
            muted: true,
            stamp: .zero
        )
        if devState.volume > 0 {
            devState.preMuteVolume = devState.volume
        }
        devState.muted = true
        devState.stamp = nowStamp
        state.outputDevices[globalId] = devState

        let remainingActiveLocal = catalog
            .filter { desc in
                !desc.isInput
                    && desc.hostId == localHostId
                    && desc.isOnline
                    && !desc.isSuspendedByDisconnect
                    && (state.outputDevices[desc.globalId]?.muted == false)
            }
            .map(\.globalId)

        let shouldMuteGuard = remainingActiveLocal.isEmpty
        return EndpointDisconnectGuardResult(
            disconnectedGlobalId: globalId,
            wasPersonalHeadphone: wasHeadphone,
            suspendedByDisconnect: suspended,
            shouldEngageLocalMuteGuard: shouldMuteGuard,
            remainingActiveLocalOutputIds: remainingActiveLocal
        )
    }

    private static func readVolumeState(
        from state: DistributedAudioMixerState,
        category: AudioEntityCategory,
        entityId: String
    ) -> VolumeMuteState? {
        switch category {
        case .mic: return state.micStates[entityId]
        case .host: return state.hostSources[entityId]
        case .output: return state.outputDevices[entityId]
        }
    }

    private static func writeVolumeState(
        _ value: VolumeMuteState,
        into state: inout DistributedAudioMixerState,
        category: AudioEntityCategory,
        entityId: String
    ) {
        switch category {
        case .mic: state.micStates[entityId] = value
        case .host: state.hostSources[entityId] = value
        case .output: state.outputDevices[entityId] = value
        }
    }
}

// MARK: - AEC3 Zero-Config Activation Policy (§5.3)

public enum AudioAecDecision {
    public static func shouldActivateAec3(
        activeMicId: String?,
        micMuted: Bool,
        activeOutputs: [AudioEndpointDescriptor],
        autoSpeakerAecEnabled: Bool
    ) -> Bool {
        guard let activeMicId, !activeMicId.isEmpty else { return false }
        guard !micMuted else { return false }
        guard autoSpeakerAecEnabled else { return false }
        return activeOutputs.contains { !$0.isPersonalHeadphoneOutput }
    }
}

// MARK: - DirectHardwareBypass Zero-Latency Policy (§3.3.3)

public enum AudioBypassPolicy {
    public static func shouldUseDirectHardwareBypass(
        hasIncomingRemoteStreams: Bool,
        hasRemoteSubscribersToLocalSystemAudio: Bool,
        activeLocalOutputGlobalIds: [String],
        systemDefaultOutputGlobalId: String?,
        localHostSourceVolume: Int,
        localHostSourceMuted: Bool,
        defaultOutputSupportsHardwareMute: Bool = true,
        hasTransientDegradedOutputs: Bool = false
    ) -> Bool {
        guard !hasIncomingRemoteStreams && !hasRemoteSubscribersToLocalSystemAudio else {
            return false
        }
        guard !localHostSourceMuted && localHostSourceVolume == 100 else {
            return false
        }
        if activeLocalOutputGlobalIds.isEmpty {
            if hasTransientDegradedOutputs || (!localHostSourceMuted && !defaultOutputSupportsHardwareMute) {
                return false
            }
            return true
        }
        return activeLocalOutputGlobalIds.count == 1
            && activeLocalOutputGlobalIds[0] == systemDefaultOutputGlobalId
    }
}

// MARK: - 0x42 State Sync Lamport Sequence Helper (XPLAT-P0-1)

extension AudioMixerStateSyncPacket {
    /// 返回 `0x42 AudioMixerStateSync` 中全部实体版本戳的最大 `lamportSeq`，
    /// 用于接收端单调推进本地 Lamport 时钟，防止重连后新操作被对端 LWW 判定为旧版本丢弃。
    public var maxEntityLamportSeq: UInt64 {
        var maxSeq = activeMicSelectionStamp.lamportSeq
        for state in micStates.values where state.stamp.lamportSeq > maxSeq {
            maxSeq = state.stamp.lamportSeq
        }
        for stamp in micReceiverStamps.values where stamp.lamportSeq > maxSeq {
            maxSeq = stamp.lamportSeq
        }
        for state in hostStates.values where state.stamp.lamportSeq > maxSeq {
            maxSeq = state.stamp.lamportSeq
        }
        for state in outputStates.values where state.stamp.lamportSeq > maxSeq {
            maxSeq = state.stamp.lamportSeq
        }
        return maxSeq
    }
}

// MARK: - Liquid Scrub Gesture Pure Math (§2.4)

public enum LiquidScrubMath {
    public static let dragThreshold: Double = 5.0

    public static func effectiveSpan(tileWidth: Double) -> Double {
        max(100.0, 0.85 * tileWidth)
    }

    public static func isDragGesture(dx: Double) -> Bool {
        abs(dx) >= dragThreshold
    }

    public static func computeTargetVolume(startVolume: Int, dx: Double, tileWidth: Double) -> Int {
        let clampedStart = max(0, min(100, startVolume))
        let span = effectiveSpan(tileWidth: tileWidth)
        let raw = Double(clampedStart) + (dx / span) * 100.0
        return max(0, min(100, Int(raw.rounded())))
    }
}

// MARK: - Stable Physical-Host Grouping & Ordering (Independent of Mute / Volume / Active State)

public enum AudioEndpointStableOrdering {
    /// 发声设备类型固定排序权重：builtInSpeaker(0) -> headphones(1) -> displaySpeaker(2) -> externalSpeaker(3) -> other(4+)。
    public static func kindSortRank(_ kind: AudioEndpointKind) -> Int {
        switch kind {
        case .builtInSpeaker:
            return 0
        case .headphones:
            return 1
        case .displaySpeaker:
            return 2
        case .externalSpeaker:
            return 3
        case .builtInMic, .headsetMic, .externalMic:
            return 4
        }
    }

    /// 主机分组优先级：本机（`localHostId`）排第 0 组；其他主机按 `hostShortName`（不区分大小写）-> `hostId` 升序。
    public static func compareHost(
        lhsHostId: String,
        lhsHostShortName: String,
        rhsHostId: String,
        rhsHostShortName: String,
        localHostId: String
    ) -> ComparisonResult {
        if lhsHostId == rhsHostId { return .orderedSame }
        if lhsHostId == localHostId { return .orderedAscending }
        if rhsHostId == localHostId { return .orderedDescending }
        let nameCmp = lhsHostShortName.localizedCaseInsensitiveCompare(rhsHostShortName)
        if nameCmp != .orderedSame { return nameCmp }
        if lhsHostId < rhsHostId { return .orderedAscending }
        if lhsHostId > rhsHostId { return .orderedDescending }
        return .orderedSame
    }

    /// 发声设备固定排序（绝不依赖 muted / volume / isActive 等用户切换状态）。
    public static func isOutputOrderedBefore(
        _ lhs: AudioEndpointDescriptor,
        _ rhs: AudioEndpointDescriptor,
        localHostId: String
    ) -> Bool {
        let hostCmp = compareHost(
            lhsHostId: lhs.hostId,
            lhsHostShortName: lhs.hostShortName,
            rhsHostId: rhs.hostId,
            rhsHostShortName: rhs.hostShortName,
            localHostId: localHostId
        )
        if hostCmp != .orderedSame {
            return hostCmp == .orderedAscending
        }
        let lhsRank = kindSortRank(lhs.kind)
        let rhsRank = kindSortRank(rhs.kind)
        if lhsRank != rhsRank {
            return lhsRank < rhsRank
        }
        let nameCmp = lhs.displayName.localizedCaseInsensitiveCompare(rhs.displayName)
        if nameCmp != .orderedSame {
            return nameCmp == .orderedAscending
        }
        if lhs.platformUid != rhs.platformUid {
            return lhs.platformUid < rhs.platformUid
        }
        return lhs.globalId < rhs.globalId
    }

    /// 麦克风固定排序（绝不依赖当前选中主麦 / muted / volume 状态）。
    public static func isMicOrderedBefore(
        _ lhs: AudioEndpointDescriptor,
        _ rhs: AudioEndpointDescriptor,
        localHostId: String
    ) -> Bool {
        let hostCmp = compareHost(
            lhsHostId: lhs.hostId,
            lhsHostShortName: lhs.hostShortName,
            rhsHostId: rhs.hostId,
            rhsHostShortName: rhs.hostShortName,
            localHostId: localHostId
        )
        if hostCmp != .orderedSame {
            return hostCmp == .orderedAscending
        }
        let nameCmp = lhs.displayName.localizedCaseInsensitiveCompare(rhs.displayName)
        if nameCmp != .orderedSame {
            return nameCmp == .orderedAscending
        }
        if lhs.platformUid != rhs.platformUid {
            return lhs.platformUid < rhs.platformUid
        }
        return lhs.globalId < rhs.globalId
    }

    public static func sortOutputs(
        _ outputs: [AudioEndpointDescriptor],
        localHostId: String
    ) -> [AudioEndpointDescriptor] {
        outputs.sorted { isOutputOrderedBefore($0, $1, localHostId: localHostId) }
    }

    public static func sortMics(
        _ mics: [AudioEndpointDescriptor],
        localHostId: String
    ) -> [AudioEndpointDescriptor] {
        mics.sorted { isMicOrderedBefore($0, $1, localHostId: localHostId) }
    }
}

// MARK: - Host Short ID Derivation (FNV-1a 32-bit, non-zero)

public enum AudioHostShortId {
    public static func derive(from hostId: String) -> UInt32 {
        var hash: UInt32 = 2_166_136_261
        for byte in hostId.utf8 {
            hash ^= UInt32(byte)
            hash = hash &* 16_777_619
        }
        return hash == 0 ? 1 : hash
    }
}
