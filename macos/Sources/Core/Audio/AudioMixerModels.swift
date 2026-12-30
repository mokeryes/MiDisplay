import Foundation

// MARK: - Cross-Device Audio Mixer Domain Models (Pure Core, Zero AppKit/SwiftUI)

public enum AudioRouterViewMode: String, Codable, Equatable, CaseIterable, Identifiable, Sendable {
    case tape    // 场景磁带（默认）
    case matrix  // 触点矩阵
    case dial    // 监听转盘

    public var id: String { rawValue }
}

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
    public var physicalDisplayKey: String?  // Canonical PeerDisplayDescriptor.displayKey for physical topology audio dedup
    public var isOnline: Bool
    public var isSuspendedByDisconnect: Bool

    public var isPersonalHeadphoneOutput: Bool { kind.isPersonalHeadphoneOutput }
    public var isLoudspeakerOutput: Bool { kind.isLoudspeakerOutput }

    private enum CodingKeys: String, CodingKey {
        case globalId
        case hostId
        case hostShortName
        case platformUid
        case displayName
        case isInput
        case kind
        case gainMode
        case linkedDisplayKey
        case physicalDisplayKey
        case isOnline
        case isSuspendedByDisconnect
    }

    public static func makeGlobalId(hostId: String, platformUid: String) -> String {
        "\(hostId)::\(platformUid)"
    }

    private static func normalizeOptionalDisplayKey(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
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
        physicalDisplayKey: String? = nil,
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
        self.physicalDisplayKey = Self.normalizeOptionalDisplayKey(physicalDisplayKey)
        self.isOnline = isOnline
        self.isSuspendedByDisconnect = isSuspendedByDisconnect
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let hostId = try c.decode(String.self, forKey: .hostId)
        let platformUid = try c.decode(String.self, forKey: .platformUid)
        self.globalId = try c.decodeIfPresent(String.self, forKey: .globalId)
            ?? Self.makeGlobalId(hostId: hostId, platformUid: platformUid)
        self.hostId = hostId
        self.hostShortName = try c.decode(String.self, forKey: .hostShortName)
        self.platformUid = platformUid
        self.displayName = try c.decode(String.self, forKey: .displayName)
        self.isInput = try c.decode(Bool.self, forKey: .isInput)
        self.kind = try c.decode(AudioEndpointKind.self, forKey: .kind)
        self.gainMode = try c.decodeIfPresent(OutputGainControlMode.self, forKey: .gainMode) ?? .osEndpointHardware
        self.linkedDisplayKey = try c.decodeIfPresent(String.self, forKey: .linkedDisplayKey)
        self.physicalDisplayKey = Self.normalizeOptionalDisplayKey(
            try c.decodeIfPresent(String.self, forKey: .physicalDisplayKey)
        )
        self.isOnline = try c.decodeIfPresent(Bool.self, forKey: .isOnline) ?? true
        self.isSuspendedByDisconnect = try c.decodeIfPresent(Bool.self, forKey: .isSuspendedByDisconnect) ?? false
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(globalId, forKey: .globalId)
        try c.encode(hostId, forKey: .hostId)
        try c.encode(hostShortName, forKey: .hostShortName)
        try c.encode(platformUid, forKey: .platformUid)
        try c.encode(displayName, forKey: .displayName)
        try c.encode(isInput, forKey: .isInput)
        try c.encode(kind, forKey: .kind)
        try c.encode(gainMode, forKey: .gainMode)
        try c.encodeIfPresent(linkedDisplayKey, forKey: .linkedDisplayKey)
        try c.encodeIfPresent(Self.normalizeOptionalDisplayKey(physicalDisplayKey), forKey: .physicalDisplayKey)
        try c.encode(isOnline, forKey: .isOnline)
        try c.encode(isSuspendedByDisconnect, forKey: .isSuspendedByDisconnect)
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
    public var micStates: [String: VolumeMuteState]            // key: mic globalId
    public var micReceivers: [String: Bool]                    // key: hostId -> receives active mic
    public var micReceiverStamps: [String: EntityVersionStamp]
    public var hostSources: [String: VolumeMuteState]          // key: hostId
    public var outputDevices: [String: VolumeMuteState]        // key: output globalId
    public var outputRoutes: [String: [String]]                // key: output globalId -> sorted unique hostIds
    public var outputRouteStamps: [String: EntityVersionStamp] // key: output globalId -> Per-Output LWW stamp

    private enum CodingKeys: String, CodingKey {
        case activeMicGlobalId
        case activeMicSelectionStamp
        case micStates
        case micReceivers
        case micReceiverStamps
        case hostSources
        case outputDevices
        case outputRoutes
        case outputRouteStamps
    }

    public init(
        activeMicGlobalId: String? = nil,
        activeMicSelectionStamp: EntityVersionStamp = .zero,
        micStates: [String: VolumeMuteState] = [:],
        micReceivers: [String: Bool] = [:],
        micReceiverStamps: [String: EntityVersionStamp] = [:],
        hostSources: [String: VolumeMuteState] = [:],
        outputDevices: [String: VolumeMuteState] = [:],
        outputRoutes: [String: [String]] = [:],
        outputRouteStamps: [String: EntityVersionStamp] = [:]
    ) {
        self.activeMicGlobalId = activeMicGlobalId
        self.activeMicSelectionStamp = activeMicSelectionStamp
        self.micStates = micStates
        self.micReceivers = micReceivers
        self.micReceiverStamps = micReceiverStamps
        self.hostSources = hostSources
        self.outputDevices = outputDevices
        var normalizedRoutes: [String: [String]] = [:]
        normalizedRoutes.reserveCapacity(outputRoutes.count)
        for (outId, hostIds) in outputRoutes {
            normalizedRoutes[outId] = AudioMixerStateReducer.normalizeRoutedHostIds(hostIds)
        }
        self.outputRoutes = normalizedRoutes
        self.outputRouteStamps = outputRouteStamps
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.activeMicGlobalId = try c.decodeIfPresent(String.self, forKey: .activeMicGlobalId)
        self.activeMicSelectionStamp = try c.decodeIfPresent(EntityVersionStamp.self, forKey: .activeMicSelectionStamp) ?? .zero
        self.micStates = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .micStates) ?? [:]
        self.micReceivers = try c.decodeIfPresent([String: Bool].self, forKey: .micReceivers) ?? [:]
        self.micReceiverStamps = try c.decodeIfPresent([String: EntityVersionStamp].self, forKey: .micReceiverStamps) ?? [:]
        let rawHostSources = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .hostSources) ?? [:]
        var normalizedHostSources: [String: VolumeMuteState] = [:]
        normalizedHostSources.reserveCapacity(rawHostSources.count)
        for (hostId, hostState) in rawHostSources {
            normalizedHostSources[hostId] = AudioMixerStateReducer.normalizeHostState(hostState)
        }
        self.hostSources = normalizedHostSources
        self.outputDevices = try c.decodeIfPresent([String: VolumeMuteState].self, forKey: .outputDevices) ?? [:]
        let rawRoutes = try c.decodeIfPresent([String: [String]].self, forKey: .outputRoutes) ?? [:]
        var normalizedRoutes: [String: [String]] = [:]
        normalizedRoutes.reserveCapacity(rawRoutes.count)
        for (outId, hostIds) in rawRoutes {
            normalizedRoutes[outId] = AudioMixerStateReducer.normalizeRoutedHostIds(hostIds)
        }
        self.outputRoutes = normalizedRoutes
        self.outputRouteStamps = try c.decodeIfPresent([String: EntityVersionStamp].self, forKey: .outputRouteStamps) ?? [:]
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

public struct ActivateMicRouteResult: Equatable, Sendable {
    public let activeMicGlobalId: String?
    public let previousMicGlobalId: String?
    public let hostEnabled: Bool
    public let switchedMic: Bool
    public let clearedActiveMic: Bool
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

    public static func normalizeHostState(_ state: VolumeMuteState) -> VolumeMuteState {
        let clampedVol = min(100, max(0, state.volume))
        let clampedPre = min(100, max(0, state.preMuteVolume))
        let effective = clampedVol > 0 ? clampedVol : (clampedPre > 0 ? clampedPre : hostDefaultVolume)
        let finalVol = min(100, max(1, effective))
        return VolumeMuteState(
            volume: finalVol,
            preMuteVolume: finalVol,
            muted: false,
            stamp: state.stamp
        )
    }

    @discardableResult
    public static func unmuteOutputOnRouteConnectIfNeeded(
        state: inout DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor] = [],
        outputGlobalId: String,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState? {
        if catalog.first(where: { $0.globalId == outputGlobalId })?.isSuspendedByDisconnect == true {
            return nil
        }
        guard let current = state.outputDevices[outputGlobalId], current.muted else {
            return nil
        }
        let restored = current.volume > 0
            ? current.volume
            : (current.preMuteVolume > 0 ? current.preMuteVolume : outputDefaultVolume)
        let clamped = min(100, max(1, restored))
        let next = VolumeMuteState(
            volume: clamped,
            preMuteVolume: clamped,
            muted: false,
            stamp: nowStamp
        )
        state.outputDevices[outputGlobalId] = next
        return next
    }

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
            if !existing.muted && existing.volume == 0 {
                let restored = existing.preMuteVolume > 0 ? existing.preMuteVolume : micDefaultVolume
                existing.volume = restored
                existing.preMuteVolume = restored
                restoredDefault = true
            }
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

    /// 单激活麦排他路由转移与开关：
    /// - 切换到新麦（或由 `nil` 首次激活）时，清空其他主机的 `micReceivers` 仅保留 `[hostId: true]`
    ///   （同时推进被清空旧主机的 `micReceiverStamps` 确保 LWW 跨端收敛），原样保留该麦预设的 `muted` / `volume`；
    ///   若该麦未静音且 `volume == 0`，恢复为 `preMuteVolume > 0 ? preMuteVolume : 70`。
    /// - 对当前已激活麦则翻转 `micReceivers[hostId]`；若全部主机均已关闭，清空 `activeMicGlobalId = nil` 与 `micReceivers = [:]`。
    @discardableResult
    public static func activateMicRoute(
        state: inout DistributedAudioMixerState,
        micGlobalId: String,
        hostId: String,
        nowStamp: EntityVersionStamp
    ) -> ActivateMicRouteResult {
        let trimmedHost = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
        let previous = state.activeMicGlobalId
        guard !micGlobalId.isEmpty, !trimmedHost.isEmpty else {
            return ActivateMicRouteResult(
                activeMicGlobalId: previous,
                previousMicGlobalId: previous,
                hostEnabled: false,
                switchedMic: false,
                clearedActiveMic: false
            )
        }

        if previous != micGlobalId {
            var priorHosts = Set(state.micReceivers.keys)
            priorHosts.formUnion(state.micReceiverStamps.keys)

            state.activeMicGlobalId = micGlobalId
            state.activeMicSelectionStamp = nowStamp
            state.micReceivers = [trimmedHost: true]
            for priorHost in priorHosts where priorHost != trimmedHost {
                state.micReceiverStamps[priorHost] = nowStamp
            }
            state.micReceiverStamps[trimmedHost] = nowStamp

            if var existing = state.micStates[micGlobalId] {
                if !existing.muted && existing.volume == 0 {
                    let restored = existing.preMuteVolume > 0 ? existing.preMuteVolume : micDefaultVolume
                    existing.volume = restored
                    existing.preMuteVolume = restored
                    if nowStamp > existing.stamp {
                        existing.stamp = nowStamp
                    }
                    state.micStates[micGlobalId] = existing
                }
            } else {
                state.micStates[micGlobalId] = VolumeMuteState(
                    volume: micDefaultVolume,
                    preMuteVolume: micDefaultVolume,
                    muted: false,
                    stamp: nowStamp
                )
            }

            return ActivateMicRouteResult(
                activeMicGlobalId: micGlobalId,
                previousMicGlobalId: previous,
                hostEnabled: true,
                switchedMic: true,
                clearedActiveMic: false
            )
        }

        // Same active mic: flip target host receiver bit
        let currentlyEnabled = resolveMicReceiveEnabled(
            micReceivers: state.micReceivers,
            hostId: trimmedHost
        )
        let nextEnabled = !currentlyEnabled
        state.micReceiverStamps[trimmedHost] = nowStamp

        if nextEnabled {
            state.micReceivers[trimmedHost] = true
            if var existing = state.micStates[micGlobalId] {
                if !existing.muted && existing.volume == 0 {
                    let restored = existing.preMuteVolume > 0 ? existing.preMuteVolume : micDefaultVolume
                    existing.volume = restored
                    existing.preMuteVolume = restored
                    if nowStamp > existing.stamp {
                        existing.stamp = nowStamp
                    }
                    state.micStates[micGlobalId] = existing
                }
            } else {
                state.micStates[micGlobalId] = VolumeMuteState(
                    volume: micDefaultVolume,
                    preMuteVolume: micDefaultVolume,
                    muted: false,
                    stamp: nowStamp
                )
            }
            return ActivateMicRouteResult(
                activeMicGlobalId: micGlobalId,
                previousMicGlobalId: previous,
                hostEnabled: true,
                switchedMic: false,
                clearedActiveMic: false
            )
        } else {
            state.micReceivers[trimmedHost] = false
            let anyRemaining = state.micReceivers.values.contains(true)
            if !anyRemaining {
                state.activeMicGlobalId = nil
                state.activeMicSelectionStamp = nowStamp
                state.micReceivers = [:]
                return ActivateMicRouteResult(
                    activeMicGlobalId: nil,
                    previousMicGlobalId: previous,
                    hostEnabled: false,
                    switchedMic: false,
                    clearedActiveMic: true
                )
            }
            return ActivateMicRouteResult(
                activeMicGlobalId: micGlobalId,
                previousMicGlobalId: previous,
                hostEnabled: false,
                switchedMic: false,
                clearedActiveMic: false
            )
        }
    }

    /// 独立按 `micGlobalId` 修改任意麦克风预设音量，绝不修改 `activeMicGlobalId` 或 `micReceivers`。
    @discardableResult
    public static func setMicPresetVolume(
        state: inout DistributedAudioMixerState,
        micGlobalId: String,
        volume: Int,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        setVolume(
            state: &state,
            category: .mic,
            entityId: micGlobalId,
            volume: volume,
            nowStamp: nowStamp
        )
    }

    /// 独立按 `micGlobalId` 切换任意麦克风预设静音状态，绝不修改 `activeMicGlobalId` 或 `micReceivers`。
    @discardableResult
    public static func toggleMicPresetMute(
        state: inout DistributedAudioMixerState,
        micGlobalId: String,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        toggleMute(
            state: &state,
            category: .mic,
            entityId: micGlobalId,
            nowStamp: nowStamp
        )
    }

    @discardableResult
    public static func toggleMute(
        state: inout DistributedAudioMixerState,
        category: AudioEntityCategory,
        entityId: String,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        if category == .host {
            let existing = state.hostSources[entityId]
                ?? VolumeMuteState(
                    volume: hostDefaultVolume,
                    preMuteVolume: hostDefaultVolume,
                    muted: false,
                    stamp: .zero
                )
            var normalized = normalizeHostState(existing)
            normalized.stamp = nowStamp
            state.hostSources[entityId] = normalized
            return normalized
        }

        let fallback = category.defaultRecoveryVolume
        var current = readVolumeState(from: state, category: category, entityId: entityId)
            ?? VolumeMuteState(volume: fallback, preMuteVolume: fallback, muted: false, stamp: .zero)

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
        if category == .host {
            let clamped = max(1, min(100, volume))
            let updated = VolumeMuteState(
                volume: clamped,
                preMuteVolume: clamped,
                muted: false,
                stamp: nowStamp
            )
            writeVolumeState(updated, into: &state, category: .host, entityId: entityId)
            return updated
        }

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

    /// 统一解析指定主机是否接收全局麦克风：缺失一律默认 `false`（仅当用户在矩阵/转盘显式开启本机接收麦克风时才为 `true`），
    /// 避免单机空闲时误启麦克风采集与虚拟麦桥接。
    public static func resolveMicReceiveEnabled(
        micReceivers: [String: Bool],
        hostId: String
    ) -> Bool {
        micReceivers[hostId] ?? false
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

    /// 规范化单输出设备的接入主机 ID 列表：去空白、去重、按 UTF-8 / ASCII 字典序升序排列。
    public static func normalizeRoutedHostIds(_ hostIds: [String]) -> [String] {
        var seen = Set<String>()
        var normalized: [String] = []
        normalized.reserveCapacity(hostIds.count)
        for raw in hostIds {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            if seen.insert(trimmed).inserted {
                normalized.append(trimmed)
            }
        }
        normalized.sort { $0.utf8.lexicographicallyPrecedes($1.utf8) }
        return normalized
    }

    /// 切换指定输出设备与指定主机音源的连线状态，返回规范化后的已接入主机列表。
    @discardableResult
    public static func toggleOutputHostRoute(
        state: inout DistributedAudioMixerState,
        outputGlobalId: String,
        hostId: String,
        nowStamp: EntityVersionStamp
    ) -> [String] {
        let trimmedHost = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
        let current = normalizeRoutedHostIds(state.outputRoutes[outputGlobalId] ?? [])
        guard !trimmedHost.isEmpty else {
            return current
        }
        let isConnected = current.contains(trimmedHost)
        return setOutputHostRoute(
            state: &state,
            outputGlobalId: outputGlobalId,
            hostId: trimmedHost,
            connected: !isConnected,
            nowStamp: nowStamp
        )
    }

    /// 显式设定指定输出设备与指定主机音源的接通/断开状态，返回规范化后的已接入主机列表。
    @discardableResult
    public static func setOutputHostRoute(
        state: inout DistributedAudioMixerState,
        outputGlobalId: String,
        hostId: String,
        connected: Bool,
        nowStamp: EntityVersionStamp
    ) -> [String] {
        let trimmedHost = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
        var next = normalizeRoutedHostIds(state.outputRoutes[outputGlobalId] ?? [])
        guard !trimmedHost.isEmpty else {
            return next
        }
        if connected {
            next.append(trimmedHost)
            next = normalizeRoutedHostIds(next)
        } else {
            next.removeAll { $0 == trimmedHost }
        }
        state.outputRoutes[outputGlobalId] = next
        state.outputRouteStamps[outputGlobalId] = nowStamp
        return next
    }

    /// 断开指定输出设备的全部主机连线（置空 `[]` 并推进该输出的 LWW 版本戳）。
    public static func disconnectAllOutputRoutes(
        state: inout DistributedAudioMixerState,
        outputGlobalId: String,
        nowStamp: EntityVersionStamp
    ) {
        state.outputRoutes[outputGlobalId] = []
        state.outputRouteStamps[outputGlobalId] = nowStamp
    }

    /// 解析指定输出设备当前生效的已接入在线主机集合（`outputRoutes[outputGlobalId] ∩ onlineHostIds`，按 ASCII 升序）。
    public static func resolveEffectiveRoutedHosts<S: Sequence>(
        state: DistributedAudioMixerState,
        outputGlobalId: String,
        onlineHostIds: S
    ) -> [String] where S.Element == String {
        guard let routed = state.outputRoutes[outputGlobalId], !routed.isEmpty else {
            return []
        }
        let onlineSet = Set(onlineHostIds)
        return normalizeRoutedHostIds(routed.filter { onlineSet.contains($0) })
    }

    /// 计算指定输出设备对指定在线主机的级联有效输出百分比（未接通或任一端静音时为 0）。
    public static func effectiveOutputVolume<S: Sequence>(
        state: DistributedAudioMixerState,
        outputGlobalId: String,
        hostId: String,
        onlineHostIds: S
    ) -> Int where S.Element == String {
        let effectiveHosts = resolveEffectiveRoutedHosts(
            state: state,
            outputGlobalId: outputGlobalId,
            onlineHostIds: onlineHostIds
        )
        guard effectiveHosts.contains(hostId) else { return 0 }
        guard let outState = state.outputDevices[outputGlobalId], !outState.muted, outState.volume > 0 else {
            return 0
        }
        let hostState = state.hostSources[hostId]
        let hostMuted = hostState?.muted ?? false
        let hostVol = max(0, min(100, hostState?.volume ?? 100))
        guard !hostMuted, hostVol > 0 else { return 0 }
        return Int((Double(hostVol) * Double(max(0, min(100, outState.volume))) / 100.0).rounded())
    }

    /// 判定指定输出设备是否存在真实可闻声学输出：
    /// `!outState.muted && outState.volume > 0 && ∃ h ∈ R(O): !hostState(h).muted && hostState(h).volume > 0`。
    public static func isOutputLive<S: Sequence>(
        state: DistributedAudioMixerState,
        outputGlobalId: String,
        onlineHostIds: S
    ) -> Bool where S.Element == String {
        guard let outState = state.outputDevices[outputGlobalId], !outState.muted, outState.volume > 0 else {
            return false
        }
        let effectiveHosts = resolveEffectiveRoutedHosts(
            state: state,
            outputGlobalId: outputGlobalId,
            onlineHostIds: onlineHostIds
        )
        return effectiveHosts.contains { hostId in
            let hostState = state.hostSources[hostId]
            let hostMuted = hostState?.muted ?? false
            let hostVol = hostState?.volume ?? 100
            return !hostMuted && hostVol > 0
        }
    }

    @discardableResult
    public static func applyMutation(
        state: inout DistributedAudioMixerState,
        mutation: AudioTileMutationPacket
    ) -> Bool {
        applyRemoteMutation(state: &state, mutation: mutation)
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
        case AudioTileMutationPacket.EntityKind.mic.rawValue:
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

        case AudioTileMutationPacket.EntityKind.host.rawValue:
            let existing = state.hostSources[mutation.entityId]
            let localStamp = existing?.stamp ?? .zero
            if let existing, existing.muted || existing.volume <= 0 {
                state.hostSources[mutation.entityId] = normalizeHostState(existing)
            }
            guard existing == nil || incomingStamp > localStamp else {
                return false
            }
            let incoming = VolumeMuteState(
                volume: mutation.volume,
                preMuteVolume: mutation.preMuteVolume,
                muted: mutation.muted,
                stamp: incomingStamp
            )
            state.hostSources[mutation.entityId] = normalizeHostState(incoming)
            return true

        case AudioTileMutationPacket.EntityKind.output.rawValue:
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

        case AudioTileMutationPacket.EntityKind.micReceiver.rawValue:
            let localStamp = state.micReceiverStamps[mutation.entityId] ?? .zero
            guard state.micReceiverStamps[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.micReceivers[mutation.entityId] = mutation.enabled ?? !mutation.muted
            state.micReceiverStamps[mutation.entityId] = incomingStamp
            return true

        case AudioTileMutationPacket.EntityKind.outputRoute.rawValue:
            let localStamp = state.outputRouteStamps[mutation.entityId] ?? .zero
            guard state.outputRouteStamps[mutation.entityId] == nil || incomingStamp > localStamp else {
                return false
            }
            state.outputRoutes[mutation.entityId] = normalizeRoutedHostIds(mutation.routedHostIds ?? [])
            state.outputRouteStamps[mutation.entityId] = incomingStamp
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

        for (key, localVal) in local.hostSources {
            let normalizedLocal = normalizeHostState(localVal)
            if normalizedLocal != localVal {
                local.hostSources[key] = normalizedLocal
                changed = true
            }
        }

        for (key, rawRemoteVal) in remote.hostSources {
            let remoteVal = normalizeHostState(rawRemoteVal)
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

        // Per-Output LWW 路由表合并
        for (outId, remoteStamp) in remote.outputRouteStamps {
            let remoteHosts = normalizeRoutedHostIds(remote.outputRoutes[outId] ?? [])
            if let localStamp = local.outputRouteStamps[outId] {
                if remoteStamp > localStamp {
                    local.outputRoutes[outId] = remoteHosts
                    local.outputRouteStamps[outId] = remoteStamp
                    changed = true
                }
            } else {
                local.outputRoutes[outId] = remoteHosts
                local.outputRouteStamps[outId] = remoteStamp
                changed = true
            }
        }

        // 兜底合并远端缺失 stamp 的 outputRoutes 条目（仅当本地尚无路由和戳时接纳）
        for (outId, remoteHosts) in remote.outputRoutes where remote.outputRouteStamps[outId] == nil {
            if local.outputRoutes[outId] == nil && local.outputRouteStamps[outId] == nil {
                local.outputRoutes[outId] = normalizeRoutedHostIds(remoteHosts)
                changed = true
            }
        }

        return changed
    }

    @discardableResult
    public static func mergeFullState(
        local: inout DistributedAudioMixerState,
        packet: AudioMixerStateSyncPacket
    ) -> Bool {
        mergeRemoteStatePacket(local: &local, packet: packet)
    }

    @discardableResult
    public static func mergeRemoteStatePacket(
        local: inout DistributedAudioMixerState,
        packet: AudioMixerStateSyncPacket
    ) -> Bool {
        let resolvedRoutes: [String: [String]]
        let resolvedRouteStamps: [String: EntityVersionStamp]
        if packet.hasExplicitOutputRoutes {
            resolvedRoutes = packet.outputRoutes
            resolvedRouteStamps = packet.outputRouteStamps
        } else {
            // 向后兼容旧版节点：0x42 缺失 outputRoutes 与 outputRouteStamps 时合成路由
            var unmutedHostIds = normalizeRoutedHostIds(
                packet.hostStates.filter { !$0.value.muted }.map(\.key)
            )
            if unmutedHostIds.isEmpty {
                unmutedHostIds = normalizeRoutedHostIds([packet.writerHostId])
            }
            var synthRoutes: [String: [String]] = [:]
            var synthStamps: [String: EntityVersionStamp] = [:]
            synthRoutes.reserveCapacity(packet.outputStates.count)
            synthStamps.reserveCapacity(packet.outputStates.count)
            for (outId, outSt) in packet.outputStates {
                synthRoutes[outId] = outSt.muted ? [] : unmutedHostIds
                synthStamps[outId] = outSt.stamp
            }
            resolvedRoutes = synthRoutes
            resolvedRouteStamps = synthStamps
        }

        var normalizedHostStates: [String: VolumeMuteState] = [:]
        normalizedHostStates.reserveCapacity(packet.hostStates.count)
        for (hostId, hostState) in packet.hostStates {
            normalizedHostStates[hostId] = normalizeHostState(hostState)
        }

        var remote = DistributedAudioMixerState(
            activeMicGlobalId: packet.activeMicId,
            activeMicSelectionStamp: packet.activeMicSelectionStamp,
            micStates: packet.micStates,
            micReceivers: packet.micReceivers,
            micReceiverStamps: packet.micReceiverStamps,
            hostSources: normalizedHostStates,
            outputDevices: packet.outputStates,
            outputRoutes: resolvedRoutes,
            outputRouteStamps: resolvedRouteStamps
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

    /// 收集指定目标主机 `targetHostId` 当前生效路由的有效输出列表（同时包含 `muted == true` 与 `muted == false`）：
    /// 1. 若传入 `resolvedTopology`，先经 `PhysicalTopologyAudioResolver.resolveOutputs` 剔除非活跃/已切走共享显示器扬声器并投影物理显示器名 `M.name`；
    /// 2. 过滤 `!d.isInput && d.isOnline && !d.isSuspendedByDisconnect && onlineHostIds.contains(d.hostId)`；
    /// 3. 按 `targetHostId` 非空（定向 `effectiveHosts.contains(target)`）或 `nil`/空（Legacy `!effectiveHosts.isEmpty`）筛选；
    /// 4. 使用 `AudioEndpointStableOrdering.sortOutputs`（基准主机 `targetHostId ?? localHostId`）做确定性排序。
    static func routedOutputs<S: Sequence>(
        forTargetHostId targetHostId: String?,
        state: DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: S,
        localHostId: String,
        resolvedTopology: ResolvedPhysicalTopology? = nil
    ) -> [AudioEndpointDescriptor] where S.Element == String {
        let onlineSet = Set(onlineHostIds)
        let normalizedTarget: String? = {
            guard let raw = targetHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !raw.isEmpty else {
                return nil
            }
            return raw
        }()
        let baseOutputs = PhysicalTopologyAudioResolver.resolveOutputs(
            catalog,
            topology: resolvedTopology,
            localHostId: localHostId
        )
        let filtered = baseOutputs.filter { desc in
            guard !desc.isInput,
                  desc.isOnline,
                  !desc.isSuspendedByDisconnect,
                  onlineSet.contains(desc.hostId) else {
                return false
            }
            let effectiveHosts = resolveEffectiveRoutedHosts(
                state: state,
                outputGlobalId: desc.globalId,
                onlineHostIds: onlineSet
            )
            if let target = normalizedTarget {
                return effectiveHosts.contains(target)
            }
            return !effectiveHosts.isEmpty
        }
        let referenceHostId = normalizedTarget ?? localHostId
        return AudioEndpointStableOrdering.sortOutputs(filtered, localHostId: referenceHostId)
    }

    /// 升级版全局音量步进（定向路由输出 + 全静音按「音量+」自动解静音 + 按主机隔离静音恢复快照）。
    public static func applyGlobalVolumeStep(
        state: inout DistributedAudioMixerState,
        action: GlobalVolumeAction,
        deltaPct: Int,
        routedOutputIds: [String],
        savedActiveSet: [String],
        nowStamp: EntityVersionStamp,
        targetHostId: String? = nil,
        onlineHostIds: Set<String>? = nil
    ) -> GlobalVolumeStepResult {
        let normalizedTarget: String? = {
            guard let raw = targetHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !raw.isEmpty else {
                return nil
            }
            return raw
        }()
        var seen = Set<String>()
        let uniqueRouted = routedOutputIds.filter { seen.insert($0).inserted }
        let routedIds: [String]
        if let onlineHostIds {
            routedIds = uniqueRouted.filter { outId in
                let hosts = resolveEffectiveRoutedHosts(
                    state: state,
                    outputGlobalId: outId,
                    onlineHostIds: onlineHostIds
                )
                if let target = normalizedTarget {
                    return hosts.contains(target)
                }
                return !hosts.isEmpty
            }
        } else {
            routedIds = uniqueRouted
        }

        guard !routedIds.isEmpty else {
            return GlobalVolumeStepResult(
                updatedOutputIds: [],
                lastActiveOutputSet: [],
                averagePercent: 0,
                allMuted: true
            )
        }

        let routedSet = Set(routedIds)
        let savedSet = savedActiveSet.filter { routedSet.contains($0) }
        let unmutedIds = routedIds.filter { !(state.outputDevices[$0]?.muted ?? false) }
        let step = max(1, abs(deltaPct))

        switch action {
        case .up:
            if !unmutedIds.isEmpty {
                var sum = 0
                for id in unmutedIds {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: outputDefaultVolume,
                        preMuteVolume: outputDefaultVolume,
                        muted: false,
                        stamp: .zero
                    )
                    let nextVol = min(100, max(0, current.volume) + step)
                    current.volume = nextVol
                    current.preMuteVolume = nextVol
                    current.muted = false
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                    sum += nextVol
                }
                let avg = (sum + unmutedIds.count / 2) / unmutedIds.count
                return GlobalVolumeStepResult(
                    updatedOutputIds: unmutedIds,
                    lastActiveOutputSet: savedSet,
                    averagePercent: avg,
                    allMuted: false
                )
            } else {
                // 全静音状态下按「音量+」自动解静音并平滑步进，确保 >= 1% 必有声且不突跳炸音
                let restoreIds = !savedSet.isEmpty ? savedSet : routedIds
                var sum = 0
                for id in restoreIds {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: 0,
                        preMuteVolume: outputDefaultVolume,
                        muted: true,
                        stamp: .zero
                    )
                    let baseVol = max(0, current.volume)
                    let nextVol = min(100, max(1, baseVol + step))
                    current.volume = nextVol
                    current.preMuteVolume = nextVol
                    current.muted = false
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                    sum += nextVol
                }
                let avg = (sum + restoreIds.count / 2) / restoreIds.count
                return GlobalVolumeStepResult(
                    updatedOutputIds: restoreIds,
                    lastActiveOutputSet: restoreIds,
                    averagePercent: avg,
                    allMuted: false
                )
            }

        case .down:
            guard !unmutedIds.isEmpty else {
                return GlobalVolumeStepResult(
                    updatedOutputIds: [],
                    lastActiveOutputSet: savedSet,
                    averagePercent: 0,
                    allMuted: true
                )
            }
            var sum = 0
            var anyUnmuted = false
            for id in unmutedIds {
                var current = state.outputDevices[id] ?? VolumeMuteState(
                    volume: outputDefaultVolume,
                    preMuteVolume: outputDefaultVolume,
                    muted: false,
                    stamp: .zero
                )
                let nextVol = max(0, current.volume - step)
                if nextVol == 0 {
                    if current.volume > 0 {
                        current.preMuteVolume = current.volume
                    }
                    current.volume = 0
                    current.muted = true
                } else {
                    current.volume = nextVol
                    current.preMuteVolume = nextVol
                    current.muted = false
                    anyUnmuted = true
                }
                current.stamp = nowStamp
                state.outputDevices[id] = current
                sum += nextVol
            }
            let nextSavedSet = anyUnmuted ? savedSet : unmutedIds
            let avg = anyUnmuted ? (sum + unmutedIds.count / 2) / unmutedIds.count : 0
            return GlobalVolumeStepResult(
                updatedOutputIds: unmutedIds,
                lastActiveOutputSet: nextSavedSet,
                averagePercent: avg,
                allMuted: !anyUnmuted
            )

        case .mute:
            if !unmutedIds.isEmpty {
                for id in unmutedIds {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: outputDefaultVolume,
                        preMuteVolume: outputDefaultVolume,
                        muted: false,
                        stamp: .zero
                    )
                    if current.volume > 0 {
                        current.preMuteVolume = current.volume
                    } else if current.preMuteVolume <= 0 {
                        current.preMuteVolume = outputDefaultVolume
                    }
                    current.muted = true
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                }
                return GlobalVolumeStepResult(
                    updatedOutputIds: unmutedIds,
                    lastActiveOutputSet: unmutedIds,
                    averagePercent: 0,
                    allMuted: true
                )
            } else {
                let restoreIds = !savedSet.isEmpty ? savedSet : routedIds
                var sum = 0
                for id in restoreIds {
                    var current = state.outputDevices[id] ?? VolumeMuteState(
                        volume: outputDefaultVolume,
                        preMuteVolume: outputDefaultVolume,
                        muted: true,
                        stamp: .zero
                    )
                    if current.volume <= 0 {
                        let restored = current.preMuteVolume > 0 ? current.preMuteVolume : outputDefaultVolume
                        current.volume = restored
                        current.preMuteVolume = restored
                    }
                    current.muted = false
                    current.stamp = nowStamp
                    state.outputDevices[id] = current
                    sum += current.volume
                }
                let avg = (sum + restoreIds.count / 2) / restoreIds.count
                return GlobalVolumeStepResult(
                    updatedOutputIds: restoreIds,
                    lastActiveOutputSet: restoreIds,
                    averagePercent: avg,
                    allMuted: false
                )
            }
        }
    }

    /// 完整拓扑 + 按主机隔离 `lastActiveOutputSetByHost` 的定向全局音量步进入口（含 Legacy `targetHostId == nil` 兼容）。
    static func applyGlobalVolumeStep(
        state: inout DistributedAudioMixerState,
        action: GlobalVolumeAction,
        deltaPct: Int,
        targetHostId: String?,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: Set<String>,
        localHostId: String,
        resolvedTopology: ResolvedPhysicalTopology? = nil,
        lastActiveOutputSetByHost: inout [String: [String]],
        legacyLastActiveOutputSet: inout [String],
        nowStamp: EntityVersionStamp
    ) -> GlobalVolumeStepResult {
        let normalizedTarget: String? = {
            guard let raw = targetHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
                  !raw.isEmpty else {
                return nil
            }
            return raw
        }()
        let routed = routedOutputs(
            forTargetHostId: normalizedTarget,
            state: state,
            catalog: catalog,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId,
            resolvedTopology: resolvedTopology
        )
        let routedIds = routed.map(\.globalId)
        let savedSet: [String]
        if let target = normalizedTarget {
            savedSet = lastActiveOutputSetByHost[target] ?? []
        } else {
            savedSet = legacyLastActiveOutputSet
        }
        let result = applyGlobalVolumeStep(
            state: &state,
            action: action,
            deltaPct: deltaPct,
            routedOutputIds: routedIds,
            savedActiveSet: savedSet,
            nowStamp: nowStamp,
            targetHostId: normalizedTarget,
            onlineHostIds: onlineHostIds
        )
        if let target = normalizedTarget {
            lastActiveOutputSetByHost[target] = result.lastActiveOutputSet
        } else {
            legacyLastActiveOutputSet = result.lastActiveOutputSet
        }
        return result
    }

    public static func applyGlobalVolumeStep(
        state: inout DistributedAudioMixerState,
        action: GlobalVolumeAction,
        deltaPct: Int,
        activeOutputIds: [String],
        lastActiveOutputSet: [String],
        nowStamp: EntityVersionStamp,
        onlineHostIds: Set<String>? = nil
    ) -> GlobalVolumeStepResult {
        let filteredActiveIds: [String]
        let filteredLastActiveSet: [String]
        if let onlineHostIds {
            filteredActiveIds = activeOutputIds.filter {
                !resolveEffectiveRoutedHosts(state: state, outputGlobalId: $0, onlineHostIds: onlineHostIds).isEmpty
            }
            filteredLastActiveSet = lastActiveOutputSet.filter {
                !resolveEffectiveRoutedHosts(state: state, outputGlobalId: $0, onlineHostIds: onlineHostIds).isEmpty
            }
        } else {
            filteredActiveIds = activeOutputIds
            filteredLastActiveSet = lastActiveOutputSet
        }

        switch action {
        case .mute:
            if !filteredActiveIds.isEmpty {
                for id in filteredActiveIds {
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
                    updatedOutputIds: filteredActiveIds,
                    lastActiveOutputSet: filteredActiveIds,
                    averagePercent: 0,
                    allMuted: true
                )
            } else if !filteredLastActiveSet.isEmpty {
                var sum = 0
                for id in filteredLastActiveSet {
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
                let avg = Int((Double(sum) / Double(filteredLastActiveSet.count)).rounded())
                return GlobalVolumeStepResult(
                    updatedOutputIds: filteredLastActiveSet,
                    lastActiveOutputSet: filteredLastActiveSet,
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
            let targets = filteredActiveIds
            guard !targets.isEmpty else {
                return GlobalVolumeStepResult(
                    updatedOutputIds: [],
                    lastActiveOutputSet: filteredLastActiveSet,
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
                lastActiveOutputSet: filteredLastActiveSet,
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
        nowStamp: EntityVersionStamp,
        onlineHostIds: Set<String>? = nil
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

        // Force disconnected output to muted=true while preserving preMuteVolume and outputRoutes[globalId].
        // NEVER auto-unmute builtInSpeaker or transfer routes to other outputs.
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
                guard !desc.isInput,
                      desc.hostId == localHostId,
                      desc.isOnline,
                      !desc.isSuspendedByDisconnect,
                      state.outputDevices[desc.globalId]?.muted == false else {
                    return false
                }
                if let onlineHostIds {
                    return !resolveEffectiveRoutedHosts(
                        state: state,
                        outputGlobalId: desc.globalId,
                        onlineHostIds: onlineHostIds
                    ).isEmpty
                }
                return true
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

    @discardableResult
    public static func handlePersonalHeadphoneReconnected(
        state: inout DistributedAudioMixerState,
        globalId: String,
        hardwareVolumePercent: Int,
        hardwareIsMuted: Bool,
        supportsHardwareVolume: Bool,
        nowStamp: EntityVersionStamp
    ) -> VolumeMuteState {
        let existing = state.outputDevices[globalId]
        let fallbackVol: Int = {
            if let pre = existing?.preMuteVolume, pre > 0 { return pre }
            if let cur = existing?.volume, cur > 0 { return cur }
            return outputDefaultVolume
        }()
        let rawVol = (supportsHardwareVolume && hardwareVolumePercent > 0)
            ? hardwareVolumePercent
            : fallbackVol
        let resolvedVol = min(100, max(1, rawVol))
        let updated = VolumeMuteState(
            volume: resolvedVol,
            preMuteVolume: resolvedVol,
            muted: hardwareIsMuted,
            stamp: nowStamp
        )
        state.outputDevices[globalId] = updated
        return updated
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
    /// Per-Output Routing 感知版 AEC3 启停判定（严格对齐 Mockup `isAecRunning()` 与跨端契约 §2.2）：
    /// 仅当自动回声消除开启、当前主麦在线且未静音且音量 > 0、至少 1 台在线主机接收主麦，
    /// 且存在至少 1 台在线未挂起非耳机外放扬声器满足 `!out.muted && out.volume > 0`
    /// 并且至少 1 台已接入该扬声器的在线主机满足 `!host.muted && host.volume > 0` 时返回 `true`。
    public static func shouldActivateAec3<S: Sequence>(
        state: DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: S,
        autoSpeakerAecEnabled: Bool,
        degradedOutputGlobalIds: Set<String> = []
    ) -> Bool where S.Element == String {
        guard autoSpeakerAecEnabled else { return false }
        let onlineSet = Set(onlineHostIds)
        guard !onlineSet.isEmpty else { return false }

        guard let activeMicId = state.activeMicGlobalId, !activeMicId.isEmpty else { return false }
        guard let micDesc = catalog.first(where: { $0.globalId == activeMicId && $0.isInput }),
              micDesc.isOnline,
              onlineSet.contains(micDesc.hostId) else {
            return false
        }
        let micState = state.micStates[activeMicId]
        let micMuted = micState?.muted ?? false
        let micVol = micState?.volume ?? AudioMixerStateReducer.micDefaultVolume
        guard !micMuted && micVol > 0 else { return false }

        let anyOnlineHostReceivesMic = onlineSet.contains { hostId in
            AudioMixerStateReducer.resolveMicReceiveEnabled(
                micReceivers: state.micReceivers,
                hostId: hostId
            )
        }
        guard anyOnlineHostReceivesMic else { return false }

        return catalog.contains { desc in
            guard !desc.isInput,
                  desc.isOnline,
                  !desc.isSuspendedByDisconnect,
                  !desc.isPersonalHeadphoneOutput,
                  !degradedOutputGlobalIds.contains(desc.globalId),
                  onlineSet.contains(desc.hostId) else {
                return false
            }
            return AudioMixerStateReducer.isOutputLive(
                state: state,
                outputGlobalId: desc.globalId,
                onlineHostIds: onlineSet
            )
        }
    }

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

    /// 区分「全局拓扑是否需要 AEC」与「本机管线是否真的要跑本地 AEC3」：
    /// 仅当全局需要 AEC 且活跃麦克风归属本机在线时返回 `true`；当活跃麦在远端主机（如 Windows）时返回 `false`，
    /// 避免纯本机播放被误踢出 `DirectHardwareBypass`。
    public static func shouldEngageLocalAec3(
        globalShouldActivateAec3: Bool,
        isLocalActiveMic: Bool
    ) -> Bool {
        globalShouldActivateAec3 && isLocalActiveMic
    }

    public static func shouldEngageLocalAec3<S: Sequence>(
        state: DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: S,
        localHostId: String,
        autoSpeakerAecEnabled: Bool,
        degradedOutputGlobalIds: Set<String> = []
    ) -> Bool where S.Element == String {
        guard let activeMicId = state.activeMicGlobalId, !activeMicId.isEmpty else { return false }
        let isLocalActiveMic = catalog.contains {
            $0.globalId == activeMicId && $0.isInput && $0.hostId == localHostId && $0.isOnline
        }
        guard isLocalActiveMic else { return false }
        return shouldActivateAec3(
            state: state,
            catalog: catalog,
            onlineHostIds: onlineHostIds,
            autoSpeakerAecEnabled: autoSpeakerAecEnabled,
            degradedOutputGlobalIds: degradedOutputGlobalIds
        )
    }
}

// MARK: - 0x45 Remote System Audio Subscription Policy (Cross-Platform Symmetric)

public enum AudioStreamSubscriptionPolicy {
    /// 0x45 `wantSystemAudio` 远端系统音频订阅纯策略判定（与 Windows `StateReducer::ShouldSubscribeRemoteSystemAudio` 严格对称）：
    /// - 对端音源静音或音量为 0 时恒返回 `false`；
    /// - 本机存在健康活跃输出路由对端时必须返回 `true`；
    /// - 仅为了 AEC3 远端参考订阅对端系统音频时，必须同时满足：
    ///   `aecEnabled && captureLocalMic && anyPeerWantsMic && anyActiveRemoteLoudspeakerRoutesPeer`；
    ///   严禁空载（无跨机输出路由且对端未订阅本机麦）时仅因本机装有虚拟麦就发 `wantSys=1` 把对端拖出 `DirectHardwareBypass`。
    public static func shouldSubscribeRemoteSystemAudio(
        peerSourceUnmuted: Bool,
        anyActiveLocalOutputRoutesPeer: Bool,
        aecEnabled: Bool,
        captureLocalMic: Bool,
        anyPeerWantsMic: Bool,
        anyActiveRemoteLoudspeakerRoutesPeer: Bool
    ) -> Bool {
        guard peerSourceUnmuted else { return false }
        if anyActiveLocalOutputRoutesPeer { return true }
        return aecEnabled
            && captureLocalMic
            && anyPeerWantsMic
            && anyActiveRemoteLoudspeakerRoutesPeer
    }

    /// 基于完整混音状态与端点目录的 `wantSystemAudio` 订阅判定（供 `AudioMixerCoordinator` 与单测共用）。
    public static func shouldSubscribeRemoteSystemAudio<S: Sequence>(
        state: DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: S,
        localHostId: String,
        peerHostId: String?,
        anyPeerWantsMic: Bool,
        localHasVirtualMicSink: Bool,
        autoSpeakerAecEnabled: Bool,
        degradedOutputGlobalIds: Set<String> = []
    ) -> Bool where S.Element == String {
        guard let peerHostId, !peerHostId.isEmpty, !localHostId.isEmpty else { return false }
        let onlineSet = Set(onlineHostIds)
        guard onlineSet.contains(peerHostId) else { return false }

        let peerHostState = state.hostSources[peerHostId]
        let peerSourceUnmuted = !(peerHostState?.muted ?? false) && ((peerHostState?.volume ?? 100) > 0)
        guard peerSourceUnmuted else { return false }

        var anyActiveLocalOutputRoutesPeer = false
        var anyActiveRemoteLoudspeakerRoutesPeer = false
        for desc in catalog {
            guard !desc.isInput,
                  desc.isOnline,
                  !desc.isSuspendedByDisconnect,
                  onlineSet.contains(desc.hostId),
                  !degradedOutputGlobalIds.contains(desc.globalId) else {
                continue
            }
            guard let outState = state.outputDevices[desc.globalId],
                  !outState.muted,
                  outState.volume > 0 else {
                continue
            }
            let routed = AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                state: state,
                outputGlobalId: desc.globalId,
                onlineHostIds: onlineSet
            )
            guard routed.contains(peerHostId) else { continue }
            if desc.hostId == localHostId {
                anyActiveLocalOutputRoutesPeer = true
            } else if desc.isLoudspeakerOutput {
                anyActiveRemoteLoudspeakerRoutesPeer = true
            }
        }

        var activeMicOnLocal = false
        var activeMicMuted = false
        if let activeMicId = state.activeMicGlobalId, !activeMicId.isEmpty {
            activeMicOnLocal = catalog.contains {
                $0.isInput && $0.globalId == activeMicId && $0.hostId == localHostId && $0.isOnline
            }
            if let micState = state.micStates[activeMicId] {
                activeMicMuted = micState.muted || micState.volume <= 0
            }
        }
        let localReceivesMic = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: state.micReceivers,
            hostId: localHostId
        )
        let captureLocalMic = activeMicOnLocal
            && !activeMicMuted
            && (anyPeerWantsMic || (localReceivesMic && localHasVirtualMicSink))
        let aecEnabled = AudioAecDecision.shouldActivateAec3(
            state: state,
            catalog: catalog,
            onlineHostIds: onlineSet,
            autoSpeakerAecEnabled: autoSpeakerAecEnabled,
            degradedOutputGlobalIds: degradedOutputGlobalIds
        )

        return shouldSubscribeRemoteSystemAudio(
            peerSourceUnmuted: peerSourceUnmuted,
            anyActiveLocalOutputRoutesPeer: anyActiveLocalOutputRoutesPeer,
            aecEnabled: aecEnabled,
            captureLocalMic: captureLocalMic,
            anyPeerWantsMic: anyPeerWantsMic,
            anyActiveRemoteLoudspeakerRoutesPeer: anyActiveRemoteLoudspeakerRoutesPeer
        )
    }
}

// MARK: - ProcessTap Native Direct Output Suppression Policy

public enum AudioProcessTapPolicy {
    /// 决定 `CoreAudioProcessTapCapture` 是否应开启 `.mutedWhenTapped` 阻断 Mac 本机默认输出直出：
    /// - 当本机默认输出正由健康本地 AUHAL sink 接管渲染（防双重回放）、
    ///   或 `needSilenceSuppressionTap == true`（存在瞬态降级输出或不支持硬件静音的未激活默认输出）、
    ///   或 macOS 默认输出未路由本机音频（`!defaultOutputRoutesLocalHost`）时返回 `true`，
    ///   直接在 HAL tap 层干净静默原生直出（避免短暂漏音、也不给菜单栏扬声器图标打静音斜杠）；
    /// - 当默认输出路由了本机音频且不由健康本地 AUHAL sink 接管、且 `!needSilenceSuppressionTap` 时返回 `false`，
    ///   避免仅因远端订阅开启 `processTap` 时无条件静音 Mac 本机声音。
    public static func shouldSuppressNativeDirectOutput(
        defaultOutputIsHealthyActiveLocalSink: Bool,
        needSilenceSuppressionTap: Bool,
        defaultOutputRoutesLocalHost: Bool = true
    ) -> Bool {
        defaultOutputIsHealthyActiveLocalSink || needSilenceSuppressionTap || !defaultOutputRoutesLocalHost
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
        hasTransientDegradedOutputs: Bool = false,
        localHostId: String? = nil,
        defaultOutputEffectiveRoutedHosts: [String]? = nil,
        shouldActivateAec3: Bool = false,
        defaultOutputGainMode: OutputGainControlMode? = nil,
        defaultOutputVolume: Int = 100,
        isCalibrating: Bool = false
    ) -> Bool {
        guard !isCalibrating else {
            return false
        }
        guard !shouldActivateAec3 else {
            return false
        }
        guard !hasIncomingRemoteStreams && !hasRemoteSubscribersToLocalSystemAudio else {
            return false
        }
        if activeLocalOutputGlobalIds.isEmpty {
            if hasTransientDegradedOutputs || (!localHostSourceMuted && !defaultOutputSupportsHardwareMute) {
                return false
            }
            return true
        }
        if defaultOutputGainMode == .pureSoftwareDigital && defaultOutputVolume < 100 {
            return false
        }
        guard !localHostSourceMuted && localHostSourceVolume == 100 else {
            return false
        }
        guard activeLocalOutputGlobalIds.count == 1,
              activeLocalOutputGlobalIds[0] == systemDefaultOutputGlobalId else {
            return false
        }
        if let defaultRouted = defaultOutputEffectiveRoutedHosts,
           let localId = localHostId {
            return defaultRouted == [localId]
        }
        return true
    }
}

// MARK: - Per-Source SyncGroup Evaluation Policy

public struct AudioSyncGroupEvaluation: Equatable, Sendable {
    public let maxOutputsPerSource: UInt32
    public let hasRemoteInSyncGroup: Bool
    public let maxRemoteBudgetUs: UInt32

    public init(
        maxOutputsPerSource: UInt32,
        hasRemoteInSyncGroup: Bool,
        maxRemoteBudgetUs: UInt32
    ) {
        self.maxOutputsPerSource = maxOutputsPerSource
        self.hasRemoteInSyncGroup = hasRemoteInSyncGroup
        self.maxRemoteBudgetUs = maxRemoteBudgetUs
    }
}

public enum AudioSyncGroupPolicy {
    public static let wiredRemoteBudgetUs: UInt32 = 55_000
    public static let wifiRemoteBudgetUs: UInt32 = 75_000
    public static let wiredRemoteOverheadUs: UInt32 = 35_000
    public static let wifiRemoteOverheadUs: UInt32 = 50_000
    public static let maxSyncGroupDelayUs: UInt32 = 350_000
    public static let hwLatencyQuantizeStepUs: UInt32 = 5_000

    /// 将原始硬件输出延迟向上量化至 5ms 步进并 clamp 至 `maxSyncGroupDelayUs`（350ms），避免 0x45 控制面抖动。
    public static func quantizeHwLatencyUs(_ rawUs: UInt32) -> UInt32 {
        guard rawUs > 0 else { return 0 }
        let step = UInt64(hwLatencyQuantizeStepUs)
        let rounded = ((UInt64(rawUs) + step - 1) / step) * step
        return UInt32(min(UInt64(maxSyncGroupDelayUs), rounded))
    }

    /// 按单音源主机 `S_m` 独立计算其有效路由目标数 `|G(S_m)|`，避免将无关主机的独立本地输出混算误触发 SyncGroup；
    /// 并将对端上报的最大活跃硬件输出延迟纳入 `maxRemoteBudgetUs` 动态预算（clamp 350ms）。
    public static func evaluate(
        state: DistributedAudioMixerState,
        activeOutputs: [AudioEndpointDescriptor],
        onlineHostIds: Set<String>,
        localHostId: String,
        hasRemoteSubscription: Bool,
        isWifi: Bool,
        peerMaxActiveHwLatencyUs: UInt32 = 0
    ) -> AudioSyncGroupEvaluation {
        var maxOutputsPerSource: UInt32 = 0
        var hasRemoteInAnyMultiOutputSource = false

        for sourceHostId in onlineHostIds {
            let srcState = state.hostSources[sourceHostId]
            let srcLive = !(srcState?.muted ?? false) && (srcState?.volume ?? 100) > 0
            guard srcLive else { continue }

            var targetCount: UInt32 = 0
            var crossesHost = false
            for out in activeOutputs {
                let routed = AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                    state: state,
                    outputGlobalId: out.globalId,
                    onlineHostIds: onlineHostIds
                )
                guard routed.contains(sourceHostId) else { continue }
                targetCount &+= 1
                if out.hostId != sourceHostId {
                    crossesHost = true
                }
            }
            if sourceHostId == localHostId,
               hasRemoteSubscription,
               !crossesHost {
                targetCount &+= 1
                crossesHost = true
            }
            if targetCount > maxOutputsPerSource {
                maxOutputsPerSource = targetCount
            }
            if crossesHost && targetCount >= 2 {
                hasRemoteInAnyMultiOutputSource = true
            }
        }

        let needsRemoteBudget = (maxOutputsPerSource >= 2) && hasRemoteInAnyMultiOutputSource
        let remoteBudgetUs: UInt32
        if needsRemoteBudget {
            let base: UInt64 = UInt64(isWifi ? wifiRemoteBudgetUs : wiredRemoteBudgetUs)
            let overhead: UInt64 = UInt64(isWifi ? wifiRemoteOverheadUs : wiredRemoteOverheadUs)
            let dynamic: UInt64 = peerMaxActiveHwLatencyUs > 0
                ? (UInt64(peerMaxActiveHwLatencyUs) + overhead)
                : base
            remoteBudgetUs = UInt32(min(UInt64(maxSyncGroupDelayUs), max(base, dynamic)))
        } else {
            remoteBudgetUs = 0
        }
        return AudioSyncGroupEvaluation(
            maxOutputsPerSource: maxOutputsPerSource,
            hasRemoteInSyncGroup: needsRemoteBudget,
            maxRemoteBudgetUs: remoteBudgetUs
        )
    }
}

// MARK: - Bluetooth Transient Hardware Mute Debounce Policy

public enum BluetoothHardwareMuteDebouncePolicy {
    public static let debounceDelayMs: Int = 100

    public enum Decision: Equatable, Sendable {
        case ignoreNoChange
        case applyImmediately(cancelPendingDebounce: Bool)
        case debounceBluetoothTransientMute(delayMs: Int)
    }

    /// 评估外部硬件音量/静音上报的去重与蓝牙活跃播放瞬态静音防抖策略：
    /// - 与当前已落盘状态完全一致时静默去重（不触发管线重建与 0x43 广播）；
    /// - 蓝牙耳机活跃播放期间突发 `muted=true && volume>0`（此前非静音）时延后 100ms 复核 HAL 真值，防止 A2DP/AVRCP 瞬态静音毛刺自锁；
    /// - 其余情形（解静音、音量为 0、音量调节、非蓝牙设备或非活跃播放）立即落盘并取消在途防抖。
    public static func evaluate(
        existingVolume: Int?,
        existingMuted: Bool?,
        observedVolume: Int,
        observedMuted: Bool,
        isBluetooth: Bool,
        isActivelyPlaying: Bool
    ) -> Decision {
        let clampedObserved = max(0, min(100, observedVolume))
        if existingVolume == clampedObserved && existingMuted == observedMuted {
            return .ignoreNoChange
        }
        if observedMuted && clampedObserved > 0 && isBluetooth && isActivelyPlaying && (existingMuted == false) {
            return .debounceBluetoothTransientMute(delayMs: debounceDelayMs)
        }
        return .applyImmediately(cancelPendingDebounce: true)
    }
}

// MARK: - Duplicate External Display Audio Name Disambiguation (Monochrome, Zero Emoji)

public enum DisplayAudioOrientation: String, Equatable, Sendable {
    case landscape = "横屏"
    case portrait = "竖屏"
}

public struct DisplayAudioDisambiguationMeta: Equatable, Sendable {
    public let interfaceLabel: String?
    public let orientation: DisplayAudioOrientation?

    public init(interfaceLabel: String? = nil, orientation: DisplayAudioOrientation? = nil) {
        self.interfaceLabel = interfaceLabel
        self.orientation = orientation
    }
}

/// 当本机存在多个相同 `displayName` 的外接显示器音频输出时，按接口类型（`DP` / `HDMI` / `USB-C`）与屏幕方向（`竖屏` / `横屏`）
/// 生成简洁单色区分后缀；若接口与方向仍无法唯一区分，则按 `platformUid` 稳定顺序附加 `#1` / `#2`。
/// 严格遵循 DESIGN.md 规范，严禁任何 Emoji。
public func disambiguateDuplicateDisplayAudioNames(
    _ outputs: [AudioEndpointDescriptor],
    metadataByGlobalId: [String: DisplayAudioDisambiguationMeta]
) -> [AudioEndpointDescriptor] {
    var displayIndicesByName: [String: [Int]] = [:]
    for (idx, desc) in outputs.enumerated() where !desc.isInput && desc.kind == .displaySpeaker {
        let baseName = desc.displayName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !baseName.isEmpty else { continue }
        displayIndicesByName[baseName, default: []].append(idx)
    }

    var result = outputs
    for (baseName, indices) in displayIndicesByName where indices.count >= 2 {
        let metas: [(idx: Int, iface: String, orient: String)] = indices.map { idx in
            let gid = outputs[idx].globalId
            let m = metadataByGlobalId[gid]
            let iface = (m?.interfaceLabel ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            let orient = m?.orientation?.rawValue ?? ""
            return (idx: idx, iface: iface, orient: orient)
        }

        let distinctIfaces = Set(metas.map(\.iface).filter { !$0.isEmpty })
        let distinctOrients = Set(metas.map(\.orient).filter { !$0.isEmpty })
        let includeIface = !distinctIfaces.isEmpty
            && (distinctIfaces.count > 1 || distinctOrients.count <= 1)
        let includeOrient = !distinctOrients.isEmpty && distinctOrients.count > 1

        var baseTagByIndex: [Int: String] = [:]
        var indicesByTag: [String: [Int]] = [:]
        for item in metas {
            var parts: [String] = []
            if includeIface && !item.iface.isEmpty {
                parts.append(item.iface)
            }
            if includeOrient && !item.orient.isEmpty {
                parts.append(item.orient)
            }
            let tag = parts.joined(separator: " ")
            baseTagByIndex[item.idx] = tag
            indicesByTag[tag, default: []].append(item.idx)
        }

        for (tag, collidingIndices) in indicesByTag {
            if collidingIndices.count == 1, let onlyIdx = collidingIndices.first {
                let d = result[onlyIdx]
                let newName = tag.isEmpty ? baseName : "\(baseName) (\(tag))"
                result[onlyIdx] = AudioEndpointDescriptor(
                    globalId: d.globalId,
                    hostId: d.hostId,
                    hostShortName: d.hostShortName,
                    platformUid: d.platformUid,
                    displayName: newName,
                    isInput: d.isInput,
                    kind: d.kind,
                    gainMode: d.gainMode,
                    linkedDisplayKey: d.linkedDisplayKey,
                    physicalDisplayKey: d.physicalDisplayKey,
                    isOnline: d.isOnline,
                    isSuspendedByDisconnect: d.isSuspendedByDisconnect
                )
            } else {
                let ordered = collidingIndices.sorted { a, b in
                    if outputs[a].platformUid != outputs[b].platformUid {
                        return outputs[a].platformUid < outputs[b].platformUid
                    }
                    return outputs[a].globalId < outputs[b].globalId
                }
                for (seqIdx, targetIdx) in ordered.enumerated() {
                    let d = result[targetIdx]
                    let ordinal = "#\(seqIdx + 1)"
                    let newName = tag.isEmpty ? "\(baseName) \(ordinal)" : "\(baseName) (\(tag) \(ordinal))"
                    result[targetIdx] = AudioEndpointDescriptor(
                        globalId: d.globalId,
                        hostId: d.hostId,
                        hostShortName: d.hostShortName,
                        platformUid: d.platformUid,
                        displayName: newName,
                        isInput: d.isInput,
                        kind: d.kind,
                        gainMode: d.gainMode,
                        linkedDisplayKey: d.linkedDisplayKey,
                        physicalDisplayKey: d.physicalDisplayKey,
                        isOnline: d.isOnline,
                        isSuspendedByDisconnect: d.isSuspendedByDisconnect
                    )
                }
            }
        }
    }

    return result
}

// MARK: - 0x42 State Sync Lamport Sequence Helper (XPLAT-P0-1)

extension AudioMixerStateSyncPacket {
    /// 返回 `0x42 AudioMixerStateSync` 中全部实体版本戳的最大 `lamportSeq`（含 `outputRouteStamps`），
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
        for stamp in outputRouteStamps.values where stamp.lamportSeq > maxSeq {
            maxSeq = stamp.lamportSeq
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

// MARK: - Circular Rotary Knob Polar Math (Zero UI Dependency)

public enum AudioRotaryKnobMath {
    public static let sweepDegrees: Double = 280.0
    public static let minCenterRadiusPt: Double = 8.0

    public static func polarAngleDegrees(x: Double, y: Double, centerX: Double, centerY: Double) -> Double {
        atan2(y - centerY, x - centerX) * 180.0 / .pi
    }

    public static func unwrapAngleDeltaDegrees(from prevDeg: Double, to curDeg: Double) -> Double {
        var delta = curDeg - prevDeg
        guard delta.isFinite else { return 0.0 }
        while delta > 180.0 { delta -= 360.0 }
        while delta <= -180.0 { delta += 360.0 }
        return delta
    }

    public static func applyAngularDelta(currentExactVolume: Double, deltaDegrees: Double) -> Double {
        min(100.0, max(0.0, currentExactVolume + deltaDegrees / (sweepDegrees / 100.0)))
    }
}

// MARK: - Collapsed Master Volume Summary & Proportional Linkage (Cross-Platform Symmetric)

public enum AudioCollapsedMasterVolumeMath {
    public struct MasterVolumeSummary: Equatable, Sendable {
        public let volume: Int
        public let muted: Bool
        public let activeOutputCount: Int
        public let hasActiveOutputs: Bool

        public init(volume: Int, muted: Bool, activeOutputCount: Int, hasActiveOutputs: Bool) {
            self.volume = volume
            self.muted = muted
            self.activeOutputCount = activeOutputCount
            self.hasActiveOutputs = hasActiveOutputs
        }
    }

    public struct MasterOutputCandidate: Equatable, Sendable {
        public let globalId: String
        public let displayName: String
        public let volume: Int
        public let muted: Bool
        public let isOnline: Bool
        public let isSuspendedByDisconnect: Bool
        public let hasEffectiveRoutes: Bool
        public let isFocused: Bool
        public let isDefaultSystemOutput: Bool
        public let isLocal: Bool

        public init(
            globalId: String,
            displayName: String,
            volume: Int,
            muted: Bool,
            isOnline: Bool,
            isSuspendedByDisconnect: Bool = false,
            hasEffectiveRoutes: Bool,
            isFocused: Bool = false,
            isDefaultSystemOutput: Bool = false,
            isLocal: Bool = false
        ) {
            self.globalId = globalId
            self.displayName = displayName
            self.volume = volume
            self.muted = muted
            self.isOnline = isOnline
            self.isSuspendedByDisconnect = isSuspendedByDisconnect
            self.hasEffectiveRoutes = hasEffectiveRoutes
            self.isFocused = isFocused
            self.isDefaultSystemOutput = isDefaultSystemOutput
            self.isLocal = isLocal
        }
    }

    public struct MasterTargetSummary: Equatable, Sendable {
        public let title: String
        public let volume: Int
        public let muted: Bool
        public let targetIds: [String]
        public let hasActiveOutputs: Bool

        public init(
            title: String,
            volume: Int,
            muted: Bool,
            targetIds: [String],
            hasActiveOutputs: Bool
        ) {
            self.title = title
            self.volume = volume
            self.muted = muted
            self.targetIds = targetIds
            self.hasActiveOutputs = hasActiveOutputs
        }
    }

    public static func summarizeTarget(outputs: [MasterOutputCandidate]) -> MasterTargetSummary {
        let validOnline = outputs.filter { $0.isOnline && !$0.isSuspendedByDisconnect }
        let routedAll = validOnline.filter(\.hasEffectiveRoutes)
        let routedLive = routedAll.filter { !$0.muted }

        if !routedLive.isEmpty {
            let title = routedLive.count == 1 ? routedLive[0].displayName : "\(routedLive.count) 台输出联动"
            let sum = routedLive.reduce(0.0) { $0 + Double(clampVolume($1.volume)) }
            let avg = Int((sum / Double(routedLive.count)).rounded())
            return MasterTargetSummary(
                title: title,
                volume: avg,
                muted: false,
                targetIds: routedLive.map(\.globalId),
                hasActiveOutputs: true
            )
        }

        if !routedAll.isEmpty {
            let title = routedAll.count == 1 ? routedAll[0].displayName : "\(routedAll.count) 台输出联动"
            let sum = routedAll.reduce(0.0) { $0 + Double(clampVolume($1.volume)) }
            let avg = Int((sum / Double(routedAll.count)).rounded())
            return MasterTargetSummary(
                title: title,
                volume: avg,
                muted: true,
                targetIds: routedAll.map(\.globalId),
                hasActiveOutputs: true
            )
        }

        let fallback = validOnline.first(where: \.isFocused)
            ?? validOnline.first(where: \.isDefaultSystemOutput)
            ?? validOnline.first(where: \.isLocal)
            ?? validOnline.first
        if let fallback {
            return MasterTargetSummary(
                title: fallback.displayName,
                volume: clampVolume(fallback.volume),
                muted: fallback.muted,
                targetIds: [fallback.globalId],
                hasActiveOutputs: false
            )
        }

        return MasterTargetSummary(
            title: "音频输出",
            volume: 0,
            muted: true,
            targetIds: [],
            hasActiveOutputs: false
        )
    }

    public static func summarize(
        routedOnlineOutputs: [(volume: Int, muted: Bool)],
        fallbackOutput: (volume: Int, muted: Bool)?
    ) -> MasterVolumeSummary {
        if !routedOnlineOutputs.isEmpty {
            let unmuted = routedOnlineOutputs.filter { !$0.muted }
            if !unmuted.isEmpty {
                let sum = unmuted.reduce(0.0) { $0 + Double(clampVolume($1.volume)) }
                let avg = Int((sum / Double(unmuted.count)).rounded())
                return MasterVolumeSummary(
                    volume: avg,
                    muted: false,
                    activeOutputCount: routedOnlineOutputs.count,
                    hasActiveOutputs: true
                )
            }
            let sum = routedOnlineOutputs.reduce(0.0) { $0 + Double(clampVolume($1.volume)) }
            let avg = Int((sum / Double(routedOnlineOutputs.count)).rounded())
            return MasterVolumeSummary(
                volume: avg,
                muted: true,
                activeOutputCount: routedOnlineOutputs.count,
                hasActiveOutputs: true
            )
        }

        if let fallbackOutput {
            return MasterVolumeSummary(
                volume: clampVolume(fallbackOutput.volume),
                muted: fallbackOutput.muted,
                activeOutputCount: 0,
                hasActiveOutputs: false
            )
        }

        return MasterVolumeSummary(
            volume: 0,
            muted: true,
            activeOutputCount: 0,
            hasActiveOutputs: false
        )
    }

    public static func proportionalTargets(
        startVolumes: [String: Int],
        targetAverage: Int
    ) -> [String: Int] {
        guard !startVolumes.isEmpty else { return [:] }
        let clampedTarget = clampVolume(targetAverage)
        if startVolumes.count == 1, let onlyKey = startVolumes.keys.first {
            return [onlyKey: clampedTarget]
        }

        let clampedStarts = startVolumes.mapValues(clampVolume)
        let startAvg = clampedStarts.values.reduce(0.0) { $0 + Double($1) } / Double(clampedStarts.count)
        let delta = Double(clampedTarget) - startAvg

        var result: [String: Int] = [:]
        result.reserveCapacity(clampedStarts.count)
        for (id, startVol) in clampedStarts {
            result[id] = clampVolume(Int((Double(startVol) + delta).rounded()))
        }
        return result
    }

    private static func clampVolume(_ value: Int) -> Int {
        max(0, min(100, value))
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

/// 纯策略状态机：跨设备音频 `0x40 AudioSessionHello` 1-RTT 防丢失与防循环回握判定。
public enum AudioSessionHandshakePolicy {
    public static let selfHealCooldownSeconds: TimeInterval = 3.0

    /// 收到对端 `0x40 AudioSessionHello` 时，判定是否应回发一次本端 `0x40`（携带本端既有密钥、`requestReply = nil`）。
    ///
    /// 1-RTT 无死循环收敛证明：
    /// - 仅当对端会话指纹（`sessionKey` / `udpMediaPort` / `hostShortId`）相对本地已登记状态首次出现或发生变更，
    ///   或对端显式携带 `requestReply == true` 时返回 `true`；
    /// - 回发报文始终复用本端既有密钥且 `requestReply = nil`，对端收到后对比指纹无变化即刻终止。
    public static func shouldReplyToHello(
        previousKey: Data?,
        previousUdpPort: UInt16?,
        previousShortId: UInt32?,
        incomingKey: Data,
        incomingUdpPort: UInt16,
        incomingShortId: UInt32,
        incomingRequestReply: Bool?
    ) -> Bool {
        if incomingRequestReply == true {
            return true
        }
        guard let previousKey, let previousUdpPort, let previousShortId else {
            return true
        }
        return previousKey != incomingKey
            || previousUdpPort != incomingUdpPort
            || previousShortId != incomingShortId
    }

    /// 缺失对端音频会话时的运行期自愈限频门控（默认 3 秒冷却）。
    public static func shouldSendSelfHealHello(
        nowUptime: TimeInterval,
        lastAttemptUptime: TimeInterval,
        cooldownSeconds: TimeInterval = selfHealCooldownSeconds
    ) -> Bool {
        if lastAttemptUptime <= 0 {
            return true
        }
        return (nowUptime - lastAttemptUptime) >= cooldownSeconds
    }

    /// 判定对端系统音频发送是否允许开启（防止本机支持 MDA2 且尚未完成 `0x40` 握手前收到 `0x45` 时提前发未加密/MDA1 触发对端 `authDrop`）。
    public static func shouldAllowSystemAudioTx(
        localSupportsMda2: Bool,
        hasReceivedPeerHello: Bool,
        peerSupportsMda2: Bool,
        hasActiveSecureMedia: Bool
    ) -> Bool {
        guard localSupportsMda2 else {
            return true
        }
        guard hasReceivedPeerHello else {
            return false
        }
        if peerSupportsMda2 {
            return hasActiveSecureMedia
        }
        return true
    }

    /// 判定是否允许对指定订阅端回退发送旧版 MDA1 系统音频包（仅当本机不支持 MDA2，或已收到对端 `0x40` 且确认对端不支持 MDA2 时允许）。
    public static func shouldAllowLegacyMda1SystemAudioFallback(
        localSupportsMda2: Bool,
        hasReceivedPeerHello: Bool,
        peerSupportsMda2: Bool
    ) -> Bool {
        guard localSupportsMda2 else {
            return true
        }
        return hasReceivedPeerHello && !peerSupportsMda2
    }
}

// MARK: - Physical Topology Audio Normalization & Single-Writer Route Transfer (Pure Core)

struct ResolvedAudioEndpointTopologyMatch: Equatable, Sendable {
    let monitor: ResolvedPhysicalMonitor
    let port: ResolvedPhysicalPort?
    let isActivePort: Bool
}

public struct PendingMonitorAudioTransfer: Equatable, Sendable {
    public let targetEndpointKey: String
    public let routedHostIds: Set<String>
    public let wasFocused: Bool
    public let expiresAt: Date

    public init(
        targetEndpointKey: String,
        routedHostIds: Set<String>,
        wasFocused: Bool,
        expiresAt: Date
    ) {
        self.targetEndpointKey = targetEndpointKey
        self.routedHostIds = routedHostIds
        self.wasFocused = wasFocused
        self.expiresAt = expiresAt
    }

    public func isExpired(at now: Date) -> Bool {
        now > expiresAt
    }
}

public struct TopologyAudioOutputDeactivation: Equatable, Sendable {
    public let outputGlobalId: String
    public let endpointKey: String
    public let savedRoutedHostIds: [String]
    public let wasFocused: Bool

    public init(
        outputGlobalId: String,
        endpointKey: String,
        savedRoutedHostIds: [String],
        wasFocused: Bool
    ) {
        self.outputGlobalId = outputGlobalId
        self.endpointKey = endpointKey
        self.savedRoutedHostIds = savedRoutedHostIds
        self.wasFocused = wasFocused
    }
}

public struct TopologyAudioImmediateTransfer: Equatable, Sendable {
    public let outputGlobalId: String
    public let targetEndpointKey: String
    public let routedHostIds: [String]
    public let wasFocused: Bool

    public init(
        outputGlobalId: String,
        targetEndpointKey: String,
        routedHostIds: [String],
        wasFocused: Bool
    ) {
        self.outputGlobalId = outputGlobalId
        self.targetEndpointKey = targetEndpointKey
        self.routedHostIds = routedHostIds
        self.wasFocused = wasFocused
    }
}

public struct TopologyAudioTransitionPlan: Equatable, Sendable {
    public let localDeactivations: [TopologyAudioOutputDeactivation]
    public let immediateTransfers: [TopologyAudioImmediateTransfer]
    public let queuedPendingTransfers: [PendingMonitorAudioTransfer]

    public init(
        localDeactivations: [TopologyAudioOutputDeactivation] = [],
        immediateTransfers: [TopologyAudioImmediateTransfer] = [],
        queuedPendingTransfers: [PendingMonitorAudioTransfer] = []
    ) {
        self.localDeactivations = localDeactivations
        self.immediateTransfers = immediateTransfers
        self.queuedPendingTransfers = queuedPendingTransfers
    }
}

enum PhysicalTopologyAudioResolver {
    static func canonicalEndpointKey(_ rawEndpointKey: String) -> String {
        guard let parsed = PhysicalTopologyConfig.parseEndpointKey(rawEndpointKey) else {
            return rawEndpointKey.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        }
        return canonicalEndpointKey(hostId: parsed.hostId, displayKey: parsed.displayKey)
    }

    static func canonicalEndpointKey(hostId: String, displayKey: String) -> String {
        let h = hostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let d = displayKey.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return "\(h)|\(d)"
    }

    static func endpointKey(for descriptor: AudioEndpointDescriptor) -> String? {
        guard !descriptor.isInput,
              descriptor.kind == .displaySpeaker,
              let key = descriptor.physicalDisplayKey?.trimmingCharacters(in: .whitespacesAndNewlines),
              !key.isEmpty else {
            return nil
        }
        return PhysicalTopologyConfig.endpointKey(hostId: descriptor.hostId, displayKey: key)
    }

    /// 构建 `canonical("<hostId>|<displayKey>") -> ResolvedAudioEndpointTopologyMatch` 映射表。
    static func onlineDisplaySpeakerCanonicalEndpoints(
        from descriptors: [AudioEndpointDescriptor]
    ) -> Set<String> {
        var set = Set<String>()
        for desc in descriptors where !desc.isInput && desc.isOnline && desc.kind == .displaySpeaker {
            if let epKey = endpointKey(for: desc) {
                set.insert(canonicalEndpointKey(epKey))
            }
        }
        return set
    }

    /// 当合并屏处于 `needsActiveChoice == true`（双端同时在线尚未显式择主）时，
    /// 按与 Windows `AudioMixerProtocol.h` 完全一致的确定性规则选出唯一胜出活跃端口：
    /// `inCatalog` 优先 → `confirmed` 优先 → `host` 升序 (`0 < 1`) → `endpointKey` 字典序升序。
    static func deterministicActivePortForNeedsChoice(
        monitor: ResolvedPhysicalMonitor,
        onlineCatalogCanonicalEndpoints: Set<String> = []
    ) -> (port: ResolvedPhysicalPort, canonicalEndpointKey: String)? {
        var best: ResolvedPhysicalPort? = nil
        var bestInCatalog = false

        for port in monitor.ports {
            guard port.host >= 0, let epKey = port.endpointKey, !epKey.isEmpty else { continue }
            let canon = canonicalEndpointKey(epKey)
            let inCat = onlineCatalogCanonicalEndpoints.contains(canon)
            guard let currentBest = best, let currentBestEp = currentBest.endpointKey else {
                best = port
                bestInCatalog = inCat
                continue
            }
            if inCat != bestInCatalog {
                if inCat {
                    best = port
                    bestInCatalog = true
                }
                continue
            }
            if port.confirmed != currentBest.confirmed {
                if port.confirmed {
                    best = port
                    bestInCatalog = inCat
                }
                continue
            }
            if port.host != currentBest.host {
                if port.host < currentBest.host {
                    best = port
                    bestInCatalog = inCat
                }
                continue
            }
            if PhysicalTopologyConfig.asciiLessThan(epKey, currentBestEp) {
                best = port
                bestInCatalog = inCat
            }
        }

        guard let winner = best, let winnerEp = winner.endpointKey else { return nil }
        return (winner, canonicalEndpointKey(winnerEp))
    }

    static func buildIndex(
        resolved: ResolvedPhysicalTopology,
        onlineCatalogCanonicalEndpoints: Set<String> = []
    ) -> [String: ResolvedAudioEndpointTopologyMatch] {
        var index: [String: ResolvedAudioEndpointTopologyMatch] = [:]

        for monitor in resolved.monitors {
            if monitor.merged {
                let anyExplicitActivePort = monitor.ports.contains(where: \.active)
                let deterministicWinnerCanon: String? = (!anyExplicitActivePort && monitor.needsActiveChoice)
                    ? deterministicActivePortForNeedsChoice(
                        monitor: monitor,
                        onlineCatalogCanonicalEndpoints: onlineCatalogCanonicalEndpoints
                    )?.canonicalEndpointKey
                    : nil
                for port in monitor.ports {
                    guard let epKey = port.endpointKey, !epKey.isEmpty else { continue }
                    let canon = canonicalEndpointKey(epKey)
                    let isActive: Bool
                    if anyExplicitActivePort {
                        isActive = port.active
                    } else if monitor.needsActiveChoice {
                        isActive = (deterministicWinnerCanon != nil && canon == deterministicWinnerCanon)
                    } else {
                        isActive = false
                    }
                    if let existing = index[canon] {
                        if isActive && !existing.isActivePort {
                            index[canon] = ResolvedAudioEndpointTopologyMatch(
                                monitor: monitor,
                                port: port,
                                isActivePort: true
                            )
                        }
                    } else {
                        index[canon] = ResolvedAudioEndpointTopologyMatch(
                            monitor: monitor,
                            port: port,
                            isActivePort: isActive
                        )
                    }
                }
                for epKey in monitor.endpointKeys {
                    let canon = canonicalEndpointKey(epKey)
                    if index[canon] == nil {
                        index[canon] = ResolvedAudioEndpointTopologyMatch(
                            monitor: monitor,
                            port: nil,
                            isActivePort: false
                        )
                    }
                }
            } else {
                // Standalone: off == true -> inactive; otherwise active.
                let isActive = !monitor.off
                for port in monitor.ports {
                    guard let epKey = port.endpointKey, !epKey.isEmpty else { continue }
                    let canon = canonicalEndpointKey(epKey)
                    index[canon] = ResolvedAudioEndpointTopologyMatch(
                        monitor: monitor,
                        port: port,
                        isActivePort: isActive
                    )
                }
                for epKey in monitor.endpointKeys {
                    let canon = canonicalEndpointKey(epKey)
                    if index[canon] == nil {
                        index[canon] = ResolvedAudioEndpointTopologyMatch(
                            monitor: monitor,
                            port: nil,
                            isActivePort: isActive
                        )
                    }
                }
            }
        }
        return index
    }

    static func match(
        for descriptor: AudioEndpointDescriptor,
        in index: [String: ResolvedAudioEndpointTopologyMatch]
    ) -> ResolvedAudioEndpointTopologyMatch? {
        guard let rawKey = endpointKey(for: descriptor) else { return nil }
        return index[canonicalEndpointKey(rawKey)]
    }

    static func match(
        for descriptor: AudioEndpointDescriptor,
        in resolved: ResolvedPhysicalTopology?,
        onlineCatalogCanonicalEndpoints: Set<String> = []
    ) -> ResolvedAudioEndpointTopologyMatch? {
        guard let resolved else { return nil }
        return match(
            for: descriptor,
            in: buildIndex(resolved: resolved, onlineCatalogCanonicalEndpoints: onlineCatalogCanonicalEndpoints)
        )
    }

    /// 判定音频输出端点在当前物理拓扑下是否处于非活跃态（应从展示与路由中隐藏/排除）。
    /// 未匹配到物理拓扑的端点（耳机、内置扬声器、旧端无 `physicalDisplayKey`）一律返回 `false`。
    static func isEndpointInactive(
        _ descriptor: AudioEndpointDescriptor,
        in resolved: ResolvedPhysicalTopology?,
        onlineCatalogCanonicalEndpoints: Set<String> = []
    ) -> Bool {
        guard let resolved else { return false }
        return isEndpointInactive(
            descriptor,
            in: buildIndex(resolved: resolved, onlineCatalogCanonicalEndpoints: onlineCatalogCanonicalEndpoints)
        )
    }

    static func isEndpointInactive(
        _ descriptor: AudioEndpointDescriptor,
        in index: [String: ResolvedAudioEndpointTopologyMatch]
    ) -> Bool {
        guard let matched = match(for: descriptor, in: index) else { return false }
        return !matched.isActivePort
    }

    /// 共享物理显示器功放保护铁律：
    /// 当目标端点归属已合并的共享物理显示器且当前为非活跃端口时，绝对禁止对其调用 BLE/ADB 或 DDC 硬件静音，
    /// 防止把正在使用该显示器扬声器的另一台电脑误静音。
    static func shouldSkipHardwareMute(
        for descriptor: AudioEndpointDescriptor,
        resolvedTopology: ResolvedPhysicalTopology?,
        onlineCatalogCanonicalEndpoints: Set<String> = []
    ) -> Bool {
        guard let matched = match(
            for: descriptor,
            in: resolvedTopology,
            onlineCatalogCanonicalEndpoints: onlineCatalogCanonicalEndpoints
        ) else {
            return false
        }
        return matched.monitor.merged && !matched.isActivePort
    }

    /// 按当前物理拓扑过滤非活跃显示器扬声器并投影统一物理显示器名称 `M.name`。
    /// 仅当存在两台**不同活跃**物理显示器拥有相同 `M.name` 时，追加简短接口/序号后缀区分（无 Emoji）。
    static func resolveOutputs(
        _ descriptors: [AudioEndpointDescriptor],
        topology: ResolvedPhysicalTopology?,
        localHostId: String
    ) -> [AudioEndpointDescriptor] {
        _ = localHostId
        let onlineEps = onlineDisplaySpeakerCanonicalEndpoints(from: descriptors)
        let index = topology.map {
            buildIndex(resolved: $0, onlineCatalogCanonicalEndpoints: onlineEps)
        } ?? [:]

        struct CandidateEntry {
            let descriptor: AudioEndpointDescriptor
            let match: ResolvedAudioEndpointTopologyMatch?
            let baseName: String
        }

        var visible: [CandidateEntry] = []
        visible.reserveCapacity(descriptors.count)

        for desc in descriptors where !desc.isInput {
            if let matched = match(for: desc, in: index) {
                guard matched.isActivePort else { continue }
                let monitorName = matched.monitor.name.trimmingCharacters(in: .whitespacesAndNewlines)
                let baseName = monitorName.isEmpty ? desc.displayName : monitorName
                visible.append(CandidateEntry(descriptor: desc, match: matched, baseName: baseName))
            } else {
                visible.append(CandidateEntry(descriptor: desc, match: nil, baseName: desc.displayName))
            }
        }

        // Group matched active display speakers by projected baseName to detect collisions across DISTINCT monitors.
        var monitorKeysByBaseName: [String: Set<String>] = [:]
        var visibleIndicesByBaseName: [String: [Int]] = [:]
        for (idx, entry) in visible.enumerated() {
            guard let matched = entry.match else { continue }
            monitorKeysByBaseName[entry.baseName, default: []].insert(matched.monitor.stableKey)
            visibleIndicesByBaseName[entry.baseName, default: []].append(idx)
        }

        var projectedNames = visible.map(\.baseName)
        for (baseName, distinctMonitorKeys) in monitorKeysByBaseName where distinctMonitorKeys.count >= 2 {
            guard let collidingIndices = visibleIndicesByBaseName[baseName] else { continue }
            var indicesByPortLabel: [String: [Int]] = [:]
            for idx in collidingIndices {
                let label = visible[idx].match?.port?.label.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                indicesByPortLabel[label, default: []].append(idx)
            }
            for (portLabel, groupIndices) in indicesByPortLabel {
                if groupIndices.count == 1, let onlyIdx = groupIndices.first, !portLabel.isEmpty {
                    projectedNames[onlyIdx] = "\(baseName) (\(portLabel))"
                } else {
                    let ordered = groupIndices.sorted { a, b in
                        let keyA = visible[a].match?.monitor.stableKey ?? visible[a].descriptor.globalId
                        let keyB = visible[b].match?.monitor.stableKey ?? visible[b].descriptor.globalId
                        if keyA != keyB {
                            return PhysicalTopologyConfig.asciiLessThan(keyA, keyB)
                        }
                        return PhysicalTopologyConfig.asciiLessThan(
                            visible[a].descriptor.globalId,
                            visible[b].descriptor.globalId
                        )
                    }
                    for (seq, idx) in ordered.enumerated() {
                        let ordinal = "#\(seq + 1)"
                        projectedNames[idx] = portLabel.isEmpty
                            ? "\(baseName) \(ordinal)"
                            : "\(baseName) (\(portLabel) \(ordinal))"
                    }
                }
            }
        }

        return zip(visible, projectedNames).map { entry, resolvedName in
            let d = entry.descriptor
            guard resolvedName != d.displayName else { return d }
            return AudioEndpointDescriptor(
                globalId: d.globalId,
                hostId: d.hostId,
                hostShortName: d.hostShortName,
                platformUid: d.platformUid,
                displayName: resolvedName,
                isInput: d.isInput,
                kind: d.kind,
                gainMode: d.gainMode,
                linkedDisplayKey: d.linkedDisplayKey,
                physicalDisplayKey: d.physicalDisplayKey,
                isOnline: d.isOnline,
                isSuspendedByDisconnect: d.isSuspendedByDisconnect
            )
        }
    }
}

/// 物理显示器切源时的音频去活与 10 秒热插拔路由承接单写者状态机（Pure Core，100% 可单测）。
struct PhysicalTopologyAudioTransferTracker: Equatable, Sendable {
    static let defaultHotplugWindowSeconds: TimeInterval = 10.0

    private(set) var previousActiveEndpointByMonitorKey: [String: String] = [:]
    private(set) var previousActiveEndpointKeys: Set<String> = []
    private(set) var pendingTransfersByCanonicalEndpointKey: [String: PendingMonitorAudioTransfer] = [:]

    mutating func reset() {
        previousActiveEndpointByMonitorKey.removeAll()
        previousActiveEndpointKeys.removeAll()
        pendingTransfersByCanonicalEndpointKey.removeAll()
    }

    mutating func pruneExpired(now: Date) {
        pendingTransfersByCanonicalEndpointKey = pendingTransfersByCanonicalEndpointKey.filter {
            !$0.value.isExpired(at: now)
        }
    }

    /// 评估一次物理拓扑快照更新，严格遵循单写者原则：
    /// - 仅旧主机对转为 `inactive` 的本机 `.displaySpeaker` 生成去活指令（清空路由，不静音共享功放）；
    /// - 仅新 `activePortId` 归属主机捕获旧端点路由并登记 10s 待转窗口（若新端点已在线则立即消费）。
    mutating func reconcile(
        resolved: ResolvedPhysicalTopology,
        catalog: [AudioEndpointDescriptor],
        localHostId: String,
        effectiveRoutedHosts: (String) -> [String],
        focusedOutputId: String,
        now: Date = Date(),
        hotplugWindowSeconds: TimeInterval = PhysicalTopologyAudioTransferTracker.defaultHotplugWindowSeconds
    ) -> TopologyAudioTransitionPlan {
        pruneExpired(now: now)

        let onlineEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(from: catalog)
        let index = PhysicalTopologyAudioResolver.buildIndex(
            resolved: resolved,
            onlineCatalogCanonicalEndpoints: onlineEps
        )
        var deactivations: [TopologyAudioOutputDeactivation] = []
        var immediateTransfers: [TopologyAudioImmediateTransfer] = []
        var newlyQueued: [PendingMonitorAudioTransfer] = []

        // 1. Old host auto-deactivation: any local displaySpeaker that is now inactive with non-empty routes.
        for desc in catalog where !desc.isInput && desc.kind == .displaySpeaker && desc.hostId == localHostId {
            guard let epKey = PhysicalTopologyAudioResolver.endpointKey(for: desc) else { continue }
            guard PhysicalTopologyAudioResolver.isEndpointInactive(desc, in: index) else { continue }
            let savedRoutes = AudioMixerStateReducer.normalizeRoutedHostIds(effectiveRoutedHosts(desc.globalId))
            guard !savedRoutes.isEmpty else { continue }
            deactivations.append(TopologyAudioOutputDeactivation(
                outputGlobalId: desc.globalId,
                endpointKey: epKey,
                savedRoutedHostIds: savedRoutes,
                wasFocused: (focusedOutputId == desc.globalId)
            ))
        }

        // 2. Active-port transition detection for merged (and standalone) monitors.
        var nextActiveByMonitorKey: [String: String] = [:]
        var nextActiveEndpointKeys = Set<String>()

        for monitor in resolved.monitors {
            let currentActiveEp: String?
            if monitor.merged {
                if let explicit = monitor.ports.first(where: { $0.active && !($0.endpointKey ?? "").isEmpty })?.endpointKey {
                    currentActiveEp = explicit
                } else if monitor.needsActiveChoice {
                    currentActiveEp = PhysicalTopologyAudioResolver.deterministicActivePortForNeedsChoice(
                        monitor: monitor,
                        onlineCatalogCanonicalEndpoints: onlineEps
                    )?.port.endpointKey
                } else {
                    currentActiveEp = nil
                }
            } else {
                currentActiveEp = monitor.off
                    ? nil
                    : (monitor.ports.first(where: { !($0.endpointKey ?? "").isEmpty })?.endpointKey ?? monitor.endpointKeys.first)
            }

            guard let targetEp = currentActiveEp, !targetEp.isEmpty else { continue }
            let targetCanon = PhysicalTopologyAudioResolver.canonicalEndpointKey(targetEp)
            nextActiveByMonitorKey[monitor.stableKey] = targetCanon
            nextActiveEndpointKeys.insert(targetCanon)

            // Resolve previous active endpoint for this monitor (handles hard:... -> grp:... key materialization).
            let prevCanon: String? = {
                if let direct = previousActiveEndpointByMonitorKey[monitor.stableKey] {
                    return direct
                }
                // Only infer prior endpoint across key materialization when target itself was NOT already active.
                guard !previousActiveEndpointKeys.contains(targetCanon) else { return nil }
                for ep in monitor.endpointKeys {
                    let c = PhysicalTopologyAudioResolver.canonicalEndpointKey(ep)
                    if c != targetCanon && previousActiveEndpointKeys.contains(c) {
                        return c
                    }
                }
                return nil
            }()

            if let prevCanon, prevCanon != targetCanon,
               !previousActiveEndpointKeys.contains(targetCanon),
               let parsedTarget = PhysicalTopologyConfig.parseEndpointKey(targetEp),
               parsedTarget.hostId == localHostId {
                // Single-writer rule: ONLY the host owning the new activePortId captures & schedules transfer.
                let oldOutput = catalog.first { desc in
                    guard let epKey = PhysicalTopologyAudioResolver.endpointKey(for: desc) else { return false }
                    return PhysicalTopologyAudioResolver.canonicalEndpointKey(epKey) == prevCanon
                }
                let savedRoutes = oldOutput.map { Set(effectiveRoutedHosts($0.globalId)) } ?? []
                let wasFocused = oldOutput.map { $0.globalId == focusedOutputId } ?? false
                let transfer = PendingMonitorAudioTransfer(
                    targetEndpointKey: targetEp,
                    routedHostIds: savedRoutes,
                    wasFocused: wasFocused,
                    expiresAt: now.addingTimeInterval(max(0.1, hotplugWindowSeconds))
                )
                pendingTransfersByCanonicalEndpointKey[targetCanon] = transfer
                newlyQueued.append(transfer)
            }
        }

        // 3. Immediately consume any pending transfer whose target local output is already online in catalog.
        let pendingSnapshot = pendingTransfersByCanonicalEndpointKey
        for (canonKey, transfer) in pendingSnapshot {
            if transfer.isExpired(at: now) {
                pendingTransfersByCanonicalEndpointKey.removeValue(forKey: canonKey)
                continue
            }
            if let outB = catalog.first(where: { desc in
                guard !desc.isInput,
                      desc.kind == .displaySpeaker,
                      desc.hostId == localHostId,
                      desc.isOnline,
                      let epKey = PhysicalTopologyAudioResolver.endpointKey(for: desc) else {
                    return false
                }
                return PhysicalTopologyAudioResolver.canonicalEndpointKey(epKey) == canonKey
            }) {
                pendingTransfersByCanonicalEndpointKey.removeValue(forKey: canonKey)
                immediateTransfers.append(TopologyAudioImmediateTransfer(
                    outputGlobalId: outB.globalId,
                    targetEndpointKey: transfer.targetEndpointKey,
                    routedHostIds: AudioMixerStateReducer.normalizeRoutedHostIds(Array(transfer.routedHostIds)),
                    wasFocused: transfer.wasFocused
                ))
            }
        }

        // Remove newlyQueued entries that were already consumed immediately.
        let consumedCanons = Set(immediateTransfers.map {
            PhysicalTopologyAudioResolver.canonicalEndpointKey($0.targetEndpointKey)
        })
        let remainingQueued = newlyQueued.filter {
            !consumedCanons.contains(PhysicalTopologyAudioResolver.canonicalEndpointKey($0.targetEndpointKey))
        }

        previousActiveEndpointByMonitorKey = nextActiveByMonitorKey
        previousActiveEndpointKeys = nextActiveEndpointKeys

        return TopologyAudioTransitionPlan(
            localDeactivations: deactivations,
            immediateTransfers: immediateTransfers,
            queuedPendingTransfers: remainingQueued
        )
    }

    /// 供本机热插拔目录刷新调用：若 `descriptor` 命中未过期的待转意图，立即消费并返回（覆盖默认播种）。
    mutating func consumePendingTransfer(
        for descriptor: AudioEndpointDescriptor,
        now: Date = Date()
    ) -> PendingMonitorAudioTransfer? {
        guard descriptor.isOnline,
              let epKey = PhysicalTopologyAudioResolver.endpointKey(for: descriptor) else {
            return nil
        }
        let canon = PhysicalTopologyAudioResolver.canonicalEndpointKey(epKey)
        guard let transfer = pendingTransfersByCanonicalEndpointKey.removeValue(forKey: canon) else {
            return nil
        }
        guard !transfer.isExpired(at: now) else {
            return nil
        }
        return transfer
    }
}

// MARK: - 0x46 Diagnostic Stats Extended with Realtime Mic Level (Backward-Compatible Wire Contract)

/// 向后兼容的 `0x46 AudioDiagnosticStats` 扩展载荷：
/// 在保留原 7 个诊断字段的前提下附加可选 `activeMicLevelPermille: UInt16?`（`0...1000`），
/// 既可由旧版对端按 `AudioDiagnosticStatsPacket` 无损解码，也可解码旧版无该字段的 `0x46` 或对端仅携带电平的轻量帧。
public struct AudioDiagnosticStatsWithMicLevelPacket: Codable, Equatable, Sendable {
    public let hostId: String
    public let jitterMs: Double
    public let packetLossPermille: Int
    public let asrcRatioPpm: Double
    public let ringLevelMs: Double
    public let aecDelayMs: Int
    public let aecErleDb: Double
    public let activeMicLevelPermille: UInt16?

    private enum CodingKeys: String, CodingKey {
        case hostId
        case jitterMs
        case packetLossPermille
        case asrcRatioPpm
        case ringLevelMs
        case aecDelayMs
        case aecErleDb
        case activeMicLevelPermille
    }

    public init(
        hostId: String,
        jitterMs: Double = 0.0,
        packetLossPermille: Int = 0,
        asrcRatioPpm: Double = 0.0,
        ringLevelMs: Double = 0.0,
        aecDelayMs: Int = 0,
        aecErleDb: Double = 0.0,
        activeMicLevelPermille: UInt16? = nil
    ) {
        self.hostId = hostId
        self.jitterMs = jitterMs
        self.packetLossPermille = packetLossPermille
        self.asrcRatioPpm = asrcRatioPpm
        self.ringLevelMs = ringLevelMs
        self.aecDelayMs = aecDelayMs
        self.aecErleDb = aecErleDb
        self.activeMicLevelPermille = activeMicLevelPermille.map { min(1000, $0) }
    }

    public init(
        base: AudioDiagnosticStatsPacket,
        activeMicLevelPermille: UInt16? = nil
    ) {
        self.init(
            hostId: base.hostId,
            jitterMs: base.jitterMs,
            packetLossPermille: base.packetLossPermille,
            asrcRatioPpm: base.asrcRatioPpm,
            ringLevelMs: base.ringLevelMs,
            aecDelayMs: base.aecDelayMs,
            aecErleDb: base.aecErleDb,
            activeMicLevelPermille: activeMicLevelPermille
        )
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.hostId = try c.decodeIfPresent(String.self, forKey: .hostId) ?? ""
        self.jitterMs = try c.decodeIfPresent(Double.self, forKey: .jitterMs) ?? 0.0
        self.packetLossPermille = try c.decodeIfPresent(Int.self, forKey: .packetLossPermille) ?? 0
        self.asrcRatioPpm = try c.decodeIfPresent(Double.self, forKey: .asrcRatioPpm) ?? 0.0
        self.ringLevelMs = try c.decodeIfPresent(Double.self, forKey: .ringLevelMs) ?? 0.0
        self.aecDelayMs = try c.decodeIfPresent(Int.self, forKey: .aecDelayMs) ?? 0
        self.aecErleDb = try c.decodeIfPresent(Double.self, forKey: .aecErleDb) ?? 0.0

        if !c.contains(.activeMicLevelPermille)
            || ((try? c.decodeNil(forKey: .activeMicLevelPermille)) == true) {
            self.activeMicLevelPermille = nil
        } else if let u16 = try? c.decode(UInt16.self, forKey: .activeMicLevelPermille) {
            self.activeMicLevelPermille = min(1000, u16)
        } else if let i64 = try? c.decode(Int64.self, forKey: .activeMicLevelPermille) {
            self.activeMicLevelPermille = UInt16(max(0, min(1000, i64)))
        } else if let dbl = try? c.decode(Double.self, forKey: .activeMicLevelPermille), dbl.isFinite {
            self.activeMicLevelPermille = UInt16(max(0, min(1000, Int(dbl.rounded()))))
        } else {
            self.activeMicLevelPermille = nil
        }
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(hostId, forKey: .hostId)
        try c.encode(jitterMs, forKey: .jitterMs)
        try c.encode(packetLossPermille, forKey: .packetLossPermille)
        try c.encode(asrcRatioPpm, forKey: .asrcRatioPpm)
        try c.encode(ringLevelMs, forKey: .ringLevelMs)
        try c.encode(aecDelayMs, forKey: .aecDelayMs)
        try c.encode(aecErleDb, forKey: .aecErleDb)
        try c.encodeIfPresent(activeMicLevelPermille, forKey: .activeMicLevelPermille)
    }
}

// MARK: - Realtime Microphone Level Envelope, 0x46 Rate-Limited TX Gate & 25Hz UI Throttle

/// 无锁麦克风实时收音电平包络计算器（纯值类型，供 10ms 采集/解码回调与单测共用）：
/// - 每 10ms 单声道帧 RMS `r`：`r < 0.002 => g = 0`，否则 `g = clamp((20*log10(r) + 48.0)/45.0, 0, 1)`；
/// - 上升时间常数 30ms（`alphaAtk = 1 - exp(-10/30) ≈ 0.2835`）；
/// - 回落时间常数 180ms（`alphaRel = 1 - exp(-10/180) ≈ 0.0540`）。
public struct MicLevelEnvelope: Equatable, Sendable {
    public static let noiseGateRms: Float = 0.002
    public static let attackAlpha: Float = Float(1.0 - exp(-10.0 / 30.0))
    public static let releaseAlpha: Float = Float(1.0 - exp(-10.0 / 180.0))

    public private(set) var level: Float

    public var permille: UInt16 {
        UInt16(max(0, min(1000, Int((level * 1000.0).rounded()))))
    }

    public init(initialLevel: Float = 0.0) {
        self.level = max(0.0, min(1.0, initialLevel.isFinite ? initialLevel : 0.0))
    }

    public static func targetGain(fromRms rms: Float) -> Float {
        guard rms.isFinite, rms >= noiseGateRms else { return 0.0 }
        let db = 20.0 * log10(Double(rms))
        let normalized = (db + 48.0) / 45.0
        return Float(max(0.0, min(1.0, normalized)))
    }

    public static func computeRms(monoSamples: UnsafePointer<Float>, frameCount: Int) -> Float {
        guard frameCount > 0 else { return 0.0 }
        var sumSq: Double = 0.0
        for i in 0..<frameCount {
            let s = Double(monoSamples[i])
            sumSq += s * s
        }
        return Float(sqrt(sumSq / Double(frameCount)))
    }

    @discardableResult
    public mutating func update(monoSamples: UnsafePointer<Float>, frameCount: Int) -> Float {
        let rms = Self.computeRms(monoSamples: monoSamples, frameCount: frameCount)
        return update(rms: rms)
    }

    @discardableResult
    public mutating func update(monoSamples: [Float]) -> Float {
        guard !monoSamples.isEmpty else {
            return update(rms: 0.0)
        }
        return monoSamples.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return update(rms: 0.0) }
            return update(monoSamples: base, frameCount: buf.count)
        }
    }

    @discardableResult
    public mutating func update(rms: Float) -> Float {
        let g = Self.targetGain(fromRms: rms)
        let alpha = (g > level) ? Self.attackAlpha : Self.releaseAlpha
        var next = level + alpha * (g - level)
        if g == 0.0 && next < 1e-4 {
            next = 0.0
        }
        level = max(0.0, min(1.0, next))
        return level
    }

    public mutating func reset() {
        level = 0.0
    }
}

/// 跨设备 `0x46` `activeMicLevelPermille` 发送节流门控：
/// - 仅当本机物理麦正在采集、未静音且 `abs(cur - last) >= 15` 时以 `<= 15Hz`（最小间隔 `65ms`）放行；
/// - 静音或停采时补发 1 帧 `0` 后彻底停发（空闲 `0 Hz`）。
public struct AudioMicLevelTxGate: Equatable, Sendable {
    public static let minIntervalSeconds: TimeInterval = 0.065
    public static let minDeltaPermille: Int = 15

    public private(set) var lastSentPermille: UInt16 = 0
    public private(set) var lastSentUptime: TimeInterval = 0.0
    public private(set) var hasSentActiveNonZero: Bool = false

    public init() {}

    public mutating func evaluate(
        isCapturingAndUnmuted: Bool,
        currentPermille: UInt16,
        nowUptime: TimeInterval
    ) -> UInt16? {
        let clamped = min(1000, currentPermille)
        if !isCapturingAndUnmuted {
            guard hasSentActiveNonZero || lastSentPermille != 0 else {
                return nil
            }
            lastSentPermille = 0
            lastSentUptime = nowUptime
            hasSentActiveNonZero = false
            return 0
        }

        let delta = abs(Int(clamped) - Int(lastSentPermille))
        let isZeroEdge = (clamped == 0 && lastSentPermille != 0)
        guard delta >= Self.minDeltaPermille || isZeroEdge else {
            return nil
        }
        if lastSentUptime > 0.0 && (nowUptime - lastSentUptime) < Self.minIntervalSeconds {
            return nil
        }
        lastSentPermille = clamped
        lastSentUptime = nowUptime
        if clamped > 0 {
            hasSentActiveNonZero = true
        }
        return clamped
    }

    public mutating func reset() {
        lastSentPermille = 0
        lastSentUptime = 0.0
        hasSentActiveNonZero = false
    }
}

/// GPUI 25Hz 轻量电平投影节流判定器：
/// 仅当 `abs(curPermille - lastUiPermille) >= 8` 或归零边沿（`curPermille == 0 && lastUiPermille != 0`）时通知 UI 刷新。
public struct AudioMicLevelUiThrottle: Equatable, Sendable {
    public static let minDeltaPermille: Int = 8

    public private(set) var lastUiPermille: UInt16 = 0

    public init() {}

    public mutating func shouldNotify(currentPermille: UInt16) -> Bool {
        let clamped = min(1000, currentPermille)
        if clamped == 0 && lastUiPermille != 0 {
            lastUiPermille = 0
            return true
        }
        if abs(Int(clamped) - Int(lastUiPermille)) >= Self.minDeltaPermille {
            lastUiPermille = clamped
            return true
        }
        return false
    }

    public mutating func shouldNotifyUi(currentPermille: UInt16, isUiVisible: Bool) -> Bool {
        guard isUiVisible else { return false }
        return shouldNotify(currentPermille: currentPermille)
    }

    public mutating func reset() -> Bool {
        guard lastUiPermille != 0 else { return false }
        lastUiPermille = 0
        return true
    }
}

// MARK: - Minimal Cascaded Volume HUD Formatter, Display Gate & 33ms Throttle (Pure Core)

public struct AudioVolumeHudPresentation: Equatable, Sendable {
    public let label: String
    public let value: Int
    public let muted: Bool

    public init(label: String, value: Int, muted: Bool) {
        self.label = label
        self.value = max(0, min(100, value))
        self.muted = muted
    }
}

public enum AudioSliderHudControl: Equatable, Sendable {
    case host(hostId: String)
    case output(outputGlobalId: String)
    case collapsedMaster
}

public enum AudioSliderHudTarget: Equatable, Sendable {
    case routedHost(hostId: String, focusedOutputId: String?)
    case directUnroutedOutput(outputGlobalId: String)
}

public enum AudioVolumeHudFormatter {
    private static func stripEmojiScalars(_ raw: String) -> String {
        let cleanedScalars = raw.unicodeScalars.filter { scalar in
            if scalar.properties.isEmojiPresentation
                || scalar.value == 0xFE0F
                || scalar.value == 0x200D
                || (scalar.value >= 0x1F000 && scalar.value <= 0x1FAFF) {
                return false
            }
            return true
        }
        return String(String.UnicodeScalarView(cleanedScalars))
    }

    private static func sanitizeHudOutputName(_ rawName: String) -> String {
        let cleaned = stripEmojiScalars(rawName).trimmingCharacters(in: .whitespacesAndNewlines)
        return cleaned.isEmpty ? "音频输出" : cleaned
    }

    /// 派生极简电脑短名（零 Emoji）：
    /// - Trim 首尾空白、剥离 Emoji、不区分大小写剥离尾部 `.local` / `.lan`；
    /// - Apple 机型归一化：`macbook` -> `"MacBook"`、`mac studio` / `mac-studio` -> `"Mac Studio"`、`mac mini` / `mac-mini` -> `"Mac mini"`、`imac` -> `"iMac"`、`mac pro` / `mac-pro` -> `"Mac Pro"`；
    /// - 超过 12 个 Unicode scalar 截断至前 12 个并去除末尾空白与连字符；
    /// - 空串兜底 `isMac ? "Mac" : "Windows"`。
    public static func deriveHudHostShortName(rawName: String, isMac: Bool) -> String {
        var name = stripEmojiScalars(rawName)
            .trimmingCharacters(in: .whitespacesAndNewlines)

        while true {
            let lower = name.lowercased()
            if lower.hasSuffix(".local") {
                name = String(name.dropLast(6)).trimmingCharacters(in: .whitespacesAndNewlines)
            } else if lower.hasSuffix(".lan") {
                name = String(name.dropLast(4)).trimmingCharacters(in: .whitespacesAndNewlines)
            } else {
                break
            }
        }

        let lower = name.lowercased()
        if lower.contains("macbook") {
            return "MacBook"
        }
        if lower.contains("mac studio") || lower.contains("mac-studio") {
            return "Mac Studio"
        }
        if lower.contains("mac mini") || lower.contains("mac-mini") {
            return "Mac mini"
        }
        if lower.contains("imac") {
            return "iMac"
        }
        if lower.contains("mac pro") || lower.contains("mac-pro") {
            return "Mac Pro"
        }

        if name.unicodeScalars.count > 12 {
            var truncated = String(String.UnicodeScalarView(name.unicodeScalars.prefix(12)))
            while let last = truncated.unicodeScalars.last,
                  CharacterSet.whitespacesAndNewlines.contains(last)
                    || last == "-"
                    || last == "\u{2013}"
                    || last == "\u{2014}" {
                truncated.unicodeScalars.removeLast()
            }
            name = truncated.trimmingCharacters(in: .whitespacesAndNewlines)
        }

        if name.isEmpty {
            return isMac ? "Mac" : "Windows"
        }
        return name
    }

    public static func isOutputSilent(
        state: DistributedAudioMixerState,
        hostId: String,
        outputGlobalId: String
    ) -> Bool {
        let hostMuted = state.hostSources[hostId]?.muted ?? false
        let outState = state.outputDevices[outputGlobalId]
        let outMuted = outState?.muted ?? false
        let outVol = max(0, min(100, outState?.volume ?? AudioMixerStateReducer.outputDefaultVolume))
        return hostMuted || outMuted || outVol <= 0
    }

    /// 单路级联最终混音百分比（位级整数恒等公式）：
    /// `isSilent ? 0 : (hostVol * outVol + 50) / 100`。
    public static func effectivePercent(
        state: DistributedAudioMixerState,
        hostId: String,
        outputGlobalId: String
    ) -> Int {
        if isOutputSilent(state: state, hostId: hostId, outputGlobalId: outputGlobalId) {
            return 0
        }
        let hostVol = max(1, min(100, state.hostSources[hostId]?.volume ?? 100))
        let outVol = max(0, min(100, state.outputDevices[outputGlobalId]?.volume ?? AudioMixerStateReducer.outputDefaultVolume))
        return (hostVol * outVol + 50) / 100
    }

    /// 格式化目标主机的极简最终混音 HUD（0 路 / 1 路 / N >= 2 路，GPUI `detail` 恒为 `nil`）。
    public static func format(
        targetHostId: String,
        hostShortName: String,
        routedOutputs: [AudioEndpointDescriptor],
        state: DistributedAudioMixerState,
        focusedOutputId: String? = nil
    ) -> AudioVolumeHudPresentation {
        let trimmedHost = hostShortName.trimmingCharacters(in: .whitespacesAndNewlines)
        let displayHost = trimmedHost.isEmpty ? "Mac" : trimmedHost

        guard !routedOutputs.isEmpty else {
            return AudioVolumeHudPresentation(
                label: "\(displayHost) · 未连接输出",
                value: 0,
                muted: true
            )
        }

        if routedOutputs.count == 1 {
            let output = routedOutputs[0]
            let silent = isOutputSilent(state: state, hostId: targetHostId, outputGlobalId: output.globalId)
            let pct = silent ? 0 : effectivePercent(state: state, hostId: targetHostId, outputGlobalId: output.globalId)
            return AudioVolumeHudPresentation(
                label: "\(displayHost) · \(sanitizeHudOutputName(output.displayName))",
                value: pct,
                muted: silent
            )
        }

        let liveOutputs = routedOutputs.filter {
            !isOutputSilent(state: state, hostId: targetHostId, outputGlobalId: $0.globalId)
        }
        let primary: AudioEndpointDescriptor
        if let focused = focusedOutputId,
           !focused.isEmpty,
           let matchedLive = liveOutputs.first(where: { $0.globalId == focused }) {
            primary = matchedLive
        } else if let firstLive = liveOutputs.first {
            primary = firstLive
        } else if let focused = focusedOutputId,
                  !focused.isEmpty,
                  let matchedAny = routedOutputs.first(where: { $0.globalId == focused }) {
            primary = matchedAny
        } else {
            primary = routedOutputs[0]
        }

        let label = "\(displayHost) · \(sanitizeHudOutputName(primary.displayName)) +\(routedOutputs.count - 1)"
        guard !liveOutputs.isEmpty else {
            return AudioVolumeHudPresentation(
                label: label,
                value: 0,
                muted: true
            )
        }

        let sumPct = liveOutputs.reduce(0) { acc, output in
            acc + effectivePercent(state: state, hostId: targetHostId, outputGlobalId: output.globalId)
        }
        let avgPct = (sumPct + liveOutputs.count / 2) / liveOutputs.count
        return AudioVolumeHudPresentation(
            label: label,
            value: max(0, min(100, avgPct)),
            muted: false
        )
    }

    /// 结合完整端点目录与物理拓扑投影的便捷格式化入口。
    static func format<S: Sequence>(
        targetHostId: String,
        hostRawName: String,
        isMac: Bool,
        state: DistributedAudioMixerState,
        catalog: [AudioEndpointDescriptor],
        onlineHostIds: S,
        localHostId: String,
        resolvedTopology: ResolvedPhysicalTopology? = nil,
        focusedOutputId: String? = nil
    ) -> AudioVolumeHudPresentation where S.Element == String {
        let shortHost = deriveHudHostShortName(rawName: hostRawName, isMac: isMac)
        let routed = AudioMixerStateReducer.routedOutputs(
            forTargetHostId: targetHostId,
            state: state,
            catalog: catalog,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId,
            resolvedTopology: resolvedTopology
        )
        return format(
            targetHostId: targetHostId,
            hostShortName: shortHost,
            routedOutputs: routed,
            state: state,
            focusedOutputId: focusedOutputId
        )
    }

    /// 未连线输出设备（`R.isEmpty`）滑块/静音直显：使用设备物理归属主机短名与自身音量/静音态，绝不误显 `"未连接输出"`。
    public static func formatDirectUnroutedOutput(
        output: AudioEndpointDescriptor,
        state: DistributedAudioMixerState,
        hostShortNameOverride: String? = nil
    ) -> AudioVolumeHudPresentation {
        let hostShort: String
        if let override = hostShortNameOverride?.trimmingCharacters(in: .whitespacesAndNewlines),
           !override.isEmpty {
            hostShort = override
        } else {
            let inferredMac = output.hostShortName.lowercased().contains("mac")
            hostShort = deriveHudHostShortName(rawName: output.hostShortName, isMac: inferredMac)
        }
        let outState = state.outputDevices[output.globalId]
        let outMuted = outState?.muted ?? false
        let outVol = max(0, min(100, outState?.volume ?? AudioMixerStateReducer.outputDefaultVolume))
        let isSilent = outMuted || outVol <= 0
        return AudioVolumeHudPresentation(
            label: "\(hostShort) · \(sanitizeHudOutputName(output.displayName))",
            value: isSilent ? 0 : outVol,
            muted: isSilent
        )
    }

    /// 面板滑块/静音按钮触发 HUD 的目标主机选择纯函数。
    public static func resolveSliderHudTarget<S: Sequence>(
        control: AudioSliderHudControl,
        state: DistributedAudioMixerState,
        onlineHostIds: S,
        localHostId: String
    ) -> AudioSliderHudTarget where S.Element == String {
        switch control {
        case .host(let hostId):
            return .routedHost(hostId: hostId, focusedOutputId: nil)
        case .collapsedMaster:
            return .routedHost(hostId: localHostId, focusedOutputId: nil)
        case .output(let outputGlobalId):
            let routedHosts = AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                state: state,
                outputGlobalId: outputGlobalId,
                onlineHostIds: onlineHostIds
            )
            if routedHosts.isEmpty {
                return .directUnroutedOutput(outputGlobalId: outputGlobalId)
            }
            if routedHosts.count == 1 {
                return .routedHost(hostId: routedHosts[0], focusedOutputId: outputGlobalId)
            }
            let chosen = routedHosts.contains(localHostId) ? localHostId : routedHosts[0]
            return .routedHost(hostId: chosen, focusedOutputId: outputGlobalId)
        }
    }
}

public enum AudioVolumeHudDisplayGate {
    /// 依据 Soft KVM 焦点与 Peer 链路状态解析物理音量键的目标主机：
    /// 仅在 `isPooledRemoteFocus && peerConnected` 且 `connectedPeerHostId` 非空时指向对端主机，其余一律安全退化为 `localHostId`。
    public static func resolveVolumeKeyTargetHostId(
        isPooledRemoteFocus: Bool,
        peerConnected: Bool,
        connectedPeerHostId: String?,
        localHostId: String,
        fallbackLocalHostId: String = ""
    ) -> String {
        if isPooledRemoteFocus && peerConnected,
           let peerId = connectedPeerHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
           !peerId.isEmpty {
            return peerId
        }
        let local = localHostId.trimmingCharacters(in: .whitespacesAndNewlines)
        if !local.isEmpty {
            return local
        }
        return fallbackLocalHostId.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// 发起端落屏门控：仅当 `effectiveTargetHostId == localHostId` 时在本机光标所在显示器弹 HUD；
    /// 光标在对端主机时本机绝不弹 HUD。
    public static func shouldPresentHudOnSender(
        targetHostId: String?,
        localHostId: String
    ) -> Bool {
        let local = localHostId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !local.isEmpty else { return false }
        let target = targetHostId?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let effectiveTarget = target.isEmpty ? local : target
        return effectiveTarget == local
    }

    /// 接收端落屏门控：当且仅当 `packetTargetHostId` 非空且等于 `localHostId` 时在本机光标所在显示器弹 HUD；
    /// 收到旧版无 `targetHostId`（`nil`/空串）报文时遵循 Legacy 不弹跨屏 HUD。
    public static func shouldPresentHudOnReceiver(
        packetTargetHostId: String?,
        localHostId: String
    ) -> Bool {
        let local = localHostId.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !local.isEmpty else { return false }
        guard let target = packetTargetHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
              !target.isEmpty else {
            return false
        }
        return target == local
    }
}

public struct AudioHudPresentPayload: Equatable, Sendable {
    public let label: String
    public let value: Int
    public let muted: Bool
    public let targetDisplayId: UInt32?

    public init(
        label: String,
        value: Int,
        muted: Bool,
        targetDisplayId: UInt32? = nil
    ) {
        self.label = label
        self.value = max(0, min(100, value))
        self.muted = muted
        self.targetDisplayId = targetDisplayId
    }
}

/// 33ms 防抖/尾沿补刷与 0.8s 语义去重纯状态器（零 Dispatch/UI 依赖，可独立单测）。
public struct AudioHudPresentThrottle: Equatable, Sendable {
    public static let minIntervalSeconds: TimeInterval = 0.033
    public static let dedupWindowSeconds: TimeInterval = 0.8

    public enum Decision: Equatable, Sendable {
        case presentNow(AudioHudPresentPayload)
        case deferTrailing(afterSeconds: TimeInterval)
        case skip
    }

    public private(set) var lastPresented: AudioHudPresentPayload?
    public private(set) var lastPresentedUptime: TimeInterval = -1.0
    public private(set) var pendingTrailing: AudioHudPresentPayload?

    public init() {}

    public mutating func evaluate(
        _ payload: AudioHudPresentPayload,
        nowUptime: TimeInterval,
        force: Bool = false
    ) -> Decision {
        let hasLast = (lastPresented != nil && lastPresentedUptime >= 0.0)
        let elapsed = hasLast ? (nowUptime - lastPresentedUptime) : TimeInterval.infinity

        if !force,
           let last = lastPresented,
           last == payload,
           elapsed >= 0.0,
           elapsed < Self.dedupWindowSeconds {
            pendingTrailing = nil
            return .skip
        }

        let isEdge: Bool = {
            if force || !hasLast { return true }
            guard let last = lastPresented else { return true }
            if last.muted != payload.muted { return true }
            if payload.value == 0 || payload.value == 100 { return true }
            if last.targetDisplayId != payload.targetDisplayId { return true }
            return false
        }()

        if !isEdge, elapsed >= 0.0, elapsed < Self.minIntervalSeconds {
            pendingTrailing = payload
            let remaining = max(0.001, Self.minIntervalSeconds - elapsed)
            return .deferTrailing(afterSeconds: remaining)
        }

        lastPresented = payload
        lastPresentedUptime = nowUptime
        pendingTrailing = nil
        return .presentNow(payload)
    }

    public mutating func flushTrailing(nowUptime: TimeInterval) -> AudioHudPresentPayload? {
        guard let pending = pendingTrailing else { return nil }
        pendingTrailing = nil
        if let last = lastPresented,
           last == pending,
           lastPresentedUptime >= 0.0,
           (nowUptime - lastPresentedUptime) < Self.dedupWindowSeconds {
            return nil
        }
        lastPresented = pending
        lastPresentedUptime = nowUptime
        return pending
    }

    public mutating func reset() {
        lastPresented = nil
        lastPresentedUptime = -1.0
        pendingTrailing = nil
    }
}
