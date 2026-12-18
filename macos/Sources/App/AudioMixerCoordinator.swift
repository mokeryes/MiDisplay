import AppKit
import CoreAudio
import CoreGraphics
import Foundation
import Security

// MARK: - View-Facing Row Models

struct AudioMixerHostRow: Identifiable, Equatable {
    let hostId: String
    let name: String
    let shortName: String
    let osLabel: String
    let volume: Int
    let muted: Bool
    let receivesActiveMic: Bool
    let hasVirtualMicSink: Bool
    let virtualMicName: String
    let isLocal: Bool
    let isDirectBypass: Bool
    let captureUnavailableHint: String?

    var id: String { hostId }
}

struct AudioMixerOutputRow: Identifiable, Equatable {
    let descriptor: AudioEndpointDescriptor
    let volume: Int
    let muted: Bool
    let isLocal: Bool
    let isDefaultSystemOutput: Bool

    var id: String { descriptor.globalId }
    var globalId: String { descriptor.globalId }
    var displayName: String { descriptor.displayName }
    var hostShortName: String { descriptor.hostShortName }
    var kind: AudioEndpointKind { descriptor.kind }
    var gainMode: OutputGainControlMode { descriptor.gainMode }
    var isOnline: Bool { descriptor.isOnline }
    var isSuspendedByDisconnect: Bool { descriptor.isSuspendedByDisconnect }
}

// MARK: - AudioMixerCoordinator (@MainActor)

/// macOS 跨设备三栏音频混合器总协调器：
/// - 统一调度 Wave 1 领域状态机（Per-Entity LWW / 级联增益拆分 / 防社死 / AEC3 决策 / Bypass 策略）
///   与 Wave 2 底层音频引擎（ProcessTap / AUHAL 定向渲染 / 虚拟麦桥接 / AEC3 / UDP 49530）；
/// - 衔接 `PeerLinkController`（0x40..0x46）、`MonitorController`（Redmi BLE/ADB）与 `ExternalDisplayController`（DDC 0x62/0x8D）；
/// - 提供统一键盘音量键处理、50ms Trailing Coalesce 本地拖动节流与 Liquid Glass HUD 反馈。
@MainActor
final class AudioMixerCoordinator: ObservableObject {

    // MARK: Published UI State

    @Published private(set) var mics: [AudioEndpointDescriptor] = []
    @Published private(set) var activeMicGlobalId: String?
    @Published var micRevealed: Bool = true
    @Published private(set) var micMuted: Bool = false
    @Published private(set) var micVolume: Int = AudioMixerStateReducer.micDefaultVolume

    @Published private(set) var hosts: [AudioMixerHostRow] = []
    @Published private(set) var outputs: [AudioMixerOutputRow] = []

    @Published var autoSpeakerAec: Bool {
        didSet {
            guard autoSpeakerAec != oldValue else { return }
            Config.autoSpeakerAec = autoSpeakerAec
            reconcileAudioPipeline()
        }
    }

    @Published private(set) var aecCurrentlyActive: Bool = false
    @Published private(set) var virtualMicStatus: VirtualMicBridgeStatus = .notInstalled
    @Published private(set) var systemCaptureCapability: SystemCaptureCapability = .unsupportedRequiresMacOS14_2
    @Published private(set) var isDirectHardwareBypass: Bool = true

    // MARK: External Dependencies

    private weak var peerLink: PeerLinkController?
    private let audioOutputMonitor: SystemAudioOutputMonitor
    var smartControllersProvider: () -> [MonitorController] = { [] }
    var externalControllersProvider: () -> [ExternalDisplayController] = { [] }

    // MARK: Underlying Wave 2 Engines

    private let processTapCapture = CoreAudioProcessTapCapture()
    private let micCaptureEngine = CoreAudioMicCaptureEngine()
    private let virtualMicBridge = MacVirtualMicBridge()
    private let aecEngine = AcousticEchoCanceller()
    private let referenceMixer = LoudspeakerReferenceMixer()
    private let udpEngine: AudioUdpMediaEngine

    private final class PumpBox: @unchecked Sendable {
        let stopFlag: UnsafeMutablePointer<Int32>
        let lock = NSLock()
        let processTapCapture: CoreAudioProcessTapCapture
        let udpEngine: AudioUdpMediaEngine
        let virtualMicBridge: MacVirtualMicBridge
        let referenceMixer: LoudspeakerReferenceMixer
        let aecEngine: AcousticEchoCanceller
        var sinks: [CoreAudioDirectedOutputSink] = []
        var localHostFeedRings: [LockFreeAudioRingBuffer] = []
        var aecEnabled: Bool = false
        var remoteAecRefRing: LockFreeAudioRingBuffer?
        var remotePeerAecWeight: Float = 0.0
        var remoteLocalHostAecWeight: Float = 0.0
        var remoteMicRing: LockFreeAudioRingBuffer?
        var localReceivesMic: Bool = true

        init(
            processTapCapture: CoreAudioProcessTapCapture,
            udpEngine: AudioUdpMediaEngine,
            virtualMicBridge: MacVirtualMicBridge,
            referenceMixer: LoudspeakerReferenceMixer,
            aecEngine: AcousticEchoCanceller
        ) {
            self.processTapCapture = processTapCapture
            self.udpEngine = udpEngine
            self.virtualMicBridge = virtualMicBridge
            self.referenceMixer = referenceMixer
            self.aecEngine = aecEngine
            stopFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            stopFlag.initialize(to: 0)
        }

        deinit {
            stopFlag.pointee = 1
            OSMemoryBarrier()
            stopFlag.deinitialize(count: 1)
            stopFlag.deallocate()
        }
    }

    private struct RemoteSinkRingAttachment {
        let peerId: String
        let key: AudioStreamKey
        let ring: LockFreeAudioRingBuffer
    }

    private struct StreamRingAttachment {
        let key: AudioStreamKey
        let ring: LockFreeAudioRingBuffer
    }

    private var localOutputSinks: [String: CoreAudioDirectedOutputSink] = [:] // key: globalId
    private var sinkRemoteAttachments: [String: RemoteSinkRingAttachment] = [:] // key: output globalId
    private var remoteAecRefAttachment: StreamRingAttachment?
    private var remoteMicAttachment: StreamRingAttachment?
    private var pumpThread: Thread?
    private let pumpBox: PumpBox

    // MARK: Distributed State & Metadata

    private var mixerState = DistributedAudioMixerState()
    private var lamportClock: UInt64 = 0
    private var catalogRevision: UInt64 = 0
    private var stateEpoch: UInt64 = 0
    private var volumeEventCounter: UInt64 = 0
    private var seenRemoteVolumeEvents: Set<UInt64> = []

    private var localEndpointsRaw: [LocalAudioEndpointSnapshot] = []
    private var localMics: [AudioEndpointDescriptor] = []
    private var localOutputs: [AudioEndpointDescriptor] = []
    private var remoteCatalogsByHostId: [String: AudioCatalogSyncPacket] = [:]
    private var allEndpointsCatalog: [AudioEndpointDescriptor] = []

    private var lastActiveOutputSet: [String] = []
    private var volumeAccelerator = VolumeStepAccelerator()

    // Drag sort-order lock & 50ms Trailing Coalesce throttling
    private var lockedOutputOrderIds: [String]?
    private var pendingThrottleWorkItems: [String: DispatchWorkItem] = [:]
    private var pendingThrottleMutations: [String: AudioTileMutationPacket] = [:]

    // Peer session state
    private var localSessionKey: Data
    private var peerUdpPortByHostId: [String: UInt16] = [:]
    private var peerShortIdByHostId: [String: UInt32] = [:]
    private var peerSessionKeyByHostId: [String: Data] = [:]
    private var peerSubscriptionByHostId: [String: AudioStreamSubscriptionPacket] = [:]
    private var lastSentSubscriptionToPeer: AudioStreamSubscriptionPacket?
    private var diagTimer: Timer?

    private var localHostId: String {
        peerLink?.localHostId ?? Config.hostId
    }

    private var localHostName: String {
        peerLink?.localHostName ?? (Host.current().localizedName ?? ProcessInfo.processInfo.hostName)
    }

    private var localHostShortName: String {
        Self.deriveShortHostName(from: localHostName, fallback: "MacBook")
    }

    // MARK: Init / Deinit

    init(
        peerLink: PeerLinkController,
        audioOutputMonitor: SystemAudioOutputMonitor
    ) {
        self.peerLink = peerLink
        self.audioOutputMonitor = audioOutputMonitor
        self.autoSpeakerAec = Config.autoSpeakerAec
        self.localSessionKey = Self.generateSessionKey()
        let udp = AudioUdpMediaEngine(localHostId: peerLink.localHostId)
        self.udpEngine = udp
        self.pumpBox = PumpBox(
            processTapCapture: self.processTapCapture,
            udpEngine: udp,
            virtualMicBridge: self.virtualMicBridge,
            referenceMixer: self.referenceMixer,
            aecEngine: self.aecEngine
        )

        self.micCaptureEngine.aec = aecEngine
        let micBridge = self.virtualMicBridge
        self.micCaptureEngine.onProcessedMicFrame = { monoPtr, frameCount in
            _ = micBridge.writeMonoMicFrame(monoPtr, frameCount: frameCount)
            if frameCount == AudioUdpMediaEngine.micAudioFrameSamples {
                let buf = Array(UnsafeBufferPointer(start: monoPtr, count: frameCount))
                _ = udp.sendActiveMicFrame(mono480: buf)
            }
        }

        wireCallbacks()
        refreshLocalCatalogAndState(broadcastToPeer: false)
    }

    deinit {
        pumpBox.stopFlag.pointee = 1
        OSMemoryBarrier()
    }

    // MARK: Lifecycle

    func start() {
        refreshLocalCatalogAndState(broadcastToPeer: false)
        if peerLink?.isConnected == true {
            handlePeerConnected()
        }
    }

    func stop() {
        diagTimer?.invalidate()
        diagTimer = nil

        for item in pendingThrottleWorkItems.values {
            item.cancel()
        }
        pendingThrottleWorkItems.removeAll()
        pendingThrottleMutations.removeAll()

        stopAudioPumpThread()
        detachRemoteAecRefRing()
        detachRemoteMicRing()
        processTapCapture.stop()
        micCaptureEngine.stop()
        virtualMicBridge.stop()
        for (id, sink) in localOutputSinks {
            detachRemoteRing(forOutputGlobalId: id, sink: sink)
            sink.stop()
        }
        localOutputSinks.removeAll()
        sinkRemoteAttachments.removeAll()
        pumpBox.lock.lock()
        pumpBox.sinks = []
        pumpBox.localHostFeedRings = []
        pumpBox.aecEnabled = false
        pumpBox.remoteAecRefRing = nil
        pumpBox.remotePeerAecWeight = 0.0
        pumpBox.remoteLocalHostAecWeight = 0.0
        pumpBox.remoteMicRing = nil
        pumpBox.lock.unlock()
        udpEngine.stop()
        aecEngine.setEngaged(false)
    }

    func rescanVirtualMic() {
        let allRaw = CoreAudioEndpointCatalogReader().readAllEndpoints()
        let status = virtualMicBridge.rescan(endpoints: allRaw)
        virtualMicStatus = status
        refreshLocalCatalogAndState(broadcastToPeer: true)
    }

    func refreshDisplaysBinding() {
        refreshLocalCatalogAndState(broadcastToPeer: true)
    }

    // MARK: Wiring Callbacks

    private func wireCallbacks() {
        audioOutputMonitor.onCatalogChange = { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.refreshLocalCatalogAndState(broadcastToPeer: true)
            }
        }

        audioOutputMonitor.onExternalHardwareVolumeChange = { [weak self] deviceUid, volumePercent, isMuted in
            Task { @MainActor [weak self] in
                self?.handleExternalHardwareVolumeChange(
                    deviceUid: deviceUid,
                    volumePercent: volumePercent,
                    isMuted: isMuted
                )
            }
        }

        audioOutputMonitor.onPersonalHeadphoneDisconnected = { [weak self] snapshot in
            Task { @MainActor [weak self] in
                self?.handleLocalHeadphoneDisconnected(deviceUid: snapshot.deviceUid, displayName: snapshot.name)
            }
        }

        peerLink?.onIncomingAudioControlMessage = { [weak self] msgType, payload in
            self?.handleIncomingAudioControlMessage(type: msgType, payload: payload)
        }

        peerLink?.onAudioPeerLinkStateChanged = { [weak self] connected in
            if connected {
                self?.handlePeerConnected()
            } else {
                self?.handlePeerDisconnected()
            }
        }
    }

    // MARK: Column 1 Actions (Microphone)

    func selectActiveMic(globalId: String) {
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.selectActiveMic(
            state: &mixerState,
            globalId: globalId,
            nowStamp: stamp
        )
        micRevealed = result.micRevealed
        publishViewState()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    func toggleActiveMicMute() {
        guard let micId = mixerState.activeMicGlobalId else { return }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.toggleMute(
            state: &mixerState,
            category: .mic,
            entityId: micId,
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        sendTileMutationImmediately(
            entityKind: "mic",
            entityId: micId,
            state: updated
        )
    }

    func previewActiveMicVolume(_ volume: Int) {
        guard let micId = mixerState.activeMicGlobalId else { return }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .mic,
            entityId: micId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        micCaptureEngine.setSoftwareGain(volumePercent: updated.volume, globalMuted: updated.muted)
        scheduleThrottledMutation(entityKind: "mic", entityId: micId, state: updated)
    }

    func commitActiveMicVolume(_ volume: Int) {
        guard let micId = mixerState.activeMicGlobalId else { return }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .mic,
            entityId: micId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        flushThrottledMutation(entityKind: "mic", entityId: micId, state: updated)
    }

    func toggleMicReceiver(hostId: String) {
        let current = mixerState.micReceivers[hostId] ?? false
        let next = !current
        let stamp = nextStamp()
        _ = AudioMixerStateReducer.setMicReceiver(
            state: &mixerState,
            hostId: hostId,
            enabled: next,
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    // MARK: Column 2 Actions (Host Audio Sources)

    func toggleHostMute(hostId: String) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.toggleMute(
            state: &mixerState,
            category: .host,
            entityId: hostId,
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        sendTileMutationImmediately(entityKind: "host", entityId: hostId, state: updated)
    }

    func previewHostVolume(hostId: String, volume: Int) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .host,
            entityId: hostId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        applyDigitalGainsToLocalSinks()
        scheduleThrottledMutation(entityKind: "host", entityId: hostId, state: updated)
    }

    func commitHostVolume(hostId: String, volume: Int) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .host,
            entityId: hostId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        flushThrottledMutation(entityKind: "host", entityId: hostId, state: updated)
    }

    func toggleAllHostSources() {
        let allOn = hosts.allSatisfy { !$0.muted }
        let targetMute = allOn
        for host in hosts {
            let stamp = nextStamp()
            let existing = mixerState.hostSources[host.hostId] ?? VolumeMuteState(
                volume: host.volume,
                preMuteVolume: host.volume > 0 ? host.volume : AudioMixerStateReducer.hostDefaultVolume,
                muted: host.muted,
                stamp: .zero
            )
            var next = existing
            if targetMute {
                if next.volume > 0 { next.preMuteVolume = next.volume }
                next.muted = true
            } else {
                if next.volume == 0 {
                    next.volume = next.preMuteVolume > 0 ? next.preMuteVolume : AudioMixerStateReducer.hostDefaultVolume
                }
                next.muted = false
            }
            next.stamp = stamp
            mixerState.hostSources[host.hostId] = next
        }
        publishViewState()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    // MARK: Column 3 Actions (Output Devices)

    func beginOutputDrag() {
        if lockedOutputOrderIds == nil {
            lockedOutputOrderIds = outputs.map(\.globalId)
        }
    }

    func endOutputDrag() {
        lockedOutputOrderIds = nil
        publishViewState()
    }

    func toggleOutputMute(globalId: String) {
        if let idx = allEndpointsCatalog.firstIndex(where: { $0.globalId == globalId }),
           allEndpointsCatalog[idx].isSuspendedByDisconnect && !allEndpointsCatalog[idx].isOnline {
            return
        }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.toggleMute(
            state: &mixerState,
            category: .output,
            entityId: globalId,
            nowStamp: stamp
        )
        applyOutputGainAndMute(globalId: globalId, state: updated)
        publishViewState()
        reconcileAudioPipeline()
        sendTileMutationImmediately(entityKind: "output", entityId: globalId, state: updated)
    }

    func previewOutputVolume(globalId: String, volume: Int) {
        beginOutputDrag()
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .output,
            entityId: globalId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        scheduleThrottledOutputApply(globalId: globalId, state: updated)
    }

    func commitOutputVolume(globalId: String, volume: Int) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .output,
            entityId: globalId,
            volume: volume,
            nowStamp: stamp
        )
        endOutputDrag()
        applyOutputGainAndMute(globalId: globalId, state: updated)
        reconcileAudioPipeline()
        flushThrottledMutation(entityKind: "output", entityId: globalId, state: updated)
    }

    // MARK: Unified Keyboard Volume Keys (§3.3)

    func handleGlobalVolumeKey(
        action: VolumeKeyAction,
        displayId hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let mappedAction: GlobalVolumeAction
        let deltaPct: Int

        switch action {
        case .volumeUp(let isRepeat):
            guard let rawStep = volumeAccelerator.nextStep(direction: 1, isRepeat: isRepeat) else { return }
            mappedAction = .up
            deltaPct = Self.stepToPercentDelta(rawStep)
        case .volumeDown(let isRepeat):
            guard let rawStep = volumeAccelerator.nextStep(direction: -1, isRepeat: isRepeat) else { return }
            mappedAction = .down
            deltaPct = Self.stepToPercentDelta(rawStep)
        case .mute:
            volumeAccelerator.reset()
            mappedAction = .mute
            deltaPct = 0
        case .brightnessUp, .brightnessDown, .brightnessUpReleased, .brightnessDownReleased:
            return
        }

        let activeIds = currentActiveOutputIds()
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &mixerState,
            action: mappedAction,
            deltaPct: deltaPct,
            activeOutputIds: activeIds,
            lastActiveOutputSet: lastActiveOutputSet,
            nowStamp: stamp
        )
        lastActiveOutputSet = result.lastActiveOutputSet

        // Apply to local hardware & digital outputs
        for outId in result.updatedOutputIds {
            if let st = mixerState.outputDevices[outId] {
                applyOutputGainAndMute(globalId: outId, state: st)
            }
        }

        publishViewState()
        reconcileAudioPipeline()

        // Forward 0x44 to connected peer if peer is online
        if peerLink?.isConnected == true {
            volumeEventCounter &+= 1
            let packet = AudioGlobalVolumeStepPacket(
                senderHostId: localHostId,
                action: mappedAction.rawValue,
                deltaPct: deltaPct,
                eventId: volumeEventCounter
            )
            _ = peerLink?.sendAudioControlJSON(type: .audioGlobalVolumeStep, value: packet)
        }

        presentVolumeHud(for: result, targetDisplayId: hudDisplayId)
    }

    func resetVolumeAccelerator() {
        volumeAccelerator.reset()
    }

    private static func stepToPercentDelta(_ rawStep: Int) -> Int {
        switch rawStep {
        case ...1: return 2
        case 2: return 4
        default: return 10
        }
    }

    private func presentVolumeHud(
        for result: GlobalVolumeStepResult,
        targetDisplayId: CGDirectDisplayID?
    ) {
        let ids = result.updatedOutputIds
        let title: String
        let iconName: String

        if ids.count == 1, let onlyId = ids.first,
           let desc = allEndpointsCatalog.first(where: { $0.globalId == onlyId }) {
            title = desc.displayName
            iconName = Self.hudIconName(for: desc.kind)
        } else if ids.count >= 2 {
            title = "混合输出 · \(ids.count) 路"
            iconName = "speaker.wave.2"
        } else {
            title = "无激活发声设备"
            iconName = "speaker.slash"
        }

        VolumeHUDController.shared.showAudioMixer(
            title: title,
            volume: result.averagePercent,
            isMuted: result.allMuted,
            headerIconName: iconName,
            targetDisplayId: targetDisplayId
        )
    }

    private static func hudIconName(for kind: AudioEndpointKind) -> String {
        switch kind {
        case .headphones: return "headphones"
        case .displaySpeaker: return "display"
        case .builtInSpeaker, .externalSpeaker: return "speaker.wave.2"
        case .builtInMic, .headsetMic, .externalMic: return "mic"
        }
    }

    // MARK: Local Catalog Building & Display Speaker Linking

    private func refreshLocalCatalogAndState(broadcastToPeer: Bool) {
        let allRaw = CoreAudioEndpointCatalogReader().readAllEndpoints().filter { !$0.isPrivateAggregate }
        localEndpointsRaw = allRaw
        systemCaptureCapability = CoreAudioProcessTapCapture.detectCapability(endpoints: allRaw)
        virtualMicStatus = virtualMicBridge.rescan(endpoints: allRaw)

        let defaultOutputUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid()
        let hostId = localHostId
        let hostShort = localHostShortName

        let smartControllers = smartControllersProvider()
        let externalControllers = externalControllersProvider()

        var builtMics: [AudioEndpointDescriptor] = []
        var builtOutputs: [AudioEndpointDescriptor] = []

        for ep in allRaw where !ep.isFilteredFromStandardCatalog {
            let (micOpt, outOpt) = ep.toEndpointDescriptors(hostId: hostId, hostShortName: hostShort)
            if let mic = micOpt {
                builtMics.append(mic)
            }
            if let baseOut = outOpt {
                var resolvedGainMode = baseOut.gainMode
                var resolvedLinkedKey = baseOut.linkedDisplayKey
                var resolvedName = baseOut.displayName

                if baseOut.kind == .displaySpeaker {
                    if let smartMatch = matchSmartMonitorController(for: ep.name, controllers: smartControllers) {
                        resolvedGainMode = .smartMonitorBleAdb
                        resolvedLinkedKey = smartMatch.id.uuidString
                        if !smartMatch.profile.displayName.isEmpty {
                            resolvedName = smartMatch.profile.displayName
                        }
                    } else if let extMatch = matchExternalDisplayController(for: ep.name, controllers: externalControllers) {
                        if extMatch.backendKind == .ddc && extMatch.capabilities.supportsVolume {
                            resolvedGainMode = .ddcHardwareVcp62
                            resolvedLinkedKey = extMatch.displayKey
                        } else {
                            resolvedGainMode = .pureSoftwareDigital
                            resolvedLinkedKey = extMatch.displayKey
                        }
                        if !extMatch.displayName.isEmpty {
                            resolvedName = extMatch.displayName
                        }
                    } else if !ep.supportsHardwareVolume {
                        resolvedGainMode = .pureSoftwareDigital
                    }
                }

                let descriptor = AudioEndpointDescriptor(
                    globalId: baseOut.globalId,
                    hostId: hostId,
                    hostShortName: hostShort,
                    platformUid: ep.deviceUid,
                    displayName: resolvedName,
                    isInput: false,
                    kind: baseOut.kind,
                    gainMode: resolvedGainMode,
                    linkedDisplayKey: resolvedLinkedKey,
                    isOnline: true,
                    isSuspendedByDisconnect: false
                )
                builtOutputs.append(descriptor)

                // Seed initial output volume/mute state if unseen
                if mixerState.outputDevices[descriptor.globalId] == nil {
                    let initialVol: Int
                    let initialMuted: Bool
                    switch resolvedGainMode {
                    case .smartMonitorBleAdb:
                        if let smart = smartControllers.first(where: { $0.id.uuidString == resolvedLinkedKey }) {
                            let maxV = max(smart.volumeMax, 1)
                            initialVol = max(0, min(100, Int((smart.volume / maxV * 100.0).rounded())))
                            initialMuted = smart.isMuted || (ep.deviceUid != defaultOutputUid)
                        } else {
                            initialVol = ep.volumePercent
                            initialMuted = (ep.deviceUid != defaultOutputUid)
                        }
                    case .ddcHardwareVcp62:
                        if let ext = externalControllers.first(where: { $0.displayKey == resolvedLinkedKey }) {
                            initialVol = max(0, min(100, Int(ext.volume.rounded())))
                            initialMuted = ext.isMuted || (ep.deviceUid != defaultOutputUid)
                        } else {
                            initialVol = ep.volumePercent
                            initialMuted = (ep.deviceUid != defaultOutputUid)
                        }
                    case .osEndpointHardware:
                        initialVol = ep.volumePercent
                        initialMuted = ep.isMuted || (ep.deviceUid != defaultOutputUid)
                    case .pureSoftwareDigital:
                        initialVol = 70
                        initialMuted = (ep.deviceUid != defaultOutputUid)
                    }

                    mixerState.outputDevices[descriptor.globalId] = VolumeMuteState(
                        volume: initialVol,
                        preMuteVolume: initialVol > 0 ? initialVol : AudioMixerStateReducer.outputDefaultVolume,
                        muted: initialMuted,
                        stamp: .zero
                    )
                }
            }
        }

        // Preserve any disconnected-suspended local headphones in catalog so UI displays "已断连挂起"
        let currentLocalOutIds = Set(builtOutputs.map(\.globalId))
        for prev in localOutputs where prev.isSuspendedByDisconnect && !currentLocalOutIds.contains(prev.globalId) {
            builtOutputs.append(prev)
        }

        localMics = builtMics
        localOutputs = builtOutputs

        // Seed local host source at 100% unmuted (enables DirectHardwareBypass by default)
        if mixerState.hostSources[hostId] == nil {
            mixerState.hostSources[hostId] = VolumeMuteState(
                volume: 100,
                preMuteVolume: 100,
                muted: false,
                stamp: .zero
            )
        }
        if mixerState.micReceivers[hostId] == nil {
            mixerState.micReceivers[hostId] = true
        }

        rebuildMergedCatalog()

        // Ensure an active mic is selected if available
        if mixerState.activeMicGlobalId == nil, let firstMic = mics.first {
            let stamp = nextStamp()
            _ = AudioMixerStateReducer.selectActiveMic(
                state: &mixerState,
                globalId: firstMic.globalId,
                nowStamp: stamp
            )
        }

        publishViewState()
        reconcileAudioPipeline()

        if broadcastToPeer && peerLink?.isConnected == true {
            sendLocalCatalogSync()
        }
    }

    private func rebuildMergedCatalog() {
        var merged: [AudioEndpointDescriptor] = []
        merged.append(contentsOf: localMics)
        merged.append(contentsOf: localOutputs)

        for remote in remoteCatalogsByHostId.values {
            merged.append(contentsOf: remote.mics)
            merged.append(contentsOf: remote.outputs)
        }
        allEndpointsCatalog = merged

        // Seed default states for newly discovered remote hosts/outputs
        for (remoteHostId, _) in remoteCatalogsByHostId {
            if mixerState.hostSources[remoteHostId] == nil {
                mixerState.hostSources[remoteHostId] = VolumeMuteState(
                    volume: 80,
                    preMuteVolume: 80,
                    muted: false,
                    stamp: .zero
                )
            }
            if mixerState.micReceivers[remoteHostId] == nil {
                mixerState.micReceivers[remoteHostId] = false
            }
        }
        for ep in merged where !ep.isInput {
            if mixerState.outputDevices[ep.globalId] == nil {
                mixerState.outputDevices[ep.globalId] = VolumeMuteState(
                    volume: AudioMixerStateReducer.outputDefaultVolume,
                    preMuteVolume: AudioMixerStateReducer.outputDefaultVolume,
                    muted: true,
                    stamp: .zero
                )
            }
        }
    }

    private func matchSmartMonitorController(
        for audioDeviceName: String,
        controllers: [MonitorController]
    ) -> MonitorController? {
        let lower = audioDeviceName.lowercased()
        let redmiKeywords = ["redmi", "g pro", "27u", "xiaomi", "mi monitor", "xmi"]
        if let exact = controllers.first(where: { ctrl in
            let n = ctrl.profile.displayName.lowercased()
            return !n.isEmpty && (lower.contains(n) || n.contains(lower))
        }) {
            return exact
        }
        if redmiKeywords.contains(where: { lower.contains($0) }) {
            return controllers.first(where: \.online) ?? controllers.first
        }
        return nil
    }

    private func matchExternalDisplayController(
        for audioDeviceName: String,
        controllers: [ExternalDisplayController]
    ) -> ExternalDisplayController? {
        let lower = audioDeviceName.lowercased()
        if let exact = controllers.first(where: { ext in
            let n = ext.displayName.lowercased()
            return !n.isEmpty && (lower.contains(n) || n.contains(lower))
        }) {
            return exact
        }
        if controllers.count == 1 {
            return controllers.first
        }
        return nil
    }

    // MARK: Publish View State (Stable Sorting + Drag Lock)

    private func publishViewState() {
        let hostId = localHostId
        let defaultUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid()

        // 1. Mics
        mics = allEndpointsCatalog.filter(\.isInput).sorted { lhs, rhs in
            if lhs.hostId != rhs.hostId {
                if lhs.hostId == hostId { return true }
                if rhs.hostId == hostId { return false }
                return lhs.hostShortName < rhs.hostShortName
            }
            return lhs.displayName.localizedCaseInsensitiveCompare(rhs.displayName) == .orderedAscending
        }

        if let activeId = mixerState.activeMicGlobalId {
            activeMicGlobalId = activeId
            let st = mixerState.micStates[activeId]
            micMuted = st?.muted ?? false
            micVolume = st?.volume ?? AudioMixerStateReducer.micDefaultVolume
        } else {
            activeMicGlobalId = nil
            micMuted = true
            micVolume = 0
        }

        // 2. Hosts (always includes local MacBook + connected peer)
        var hostRows: [AudioMixerHostRow] = []
        let localSourceState = mixerState.hostSources[hostId] ?? VolumeMuteState(volume: 100, muted: false)
        hostRows.append(AudioMixerHostRow(
            hostId: hostId,
            name: localHostName,
            shortName: localHostShortName,
            osLabel: isDirectHardwareBypass ? "本机直出" : "macOS",
            volume: localSourceState.volume,
            muted: localSourceState.muted,
            receivesActiveMic: mixerState.micReceivers[hostId] ?? true,
            hasVirtualMicSink: virtualMicStatus.isAvailable,
            virtualMicName: virtualMicStatus.deviceName,
            isLocal: true,
            isDirectBypass: isDirectHardwareBypass,
            captureUnavailableHint: systemCaptureCapability.isCaptureSupported ? nil : systemCaptureCapability.userHint
        ))

        if let peer = peerLink, peer.isConnected, let remoteHostId = peer.connectedPeerHostId {
            let remoteName = peer.connectedPeerHostName ?? "Windows PC"
            let remoteShort = Self.deriveShortHostName(from: remoteName, fallback: "Windows")
            let remoteOsRaw = (peer.connectedPeerOs ?? "windows").lowercased()
            let remoteOsLabel = remoteOsRaw.contains("mac") ? "macOS" : "Win 11"
            let remoteSource = mixerState.hostSources[remoteHostId] ?? VolumeMuteState(volume: 80, muted: false)
            let remoteCatalog = remoteCatalogsByHostId[remoteHostId]

            hostRows.append(AudioMixerHostRow(
                hostId: remoteHostId,
                name: remoteName,
                shortName: remoteShort,
                osLabel: remoteOsLabel,
                volume: remoteSource.volume,
                muted: remoteSource.muted,
                receivesActiveMic: mixerState.micReceivers[remoteHostId] ?? false,
                hasVirtualMicSink: remoteCatalog?.hasVirtualMicSink ?? false,
                virtualMicName: remoteCatalog?.virtualMicName ?? "",
                isLocal: false,
                isDirectBypass: false,
                captureUnavailableHint: nil
            ))
        }
        hosts = hostRows

        // 3. Outputs (Active first -> Local physical -> Remote; locked during drag)
        let rawOutputRows: [AudioMixerOutputRow] = allEndpointsCatalog
            .filter { !$0.isInput }
            .map { desc in
                let st = mixerState.outputDevices[desc.globalId] ?? VolumeMuteState(
                    volume: AudioMixerStateReducer.outputDefaultVolume,
                    muted: true
                )
                let isLocal = (desc.hostId == hostId)
                return AudioMixerOutputRow(
                    descriptor: desc,
                    volume: st.volume,
                    muted: st.muted,
                    isLocal: isLocal,
                    isDefaultSystemOutput: isLocal && (desc.platformUid == defaultUid)
                )
            }

        if let lockedIds = lockedOutputOrderIds {
            let rank = Dictionary(uniqueKeysWithValues: lockedIds.enumerated().map { ($0.element, $0.offset) })
            outputs = rawOutputRows.sorted { lhs, rhs in
                let rL = rank[lhs.globalId] ?? Int.max
                let rR = rank[rhs.globalId] ?? Int.max
                if rL != rR { return rL < rR }
                return lhs.displayName.localizedCaseInsensitiveCompare(rhs.displayName) == .orderedAscending
            }
        } else {
            outputs = rawOutputRows.sorted { lhs, rhs in
                let lhsActive = !lhs.muted && lhs.isOnline && !lhs.isSuspendedByDisconnect
                let rhsActive = !rhs.muted && rhs.isOnline && !rhs.isSuspendedByDisconnect
                if lhsActive != rhsActive { return lhsActive }
                if lhs.isLocal != rhs.isLocal { return lhs.isLocal }
                return lhs.displayName.localizedCaseInsensitiveCompare(rhs.displayName) == .orderedAscending
            }
        }
    }

    // MARK: Hardware & Digital Gain Application (Anti-Double-Attenuation Invariant)

    private func applyOutputGainAndMute(globalId: String, state: VolumeMuteState) {
        guard let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && !$0.isInput }) else {
            return
        }
        guard desc.hostId == localHostId else {
            return // Remote host applies its own hardware gain
        }

        let localHostState = mixerState.hostSources[localHostId] ?? VolumeMuteState(volume: 100, muted: false)
        let split = AudioCascadeGainCalculator.compute(
            hostVolume: localHostState.volume,
            hostMuted: localHostState.muted,
            outputVolume: state.volume,
            outputMuted: state.muted,
            gainMode: desc.gainMode
        )

        switch desc.gainMode {
        case .osEndpointHardware:
            if let hwTarget = split.hardwareTargetPercent {
                if !state.muted {
                    _ = audioOutputMonitor.setHardwareVolume(deviceUid: desc.platformUid, volumePercent: hwTarget)
                }
                _ = audioOutputMonitor.setHardwareMute(deviceUid: desc.platformUid, muted: state.muted)
            }

        case .smartMonitorBleAdb:
            if let key = desc.linkedDisplayKey,
               let ctrl = smartControllersProvider().first(where: { $0.id.uuidString == key }) {
                if state.muted != ctrl.isMuted {
                    ctrl.toggleMute(showHUD: false)
                }
                if !state.muted, let hwTarget = split.hardwareTargetPercent {
                    let scaled = Int((Double(hwTarget) / 100.0 * max(ctrl.volumeMax, 1)).rounded())
                    ctrl.setVolume(scaled)
                }
            }

        case .ddcHardwareVcp62:
            if let key = desc.linkedDisplayKey,
               let ext = externalControllersProvider().first(where: { $0.displayKey == key }) {
                if state.muted != ext.isMuted {
                    ext.toggleMute()
                }
                if !state.muted, let hwTarget = split.hardwareTargetPercent {
                    ext.setVolume(hwTarget)
                }
            }

        case .pureSoftwareDigital:
            // No hardware volume write; digitalStreamMultiplier carries full product.
            break
        }

        applyDigitalGainsToLocalSinks()
    }

    private func applyDigitalGainsToLocalSinks() {
        for (outGlobalId, sink) in localOutputSinks {
            guard let desc = allEndpointsCatalog.first(where: { $0.globalId == outGlobalId }),
                  let outState = mixerState.outputDevices[outGlobalId] else {
                continue
            }
            for host in hosts {
                let split = AudioCascadeGainCalculator.compute(
                    hostVolume: host.volume,
                    hostMuted: host.muted,
                    outputVolume: outState.volume,
                    outputMuted: outState.muted,
                    gainMode: desc.gainMode
                )
                sink.updateSourceGain(sourceId: host.hostId, targetGain: split.digitalStreamMultiplier)
            }
        }
    }

    // MARK: Bidirectional Hardware Sync (AirPods Stem / System Volume)

    private func handleExternalHardwareVolumeChange(
        deviceUid: String,
        volumePercent: Int,
        isMuted: Bool
    ) {
        let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)
        guard allEndpointsCatalog.contains(where: { $0.globalId == globalId && !$0.isInput }) else {
            return
        }
        let stamp = nextStamp()
        let existing = mixerState.outputDevices[globalId]
        let updated = VolumeMuteState(
            volume: volumePercent,
            preMuteVolume: volumePercent > 0 ? volumePercent : (existing?.preMuteVolume ?? AudioMixerStateReducer.outputDefaultVolume),
            muted: isMuted,
            stamp: stamp
        )
        mixerState.outputDevices[globalId] = updated
        publishViewState()
        sendTileMutationImmediately(entityKind: "output", entityId: globalId, state: updated)
    }

    // MARK: Anti-Embarrassment Headphone Disconnect Hard Guard (§4.4)

    private func handleLocalHeadphoneDisconnected(deviceUid: String, displayName: String) {
        let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)

        // 1. Immediately tear down bound AUHAL sink
        if let sink = localOutputSinks.removeValue(forKey: globalId) {
            detachRemoteRing(forOutputGlobalId: globalId, sink: sink)
            sink.stop()
        }

        // 2. Apply pure reducer disconnect guard (NEVER auto-unmutes builtInSpeaker)
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &mixerState,
            catalog: &allEndpointsCatalog,
            globalId: globalId,
            localHostId: localHostId,
            nowStamp: stamp
        )

        // Reflect suspended flag in localOutputs cache
        if let idx = localOutputs.firstIndex(where: { $0.globalId == globalId }) {
            localOutputs[idx].isOnline = false
            localOutputs[idx].isSuspendedByDisconnect = result.suspendedByDisconnect
        }

        // 3. If no other local outputs are active and OS fell back to an unmuted built-in speaker, mute it immediately!
        if result.shouldEngageLocalMuteGuard {
            if let defaultUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid(),
               let defaultEp = localEndpointsRaw.first(where: { $0.deviceUid == defaultUid && $0.isOutput }),
               defaultEp.outputKind == .builtInSpeaker {
                let builtInGlobalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: defaultUid)
                let builtInActive = mixerState.outputDevices[builtInGlobalId]?.muted == false
                if !builtInActive {
                    _ = audioOutputMonitor.setHardwareMute(deviceUid: defaultUid, muted: true)
                }
            }
        }

        publishViewState()
        reconcileAudioPipeline()
        broadcastFullMixerState()

        if result.wasPersonalHeadphone {
            VolumeHUDController.shared.showAudioMixer(
                title: "耳机已断开 · 已自动静音防外放",
                volume: 0,
                isMuted: true,
                headerIconName: "speaker.slash.fill",
                autoHideDelay: 2.0
            )
            AppLogger.shared.info("防社死保护已触发：耳机「\(displayName)」断连，已挂起并静默默认扬声器", category: .app)
        }
    }

    // MARK: Pipeline Reconciliation (DirectHardwareBypass / ManagedMixerGraph / AEC3 / Subscriptions)

    private func reconcileAudioPipeline() {
        syncUdpSubscribersFromCachedSubscriptions()

        let hostId = localHostId
        let defaultUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid()
        let defaultGlobalId = defaultUid.map { AudioEndpointDescriptor.makeGlobalId(hostId: hostId, platformUid: $0) }
        let peerId = (peerLink?.isConnected == true) ? peerLink?.connectedPeerHostId : nil

        let activeLocalOutputs = allEndpointsCatalog.filter { desc in
            !desc.isInput
                && desc.hostId == hostId
                && desc.isOnline
                && !desc.isSuspendedByDisconnect
                && (mixerState.outputDevices[desc.globalId]?.muted == false)
        }
        let activeAllOutputs = allEndpointsCatalog.filter { desc in
            !desc.isInput
                && desc.isOnline
                && !desc.isSuspendedByDisconnect
                && (mixerState.outputDevices[desc.globalId]?.muted == false)
        }
        let remoteActiveLoudspeakers = activeAllOutputs.filter { desc in
            desc.hostId != hostId && desc.isLoudspeakerOutput
        }

        let isLocalActiveMic: Bool = {
            guard let micId = mixerState.activeMicGlobalId,
                  let micDesc = allEndpointsCatalog.first(where: { $0.globalId == micId && $0.isInput }) else {
                return false
            }
            return micDesc.hostId == hostId
        }()

        let localHostState = mixerState.hostSources[hostId] ?? VolumeMuteState(volume: 100, muted: false)

        // AEC3 zero-config decision (§5.3)
        let shouldAec = AudioAecDecision.shouldActivateAec3(
            activeMicId: mixerState.activeMicGlobalId,
            micMuted: micMuted,
            activeOutputs: activeAllOutputs,
            autoSpeakerAecEnabled: autoSpeakerAec
        )
        aecEngine.setEngaged(shouldAec)
        if aecCurrentlyActive != shouldAec {
            aecCurrentlyActive = shouldAec
        }

        let hasRemoteSubscribersToLocalSystemAudio = peerSubscriptionByHostId.values.contains { $0.wantSystemAudio }
        let hasIncomingRemoteSystemAudio: Bool = {
            guard let peerId else { return false }
            let peerHostOn = mixerState.hostSources[peerId]?.muted == false
            return peerHostOn && (!activeLocalOutputs.isEmpty || (shouldAec && isLocalActiveMic))
        }()

        let bypass = AudioBypassPolicy.shouldUseDirectHardwareBypass(
            hasIncomingRemoteStreams: hasIncomingRemoteSystemAudio,
            hasRemoteSubscribersToLocalSystemAudio: hasRemoteSubscribersToLocalSystemAudio,
            activeLocalOutputGlobalIds: activeLocalOutputs.map(\.globalId),
            systemDefaultOutputGlobalId: defaultGlobalId,
            localHostSourceVolume: localHostState.volume,
            localHostSourceMuted: localHostState.muted
        ) && !shouldAec

        if isDirectHardwareBypass != bypass {
            isDirectHardwareBypass = bypass
            publishViewState()
        }

        if bypass {
            if processTapCapture.isRunning {
                processTapCapture.stop()
            }
            for (id, sink) in localOutputSinks {
                detachRemoteRing(forOutputGlobalId: id, sink: sink)
                sink.stop()
            }
            localOutputSinks.removeAll()
            sinkRemoteAttachments.removeAll()
            detachRemoteAecRefRing()
        } else {
            // ManagedMixerGraph mode: start ProcessTap if supported and needed
            let needLocalCapture = (!localHostState.muted && (hasRemoteSubscribersToLocalSystemAudio || !activeLocalOutputs.isEmpty))
                || shouldAec
            if needLocalCapture && systemCaptureCapability.isCaptureSupported {
                let suppressDirectOut = true
                if !processTapCapture.isRunning {
                    _ = try? processTapCapture.start(suppressNativeDirectOutput: suppressDirectOut)
                } else {
                    _ = try? processTapCapture.setSuppressNativeDirectOutput(suppressDirectOut)
                }
            } else if processTapCapture.isRunning {
                processTapCapture.stop()
            }

            reconcileLocalOutputSinks(activeLocalOutputs: activeLocalOutputs)
            applyDigitalGainsToLocalSinks()
            reconcileRemoteAecRefRing(
                shouldAec: shouldAec,
                isLocalActiveMic: isLocalActiveMic,
                peerId: peerId,
                remoteActiveLoudspeakers: remoteActiveLoudspeakers
            )
        }

        let needRemoteMicPump = reconcileMicPipeline()

        // Compute cross-host remote loudspeaker AEC3 weights when mic is on Mac and Windows has active loudspeakers
        let remotePeerAecWeight: Float = {
            guard !bypass, shouldAec, isLocalActiveMic,
                  let peerId,
                  !remoteActiveLoudspeakers.isEmpty else { return 0.0 }
            let peerHostState = mixerState.hostSources[peerId] ?? VolumeMuteState(volume: 80, muted: false)
            guard !peerHostState.muted else { return 0.0 }
            let hostGain = Float(max(0, min(100, peerHostState.volume))) / 100.0
            var sum: Float = 0.0
            for desc in remoteActiveLoudspeakers {
                let outVol = mixerState.outputDevices[desc.globalId]?.volume ?? AudioMixerStateReducer.outputDefaultVolume
                sum += hostGain * (Float(max(0, min(100, outVol))) / 100.0)
            }
            return min(2.0, sum)
        }()

        let remoteLocalHostAecWeight: Float = {
            guard !bypass, shouldAec, isLocalActiveMic,
                  !localHostState.muted,
                  hasRemoteSubscribersToLocalSystemAudio,
                  !remoteActiveLoudspeakers.isEmpty else { return 0.0 }
            let hostGain = Float(max(0, min(100, localHostState.volume))) / 100.0
            var sum: Float = 0.0
            for desc in remoteActiveLoudspeakers {
                let outVol = mixerState.outputDevices[desc.globalId]?.volume ?? AudioMixerStateReducer.outputDefaultVolume
                sum += hostGain * (Float(max(0, min(100, outVol))) / 100.0)
            }
            return min(2.0, sum)
        }()

        let activeSinks = Array(localOutputSinks.values)
        let localFeedRings = activeSinks.compactMap { $0.ringBuffer(forSourceId: hostId) }
        let localReceivesMic = mixerState.micReceivers[hostId] ?? true

        pumpBox.lock.lock()
        pumpBox.sinks = activeSinks
        pumpBox.localHostFeedRings = localFeedRings
        pumpBox.aecEnabled = (!bypass && shouldAec)
        pumpBox.remoteAecRefRing = remoteAecRefAttachment?.ring
        pumpBox.remotePeerAecWeight = remotePeerAecWeight
        pumpBox.remoteLocalHostAecWeight = remoteLocalHostAecWeight
        pumpBox.remoteMicRing = remoteMicAttachment?.ring
        pumpBox.localReceivesMic = localReceivesMic
        pumpBox.lock.unlock()

        if !bypass || needRemoteMicPump {
            ensureAudioPumpThreadRunning()
        } else {
            stopAudioPumpThread()
        }

        sendStreamSubscriptionIfNeeded(
            activeLocalOutputs: activeLocalOutputs,
            shouldEnableAecForCurrentTopology: shouldAec,
            isLocalActiveMic: isLocalActiveMic
        )
    }

    private func detachRemoteRing(forOutputGlobalId globalId: String, sink: CoreAudioDirectedOutputSink? = nil) {
        if let attachment = sinkRemoteAttachments.removeValue(forKey: globalId) {
            udpEngine.removeReceiveRingBuffer(attachment.ring, for: attachment.key)
            sink?.releaseSlot(forSourceId: attachment.peerId)
        }
    }

    private func detachRemoteAecRefRing() {
        if let attachment = remoteAecRefAttachment {
            udpEngine.removeReceiveRingBuffer(attachment.ring, for: attachment.key)
            remoteAecRefAttachment = nil
        }
    }

    private func detachRemoteMicRing() {
        if let attachment = remoteMicAttachment {
            udpEngine.removeReceiveRingBuffer(attachment.ring, for: attachment.key)
            remoteMicAttachment = nil
        }
    }

    private func reconcileLocalOutputSinks(activeLocalOutputs: [AudioEndpointDescriptor]) {
        let activeIds = Set(activeLocalOutputs.map(\.globalId))

        // Stop sinks no longer active and detach their UDP receive rings
        for (id, sink) in localOutputSinks where !activeIds.contains(id) {
            detachRemoteRing(forOutputGlobalId: id, sink: sink)
            sink.stop()
            localOutputSinks.removeValue(forKey: id)
        }

        // Start sinks for newly active local outputs
        for desc in activeLocalOutputs where localOutputSinks[desc.globalId] == nil {
            guard let ep = localEndpointsRaw.first(where: { $0.deviceUid == desc.platformUid && $0.isOutput }) else {
                continue
            }
            let sink = CoreAudioDirectedOutputSink(
                deviceId: ep.deviceId,
                deviceUid: ep.deviceUid,
                isLoudspeaker: desc.isLoudspeakerOutput,
                initialChannelCount: max(1, min(2, ep.outputChannelCount))
            )
            sink.onDeviceInvalidated = { [weak self] uid in
                Task { @MainActor [weak self] in
                    self?.handleLocalHeadphoneDisconnected(deviceUid: uid, displayName: desc.displayName)
                }
            }
            // Acquire local host slot before starting AUHAL sink
            _ = try? sink.acquireSlot(forSourceId: localHostId, targetGain: 1.0, targetLevelMs: 10.0)
            if (try? sink.start()) != nil {
                localOutputSinks[desc.globalId] = sink
            }
        }

        // Ensure ALL active sinks (both newly created and pre-existing) have local + peer fan-out slots mounted
        let peerId = (peerLink?.isConnected == true) ? peerLink?.connectedPeerHostId : nil
        let peerShortId = peerId.flatMap { peerShortIdByHostId[$0] }

        for (globalId, sink) in localOutputSinks {
            if sink.ringBuffer(forSourceId: localHostId) == nil {
                _ = try? sink.acquireSlot(forSourceId: localHostId, targetGain: 1.0, targetLevelMs: 10.0)
            }

            if let peerId, let peerShortId {
                let targetKey = AudioStreamKey(sourceHostShortId: peerShortId, streamKind: .hostSystemAudio)
                if let existing = sinkRemoteAttachments[globalId],
                   existing.peerId == peerId,
                   existing.key == targetKey,
                   sink.ringBuffer(forSourceId: peerId) != nil {
                    continue
                }
                detachRemoteRing(forOutputGlobalId: globalId, sink: sink)
                let initialPeerGain: Float = {
                    guard let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId }),
                          let outState = mixerState.outputDevices[globalId] else {
                        return 0.0
                    }
                    let peerHostState = mixerState.hostSources[peerId] ?? VolumeMuteState(volume: 80, muted: false)
                    return AudioCascadeGainCalculator.compute(
                        hostVolume: peerHostState.volume,
                        hostMuted: peerHostState.muted,
                        outputVolume: outState.volume,
                        outputMuted: outState.muted,
                        gainMode: desc.gainMode
                    ).digitalStreamMultiplier
                }()
                if let (_, ring) = try? sink.acquireSlot(forSourceId: peerId, targetGain: initialPeerGain, targetLevelMs: 10.0) {
                    udpEngine.addReceiveRingBuffer(ring, for: targetKey)
                    sinkRemoteAttachments[globalId] = RemoteSinkRingAttachment(
                        peerId: peerId,
                        key: targetKey,
                        ring: ring
                    )
                }
            } else {
                detachRemoteRing(forOutputGlobalId: globalId, sink: sink)
            }
        }
    }

    private func reconcileRemoteAecRefRing(
        shouldAec: Bool,
        isLocalActiveMic: Bool,
        peerId: String?,
        remoteActiveLoudspeakers: [AudioEndpointDescriptor]
    ) {
        guard shouldAec,
              isLocalActiveMic,
              !remoteActiveLoudspeakers.isEmpty,
              let peerId,
              let peerShortId = peerShortIdByHostId[peerId] else {
            detachRemoteAecRefRing()
            return
        }

        let targetKey = AudioStreamKey(sourceHostShortId: peerShortId, streamKind: .hostSystemAudio)
        if let existing = remoteAecRefAttachment, existing.key == targetKey {
            return
        }
        detachRemoteAecRefRing()
        let ring = LockFreeAudioRingBuffer(requestedFrameCapacity: 8192, channels: 2, sampleRate: 48_000.0)
        udpEngine.addReceiveRingBuffer(ring, for: targetKey)
        remoteAecRefAttachment = StreamRingAttachment(key: targetKey, ring: ring)
    }

    @discardableResult
    private func reconcileMicPipeline() -> Bool {
        let hostId = localHostId
        let localReceivesMic = mixerState.micReceivers[hostId] ?? true
        let bridgeAvailable = virtualMicBridge.status.isAvailable
        virtualMicBridge.setLocalReceiveEnabled(localReceivesMic)

        guard let activeMicId = mixerState.activeMicGlobalId,
              let micDesc = allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput }) else {
            if micCaptureEngine.isRunning { micCaptureEngine.stop() }
            detachRemoteMicRing()
            if virtualMicBridge.isRunning { virtualMicBridge.stop() }
            return false
        }

        let isLocalMic = (micDesc.hostId == hostId)
        let remoteWantsMic = peerSubscriptionByHostId.values.contains { $0.wantActiveMic }
        let needMicCapture = isLocalMic && !micMuted && (remoteWantsMic || (localReceivesMic && bridgeAvailable))

        micCaptureEngine.setSoftwareGain(volumePercent: micVolume, globalMuted: micMuted)

        if isLocalMic {
            detachRemoteMicRing()
            if needMicCapture {
                if let ep = localEndpointsRaw.first(where: { $0.deviceUid == micDesc.platformUid && $0.isInput }) {
                    if !micCaptureEngine.isRunning {
                        _ = try? micCaptureEngine.start(deviceId: ep.deviceId)
                    }
                }
                if localReceivesMic && bridgeAvailable {
                    if !virtualMicBridge.isRunning {
                        _ = try? virtualMicBridge.start()
                    }
                } else if virtualMicBridge.isRunning {
                    virtualMicBridge.stop()
                }
            } else {
                if micCaptureEngine.isRunning {
                    micCaptureEngine.stop()
                }
                if virtualMicBridge.isRunning {
                    virtualMicBridge.stop()
                }
            }
            return false
        } else {
            if micCaptureEngine.isRunning {
                micCaptureEngine.stop()
            }
            let peerId = (peerLink?.isConnected == true) ? peerLink?.connectedPeerHostId : nil
            let peerShortId = peerId.flatMap { peerShortIdByHostId[$0] }
            let wantRemoteMicBridge = !micMuted && localReceivesMic && bridgeAvailable && (peerShortId != nil)

            if wantRemoteMicBridge, let peerShortId {
                let targetKey = AudioStreamKey(sourceHostShortId: peerShortId, streamKind: .globalActiveMic)
                if remoteMicAttachment?.key != targetKey {
                    detachRemoteMicRing()
                    let ring = LockFreeAudioRingBuffer(requestedFrameCapacity: 8192, channels: 1, sampleRate: 48_000.0)
                    udpEngine.addReceiveRingBuffer(ring, for: targetKey)
                    remoteMicAttachment = StreamRingAttachment(key: targetKey, ring: ring)
                }
                if !virtualMicBridge.isRunning {
                    _ = try? virtualMicBridge.start()
                }
                return true
            } else {
                detachRemoteMicRing()
                if virtualMicBridge.isRunning {
                    virtualMicBridge.stop()
                }
                return false
            }
        }
    }

    // MARK: 5ms Audio Pump Thread (ProcessTap -> Local AUHAL Sinks + UDP + Remote Mic Bridge + AEC3 Ref)

    private func ensureAudioPumpThreadRunning() {
        let alreadyRunning = (pumpThread != nil && pumpThread?.isFinished == false)
        guard !alreadyRunning else { return }

        pumpBox.stopFlag.pointee = 0
        OSMemoryBarrier()

        let box = pumpBox
        let thread = Thread {
            Self.runAudioPumpLoop(box: box)
        }
        thread.name = "com.midisplay.audio-mixer-pump"
        thread.qualityOfService = .userInteractive
        pumpThread = thread
        thread.start()
    }

    private func stopAudioPumpThread() {
        pumpBox.stopFlag.pointee = 1
        OSMemoryBarrier()
        if let thread = pumpThread {
            let deadline = Date().addingTimeInterval(0.25)
            while !thread.isFinished && Date() < deadline {
                usleep(2_000)
            }
        }
        pumpThread = nil
    }

    nonisolated private static func runAudioPumpLoop(box: PumpBox) {
        let processTapCapture = box.processTapCapture
        let udpEngine = box.udpEngine
        let virtualMicBridge = box.virtualMicBridge
        let referenceMixer = box.referenceMixer
        let aecEngine = box.aecEngine
        let frameSamples = AudioUdpMediaEngine.systemAudioFrameSamples // 240 frames = 5ms @ 48kHz
        let micChunkFrames = AudioUdpMediaEngine.systemAudioFrameSamples // 240 frames = 5ms mono slice
        var stereoBuf = [Float](repeating: 0.0, count: frameSamples * 2)
        var aecMonoScratch = [Float](repeating: 0.0, count: frameSamples)
        var remoteAecDrainScratch = [Float](repeating: 0.0, count: frameSamples * 2)
        var remoteMicMonoBuf = [Float](repeating: 0.0, count: micChunkFrames)
        let silenceMonoBuf = [Float](repeating: 0.0, count: micChunkFrames)

        while true {
            OSMemoryBarrier()
            if box.stopFlag.pointee != 0 { break }

            box.lock.lock()
            let aecOn = box.aecEnabled
            let sinks = box.sinks
            let localHostFeedRings = box.localHostFeedRings
            let remoteAecRefRing = box.remoteAecRefRing
            let remotePeerAecWeight = box.remotePeerAecWeight
            let remoteLocalHostAecWeight = box.remoteLocalHostAecWeight
            let remoteMicRing = box.remoteMicRing
            let localReceivesMic = box.localReceivesMic
            box.lock.unlock()

            var didWork = false
            var readLocalTapFrame = false

            if processTapCapture.isRunning,
               processTapCapture.ringBuffer.availableToReadFrames >= frameSamples {
                let read = stereoBuf.withUnsafeMutableBufferPointer { ptr -> Int in
                    guard let base = ptr.baseAddress else { return 0 }
                    return processTapCapture.ringBuffer.read(into: base, frameCount: frameSamples)
                }
                if read == frameSamples {
                    didWork = true
                    readLocalTapFrame = true
                    _ = udpEngine.sendSystemAudioFrame(interleavedStereo240: stereoBuf)
                    for ring in localHostFeedRings {
                        _ = ring.write(interleavedSamples: stereoBuf)
                    }
                }
            }

            if let remoteMicRing {
                while remoteMicRing.availableToReadFrames >= micChunkFrames {
                    let read = remoteMicMonoBuf.withUnsafeMutableBufferPointer { ptr -> Int in
                        guard let base = ptr.baseAddress else { return 0 }
                        return remoteMicRing.read(into: base, frameCount: micChunkFrames)
                    }
                    guard read > 0 else { break }
                    didWork = true
                    if localReceivesMic {
                        remoteMicMonoBuf.withUnsafeBufferPointer { ptr in
                            if let base = ptr.baseAddress {
                                _ = virtualMicBridge.writeMonoMicFrame(base, frameCount: read)
                            }
                        }
                    } else {
                        silenceMonoBuf.withUnsafeBufferPointer { ptr in
                            if let base = ptr.baseAddress {
                                _ = virtualMicBridge.writeMonoMicFrame(base, frameCount: read)
                            }
                        }
                    }
                }
            }

            if aecOn {
                referenceMixer.beginFrame(frameCount: frameSamples)
                for sink in sinks {
                    if sink.aecRenderRefRingBuffer.availableToReadFrames >= frameSamples {
                        _ = referenceMixer.accumulate(
                            from: sink.aecRenderRefRingBuffer,
                            frameCount: frameSamples,
                            weight: 1.0,
                            isPersonalHeadphone: false
                        )
                        didWork = true
                    }
                }
                if let remoteAecRefRing,
                   remoteAecRefRing.availableToReadFrames >= frameSamples {
                    if remotePeerAecWeight > 1e-6 {
                        _ = referenceMixer.accumulate(
                            from: remoteAecRefRing,
                            frameCount: frameSamples,
                            weight: remotePeerAecWeight,
                            isPersonalHeadphone: false
                        )
                        didWork = true
                    } else {
                        remoteAecDrainScratch.withUnsafeMutableBufferPointer { ptr in
                            if let base = ptr.baseAddress {
                                _ = remoteAecRefRing.read(into: base, frameCount: frameSamples)
                            }
                        }
                    }
                }
                if readLocalTapFrame && remoteLocalHostAecWeight > 1e-6 {
                    stereoBuf.withUnsafeBufferPointer { ptr in
                        if let base = ptr.baseAddress {
                            referenceMixer.accumulate(
                                base,
                                frameCount: frameSamples,
                                channels: 2,
                                weight: remoteLocalHostAecWeight,
                                isPersonalHeadphone: false
                            )
                        }
                    }
                    didWork = true
                }
                referenceMixer.finishAndFeed(into: aecEngine)
            } else {
                // Drain unused AEC ref buffers to avoid overflow
                for sink in sinks where sink.aecRenderRefRingBuffer.availableToReadFrames >= frameSamples {
                    aecMonoScratch.withUnsafeMutableBufferPointer { ptr in
                        if let base = ptr.baseAddress {
                            _ = sink.aecRenderRefRingBuffer.read(into: base, frameCount: frameSamples)
                        }
                    }
                }
                if let remoteAecRefRing, remoteAecRefRing.availableToReadFrames >= frameSamples {
                    remoteAecDrainScratch.withUnsafeMutableBufferPointer { ptr in
                        if let base = ptr.baseAddress {
                            _ = remoteAecRefRing.read(into: base, frameCount: frameSamples)
                        }
                    }
                }
            }

            if !didWork {
                usleep(2_000)
            }
        }
    }

    // MARK: Peer Control Protocol (0x40..0x46)

    private func handlePeerConnected() {
        localSessionKey = Self.generateSessionKey()
        let boundPort = (try? udpEngine.start()) ?? AudioUdpMediaEngine.defaultPort

        let hello = AudioSessionHelloPacket(
            v: 1,
            hostId: localHostId,
            hostShortId: udpEngine.localHostShortId,
            udpMediaPort: boundPort,
            sessionKeyHex: Self.hexString(from: localSessionKey),
            capabilities: ["pcm16_5ms", "dtx", "aec3"],
            osVersion: ProcessInfo.processInfo.operatingSystemVersionString
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioSessionHello, value: hello)
        sendLocalCatalogSync()
        broadcastFullMixerState()
        startDiagTimerIfNeeded()
        publishViewState()
        reconcileAudioPipeline()
    }

    private func handlePeerDisconnected() {
        diagTimer?.invalidate()
        diagTimer = nil

        detachRemoteAecRefRing()
        detachRemoteMicRing()
        for (id, sink) in localOutputSinks {
            detachRemoteRing(forOutputGlobalId: id, sink: sink)
        }
        sinkRemoteAttachments.removeAll()

        for shortId in peerShortIdByHostId.values {
            udpEngine.unregisterPeerSession(hostShortId: shortId)
        }
        for hostId in peerUdpPortByHostId.keys {
            udpEngine.removeSubscriber(hostId: hostId)
        }
        for hostId in peerSubscriptionByHostId.keys {
            udpEngine.removeSubscriber(hostId: hostId)
        }
        peerUdpPortByHostId.removeAll()
        peerShortIdByHostId.removeAll()
        peerSessionKeyByHostId.removeAll()
        peerSubscriptionByHostId.removeAll()
        remoteCatalogsByHostId.removeAll()
        lastSentSubscriptionToPeer = nil
        udpEngine.stop()

        rebuildMergedCatalog()
        publishViewState()
        reconcileAudioPipeline()
    }

    private func syncUdpSubscribersFromCachedSubscriptions() {
        guard let ip = peerLink?.connectedPeerIp, !ip.isEmpty else { return }
        for (hostId, sub) in peerSubscriptionByHostId {
            let port = sub.targetUdpPort > 0
                ? sub.targetUdpPort
                : (peerUdpPortByHostId[hostId] ?? AudioUdpMediaEngine.defaultPort)
            let subscriber = AudioUdpSubscriber(
                hostId: sub.subscriberHostId,
                ip: ip,
                port: port,
                sessionKey: localSessionKey,
                wantSystemAudio: sub.wantSystemAudio,
                wantActiveMic: sub.wantActiveMic
            )
            _ = try? udpEngine.upsertSubscriber(subscriber)
        }
    }

    private func handleIncomingAudioControlMessage(type: PeerMessageType, payload: Data) {
        let decoder = JSONDecoder()
        switch type {
        case .audioSessionHello:
            guard let hello = try? decoder.decode(AudioSessionHelloPacket.self, from: payload),
                  let keyData = Self.dataFromHex(hello.sessionKeyHex),
                  keyData.count == AudioMediaWireCodec.sessionKeyByteCount else {
                return
            }
            peerUdpPortByHostId[hello.hostId] = hello.udpMediaPort
            peerShortIdByHostId[hello.hostId] = hello.hostShortId
            peerSessionKeyByHostId[hello.hostId] = keyData
            let session = AudioUdpPeerSession(
                hostId: hello.hostId,
                hostShortId: hello.hostShortId,
                sessionKey: keyData,
                isWiredLink: peerLink?.isWiredLink ?? true
            )
            _ = try? udpEngine.registerPeerSession(session)
            reconcileAudioPipeline()

        case .audioCatalogSync:
            guard let catalog = try? decoder.decode(AudioCatalogSyncPacket.self, from: payload) else {
                return
            }
            remoteCatalogsByHostId[catalog.hostId] = catalog
            rebuildMergedCatalog()
            publishViewState()
            reconcileAudioPipeline()

        case .audioMixerStateSync:
            guard let packet = try? decoder.decode(AudioMixerStateSyncPacket.self, from: payload) else {
                return
            }
            lamportClock = max(lamportClock, packet.stateEpoch)
            let changed = AudioMixerStateReducer.mergeRemoteStatePacket(local: &mixerState, packet: packet)
            if changed {
                for out in localOutputs {
                    if let st = mixerState.outputDevices[out.globalId] {
                        applyOutputGainAndMute(globalId: out.globalId, state: st)
                    }
                }
                publishViewState()
                reconcileAudioPipeline()
            }

        case .audioTileMutation:
            guard let mutation = try? decoder.decode(AudioTileMutationPacket.self, from: payload) else {
                return
            }
            lamportClock = max(lamportClock, mutation.lamportSeq)
            let applied = AudioMixerStateReducer.applyRemoteMutation(state: &mixerState, mutation: mutation)
            if applied {
                if mutation.entityKind == "output", let st = mixerState.outputDevices[mutation.entityId] {
                    applyOutputGainAndMute(globalId: mutation.entityId, state: st)
                }
                publishViewState()
                reconcileAudioPipeline()
            }

        case .audioGlobalVolumeStep:
            guard let step = try? decoder.decode(AudioGlobalVolumeStepPacket.self, from: payload),
                  step.senderHostId != localHostId,
                  !seenRemoteVolumeEvents.contains(step.eventId),
                  let action = GlobalVolumeAction(rawValue: step.action) else {
                return
            }
            seenRemoteVolumeEvents.insert(step.eventId)
            if seenRemoteVolumeEvents.count > 256 {
                seenRemoteVolumeEvents.removeAll()
                seenRemoteVolumeEvents.insert(step.eventId)
            }
            let activeIds = currentActiveOutputIds()
            let stamp = nextStamp()
            let result = AudioMixerStateReducer.applyGlobalVolumeStep(
                state: &mixerState,
                action: action,
                deltaPct: step.deltaPct,
                activeOutputIds: activeIds,
                lastActiveOutputSet: lastActiveOutputSet,
                nowStamp: stamp
            )
            lastActiveOutputSet = result.lastActiveOutputSet
            for outId in result.updatedOutputIds {
                if let st = mixerState.outputDevices[outId] {
                    applyOutputGainAndMute(globalId: outId, state: st)
                }
            }
            publishViewState()
            reconcileAudioPipeline()

        case .audioStreamSubscription:
            guard let sub = try? decoder.decode(AudioStreamSubscriptionPacket.self, from: payload) else {
                return
            }
            peerSubscriptionByHostId[sub.subscriberHostId] = sub
            syncUdpSubscribersFromCachedSubscriptions()
            reconcileAudioPipeline()

        case .audioDiagnosticStats:
            break

        default:
            break
        }
    }

    private func sendLocalCatalogSync() {
        catalogRevision &+= 1
        let packet = AudioCatalogSyncPacket(
            hostId: localHostId,
            catalogRev: catalogRevision,
            hasVirtualMicSink: virtualMicStatus.isAvailable,
            virtualMicName: virtualMicStatus.deviceName,
            mics: localMics,
            outputs: localOutputs
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioCatalogSync, value: packet)
    }

    private func broadcastFullMixerState() {
        guard peerLink?.isConnected == true else { return }
        stateEpoch &+= 1
        let receiverIds = mixerState.micReceivers.filter(\.value).map(\.key).sorted()
        let packet = AudioMixerStateSyncPacket(
            stateEpoch: stateEpoch,
            writerHostId: localHostId,
            activeMicId: mixerState.activeMicGlobalId,
            activeMicSelectionStamp: mixerState.activeMicSelectionStamp,
            micMuted: micMuted,
            micVolume: micVolume,
            micStates: mixerState.micStates,
            micReceiverHostIds: receiverIds,
            micReceivers: mixerState.micReceivers,
            micReceiverStamps: mixerState.micReceiverStamps,
            hostStates: mixerState.hostSources,
            outputStates: mixerState.outputDevices
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioMixerStateSync, value: packet)
    }

    private func sendStreamSubscriptionIfNeeded(
        activeLocalOutputs: [AudioEndpointDescriptor],
        shouldEnableAecForCurrentTopology: Bool,
        isLocalActiveMic: Bool
    ) {
        guard peerLink?.isConnected == true,
              let peerId = peerLink?.connectedPeerHostId else { return }

        let peerHostActive = mixerState.hostSources[peerId]?.muted == false
        let wantRemoteSystemAudio = peerHostActive
            && (!activeLocalOutputs.isEmpty || (shouldEnableAecForCurrentTopology && isLocalActiveMic))

        let activeMicOnRemote: Bool = {
            guard let micId = mixerState.activeMicGlobalId,
                  let desc = allEndpointsCatalog.first(where: { $0.globalId == micId }) else {
                return false
            }
            return desc.hostId == peerId
        }()
        let localReceivesMic = mixerState.micReceivers[localHostId] ?? false
        let wantRemoteMic = activeMicOnRemote && !micMuted && localReceivesMic

        let packet = AudioStreamSubscriptionPacket(
            subscriberHostId: localHostId,
            wantSystemAudio: wantRemoteSystemAudio,
            wantActiveMic: wantRemoteMic,
            targetUdpPort: udpEngine.boundPort > 0 ? udpEngine.boundPort : AudioUdpMediaEngine.defaultPort
        )
        guard packet != lastSentSubscriptionToPeer else { return }
        lastSentSubscriptionToPeer = packet
        _ = peerLink?.sendAudioControlJSON(type: .audioStreamSubscription, value: packet)
    }

    // MARK: 50ms Trailing Coalesce Throttling

    private func scheduleThrottledMutation(
        entityKind: String,
        entityId: String,
        state: VolumeMuteState
    ) {
        let key = "\(entityKind)::\(entityId)"
        let packet = AudioTileMutationPacket(
            entityKind: entityKind,
            entityId: entityId,
            volume: state.volume,
            preMuteVolume: state.preMuteVolume,
            muted: state.muted,
            lamportSeq: state.stamp.lamportSeq,
            writerHostId: state.stamp.writerHostId
        )
        pendingThrottleMutations[key] = packet

        guard pendingThrottleWorkItems[key] == nil else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingThrottleWorkItems.removeValue(forKey: key)
            if let latest = self.pendingThrottleMutations.removeValue(forKey: key) {
                _ = self.peerLink?.sendAudioControlJSON(type: .audioTileMutation, value: latest)
            }
        }
        pendingThrottleWorkItems[key] = work
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(50), execute: work)
    }

    private func scheduleThrottledOutputApply(globalId: String, state: VolumeMuteState) {
        let key = "output::\(globalId)"
        let packet = AudioTileMutationPacket(
            entityKind: "output",
            entityId: globalId,
            volume: state.volume,
            preMuteVolume: state.preMuteVolume,
            muted: state.muted,
            lamportSeq: state.stamp.lamportSeq,
            writerHostId: state.stamp.writerHostId
        )
        pendingThrottleMutations[key] = packet

        guard pendingThrottleWorkItems[key] == nil else { return }
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingThrottleWorkItems.removeValue(forKey: key)
            if let latest = self.pendingThrottleMutations.removeValue(forKey: key) {
                if let latestState = self.mixerState.outputDevices[globalId] {
                    self.applyOutputGainAndMute(globalId: globalId, state: latestState)
                }
                _ = self.peerLink?.sendAudioControlJSON(type: .audioTileMutation, value: latest)
            }
        }
        pendingThrottleWorkItems[key] = work
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(50), execute: work)
    }

    private func flushThrottledMutation(
        entityKind: String,
        entityId: String,
        state: VolumeMuteState
    ) {
        let key = "\(entityKind)::\(entityId)"
        pendingThrottleWorkItems.removeValue(forKey: key)?.cancel()
        pendingThrottleMutations.removeValue(forKey: key)
        sendTileMutationImmediately(entityKind: entityKind, entityId: entityId, state: state)
    }

    private func sendTileMutationImmediately(
        entityKind: String,
        entityId: String,
        state: VolumeMuteState
    ) {
        guard peerLink?.isConnected == true else { return }
        let packet = AudioTileMutationPacket(
            entityKind: entityKind,
            entityId: entityId,
            volume: state.volume,
            preMuteVolume: state.preMuteVolume,
            muted: state.muted,
            lamportSeq: state.stamp.lamportSeq,
            writerHostId: state.stamp.writerHostId
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioTileMutation, value: packet)
    }

    // MARK: Telemetry Timer (5s Optional 0x46)

    private func startDiagTimerIfNeeded() {
        diagTimer?.invalidate()
        let timer = Timer(timeInterval: 5.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.peerLink?.isConnected == true, !self.isDirectHardwareBypass else { return }
                let (delayMs, erleDb) = self.aecEngine.metrics()
                let stats = self.udpEngine.makeDiagnosticStats(
                    aecDelayMs: delayMs,
                    aecErleDb: Double(erleDb)
                )
                _ = self.peerLink?.sendAudioControlJSON(type: .audioDiagnosticStats, value: stats)
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        diagTimer = timer
    }

    // MARK: Helpers

    private func nextStamp() -> EntityVersionStamp {
        lamportClock &+= 1
        return EntityVersionStamp(lamportSeq: lamportClock, writerHostId: localHostId)
    }

    private func currentActiveOutputIds() -> [String] {
        allEndpointsCatalog
            .filter { desc in
                !desc.isInput
                    && desc.isOnline
                    && !desc.isSuspendedByDisconnect
                    && (mixerState.outputDevices[desc.globalId]?.muted == false)
            }
            .map(\.globalId)
    }

    private static func deriveShortHostName(from fullName: String, fallback: String) -> String {
        let trimmed = fullName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return fallback }
        if trimmed.count <= 12 { return trimmed }
        if trimmed.lowercased().contains("macbook") { return "MacBook" }
        if trimmed.lowercased().contains("mac studio") { return "Mac Studio" }
        if trimmed.lowercased().contains("mac mini") { return "Mac mini" }
        if trimmed.lowercased().contains("imac") { return "iMac" }
        return String(trimmed.prefix(12))
    }

    private static func generateSessionKey() -> Data {
        var bytes = [UInt8](repeating: 0, count: AudioMediaWireCodec.sessionKeyByteCount)
        let rc = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        if rc != errSecSuccess {
            for i in 0..<bytes.count {
                bytes[i] = UInt8.random(in: 0...255)
            }
        }
        return Data(bytes)
    }

    private static func hexString(from data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    private static func dataFromHex(_ hex: String) -> Data? {
        let cleaned = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard cleaned.count % 2 == 0 else { return nil }
        var out = Data()
        out.reserveCapacity(cleaned.count / 2)
        var idx = cleaned.startIndex
        while idx < cleaned.endIndex {
            let nextIdx = cleaned.index(idx, offsetBy: 2)
            guard let byte = UInt8(cleaned[idx..<nextIdx], radix: 16) else { return nil }
            out.append(byte)
            idx = nextIdx
        }
        return out
    }
}
