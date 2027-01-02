import AppKit
import CoreAudio
import CoreGraphics
import Foundation
import MiDisplayCoreFFI
import Security

// MARK: - GPUI Telemetry Snapshot

struct AudioSyncTelemetrySnapshot: Equatable {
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
    let routedHostIds: [String]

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
    @Published var focusedMicGlobalId: String?
    @Published var micRevealed: Bool = true
    @Published private(set) var micMuted: Bool = false
    @Published private(set) var micVolume: Int = AudioMixerStateReducer.micDefaultVolume
    /// 实时收音电平（0.0...1.0）；由 25Hz 节流定时器按 `abs >= 8‰` 或归零边沿更新并手动触发 `objectWillChange.send()`，避免高频无效重绘。
    private(set) var micLevel: Float = 0.0
    /// 由宿主注入：当前麦克风电平表 UI 是否处于前台可见状态（`nil` 时默认为 `true` 以保持向后兼容）
    var isMicLevelUiVisibleProvider: (() -> Bool)?
    @Published private(set) var micHint: String = ""
    @Published private(set) var syncHint: String = ""

    @Published private(set) var hosts: [AudioMixerHostRow] = []
    @Published private(set) var outputs: [AudioMixerOutputRow] = []

    @Published var routerExpanded: Bool {
        didSet {
            guard routerExpanded != oldValue else { return }
            Config.audioRouterExpanded = routerExpanded
        }
    }

    @Published var routerViewMode: AudioRouterViewMode {
        didSet {
            guard routerViewMode != oldValue else { return }
            Config.audioRouterViewMode = routerViewMode
        }
    }

    @Published var micExpanded: Bool {
        didSet {
            guard micExpanded != oldValue else { return }
            Config.audioMicExpanded = micExpanded
        }
    }

    @Published var focusedOutputId: String {
        didSet {
            guard focusedOutputId != oldValue else { return }
            Config.audioFocusedOutputId = focusedOutputId
        }
    }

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
    @Published private(set) var calibrationStatus: String = "idle"

    // MARK: External Dependencies

    private weak var peerLink: PeerLinkController?
    private let audioOutputMonitor: SystemAudioOutputMonitor
    var smartControllersProvider: () -> [MonitorController] = { [] }
    var externalControllersProvider: () -> [ExternalDisplayController] = { [] }
    var systemDisplaysProvider: () -> [SystemDisplayInfo] = { [] }
    var cursorDisplayIdProvider: () -> CGDirectDisplayID? = { nil }

    // MARK: Underlying Wave 2 & Phase 1 Rust Sync Engines

    let audioBackend: AudioEngineBackend
    private let rustRuntime: RustAudioSyncRuntime?
    private let processTapCapture = CoreAudioProcessTapCapture()
    private let micCaptureEngine = CoreAudioMicCaptureEngine()
    private let virtualMicBridge = MacVirtualMicBridge()
    private let aecEngine = AcousticEchoCanceller()
    private let referenceMixer = LoudspeakerReferenceMixer()
    private let udpEngine: AudioUdpMediaEngine

    private final class PumpBox: @unchecked Sendable {
        let stopFlag: UnsafeMutablePointer<Int32>
        let calibrationActiveFlag: UnsafeMutablePointer<Int32>
        let calibrationOnlyMicFlag: UnsafeMutablePointer<Int32>
        let lock = NSLock()
        let wakeCondition = NSCondition()
        private var pendingWake: Bool = false
        let audioBackend: AudioEngineBackend
        let rustRuntime: RustAudioSyncRuntime?
        let processTapCapture: CoreAudioProcessTapCapture
        let udpEngine: AudioUdpMediaEngine
        let virtualMicBridge: MacVirtualMicBridge
        let referenceMixer: LoudspeakerReferenceMixer
        let aecEngine: AcousticEchoCanceller
        var sinks: [CoreAudioDirectedOutputSink] = []
        var peerHostIdByShortId: [UInt32: String] = [:]
        var localHostFeedRings: [LockFreeAudioRingBuffer] = []
        var rustLocalRenderSlotMask: UInt32 = 0
        var rustRenderSlotsByPeerShortId: [UInt32: [UInt32]] = [:]
        var aecEnabled: Bool = false
        var remoteAecRefRing: LockFreeAudioRingBuffer?
        var remotePeerAecWeight: Float = 0.0
        var remoteLocalHostAecWeight: Float = 0.0
        var remoteMicRing: LockFreeAudioRingBuffer?
        var localReceivesMic: Bool = false
        var lastActiveCodec: String = "idle"

        func signalWake() {
            wakeCondition.lock()
            pendingWake = true
            wakeCondition.broadcast()
            wakeCondition.unlock()
        }

        func waitForWorkOrStop() {
            wakeCondition.lock()
            defer { wakeCondition.unlock() }
            while !pendingWake {
                OSMemoryBarrier()
                if stopFlag.pointee != 0 {
                    break
                }
                wakeCondition.wait()
            }
            pendingWake = false
        }

        init(
            audioBackend: AudioEngineBackend,
            rustRuntime: RustAudioSyncRuntime?,
            processTapCapture: CoreAudioProcessTapCapture,
            udpEngine: AudioUdpMediaEngine,
            virtualMicBridge: MacVirtualMicBridge,
            referenceMixer: LoudspeakerReferenceMixer,
            aecEngine: AcousticEchoCanceller
        ) {
            self.audioBackend = audioBackend
            self.rustRuntime = rustRuntime
            self.processTapCapture = processTapCapture
            self.udpEngine = udpEngine
            self.virtualMicBridge = virtualMicBridge
            self.referenceMixer = referenceMixer
            self.aecEngine = aecEngine
            stopFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            stopFlag.initialize(to: 0)
            calibrationActiveFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            calibrationActiveFlag.initialize(to: 0)
            calibrationOnlyMicFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            calibrationOnlyMicFlag.initialize(to: 0)
        }

        deinit {
            stopFlag.pointee = 1
            calibrationActiveFlag.pointee = 0
            calibrationOnlyMicFlag.pointee = 0
            OSMemoryBarrier()
            stopFlag.deinitialize(count: 1)
            stopFlag.deallocate()
            calibrationActiveFlag.deinitialize(count: 1)
            calibrationActiveFlag.deallocate()
            calibrationOnlyMicFlag.deinitialize(count: 1)
            calibrationOnlyMicFlag.deallocate()
        }
    }

    private struct RemoteSinkRingAttachment {
        let peerId: String
        let key: AudioStreamKey
        let ring: LockFreeAudioRingBuffer
    }

    private struct UncheckedSendableThreadBox: @unchecked Sendable {
        let thread: Thread?
    }

    private struct StreamRingAttachment {
        let key: AudioStreamKey
        let ring: LockFreeAudioRingBuffer
    }

    private final class SerialLocalMicHwLogBox: @unchecked Sendable {
        var lastSummary: String?
    }

    /// 跨线程麦克风实时电平包络盒（由本机 DSP 采集线程与 UDP 接收线程各自更新，主线程 25Hz 定时器只读无锁快照）。
    private final class MicLevelAtomicBox: @unchecked Sendable {
        private let localLock = NSLock()
        private var localEnvelope = MicLevelEnvelope()
        private let remoteRxLock = NSLock()
        private var remoteRxEnvelope = MicLevelEnvelope()
        private let localPermillePtr: UnsafeMutablePointer<Int32>
        private let remoteRxPermillePtr: UnsafeMutablePointer<Int32>

        init() {
            localPermillePtr = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            localPermillePtr.initialize(to: 0)
            remoteRxPermillePtr = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
            remoteRxPermillePtr.initialize(to: 0)
        }

        deinit {
            localPermillePtr.deinitialize(count: 1)
            localPermillePtr.deallocate()
            remoteRxPermillePtr.deinitialize(count: 1)
            remoteRxPermillePtr.deallocate()
        }

        func ingestLocalFrame(_ samples: UnsafePointer<Float>, frameCount: Int) {
            localLock.lock()
            _ = localEnvelope.update(monoSamples: samples, frameCount: frameCount)
            let p = Int32(localEnvelope.permille)
            localLock.unlock()
            localPermillePtr.pointee = p
            OSMemoryBarrier()
        }

        func ingestRemoteRxFrame(_ samples: [Float]) {
            remoteRxLock.lock()
            _ = remoteRxEnvelope.update(monoSamples: samples)
            let p = Int32(remoteRxEnvelope.permille)
            remoteRxLock.unlock()
            remoteRxPermillePtr.pointee = p
            OSMemoryBarrier()
        }

        func resetLocal() {
            localLock.lock()
            localEnvelope.reset()
            localLock.unlock()
            localPermillePtr.pointee = 0
            OSMemoryBarrier()
        }

        func resetRemoteRx() {
            remoteRxLock.lock()
            remoteRxEnvelope.reset()
            remoteRxLock.unlock()
            remoteRxPermillePtr.pointee = 0
            OSMemoryBarrier()
        }

        func readLocalPermille() -> UInt16 {
            OSMemoryBarrier()
            return UInt16(max(0, min(1000, Int(localPermillePtr.pointee))))
        }

        func readRemoteRxPermille() -> UInt16 {
            OSMemoryBarrier()
            return UInt16(max(0, min(1000, Int(remoteRxPermillePtr.pointee))))
        }
    }

    private struct InitialRustRouteGainSpec: Sendable {
        let sourceHostShortId: UInt32
        let hostVolPct: UInt8
        let hostMuted: Bool
        let outVolPct: UInt8
        let outMuted: Bool
        let hwVolControlled: Bool
    }

    private struct DesiredSinkSpec: Sendable {
        let globalId: String
        let deviceId: AudioDeviceID
        let deviceUid: String
        let displayName: String
        let isLoudspeaker: Bool
        let channelCount: Int
        let wantsLocalSlot: Bool
        let initialLocalGain: Float
        let initialRustRoutes: [InitialRustRouteGainSpec]
    }

    private struct AudioHalReconcilePlan: Sendable {
        let localHostId: String
        let bypass: Bool
        let wantProcessTap: Bool
        let suppressNativeDirectOut: Bool
        let desiredSinks: [DesiredSinkSpec]
        let wantLocalMicCapture: Bool
        let localMicDeviceId: AudioDeviceID?
        let localMicDeviceUid: String?
        let wantVirtualMicBridge: Bool
        let virtualMicDeviceUid: String?
    }

    /// 仅在 `halExecutor.queue` 串行队列内读写的设备级活跃 Sink 注册表：
    /// 新建并 `start()` 某 `AudioDeviceID` 前先停掉同设备遗留实例（含尚未回主线程 commit 的孤儿实例），
    /// 彻底杜绝同一物理设备并发运行双 `AUHAL`。
    private final class HalDeviceSinkRegistry: @unchecked Sendable {
        private var activeHalSinksByDeviceId: [AudioDeviceID: CoreAudioDirectedOutputSink] = [:]

        func stopAndRemoveIfPresent(deviceId: AudioDeviceID) {
            if let old = activeHalSinksByDeviceId.removeValue(forKey: deviceId) {
                AudioDiagnosticsLog.info("stopping prior HAL sink before restart deviceID=\(deviceId) uid=\(old.deviceUid)")
                old.stop()
            }
        }

        func register(_ sink: CoreAudioDirectedOutputSink) {
            activeHalSinksByDeviceId[sink.deviceId] = sink
        }

        func stopAndRemove(_ sink: CoreAudioDirectedOutputSink) {
            sink.stop()
            if let existing = activeHalSinksByDeviceId[sink.deviceId], existing === sink {
                activeHalSinksByDeviceId.removeValue(forKey: sink.deviceId)
            }
        }

        func stopAndRemoveAll() {
            let remaining = Array(activeHalSinksByDeviceId.values)
            activeHalSinksByDeviceId.removeAll()
            for sink in remaining {
                sink.stop()
            }
        }
    }

    private static let persistentFallbackFailureThreshold: Int = 5

    private let halExecutor = AudioHalLifecycleExecutor(
        label: "com.midisplay.audio-hal-lifecycle",
        qos: .userInitiated
    )
    private let halSinkRegistry = HalDeviceSinkRegistry()
    private let hardwareControlQueue = DispatchQueue(
        label: "com.midisplay.audio-hw-control",
        qos: .userInteractive
    )
    private let failureBackoff = AudioFailureBackoffTracker(baseDelay: 2.0, maxDelay: 32.0)
    private var degradedOutputGlobalIds: Set<String> = []
    private var knownOnlineLocalOutputUids: Set<String> = []
    private var knownOnlineLocalMicUids: Set<String> = []
    private var peerSessionGeneration: UInt64 = 0
    private var lastDispatchedTopologySignature: AudioHalTopologySignature?
    private var lastDispatchedGeneration: UInt64 = 0
    private var halReconcileInFlightGeneration: UInt64?
    /// 按输出设备 `globalId` 追踪在途的独立设备队列启动代际（防止单个异常 HDMI/DP 设备的 10s 卡死阻塞其他健康设备或被重复派发）。
    private var inFlightSinkStartsByGlobalId: [String: (deviceUid: String, deviceGen: UInt64)] = [:]
    private var lastTrackedBackoffKeys: [String] = []
    private var backoffRetryTimer: DispatchSourceTimer?
    private var wakeObservers: [NSObjectProtocol] = []
    private var postWakeRecheckWorkItem: DispatchWorkItem?

    private var localOutputSinks: [String: CoreAudioDirectedOutputSink] = [:] // key: globalId
    private var retiredSinkUnderrunCount: UInt64 = 0
    private var sinkRemoteAttachments: [String: [String: RemoteSinkRingAttachment]] = [:] // [outputGlobalId: [peerId: attachment]]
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
    private var seenRemoteVolumeEvents: Set<String> = []

    private var localEndpointsRaw: [LocalAudioEndpointSnapshot] = []
    private var localMics: [AudioEndpointDescriptor] = []
    private var localOutputs: [AudioEndpointDescriptor] = []
    private var remoteCatalogsByHostId: [String: AudioCatalogSyncPacket] = [:]
    private var allEndpointsCatalog: [AudioEndpointDescriptor] = []
    private var topologyTransferTracker = PhysicalTopologyAudioTransferTracker()

    private var lastActiveOutputSet: [String] = []
    private var lastActiveOutputSetByHost: [String: [String]] = [:]
    private var masterDragStartVolumes: [String: Int] = [:]
    private var volumeAccelerator = VolumeStepAccelerator()
    private var hudPresentThrottle = AudioHudPresentThrottle()
    private var pendingHudTrailingWorkItem: DispatchWorkItem?

    // 50ms Trailing Coalesce throttling
    private var pendingThrottleWorkItems: [String: DispatchWorkItem] = [:]
    private var pendingThrottleMutations: [String: AudioTileMutationPacket] = [:]
    private var pendingBluetoothMuteDebounce: [String: (token: UInt64, workItem: DispatchWorkItem)] = [:]
    private var nextBtDebounceToken: UInt64 = 0
    private var lastWasDirectHardwareBypass: Bool = true
    private var lastManagedActiveOsHardwareGlobalIds: Set<String> = []
    private let localMicHwLogBox = SerialLocalMicHwLogBox()
    private let defaultInputReconciler: MacDefaultInputDeviceReconciler
    private var bluetoothProfileTransitionGuard = BluetoothProfileTransitionGuard()
    private var lastDesiredLocalMicDeviceUid: String?
    private let micLevelBox = MicLevelAtomicBox()
    private var micLevelTimer: DispatchSourceTimer?
    private var micLevelTxGate = AudioMicLevelTxGate()
    private var micLevelUiThrottle = AudioMicLevelUiThrottle()
    private var remotePeerDiagMicLevelPermille: UInt16 = 0

    // Peer session state
    private var localSessionKey: Data
    private var activeConnectedPeerHostId: String?
    private var peerUdpPortByHostId: [String: UInt16] = [:]
    private var peerShortIdByHostId: [String: UInt32] = [:]
    private var peerSessionKeyByHostId: [String: Data] = [:]
    private var peerSubscriptionByHostId: [String: AudioStreamSubscriptionPacket] = [:]
    private var mediaClockPeers = Set<String>()
    private var peerMediaPublicHex: [String: String] = [:]
    private var lastAudioHelloSelfHealUptime: TimeInterval = 0
    private var probedHwLatencyUsByGlobalId: [String: UInt32] = [:]
    private var rustOutputSlotsByGlobalId: [String: UInt32] = [:]
    private struct LocalCatalogSyncSnapshot: Equatable {
        let hasVirtualMicSink: Bool
        let virtualMicName: String
        let mics: [AudioEndpointDescriptor]
        let outputs: [AudioEndpointDescriptor]
    }

    private var lastSentSubscriptionToPeer: AudioStreamSubscriptionPacket?
    private var lastWantRemoteSystemAudio: Bool = false
    private var lastSentLocalCatalogSnapshot: LocalCatalogSyncSnapshot?
    private var lastLoggedRoutingSummary: String?
    private var lastLoggedDisplaySpeakerTopoDiagSummary: String?
    private var subscriptionLogDedup = AudioSubscriptionLogDeduplicator()
    private var mediaProbeKeepaliveTimer: DispatchSourceTimer?
    private var pendingZeroRxProbeRetryWorkItem: DispatchWorkItem?
    private var lastZeroRxProbeRetryUptime: TimeInterval = 0
    private var telemetryHeartbeatTimer: DispatchSourceTimer?
    private var lastTelemetryHeartbeatSnapshot: AudioTelemetryHeartbeatSnapshot?
    private var diagTimer: Timer?
    private var calibrationPollTimer: Timer?
    private var calibrationStartedAt: Date?
    private var calibratingOutputGlobalId: String?
    private var pendingChirpOutputGlobalId: String?
    private var hasCompletedInitialCatalogProbe: Bool = false
    private let disableLanBind: Bool

    var localHostId: String {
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
        audioOutputMonitor: SystemAudioOutputMonitor,
        backend: AudioEngineBackend = AudioEngineBackend.resolve(),
        disableLanBind: Bool = false
    ) {
        self.peerLink = peerLink
        self.audioOutputMonitor = audioOutputMonitor
        self.disableLanBind = disableLanBind
        self.routerExpanded = Config.audioRouterExpanded
        self.routerViewMode = Config.audioRouterViewMode
        self.micExpanded = Config.audioMicExpanded
        self.focusedOutputId = Config.audioFocusedOutputId
        self.autoSpeakerAec = Config.autoSpeakerAec
        self.localSessionKey = Self.generateSessionKey()
        self.defaultInputReconciler = MacDefaultInputDeviceReconciler(
            readCurrentDefaultInputUid: { [audioOutputMonitor] in
                audioOutputMonitor.readDefaultInputDeviceUid()
            },
            setDefaultInputUid: { [audioOutputMonitor] uid in
                audioOutputMonitor.setDefaultInputDevice(deviceUid: uid)
            },
            isVirtualLoopbackUid: { [audioOutputMonitor] uid in
                if let snap = audioOutputMonitor.endpointSnapshot(forUid: uid) {
                    return snap.isVirtualLoopback
                }
                return AudioEndpointClassifier.isVirtualLoopbackDevice(
                    name: "",
                    deviceUid: uid,
                    transport: .virtual
                )
            },
            onlineNonVirtualInputUids: { [audioOutputMonitor] in
                audioOutputMonitor.readOnlineNonVirtualInputDeviceUids()
            }
        )
        let udp = AudioUdpMediaEngine(localHostId: peerLink.localHostId)
        self.udpEngine = udp

        let createdRustRuntime: RustAudioSyncRuntime?
        let effectiveBackend: AudioEngineBackend
        if backend == .rustSyncV3 {
            do {
                let rt = try RustAudioSyncRuntime(
                    hostId: peerLink.localHostId,
                    hostName: peerLink.localHostName,
                    osTag: "macos"
                )
                let sysHandles = try rt.registerLocalEndpoint(
                    slot: RustAudioSyncRuntime.systemCaptureSlot,
                    isInput: true,
                    sampleRate: 48_000,
                    channels: 2,
                    initialHwLatencyUs: 5_000,
                    globalId: "\(rt.hostId)::sys-capture"
                )
                let micHandles = try rt.registerLocalEndpoint(
                    slot: RustAudioSyncRuntime.micCaptureSlot,
                    isInput: true,
                    sampleRate: 48_000,
                    channels: 1,
                    initialHwLatencyUs: CoreAudioLatencyProbe.probeDefaultInput()?.totalLatencyUs ?? 5_000,
                    globalId: "\(rt.hostId)::mic-capture"
                )
                self.processTapCapture.attachRustCaptureRing(sysHandles.captureRing)
                self.micCaptureEngine.attachRustMicCaptureRing(micHandles.captureRing)
                createdRustRuntime = rt
                effectiveBackend = .rustSyncV3
                AudioDiagnosticsLog.info(
                    "rustAudioSync runtime initialized hostId=\(rt.hostId) bundledAec3=\(rt.isBundledAec3Enabled)"
                )
            } catch {
                AudioDiagnosticsLog.error(
                    "rustAudioSync runtime init failed; falling back to legacy backend err=\(error)"
                )
                createdRustRuntime = nil
                effectiveBackend = .legacy
            }
        } else {
            createdRustRuntime = nil
            effectiveBackend = .legacy
        }

        self.audioBackend = effectiveBackend
        self.rustRuntime = createdRustRuntime
        self.pumpBox = PumpBox(
            audioBackend: effectiveBackend,
            rustRuntime: createdRustRuntime,
            processTapCapture: self.processTapCapture,
            udpEngine: udp,
            virtualMicBridge: self.virtualMicBridge,
            referenceMixer: self.referenceMixer,
            aecEngine: self.aecEngine
        )

        self.micCaptureEngine.aec = aecEngine
        let micBridge = self.virtualMicBridge
        let calibMicBox = self.pumpBox
        let levelBox = self.micLevelBox
        self.micCaptureEngine.onProcessedMicFrame = { monoPtr, frameCount in
            OSMemoryBarrier()
            guard calibMicBox.calibrationOnlyMicFlag.pointee == 0 else {
                levelBox.resetLocal()
                return
            }
            levelBox.ingestLocalFrame(monoPtr, frameCount: frameCount)
            _ = micBridge.writeMonoMicFrame(monoPtr, frameCount: frameCount)
            if frameCount == AudioUdpMediaEngine.micAudioFrameSamples {
                let buf = Array(UnsafeBufferPointer(start: monoPtr, count: frameCount))
                _ = udp.sendActiveMicFrame(mono480: buf)
            }
        }
        if let rt = createdRustRuntime {
            let calibBox = self.pumpBox
            self.micCaptureEngine.onRaw48kMicFrameForCalibration = { monoPtr, frameCount, captureMonoUs in
                OSMemoryBarrier()
                guard calibBox.calibrationActiveFlag.pointee != 0 else { return }
                try? rt.feedCalibrationCapture(
                    samples: monoPtr,
                    frameCount: frameCount,
                    captureMonoUs: captureMonoUs
                )
            }
        }
        self.micCaptureEngine.onDeviceInvalidated = { [weak self] deviceId in
            AudioDiagnosticsLog.warn("micCapture device invalidated deviceID=\(deviceId); triggering async catalog refresh")
            Task { @MainActor [weak self] in
                self?.audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: true)
            }
        }

        // H11: Bind UDP DTX heartbeat & decoded frame notifications directly to active sinks via pumpBox.lock
        // (leaf lock, zero MainActor hops, zero RT thread locks; decoded frames are already written to rings before callback).
        let dtxBox = self.pumpBox
        udp.onHeartbeatReceived = { key, _ in
            guard key.streamKind == .hostSystemAudio else { return }
            dtxBox.lock.lock()
            let peerHostId = dtxBox.peerHostIdByShortId[key.sourceHostShortId]
            let sinks = dtxBox.sinks
            dtxBox.lock.unlock()
            guard let peerHostId else { return }
            for sink in sinks {
                sink.setSourceDtxSleeping(sourceId: peerHostId, sleeping: true)
            }
        }
        udp.onFrameDecoded = { key, _, _ in
            dtxBox.signalWake()
            guard key.streamKind == .hostSystemAudio else { return }
            dtxBox.lock.lock()
            let peerHostId = dtxBox.peerHostIdByShortId[key.sourceHostShortId]
            let sinks = dtxBox.sinks
            dtxBox.lock.unlock()
            guard let peerHostId else { return }
            for sink in sinks {
                sink.setSourceDtxSleeping(sourceId: peerHostId, sleeping: false)
            }
        }
        udp.onMicFrameDecoded = { _, samples in
            levelBox.ingestRemoteRxFrame(samples)
        }
        udp.onUnknownPeerDatagram = { [weak self] sourceShortId in
            Task { @MainActor [weak self] in
                self?.maybeSelfHealMissingPeerSession(reason: String(format: "unknown_peer_udp(0x%08X)", sourceShortId))
            }
        }
        if let rt = createdRustRuntime {
            udp.onVerifiedDatagramReceived = { datagram, sourceShortId, streamKind, arrivalMonoUs in
                dtxBox.signalWake()
                guard streamKind == .hostSystemAudio else { return }
                dtxBox.lock.lock()
                let slots = dtxBox.rustRenderSlotsByPeerShortId[sourceShortId] ?? []
                dtxBox.lastActiveCodec = "pcm16"
                dtxBox.lock.unlock()
                for slot in slots {
                    try? rt.ingestRemotePacket(renderSlot: slot, bytes: datagram, nowMonoUs: arrivalMonoUs)
                }
            }
            udp.onRawMda2DatagramReceived = { datagram, sourceShortId, arrivalMonoUs in
                let codecLabel = (datagram.count >= 40 && (datagram[4] & 0x03) == 1) ? "opus" : "pcm16"
                dtxBox.lock.lock()
                let slots = dtxBox.rustRenderSlotsByPeerShortId[sourceShortId] ?? []
                dtxBox.lastActiveCodec = codecLabel
                dtxBox.lock.unlock()
                dtxBox.signalWake()
                for slot in slots {
                    try? rt.ingestRemotePacket(renderSlot: slot, bytes: datagram, nowMonoUs: arrivalMonoUs)
                }
            }
        }

        wireCallbacks()
        let initialEndpoints = audioOutputMonitor.cachedAllEndpoints
        let initialDefaultUid = audioOutputMonitor.cachedDefaultOutputDeviceUid
        if !initialEndpoints.isEmpty || initialDefaultUid != nil {
            hasCompletedInitialCatalogProbe = true
            refreshLocalCatalogAndState(
                broadcastToPeer: false,
                preloadedEndpoints: initialEndpoints,
                preloadedDefaultOutputUid: initialDefaultUid
            )
        } else {
            // 冷启尚未完成首次默认输出端点探测前，仅初始化 UI 状态，绝不因空目录误判 bypass=false 创建 CATap
            refreshLocalCatalogAndState(
                broadcastToPeer: false,
                preloadedEndpoints: initialEndpoints,
                preloadedDefaultOutputUid: initialDefaultUid
            )
        }
    }

    deinit {
        calibrationPollTimer?.invalidate()
        micLevelTimer?.setEventHandler {}
        micLevelTimer?.cancel()
        mediaProbeKeepaliveTimer?.setEventHandler {}
        mediaProbeKeepaliveTimer?.cancel()
        pendingZeroRxProbeRetryWorkItem?.cancel()
        for entry in pendingBluetoothMuteDebounce.values {
            entry.workItem.cancel()
        }
        telemetryHeartbeatTimer?.setEventHandler {}
        telemetryHeartbeatTimer?.cancel()
        backoffRetryTimer?.setEventHandler {}
        backoffRetryTimer?.cancel()
        postWakeRecheckWorkItem?.cancel()
        let workspaceCenter = NSWorkspace.shared.notificationCenter
        for token in wakeObservers {
            workspaceCenter.removeObserver(token)
        }
        pumpBox.stopFlag.pointee = 1
        pumpBox.calibrationActiveFlag.pointee = 0
        pumpBox.calibrationOnlyMicFlag.pointee = 0
        OSMemoryBarrier()
        pumpBox.signalWake()
        let sinksToStop = Array(localOutputSinks.values)
        let registry = halSinkRegistry
        let tap = processTapCapture
        let mic = micCaptureEngine
        let vmic = virtualMicBridge
        let udp = udpEngine
        let rustRt = rustRuntime
        let threadBox = UncheckedSendableThreadBox(thread: pumpThread)
        _ = halExecutor.shutdownAsync {
            Self.drainAudioPumpThread(threadBox.thread)
            tap.attachRustCaptureRing(nil)
            mic.attachRustMicCaptureRing(nil)
            tap.stop()
            mic.stop()
            vmic.stop()
            for sink in sinksToStop {
                sink.detachRustRenderContext()
                registry.stopAndRemove(sink)
            }
            registry.stopAndRemoveAll()
            udp.stop()
            rustRt?.shutdown()
        }
    }

    // MARK: Lifecycle

    func start() {
        _ = halExecutor.reopen()
        installWakeObserversIfNeeded()
        startTelemetryHeartbeatTimerIfNeeded()
        AudioDiagnosticsLog.info("coordinator start (hostId=\(localHostId))")
        let reconciler = defaultInputReconciler
        hardwareControlQueue.async {
            let outcome = reconciler.recoverFromCrashIfNeeded()
            if outcome != .unchanged {
                AudioDiagnosticsLog.info("defaultInput crash recovery on start -> \(outcome)")
            }
        }
        let preloaded = audioOutputMonitor.cachedAllEndpoints
        let preloadedDefault = audioOutputMonitor.cachedDefaultOutputDeviceUid
        if !preloaded.isEmpty || preloadedDefault != nil {
            hasCompletedInitialCatalogProbe = true
            refreshLocalCatalogAndState(
                broadcastToPeer: false,
                preloadedEndpoints: preloaded,
                preloadedDefaultOutputUid: preloadedDefault
            )
        }
        audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: true) { [weak self] allRaw, defaultUid in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let wasUnprobed = !self.hasCompletedInitialCatalogProbe
                self.hasCompletedInitialCatalogProbe = true
                if wasUnprobed {
                    self.refreshLocalCatalogAndState(
                        broadcastToPeer: self.peerLink?.isConnected == true,
                        preloadedEndpoints: allRaw,
                        preloadedDefaultOutputUid: defaultUid
                    )
                }
            }
        }
        if peerLink?.isConnected == true {
            handlePeerConnected()
        }
    }

    func stop() {
        AudioDiagnosticsLog.info("coordinator stop")
        peerSessionGeneration &+= 1
        activeConnectedPeerHostId = nil
        diagTimer?.invalidate()
        diagTimer = nil
        calibrationPollTimer?.invalidate()
        calibrationPollTimer = nil
        calibrationStartedAt = nil
        calibratingOutputGlobalId = nil
        pendingChirpOutputGlobalId = nil
        calibrationStatus = "idle"
        syncHint = ""
        cancelMicLevelTimer()
        micLevelBox.resetLocal()
        micLevelBox.resetRemoteRx()
        remotePeerDiagMicLevelPermille = 0
        micLevelTxGate.reset()
        _ = micLevelUiThrottle.reset()
        micLevel = 0.0
        cancelMediaProbeKeepaliveTimer()
        cancelPendingZeroRxProbeRetry()
        lastZeroRxProbeRetryUptime = 0
        lastWantRemoteSystemAudio = false
        cancelAllBluetoothMuteDebounces()
        lastWasDirectHardwareBypass = true
        lastManagedActiveOsHardwareGlobalIds.removeAll()
        cancelTelemetryHeartbeatTimer()
        lastTelemetryHeartbeatSnapshot = nil
        lastLoggedRoutingSummary = nil
        lastLoggedDisplaySpeakerTopoDiagSummary = nil
        subscriptionLogDedup.reset()
        cancelBackoffRetryTimer()
        removeWakeObservers()
        lastDispatchedTopologySignature = nil
        lastDispatchedGeneration = 0
        halReconcileInFlightGeneration = nil
        lastTrackedBackoffKeys.removeAll()
        bluetoothProfileTransitionGuard.reset()
        lastDesiredLocalMicDeviceUid = nil
        topologyTransferTracker.reset()

        for item in pendingThrottleWorkItems.values {
            item.cancel()
        }
        pendingThrottleWorkItems.removeAll()
        pendingThrottleMutations.removeAll()
        pendingHudTrailingWorkItem?.cancel()
        pendingHudTrailingWorkItem = nil
        hudPresentThrottle.reset()
        seenRemoteVolumeEvents.removeAll()

        let threadBox = UncheckedSendableThreadBox(thread: detachAudioPumpThreadForAsyncStop())
        detachRemoteAecRefRing()
        detachRemoteMicRing()
        let sinksToStop = Array(localOutputSinks.values)
        for (id, sink) in localOutputSinks {
            detachRemoteRing(forOutputGlobalId: id, sink: sink)
        }
        localOutputSinks.removeAll()
        retiredSinkUnderrunCount = 0
        rustOutputSlotsByGlobalId.removeAll()
        inFlightSinkStartsByGlobalId.removeAll()
        sinkRemoteAttachments.removeAll()
        degradedOutputGlobalIds.removeAll()
        failureBackoff.resetAll()
        pumpBox.calibrationActiveFlag.pointee = 0
        pumpBox.calibrationOnlyMicFlag.pointee = 0
        OSMemoryBarrier()
        pumpBox.lock.lock()
        pumpBox.sinks = []
        pumpBox.peerHostIdByShortId = [:]
        pumpBox.localHostFeedRings = []
        pumpBox.rustLocalRenderSlotMask = 0
        pumpBox.rustRenderSlotsByPeerShortId = [:]
        pumpBox.aecEnabled = false
        pumpBox.remoteAecRefRing = nil
        pumpBox.remotePeerAecWeight = 0.0
        pumpBox.remoteLocalHostAecWeight = 0.0
        pumpBox.remoteMicRing = nil
        pumpBox.lastActiveCodec = "idle"
        pumpBox.lock.unlock()
        pumpBox.signalWake()
        aecEngine.setEngaged(false)

        let registry = halSinkRegistry
        let tap = processTapCapture
        let mic = micCaptureEngine
        let vmic = virtualMicBridge
        let udp = udpEngine
        let rustRt = rustRuntime
        let stopHostId = localHostId
        _ = halExecutor.shutdownAsync {
            Self.drainAudioPumpThread(threadBox.thread)
            tap.stop()
            mic.stop()
            vmic.stop()
            for sink in sinksToStop {
                sink.detachRustRenderContext()
                registry.stopAndRemove(sink)
                let gId = AudioEndpointDescriptor.makeGlobalId(hostId: stopHostId, platformUid: sink.deviceUid)
                rustRt?.releaseOutputEndpointSlot(globalId: gId)
            }
            registry.stopAndRemoveAll()
            udp.stop()
        }

        // 应用退出（applicationWillTerminate -> audioMixer.stop()）前同步还原原始默认输入设备，绝不遗留 BlackHole。
        // 锁序铁律：hardwareControlQueue 永不反向 sync 回 MainActor，此处同步等待零死锁风险。
        let reconciler = defaultInputReconciler
        hardwareControlQueue.sync {
            let outcome = reconciler.restoreOriginalIfTakenOver()
            if outcome != .unchanged {
                AudioDiagnosticsLog.info("defaultInput restored synchronously on stop -> \(outcome)")
            }
        }
    }

    // MARK: Phase 1 Rust Sync Acoustic Offset, Latency & Log-Chirp Calibration APIs

    private static let userAcousticOffsetKeyPrefix = "com.midisplay.audio.userAcousticOffsetMs."

    func userAcousticOffsetMs(for outputGlobalId: String) -> Double {
        UserDefaults.standard.double(forKey: Self.userAcousticOffsetKeyPrefix + outputGlobalId)
    }

    func probedHwLatencyUs(for outputGlobalId: String) -> UInt32 {
        probedHwLatencyUsByGlobalId[outputGlobalId] ?? 0
    }

    /// 设置并持久化输出端点的用户手动声学延迟微调（毫秒，±250 ms），并实时同步到 Rust 渲染引擎。
    func setUserAcousticOffsetMs(outputGlobalId: String, offsetMs: Double) {
        let clamped = max(-250.0, min(250.0, offsetMs.isFinite ? offsetMs : 0.0))
        UserDefaults.standard.set(clamped, forKey: Self.userAcousticOffsetKeyPrefix + outputGlobalId)
        guard let rustRuntime,
              let slot = rustOutputSlotsByGlobalId[outputGlobalId] ?? rustRuntime.outputSlot(forGlobalId: outputGlobalId) else {
            return
        }
        do {
            try rustRuntime.setUserAcousticOffsetMs(endpointSlot: slot, offsetMs: clamped)
            AudioDiagnosticsLog.info(
                String(format: "rustAudioSync userOffset applied globalId=%@ slot=%u offsetMs=%.1f", outputGlobalId, slot, clamped)
            )
        } catch {
            AudioDiagnosticsLog.warn("rustAudioSync setUserAcousticOffsetMs failed globalId=\(outputGlobalId) err=\(error)")
        }
    }

    /// 在指定本地输出端点上启动 20 ms Log-Chirp 声学延迟自动标定。
    func startAcousticChirpCalibration(outputGlobalId: String) throws {
        guard let rustRuntime else {
            throw RustAudioSyncError.notInitialized
        }
        guard let slot = rustOutputSlotsByGlobalId[outputGlobalId] ?? rustRuntime.outputSlot(forGlobalId: outputGlobalId) else {
            throw RustAudioSyncError.invalidArgument("output \(outputGlobalId) is not registered in Rust runtime")
        }
        try rustRuntime.startChirpCalibration(renderSlot: slot)
        pumpBox.calibrationActiveFlag.pointee = 1
        OSMemoryBarrier()
        AudioDiagnosticsLog.info("rustAudioSync chirp calibration started globalId=\(outputGlobalId) slot=\(slot)")
    }

    /// 轮询 20 ms Log-Chirp 声学标定结果；结束（成功或失败）时自动停用麦克风标定旁路。
    func pollAcousticChirpCalibration() -> RustCalibrationPollResult {
        guard let rustRuntime else {
            pumpBox.calibrationActiveFlag.pointee = 0
            pumpBox.calibrationOnlyMicFlag.pointee = 0
            OSMemoryBarrier()
            return .failed
        }
        let result = rustRuntime.pollCalibrationResult()
        switch result {
        case .inProgress:
            break
        case .completed, .failed:
            pumpBox.calibrationActiveFlag.pointee = 0
            pumpBox.calibrationOnlyMicFlag.pointee = 0
            OSMemoryBarrier()
        }
        return result
    }

    // MARK: GPUI & Core Snapshot Telemetry APIs

    func readCoreSnapshotPod() -> MdCoreSnapshotPod? {
        try? rustRuntime?.readSnapshotPod()
    }

    func currentSyncTelemetry() -> AudioSyncTelemetrySnapshot {
        let pod = readCoreSnapshotPod()
        let backendLabel = (audioBackend == .rustSyncV3) ? "rustSyncV3" : "legacy"
        let mode: String
        if isDirectHardwareBypass {
            mode = "bypass"
        } else if audioBackend == .rustSyncV3 {
            mode = ((pod?.header.audio_sync_group_active ?? 0) != 0) ? "sync" : "solo"
        } else {
            var outputsPerSource: [String: Int] = [:]
            for row in outputs where row.isOnline
                && !row.isSuspendedByDisconnect
                && !row.muted
                && row.volume > 0
                && !row.routedHostIds.isEmpty {
                for hostId in row.routedHostIds {
                    outputsPerSource[hostId, default: 0] += 1
                }
            }
            mode = ((outputsPerSource.values.max() ?? 0) >= 2) ? "sync" : "solo"
        }

        let codec: String
        if isDirectHardwareBypass {
            codec = "idle"
        } else {
            pumpBox.lock.lock()
            let observedCodec = pumpBox.lastActiveCodec
            pumpBox.lock.unlock()
            if observedCodec != "idle" {
                codec = observedCodec
            } else if processTapCapture.isRunning || !localOutputSinks.isEmpty {
                codec = "pcm16"
            } else {
                codec = "idle"
            }
        }

        let clockSynced: Bool
        let clockOffsetUs: Int64
        if let link = peerLink, link.isConnected {
            let peerClock = link.clockSyncSnapshot
            clockSynced = peerClock.isSynchronized || !mediaClockPeers.isEmpty
            clockOffsetUs = peerClock.isSynchronized ? peerClock.peerMinusLocalOffsetUs : 0
        } else {
            clockSynced = false
            clockOffsetUs = 0
        }

        return AudioSyncTelemetrySnapshot(
            backend: backendLabel,
            mode: mode,
            codec: codec,
            secure: udpEngine.hasActiveSecureMedia,
            clockSynced: clockSynced,
            clockOffsetUs: clockOffsetUs,
            syncErrorUs: !isDirectHardwareBypass ? (pod?.header.worst_audio_sync_err_us ?? 0) : 0,
            calibration: calibrationStatus,
            hint: syncHint
        )
    }

    /// GPUI 宿主触发 20 ms Log-Chirp 声学延迟标定：
    /// - 若当前处于 `DirectHardwareBypass` 或目标 `renderSlot` 尚未注册，则先强制切换至 Managed 模式、缓存 `pendingChirpOutputGlobalId`
    ///   并临时借用本机内置麦/首台非虚拟物理麦，待 `commitStartedLocalOutputSink` 注册槽位后立即触发 `rt.startChirpCalibration(renderSlot:)`；
    /// - 标定完成或超时后自动停采临时麦、持久化保存校准偏移并恢复原管线模式。
    @MainActor
    func triggerAcousticChirpCalibration(outputGlobalId: String?) {
        calibrationPollTimer?.invalidate()
        calibrationPollTimer = nil
        calibrationStartedAt = nil
        calibratingOutputGlobalId = nil
        pendingChirpOutputGlobalId = nil
        syncHint = ""
        pumpBox.calibrationActiveFlag.pointee = 0
        pumpBox.calibrationOnlyMicFlag.pointee = 0
        OSMemoryBarrier()

        guard rustRuntime != nil else {
            reconcileAudioPipeline()
            calibrationStatus = "failed"
            syncHint = "需启用同步引擎"
            objectWillChange.send()
            return
        }

        let defaultGlobalId = audioOutputMonitor.cachedDefaultOutputDeviceUid.map {
            AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: $0)
        }
        let resolvedOutputId: String? = {
            if let explicit = outputGlobalId?.trimmingCharacters(in: .whitespacesAndNewlines),
               !explicit.isEmpty {
                return explicit
            }
            if !focusedOutputId.isEmpty,
               outputs.contains(where: { $0.globalId == focusedOutputId && $0.isLocal && $0.isOnline }) {
                return focusedOutputId
            }
            if let defaultGlobalId,
               outputs.contains(where: { $0.globalId == defaultGlobalId && $0.isLocal && $0.isOnline }) {
                return defaultGlobalId
            }
            if let activeLocal = outputs.first(where: { $0.isLocal && $0.isOnline && !$0.muted && !$0.routedHostIds.isEmpty }) {
                return activeLocal.globalId
            }
            return outputs.first(where: { $0.isLocal && $0.isOnline })?.globalId
        }()

        guard let targetId = resolvedOutputId else {
            reconcileAudioPipeline()
            calibrationStatus = "failed"
            syncHint = "无可用本机输出"
            objectWillChange.send()
            return
        }

        guard CalibrationMicPlanSelector.selectLocalMicForCalibration(
            activeMicGlobalId: mixerState.activeMicGlobalId,
            activeMicAlreadyCapturingNormally: false,
            catalog: allEndpointsCatalog,
            localEndpoints: localEndpointsRaw,
            localHostId: localHostId
        ) != nil else {
            reconcileAudioPipeline()
            calibrationStatus = "failed"
            syncHint = "无可用本机麦克风"
            objectWillChange.send()
            return
        }

        calibratingOutputGlobalId = targetId
        calibrationStatus = "running"
        calibrationStartedAt = Date()
        pumpBox.calibrationActiveFlag.pointee = 1
        OSMemoryBarrier()

        let hasLiveSinkAndSlot: Bool = {
            guard localOutputSinks[targetId] != nil, let rt = rustRuntime else { return false }
            return (rustOutputSlotsByGlobalId[targetId] ?? rt.outputSlot(forGlobalId: targetId)) != nil
        }()

        if hasLiveSinkAndSlot {
            do {
                try startAcousticChirpCalibration(outputGlobalId: targetId)
            } catch {
                AudioDiagnosticsLog.warn("rustAudioSync triggerAcousticChirpCalibration failed globalId=\(targetId) err=\(error)")
                calibratingOutputGlobalId = nil
                pendingChirpOutputGlobalId = nil
                pumpBox.calibrationActiveFlag.pointee = 0
                pumpBox.calibrationOnlyMicFlag.pointee = 0
                OSMemoryBarrier()
                reconcileAudioPipeline()
                calibrationStatus = "failed"
                objectWillChange.send()
                return
            }
        } else {
            pendingChirpOutputGlobalId = targetId
            AudioDiagnosticsLog.info("rustAudioSync deferring chirp calibration until sink slot commits globalId=\(targetId)")
        }

        reconcileAudioPipeline(forceHalReconcile: true)
        objectWillChange.send()

        let timer = Timer(timeInterval: 0.15, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.stepAcousticChirpCalibrationPoll()
            }
        }
        timer.tolerance = 0.05
        RunLoop.main.add(timer, forMode: .common)
        calibrationPollTimer = timer
    }

    private func stepAcousticChirpCalibrationPoll() {
        if pendingChirpOutputGlobalId != nil {
            if let started = calibrationStartedAt, Date().timeIntervalSince(started) >= 4.0 {
                calibrationPollTimer?.invalidate()
                calibrationPollTimer = nil
                calibrationStartedAt = nil
                calibratingOutputGlobalId = nil
                pendingChirpOutputGlobalId = nil
                pumpBox.calibrationActiveFlag.pointee = 0
                pumpBox.calibrationOnlyMicFlag.pointee = 0
                OSMemoryBarrier()
                reconcileAudioPipeline(forceHalReconcile: true)
                calibrationStatus = "failed"
                objectWillChange.send()
            }
            return
        }

        let result = pollAcousticChirpCalibration()
        switch result {
        case .inProgress:
            if let started = calibrationStartedAt, Date().timeIntervalSince(started) >= 4.0 {
                calibrationPollTimer?.invalidate()
                calibrationPollTimer = nil
                calibrationStartedAt = nil
                calibratingOutputGlobalId = nil
                pendingChirpOutputGlobalId = nil
                pumpBox.calibrationActiveFlag.pointee = 0
                pumpBox.calibrationOnlyMicFlag.pointee = 0
                OSMemoryBarrier()
                reconcileAudioPipeline(forceHalReconcile: true)
                calibrationStatus = "failed"
                objectWillChange.send()
            }
        case .completed(let delayUs, _):
            calibrationPollTimer?.invalidate()
            calibrationPollTimer = nil
            calibrationStartedAt = nil
            let targetId = calibratingOutputGlobalId
            calibratingOutputGlobalId = nil
            pendingChirpOutputGlobalId = nil
            pumpBox.calibrationActiveFlag.pointee = 0
            pumpBox.calibrationOnlyMicFlag.pointee = 0
            OSMemoryBarrier()
            let delayMs = Double(delayUs) / 1000.0
            if let targetId {
                setUserAcousticOffsetMs(outputGlobalId: targetId, offsetMs: delayMs)
            }
            reconcileAudioPipeline(forceHalReconcile: true)
            calibrationStatus = String(format: "ok:%+.1fms", delayMs)
            syncHint = ""
            objectWillChange.send()
        case .failed:
            calibrationPollTimer?.invalidate()
            calibrationPollTimer = nil
            calibrationStartedAt = nil
            calibratingOutputGlobalId = nil
            pendingChirpOutputGlobalId = nil
            pumpBox.calibrationActiveFlag.pointee = 0
            pumpBox.calibrationOnlyMicFlag.pointee = 0
            OSMemoryBarrier()
            reconcileAudioPipeline(forceHalReconcile: true)
            calibrationStatus = "failed"
            objectWillChange.send()
        }
    }

    func rescanVirtualMic() {
        AudioDiagnosticsLog.info("virtualMicBridge manual rescan requested")
        audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: false) { [weak self] allRaw, defaultUid in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let status = self.virtualMicBridge.rescan(endpoints: allRaw, restartIfNeeded: false)
                self.virtualMicStatus = status
                if case .available(_, let uid, _) = status {
                    _ = self.failureBackoff.reset(key: Self.virtualMicBackoffKey(uid))
                }
                self.refreshLocalCatalogAndState(
                    broadcastToPeer: true,
                    preloadedEndpoints: allRaw,
                    preloadedDefaultOutputUid: defaultUid
                )
            }
        }
    }

    func refreshDisplaysBinding() {
        refreshLocalCatalogAndState(
            broadcastToPeer: true,
            preloadedEndpoints: audioOutputMonitor.cachedAllEndpoints,
            preloadedDefaultOutputUid: audioOutputMonitor.cachedDefaultOutputDeviceUid
        )
    }

    // MARK: Wiring Callbacks

    private func wireCallbacks() {
        audioOutputMonitor.onCatalogChange = { [weak self] _ in
            guard let self else { return }
            let allRaw = self.audioOutputMonitor.cachedAllEndpoints
            let defaultUid = self.audioOutputMonitor.cachedDefaultOutputDeviceUid
            Task { @MainActor [weak self] in
                self?.refreshLocalCatalogAndState(
                    broadcastToPeer: true,
                    preloadedEndpoints: allRaw,
                    preloadedDefaultOutputUid: defaultUid
                )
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

        audioOutputMonitor.onExternalHardwareInputVolumeChange = { [weak self] deviceUid, volumePercent, isMuted in
            Task { @MainActor [weak self] in
                self?.handleExternalHardwareInputVolumeChange(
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

        peerLink?.onAudioPeerEndpointChanged = { [weak self] in
            self?.handlePeerEndpointChanged()
        }

        peerLink?.onAudioPhysicalTopologyChanged = { [weak self] in
            self?.reconcilePhysicalTopologyAudio()
        }
    }

    // MARK: Physical Topology Audio Normalization & Single-Writer Route Transfer

    private func currentResolvedPhysicalTopology() -> ResolvedPhysicalTopology? {
        guard let peerLink else { return nil }
        guard peerLink.localTopology != nil || peerLink.peerTopology != nil else { return nil }
        let activeLocalPhysicalCount = systemDisplaysProvider().filter { $0.isPhysical && $0.isActive }.count
        return peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)
    }

    func reconcilePhysicalTopologyAudio() {
        guard let resolved = currentResolvedPhysicalTopology() else {
            publishViewState()
            return
        }
        let plan = topologyTransferTracker.reconcile(
            resolved: resolved,
            catalog: allEndpointsCatalog,
            localHostId: localHostId,
            effectiveRoutedHosts: { [weak self] gid in
                self?.effectiveRoutedHosts(for: gid) ?? []
            },
            focusedOutputId: focusedOutputId,
            now: Date()
        )

        var stateChanged = false
        var didResetBackoff = false

        // 1. 旧主机自动去活：仅清空路由并停止 AUHAL sink，铁律严禁对共享物理显示器调用 BLE/ADB/DDC 硬件静音
        for deact in plan.localDeactivations {
            let stamp = nextStamp()
            AudioMixerStateReducer.disconnectAllOutputRoutes(
                state: &mixerState,
                outputGlobalId: deact.outputGlobalId,
                nowStamp: stamp
            )
            sendOutputRouteMutationImmediately(
                outputGlobalId: deact.outputGlobalId,
                routedHostIds: [],
                stamp: stamp
            )
            stateChanged = true
            AudioDiagnosticsLog.info(
                "topology audio deactivated local display speaker globalId=\(deact.outputGlobalId) ep=\(deact.endpointKey) clearedRoutes=\(deact.savedRoutedHostIds) (hwMuteSkipped=true)"
            )
        }

        // 2. 新主机单写者立即承接（新端点已在线）
        for transfer in plan.immediateTransfers {
            let stamp = nextStamp()
            mixerState.outputRoutes[transfer.outputGlobalId] = transfer.routedHostIds
            mixerState.outputRouteStamps[transfer.outputGlobalId] = stamp
            if transfer.wasFocused {
                focusedOutputId = transfer.outputGlobalId
            }
            if !transfer.routedHostIds.isEmpty {
                if resetOutputBackoffIfNeeded(forGlobalId: transfer.outputGlobalId) {
                    didResetBackoff = true
                }
                if let st = mixerState.outputDevices[transfer.outputGlobalId], !st.muted {
                    applyOutputGainAndMute(globalId: transfer.outputGlobalId, state: st)
                }
            }
            sendOutputRouteMutationImmediately(
                outputGlobalId: transfer.outputGlobalId,
                routedHostIds: transfer.routedHostIds,
                stamp: stamp
            )
            stateChanged = true
            AudioDiagnosticsLog.info(
                "topology audio transferred immediately globalId=\(transfer.outputGlobalId) ep=\(transfer.targetEndpointKey) routes=\(transfer.routedHostIds) wasFocused=\(transfer.wasFocused)"
            )
        }

        for pending in plan.queuedPendingTransfers {
            AudioDiagnosticsLog.info(
                "topology audio queued 10s hotplug transfer targetEp=\(pending.targetEndpointKey) routes=\(pending.routedHostIds.sorted()) wasFocused=\(pending.wasFocused)"
            )
        }

        publishViewState()
        if hasCompletedInitialCatalogProbe {
            reconcileAudioPipeline(forceHalReconcile: didResetBackoff || stateChanged)
        }
    }

    // MARK: Column 1 Actions (Microphone)

    func micState(for globalId: String) -> VolumeMuteState {
        mixerState.micStates[globalId] ?? VolumeMuteState(
            volume: AudioMixerStateReducer.micDefaultVolume,
            preMuteVolume: AudioMixerStateReducer.micDefaultVolume,
            muted: false
        )
    }

    func selectActiveMic(globalId: String) {
        if let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && $0.isInput }) {
            _ = failureBackoff.reset(key: Self.micBackoffKey(desc.platformUid))
        }
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.selectActiveMic(
            state: &mixerState,
            globalId: globalId,
            nowStamp: stamp
        )
        micRevealed = result.micRevealed
        focusedMicGlobalId = globalId
        publishViewState()
        applyLocalMicGainAndSoftwareMute()
        reconcileLocalDefaultInputDevice()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    /// 独立按 `globalId` 翻转任意麦克风预设静音态（绝不改变 `activeMicGlobalId` 或 `micReceivers`，绝不对物理麦写 OS 硬件静音）。
    func toggleMicMute(globalId: String) {
        if let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && $0.isInput }) {
            _ = failureBackoff.reset(key: Self.micBackoffKey(desc.platformUid))
            if desc.hostId == localHostId && globalId == mixerState.activeMicGlobalId {
                armBluetoothProfileGuardIfNeeded(micUid: desc.platformUid)
            }
        }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.toggleMicPresetMute(
            state: &mixerState,
            micGlobalId: globalId,
            nowStamp: stamp
        )
        publishViewState()
        if globalId == mixerState.activeMicGlobalId {
            applyLocalMicGainAndSoftwareMute()
            reconcileLocalDefaultInputDevice()
            reconcileAudioPipeline()
        }
        sendTileMutationImmediately(
            entityKind: "mic",
            entityId: globalId,
            state: updated
        )
    }

    /// 独立按 `globalId` 设定任意麦克风预设音量（绝不改变 `activeMicGlobalId` 或 `micReceivers`）。
    func setMicVolume(globalId: String, volume: Int) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setMicPresetVolume(
            state: &mixerState,
            micGlobalId: globalId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        if globalId == mixerState.activeMicGlobalId {
            applyLocalMicGainAndSoftwareMute()
            reconcileLocalDefaultInputDevice()
            reconcileAudioPipeline()
        }
        flushThrottledMutation(entityKind: "mic", entityId: globalId, state: updated)
    }

    func toggleActiveMicMute() {
        guard let micId = mixerState.activeMicGlobalId else { return }
        toggleMicMute(globalId: micId)
    }

    func previewActiveMicVolume(_ volume: Int) {
        guard let micId = mixerState.activeMicGlobalId else { return }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setMicPresetVolume(
            state: &mixerState,
            micGlobalId: micId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        let swGainPct = activeLocalMicSupportsHardwareInputVolume ? 100 : updated.volume
        micCaptureEngine.setSoftwareGain(volumePercent: swGainPct, globalMuted: updated.muted)
        scheduleThrottledMicApply(entityId: micId, state: updated)
    }

    func commitActiveMicVolume(_ volume: Int) {
        guard let micId = mixerState.activeMicGlobalId else { return }
        setMicVolume(globalId: micId, volume: volume)
    }

    /// 单激活麦排他路由开关：支持对任意麦点 `+` 直达目标主机，远端麦给本机且缺虚拟声卡时拒绝置位并提示安装 BlackHole。
    func toggleMicReceiver(micGlobalId: String, hostId: String) {
        guard let micDesc = allEndpointsCatalog.first(where: {
            $0.globalId == micGlobalId && $0.isInput && $0.isOnline
        }) else {
            return
        }

        let isEnablingLocalForRemoteMic: Bool = {
            guard micDesc.hostId != localHostId, hostId == localHostId else { return false }
            if mixerState.activeMicGlobalId != micGlobalId {
                return true
            }
            return !AudioMixerStateReducer.resolveMicReceiveEnabled(
                micReceivers: mixerState.micReceivers,
                hostId: hostId
            )
        }()

        if isEnablingLocalForRemoteMic && !virtualMicBridge.status.isAvailable {
            focusedMicGlobalId = micGlobalId
            micHint = "需安装 BlackHole 虚拟声卡"
            AudioDiagnosticsLog.warn(
                "rejected local Mac receiver for remote mic (\(micGlobalId)): virtual loopback driver not installed"
            )
            publishViewState()
            objectWillChange.send()
            return
        }

        micHint = ""
        if micDesc.hostId == localHostId {
            _ = failureBackoff.reset(key: Self.micBackoffKey(micDesc.platformUid))
            armBluetoothProfileGuardIfNeeded(micUid: micDesc.platformUid)
        }
        if let prevId = mixerState.activeMicGlobalId,
           prevId != micGlobalId,
           let prevDesc = allEndpointsCatalog.first(where: { $0.globalId == prevId && $0.isInput && $0.hostId == localHostId }) {
            armBluetoothProfileGuardIfNeeded(micUid: prevDesc.platformUid)
        }

        let stamp = nextStamp()
        _ = AudioMixerStateReducer.activateMicRoute(
            state: &mixerState,
            micGlobalId: micGlobalId,
            hostId: hostId,
            nowStamp: stamp
        )
        focusedMicGlobalId = micGlobalId
        publishViewState()
        applyLocalMicGainAndSoftwareMute()
        reconcileLocalDefaultInputDevice()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    func toggleMicReceiver(hostId: String) {
        guard let micId = mixerState.activeMicGlobalId else { return }
        toggleMicReceiver(micGlobalId: micId, hostId: hostId)
    }

    // MARK: Column 2 Actions (Host Audio Sources)

    func toggleHostMute(
        hostId: String,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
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
        if showHud {
            presentVolumeHudForSliderControl(
                .host(hostId: hostId),
                targetDisplayId: hudDisplayId,
                force: true
            )
        }
    }

    func previewHostVolume(
        hostId: String,
        volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .host,
            entityId: hostId,
            volume: max(1, volume),
            nowStamp: stamp
        )
        publishViewState()
        applyDigitalGainsToLocalSinks()
        scheduleThrottledMutation(entityKind: "host", entityId: hostId, state: updated)
        if showHud {
            presentVolumeHudForSliderControl(
                .host(hostId: hostId),
                targetDisplayId: hudDisplayId,
                force: false
            )
        }
    }

    func commitHostVolume(
        hostId: String,
        volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .host,
            entityId: hostId,
            volume: max(1, volume),
            nowStamp: stamp
        )
        publishViewState()
        reconcileAudioPipeline()
        flushThrottledMutation(entityKind: "host", entityId: hostId, state: updated)
        if showHud {
            presentVolumeHudForSliderControl(
                .host(hostId: hostId),
                targetDisplayId: hudDisplayId,
                force: false
            )
        }
    }

    func toggleAllHostSources() {
        var targetHostIds = Set(mixerState.hostSources.keys)
        for host in hosts {
            targetHostIds.insert(host.hostId)
        }
        for hostId in currentOnlineHostIds() {
            targetHostIds.insert(hostId)
        }
        let hostVolumeById = Dictionary(uniqueKeysWithValues: hosts.map { ($0.hostId, $0.volume) })
        for hostId in targetHostIds.sorted() {
            let stamp = nextStamp()
            let fallbackVol = hostVolumeById[hostId] ?? AudioMixerStateReducer.hostDefaultVolume
            let existing = mixerState.hostSources[hostId] ?? VolumeMuteState(
                volume: fallbackVol,
                preMuteVolume: fallbackVol > 0 ? fallbackVol : AudioMixerStateReducer.hostDefaultVolume,
                muted: false,
                stamp: .zero
            )
            var normalized = AudioMixerStateReducer.normalizeHostState(existing)
            normalized.stamp = stamp
            mixerState.hostSources[hostId] = normalized
        }
        publishViewState()
        reconcileAudioPipeline()
        broadcastFullMixerState()
    }

    // MARK: Column 3 Actions (Output Devices)

    func beginOutputDrag() {
        // 发声设备列表按物理连接归属永久固定排序，拖动时无需锁定重排
    }

    func endOutputDrag() {
        publishViewState()
    }

    func toggleOutputMute(
        globalId: String,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        if let idx = allEndpointsCatalog.firstIndex(where: { $0.globalId == globalId }),
           allEndpointsCatalog[idx].isSuspendedByDisconnect && !allEndpointsCatalog[idx].isOnline {
            return
        }
        let didResetBackoff = resetOutputBackoffIfNeeded(forGlobalId: globalId)
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.toggleMute(
            state: &mixerState,
            category: .output,
            entityId: globalId,
            nowStamp: stamp
        )
        applyOutputGainAndMute(globalId: globalId, state: updated)
        publishViewState()
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff && !updated.muted)
        sendTileMutationImmediately(entityKind: "output", entityId: globalId, state: updated)
        if showHud {
            presentVolumeHudForSliderControl(
                .output(outputGlobalId: globalId),
                targetDisplayId: hudDisplayId,
                force: true
            )
        }
    }

    func previewOutputVolume(
        globalId: String,
        volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        beginOutputDrag()
        cancelBluetoothMuteDebounce(forGlobalId: globalId)
        var didResetBackoff = false
        if volume > 0 {
            didResetBackoff = resetOutputBackoffIfNeeded(forGlobalId: globalId)
        }
        let stamp = nextStamp()
        let updated = AudioMixerStateReducer.setVolume(
            state: &mixerState,
            category: .output,
            entityId: globalId,
            volume: volume,
            nowStamp: stamp
        )
        publishViewState()
        if didResetBackoff && !updated.muted {
            reconcileAudioPipeline(forceHalReconcile: true)
        }
        scheduleThrottledOutputApply(globalId: globalId, state: updated)
        if showHud {
            presentVolumeHudForSliderControl(
                .output(outputGlobalId: globalId),
                targetDisplayId: hudDisplayId,
                force: false
            )
        }
    }

    func commitOutputVolume(
        globalId: String,
        volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let didResetBackoff = volume > 0 ? resetOutputBackoffIfNeeded(forGlobalId: globalId) : false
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
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff && !updated.muted)
        flushThrottledMutation(entityKind: "output", entityId: globalId, state: updated)
        if showHud {
            presentVolumeHudForSliderControl(
                .output(outputGlobalId: globalId),
                targetDisplayId: hudDisplayId,
                force: false
            )
        }
    }

    // MARK: Collapsed Router Read-Only Summaries & Master Volume Actions

    private var collapsedMasterTargetSummary: AudioCollapsedMasterVolumeMath.MasterTargetSummary {
        let candidates = outputs.map { row in
            AudioCollapsedMasterVolumeMath.MasterOutputCandidate(
                globalId: row.globalId,
                displayName: row.displayName,
                volume: row.volume,
                muted: row.muted,
                isOnline: row.isOnline,
                isSuspendedByDisconnect: row.isSuspendedByDisconnect,
                hasEffectiveRoutes: !row.routedHostIds.isEmpty,
                isFocused: !focusedOutputId.isEmpty && row.globalId == focusedOutputId,
                isDefaultSystemOutput: row.isDefaultSystemOutput,
                isLocal: row.isLocal
            )
        }
        return AudioCollapsedMasterVolumeMath.summarizeTarget(outputs: candidates)
    }

    var collapsedMasterSummary: AudioCollapsedMasterVolumeMath.MasterVolumeSummary {
        let summary = collapsedMasterTargetSummary
        return AudioCollapsedMasterVolumeMath.MasterVolumeSummary(
            volume: summary.volume,
            muted: summary.muted,
            activeOutputCount: summary.hasActiveOutputs ? summary.targetIds.count : 0,
            hasActiveOutputs: summary.hasActiveOutputs
        )
    }

    var collapsedMasterTargetTitle: String {
        collapsedMasterTargetSummary.title
    }

    func isMicActivelyCapturing(_ globalId: String) -> Bool {
        globalId == activeMicGlobalId && !micMuted && hosts.contains(where: \.receivesActiveMic)
    }

    func beginMasterVolumeDrag() {
        let routed = routedOnlineOutputRows
        if !routed.isEmpty {
            masterDragStartVolumes = Dictionary(uniqueKeysWithValues: routed.map { ($0.globalId, $0.volume) })
        } else if let fallback = collapsedMasterFallbackOutputRow {
            masterDragStartVolumes = [fallback.globalId: fallback.volume]
        } else {
            masterDragStartVolumes = [:]
        }
        beginOutputDrag()
    }

    func previewCollapsedMasterVolume(
        _ volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let clamped = max(0, min(100, volume))
        let routed = routedOnlineOutputRows
        if routed.count == 1 {
            previewOutputVolume(globalId: routed[0].globalId, volume: clamped, showHud: false)
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
            }
            return
        }
        if routed.isEmpty {
            if let fallback = collapsedMasterFallbackOutputRow {
                previewOutputVolume(globalId: fallback.globalId, volume: clamped, showHud: false)
            }
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
            }
            return
        }

        beginOutputDrag()
        let startSnapshot = resolveMasterDragStartSnapshot(for: routed)
        let targets = AudioCollapsedMasterVolumeMath.proportionalTargets(
            startVolumes: startSnapshot,
            targetAverage: clamped
        )
        var didResetBackoff = false
        var anyMuteChanged = false
        for row in routed {
            let prevMuted = mixerState.outputDevices[row.globalId]?.muted ?? row.muted
            let targetVol = targets[row.globalId] ?? clamped
            if targetVol > 0, resetOutputBackoffIfNeeded(forGlobalId: row.globalId) {
                didResetBackoff = true
            }
            let stamp = nextStamp()
            let updated = AudioMixerStateReducer.setVolume(
                state: &mixerState,
                category: .output,
                entityId: row.globalId,
                volume: targetVol,
                nowStamp: stamp
            )
            if updated.muted != prevMuted {
                anyMuteChanged = true
            }
            applyOutputGainAndMute(globalId: row.globalId, state: updated)
            scheduleThrottledMutation(entityKind: "output", entityId: row.globalId, state: updated)
        }
        publishViewState()
        if didResetBackoff || anyMuteChanged {
            reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
        }
        if showHud {
            presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
        }
    }

    func commitCollapsedMasterVolume(
        _ volume: Int,
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        defer { masterDragStartVolumes.removeAll() }
        let clamped = max(0, min(100, volume))
        let routed = routedOnlineOutputRows
        if routed.count == 1 {
            commitOutputVolume(globalId: routed[0].globalId, volume: clamped, showHud: false)
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
            }
            return
        }
        if routed.isEmpty {
            if let fallback = collapsedMasterFallbackOutputRow {
                commitOutputVolume(globalId: fallback.globalId, volume: clamped, showHud: false)
            } else {
                endOutputDrag()
            }
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
            }
            return
        }

        let startSnapshot = resolveMasterDragStartSnapshot(for: routed)
        let targets = AudioCollapsedMasterVolumeMath.proportionalTargets(
            startVolumes: startSnapshot,
            targetAverage: clamped
        )
        var didResetBackoff = false
        for row in routed {
            let targetVol = targets[row.globalId] ?? clamped
            if targetVol > 0, resetOutputBackoffIfNeeded(forGlobalId: row.globalId) {
                didResetBackoff = true
            }
            let stamp = nextStamp()
            let updated = AudioMixerStateReducer.setVolume(
                state: &mixerState,
                category: .output,
                entityId: row.globalId,
                volume: targetVol,
                nowStamp: stamp
            )
            cancelPendingThrottle(entityKind: "output", entityId: row.globalId)
            applyOutputGainAndMute(globalId: row.globalId, state: updated)
        }
        endOutputDrag()
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
        broadcastFullMixerState()
        if showHud {
            presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: false)
        }
    }

    func toggleCollapsedMasterMute(
        showHud: Bool = true,
        hudDisplayId: CGDirectDisplayID? = nil
    ) {
        let routed = routedOnlineOutputRows
        if routed.isEmpty {
            if let fallback = collapsedMasterFallbackOutputRow {
                toggleOutputMute(globalId: fallback.globalId, showHud: false)
            }
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: true)
            }
            return
        }
        if routed.count == 1 {
            toggleOutputMute(globalId: routed[0].globalId, showHud: false)
            if showHud {
                presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: true)
            }
            return
        }

        let shouldMute = routed.contains { !$0.muted }
        var didResetBackoff = false
        var changedAny = false
        for row in routed {
            let current = mixerState.outputDevices[row.globalId] ?? VolumeMuteState(
                volume: row.volume,
                preMuteVolume: row.volume > 0 ? row.volume : AudioMixerStateReducer.outputDefaultVolume,
                muted: row.muted,
                stamp: .zero
            )
            var next = current
            if shouldMute {
                guard !current.muted else { continue }
                if next.volume > 0 {
                    next.preMuteVolume = next.volume
                } else if next.preMuteVolume == 0 {
                    next.preMuteVolume = AudioMixerStateReducer.outputDefaultVolume
                }
                next.muted = true
            } else {
                guard current.muted else { continue }
                if next.volume == 0 {
                    let restored = next.preMuteVolume > 0 ? next.preMuteVolume : AudioMixerStateReducer.outputDefaultVolume
                    next.volume = restored
                    next.preMuteVolume = restored
                } else {
                    next.preMuteVolume = next.volume
                }
                next.muted = false
                if resetOutputBackoffIfNeeded(forGlobalId: row.globalId) {
                    didResetBackoff = true
                }
            }
            next.stamp = nextStamp()
            mixerState.outputDevices[row.globalId] = next
            cancelPendingThrottle(entityKind: "output", entityId: row.globalId)
            applyOutputGainAndMute(globalId: row.globalId, state: next)
            changedAny = true
        }
        if changedAny {
            publishViewState()
            reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
            broadcastFullMixerState()
        }
        if showHud {
            presentVolumeHudForSliderControl(.collapsedMaster, targetDisplayId: hudDisplayId, force: true)
        }
    }

    private var routedOnlineOutputRows: [AudioMixerOutputRow] {
        let allRouted = outputs.filter { $0.isOnline && !$0.isSuspendedByDisconnect && !$0.routedHostIds.isEmpty }
        let liveRouted = allRouted.filter { !$0.muted }
        return liveRouted.isEmpty ? allRouted : liveRouted
    }

    private var collapsedMasterFallbackOutputRow: AudioMixerOutputRow? {
        if !focusedOutputId.isEmpty,
           let focused = outputs.first(where: {
               $0.globalId == focusedOutputId && $0.isOnline && !$0.isSuspendedByDisconnect
           }) {
            return focused
        }
        if let defaultLocal = outputs.first(where: {
            $0.isDefaultSystemOutput && $0.isOnline && !$0.isSuspendedByDisconnect
        }) {
            return defaultLocal
        }
        if let firstLocal = outputs.first(where: {
            $0.isLocal && $0.isOnline && !$0.isSuspendedByDisconnect
        }) {
            return firstLocal
        }
        return outputs.first(where: { $0.isOnline && !$0.isSuspendedByDisconnect })
    }

    private func resolveMasterDragStartSnapshot(for routed: [AudioMixerOutputRow]) -> [String: Int] {
        let routedIds = Set(routed.map(\.globalId))
        if Set(masterDragStartVolumes.keys) == routedIds {
            return masterDragStartVolumes
        }
        let snapshot = Dictionary(uniqueKeysWithValues: routed.map { ($0.globalId, $0.volume) })
        masterDragStartVolumes = snapshot
        return snapshot
    }

    private func cancelPendingThrottle(entityKind: String, entityId: String) {
        let key = "\(entityKind)::\(entityId)"
        pendingThrottleWorkItems.removeValue(forKey: key)?.cancel()
        pendingThrottleMutations.removeValue(forKey: key)
    }

    // MARK: Per-Output Host Routing Actions & Queries

    func toggleOutputHostRoute(outputGlobalId: String, hostId: String) {
        if let idx = allEndpointsCatalog.firstIndex(where: { $0.globalId == outputGlobalId }),
           allEndpointsCatalog[idx].isSuspendedByDisconnect && !allEndpointsCatalog[idx].isOnline {
            return
        }
        let trimmedHost = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
        let wasConnected = effectiveRoutedHosts(for: outputGlobalId).contains(trimmedHost)
        let stamp = nextStamp()
        let updatedHosts = AudioMixerStateReducer.toggleOutputHostRoute(
            state: &mixerState,
            outputGlobalId: outputGlobalId,
            hostId: hostId,
            nowStamp: stamp
        )
        let effectiveNow = effectiveRoutedHosts(for: outputGlobalId)
        if !wasConnected && effectiveNow.contains(trimmedHost),
           let unmutedOutput = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
               state: &mixerState,
               catalog: allEndpointsCatalog,
               outputGlobalId: outputGlobalId,
               nowStamp: nextStamp()
           ) {
            sendTileMutationImmediately(
                entityKind: "output",
                entityId: outputGlobalId,
                state: unmutedOutput
            )
        }
        applyOutputRouteChangeLocallyAndSync(
            outputGlobalId: outputGlobalId,
            routedHostIds: updatedHosts,
            stamp: stamp
        )
    }

    func setOutputHostRoute(outputGlobalId: String, hostId: String, connected: Bool) {
        if connected,
           let idx = allEndpointsCatalog.firstIndex(where: { $0.globalId == outputGlobalId }),
           allEndpointsCatalog[idx].isSuspendedByDisconnect && !allEndpointsCatalog[idx].isOnline {
            return
        }
        let trimmedHost = hostId.trimmingCharacters(in: .whitespacesAndNewlines)
        let stamp = nextStamp()
        let updatedHosts = AudioMixerStateReducer.setOutputHostRoute(
            state: &mixerState,
            outputGlobalId: outputGlobalId,
            hostId: hostId,
            connected: connected,
            nowStamp: stamp
        )
        let effectiveNow = effectiveRoutedHosts(for: outputGlobalId)
        if connected && effectiveNow.contains(trimmedHost),
           let unmutedOutput = AudioMixerStateReducer.unmuteOutputOnRouteConnectIfNeeded(
               state: &mixerState,
               catalog: allEndpointsCatalog,
               outputGlobalId: outputGlobalId,
               nowStamp: nextStamp()
           ) {
            sendTileMutationImmediately(
                entityKind: "output",
                entityId: outputGlobalId,
                state: unmutedOutput
            )
        }
        applyOutputRouteChangeLocallyAndSync(
            outputGlobalId: outputGlobalId,
            routedHostIds: updatedHosts,
            stamp: stamp
        )
    }

    func disconnectAllOutputRoutes(outputGlobalId: String) {
        let stamp = nextStamp()
        AudioMixerStateReducer.disconnectAllOutputRoutes(
            state: &mixerState,
            outputGlobalId: outputGlobalId,
            nowStamp: stamp
        )
        applyOutputRouteChangeLocallyAndSync(
            outputGlobalId: outputGlobalId,
            routedHostIds: [],
            stamp: stamp
        )
    }

    func effectiveOutputVolume(outputGlobalId: String, hostId: String) -> Int {
        AudioMixerStateReducer.effectiveOutputVolume(
            state: mixerState,
            outputGlobalId: outputGlobalId,
            hostId: hostId,
            onlineHostIds: currentOnlineHostIds()
        )
    }

    func isOutputLive(outputGlobalId: String) -> Bool {
        guard let desc = allEndpointsCatalog.first(where: { $0.globalId == outputGlobalId && !$0.isInput }),
              desc.isOnline,
              !desc.isSuspendedByDisconnect,
              !degradedOutputGlobalIds.contains(outputGlobalId) else {
            return false
        }
        return AudioMixerStateReducer.isOutputLive(
            state: mixerState,
            outputGlobalId: outputGlobalId,
            onlineHostIds: currentOnlineHostIds()
        )
    }

    private func applyOutputRouteChangeLocallyAndSync(
        outputGlobalId: String,
        routedHostIds: [String],
        stamp: EntityVersionStamp
    ) {
        let effectiveNow = effectiveRoutedHosts(for: outputGlobalId)
        var didResetBackoff = false
        if !effectiveNow.isEmpty {
            didResetBackoff = resetOutputBackoffIfNeeded(forGlobalId: outputGlobalId)
            if let outState = mixerState.outputDevices[outputGlobalId] {
                applyOutputGainAndMute(globalId: outputGlobalId, state: outState)
            }
        }
        publishViewState()
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
        sendOutputRouteMutationImmediately(
            outputGlobalId: outputGlobalId,
            routedHostIds: routedHostIds,
            stamp: stamp
        )
    }

    // MARK: Unified Keyboard Volume Keys (§3.3)

    func handleGlobalVolumeKey(
        action: VolumeKeyAction,
        targetHostId: String? = nil,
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

        let effectiveTargetHostId: String = {
            if let trimmed = targetHostId?.trimmingCharacters(in: .whitespacesAndNewlines),
               !trimmed.isEmpty {
                return trimmed
            }
            return localHostId
        }()

        let onlineHostIds = currentOnlineHostIds()
        let resolvedTopology = currentResolvedPhysicalTopology()
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &mixerState,
            action: mappedAction,
            deltaPct: deltaPct,
            targetHostId: effectiveTargetHostId,
            catalog: allEndpointsCatalog,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId,
            resolvedTopology: resolvedTopology,
            lastActiveOutputSetByHost: &lastActiveOutputSetByHost,
            legacyLastActiveOutputSet: &lastActiveOutputSet,
            nowStamp: stamp
        )

        // Apply to local hardware & digital outputs (including cross-host routed local sinks)
        var didResetBackoff = false
        for outId in result.updatedOutputIds {
            if let st = mixerState.outputDevices[outId] {
                if !st.muted {
                    if resetOutputBackoffIfNeeded(forGlobalId: outId) {
                        didResetBackoff = true
                    }
                }
                applyOutputGainAndMute(globalId: outId, state: st)
            }
        }

        publishViewState()
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff)

        // Forward single 0x44 to connected peer (never emit 0x43/0x42 alongside 0x44)
        if peerLink?.isConnected == true {
            volumeEventCounter &+= 1
            let packet = AudioGlobalVolumeStepPacket(
                senderHostId: localHostId,
                action: mappedAction.rawValue,
                deltaPct: deltaPct,
                eventId: volumeEventCounter,
                targetHostId: effectiveTargetHostId
            )
            _ = peerLink?.sendAudioControlJSON(type: .audioGlobalVolumeStep, value: packet)
        }

        // Sender HUD display gate: strictly present on this host ONLY when targetHostId == localHostId
        if AudioVolumeHudDisplayGate.shouldPresentHudOnSender(
            targetHostId: effectiveTargetHostId,
            localHostId: localHostId
        ) {
            presentVolumeHud(
                forTargetHostId: effectiveTargetHostId,
                focusedOutputId: focusedOutputId.isEmpty ? nil : focusedOutputId,
                targetDisplayId: hudDisplayId ?? cursorDisplayIdProvider(),
                force: true
            )
        }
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

    func presentVolumeHudForSliderControl(
        _ control: AudioSliderHudControl,
        targetDisplayId: CGDirectDisplayID? = nil,
        force: Bool = false
    ) {
        let onlineHostIds = currentOnlineHostIds()
        let resolvedDisplayId = targetDisplayId ?? cursorDisplayIdProvider()
        let target = AudioVolumeHudFormatter.resolveSliderHudTarget(
            control: control,
            state: mixerState,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId
        )
        switch target {
        case .routedHost(let hostId, let controlFocusedOutputId):
            let focusId = controlFocusedOutputId ?? (focusedOutputId.isEmpty ? nil : focusedOutputId)
            presentVolumeHud(
                forTargetHostId: hostId,
                focusedOutputId: focusId,
                targetDisplayId: resolvedDisplayId,
                force: force
            )
        case .directUnroutedOutput(let outputGlobalId):
            let resolvedTopology = currentResolvedPhysicalTopology()
            let projectedOutputs = PhysicalTopologyAudioResolver.resolveOutputs(
                allEndpointsCatalog,
                topology: resolvedTopology,
                localHostId: localHostId
            )
            guard let desc = projectedOutputs.first(where: { $0.globalId == outputGlobalId })
                ?? allEndpointsCatalog.first(where: { $0.globalId == outputGlobalId && !$0.isInput }) else {
                return
            }
            let hostShort = hudHostShortName(forHostId: desc.hostId)
            let presentation = AudioVolumeHudFormatter.formatDirectUnroutedOutput(
                output: desc,
                state: mixerState,
                hostShortNameOverride: hostShort
            )
            submitVolumeHudPresentation(
                presentation,
                targetDisplayId: resolvedDisplayId,
                force: force
            )
        }
    }

    func presentVolumeHud(
        forTargetHostId targetHostId: String,
        focusedOutputId preferredFocusId: String? = nil,
        targetDisplayId: CGDirectDisplayID? = nil,
        force: Bool = true
    ) {
        let onlineHostIds = currentOnlineHostIds()
        let resolvedTopology = currentResolvedPhysicalTopology()
        let routed = AudioMixerStateReducer.routedOutputs(
            forTargetHostId: targetHostId,
            state: mixerState,
            catalog: allEndpointsCatalog,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId,
            resolvedTopology: resolvedTopology
        )
        let hostShort = hudHostShortName(forHostId: targetHostId)
        let presentation = AudioVolumeHudFormatter.format(
            targetHostId: targetHostId,
            hostShortName: hostShort,
            routedOutputs: routed,
            state: mixerState,
            focusedOutputId: preferredFocusId
        )
        submitVolumeHudPresentation(
            presentation,
            targetDisplayId: targetDisplayId ?? cursorDisplayIdProvider(),
            force: force
        )
    }

    private func submitVolumeHudPresentation(
        _ presentation: AudioVolumeHudPresentation,
        targetDisplayId: CGDirectDisplayID?,
        force: Bool
    ) {
        let payload = AudioHudPresentPayload(
            label: presentation.label,
            value: presentation.value,
            muted: presentation.muted,
            targetDisplayId: targetDisplayId.map { UInt32($0) }
        )
        let now = ProcessInfo.processInfo.systemUptime
        switch hudPresentThrottle.evaluate(payload, nowUptime: now, force: force) {
        case .presentNow(let ready):
            pendingHudTrailingWorkItem?.cancel()
            pendingHudTrailingWorkItem = nil
            showVolumeHudPayload(ready)
        case .deferTrailing(let delay):
            if pendingHudTrailingWorkItem == nil {
                let work = DispatchWorkItem { [weak self] in
                    MainActor.assumeIsolated {
                        guard let self else { return }
                        self.pendingHudTrailingWorkItem = nil
                        if let flushed = self.hudPresentThrottle.flushTrailing(
                            nowUptime: ProcessInfo.processInfo.systemUptime
                        ) {
                            self.showVolumeHudPayload(flushed)
                        }
                    }
                }
                pendingHudTrailingWorkItem = work
                DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
            }
        case .skip:
            if hudPresentThrottle.pendingTrailing == nil {
                pendingHudTrailingWorkItem?.cancel()
                pendingHudTrailingWorkItem = nil
            }
        }
    }

    private func showVolumeHudPayload(_ payload: AudioHudPresentPayload) {
        VolumeHUDController.shared.showVolume(
            label: payload.label,
            value: payload.value,
            muted: payload.muted,
            headerIconName: payload.muted ? "speaker.slash" : "speaker.wave.2",
            targetDisplayId: payload.targetDisplayId.map { CGDirectDisplayID($0) }
        )
    }

    private func hudHostShortName(forHostId hostId: String) -> String {
        if hostId == localHostId {
            return AudioVolumeHudFormatter.deriveHudHostShortName(rawName: localHostName, isMac: true)
        }
        if let peer = peerLink, peer.connectedPeerHostId == hostId {
            let peerOs = (peer.connectedPeerOs ?? "windows").lowercased()
            let isMac = peerOs.contains("mac") || peerOs.contains("darwin")
            let rawName = peer.connectedPeerHostName
                ?? remoteCatalogsByHostId[hostId]?.outputs.first?.hostShortName
                ?? (isMac ? "Mac" : "Windows")
            return AudioVolumeHudFormatter.deriveHudHostShortName(rawName: rawName, isMac: isMac)
        }
        if let row = hosts.first(where: { $0.hostId == hostId }) {
            let isMac = row.isLocal || row.osLabel.lowercased().contains("mac")
            return AudioVolumeHudFormatter.deriveHudHostShortName(rawName: row.name, isMac: isMac)
        }
        if let desc = allEndpointsCatalog.first(where: { $0.hostId == hostId }) {
            let isMac = desc.hostShortName.lowercased().contains("mac")
            return AudioVolumeHudFormatter.deriveHudHostShortName(rawName: desc.hostShortName, isMac: isMac)
        }
        return AudioVolumeHudFormatter.deriveHudHostShortName(rawName: "", isMac: false)
    }

    // MARK: Local Catalog Building & Display Speaker Linking

    private func refreshLocalCatalogAndState(
        broadcastToPeer: Bool,
        preloadedEndpoints: [LocalAudioEndpointSnapshot]? = nil,
        preloadedDefaultOutputUid: String? = nil
    ) {
        let allRaw = (preloadedEndpoints ?? audioOutputMonitor.cachedAllEndpoints).filter { !$0.isPrivateAggregate }
        localEndpointsRaw = allRaw
        systemCaptureCapability = CoreAudioProcessTapCapture.detectCapability(endpoints: allRaw)
        virtualMicStatus = virtualMicBridge.rescan(endpoints: allRaw, restartIfNeeded: false)

        let defaultOutputUid = preloadedDefaultOutputUid ?? audioOutputMonitor.cachedDefaultOutputDeviceUid
        if !allRaw.isEmpty || defaultOutputUid != nil {
            hasCompletedInitialCatalogProbe = true
        }
        let hostId = localHostId
        let hostShort = localHostShortName

        let smartControllers = smartControllersProvider()
        let externalControllers = externalControllersProvider()
        let systemDisplays = systemDisplaysProvider()
        let prevOutputGainModes = Dictionary(uniqueKeysWithValues: localOutputs.map { ($0.globalId, $0.gainMode) })
        let previouslySuspendedHeadphoneIds = Set(
            localOutputs
                .filter { $0.kind.isPersonalHeadphoneOutput && $0.isSuspendedByDisconnect && !$0.isOnline }
                .map(\.globalId)
        )
        var reconnectedHeadphoneMutations: [(globalId: String, state: VolumeMuteState)] = []
        var usedSmartControllerIds = Set<UUID>()
        var usedExternalDisplayKeys = Set<String>()
        var usedPhysicalDisplayKeys = Set<String>()

        var builtMics: [AudioEndpointDescriptor] = []
        var builtOutputs: [AudioEndpointDescriptor] = []
        var displayDisambiguationMeta: [String: DisplayAudioDisambiguationMeta] = [:]
        var pendingOutputs: [(ep: LocalAudioEndpointSnapshot, baseOut: AudioEndpointDescriptor)] = []

        for ep in allRaw where !ep.isFilteredFromStandardCatalog {
            let (micOpt, outOpt) = ep.toEndpointDescriptors(hostId: hostId, hostShortName: hostShort)
            if let mic = micOpt {
                builtMics.append(mic)
                if mixerState.micStates[mic.globalId] == nil && (ep.supportsHardwareInputVolume || ep.supportsHardwareInputMute) {
                    let initialMicVol = ep.supportsHardwareInputVolume
                        ? ep.inputVolumePercent
                        : AudioMixerStateReducer.micDefaultVolume
                    let initialMicMuted: Bool
                    if ep.transport == .bluetooth {
                        // 蓝牙 HFP 设备在 macOS 建链时易被 coreaudiod 恢复为 isInputMuted=true；
                        // 严禁毒化新发现蓝牙麦的逻辑初始态，固定播种 muted=false，待激活时单向刷回硬件非静音。
                        initialMicMuted = false
                    } else {
                        initialMicMuted = ep.isInputMuted || (ep.supportsHardwareInputVolume && initialMicVol == 0)
                    }
                    mixerState.micStates[mic.globalId] = VolumeMuteState(
                        volume: initialMicVol > 0 ? initialMicVol : AudioMixerStateReducer.micDefaultVolume,
                        preMuteVolume: initialMicVol > 0 ? initialMicVol : AudioMixerStateReducer.micDefaultVolume,
                        muted: initialMicMuted,
                        stamp: .zero
                    )
                }
            }
            if let baseOut = outOpt {
                pendingOutputs.append((ep: ep, baseOut: baseOut))
            }
        }

        // 两阶段全局绑定所有 .displaySpeaker 端点（活跃外接物理屏严格优先 → 传输冲突安全回退 → 软断开/非活跃兜底）
        struct DisplaySpeakerBindingResult {
            let gainMode: OutputGainControlMode
            let linkedDisplayKey: String?
            let physicalDisplayKey: String?
            let displayName: String
            let interfaceLabel: String?
            let orientation: DisplayAudioOrientation?
        }

        let smartCandidates = buildSmartDisplayAudioCandidates(from: smartControllers)
        let externalCandidates = buildExternalDisplayAudioCandidates(from: externalControllers)
        let activeExternalControllers = externalControllers.filter { $0.display.isActive }
        let inactiveExternalControllers = externalControllers.filter { !$0.display.isActive }
        let activeSystemDisplays = systemDisplays.filter { $0.isPhysicalExternal && $0.isActive }
        let inactiveSystemDisplays = systemDisplays.filter { $0.isPhysicalExternal && !$0.isActive }

        let displaySpeakerIndices = pendingOutputs.indices.filter { pendingOutputs[$0].baseOut.kind == .displaySpeaker }
        var bindingsByOutputIndex: [Int: DisplaySpeakerBindingResult] = [:]

        func markPhysicalDisplayKeyUsed(_ rawKey: String?) {
            guard let rawKey, !rawKey.isEmpty else { return }
            usedPhysicalDisplayKeys.insert(rawKey)
            let keyLower = rawKey.lowercased()
            for ext in externalControllers where ext.displayKey.lowercased() == keyLower {
                usedExternalDisplayKeys.insert(ext.displayKey)
            }
            for ctrl in smartControllers {
                let linkedKey = ctrl.resolveLinkedSmartDisplay?()?.stableSettingsKey ?? ctrl.profile.linkedDisplayUUID
                if let linkedKey, !linkedKey.isEmpty, linkedKey.lowercased() == keyLower {
                    usedSmartControllerIds.insert(ctrl.id)
                }
            }
        }

        func bindToSmartController(
            _ smartMatch: MonitorController,
            ep: LocalAudioEndpointSnapshot,
            baseOut: AudioEndpointDescriptor
        ) -> DisplaySpeakerBindingResult {
            usedSmartControllerIds.insert(smartMatch.id)
            let resolvedGainMode: OutputGainControlMode = (smartMatch.online && smartMatch.hasKnownVolume)
                ? .smartMonitorBleAdb
                : .pureSoftwareDigital
            let resolvedLinkedKey = smartMatch.id.uuidString
            let resolvedName = !smartMatch.profile.displayName.isEmpty
                ? smartMatch.profile.displayName
                : baseOut.displayName
            let linkedInfo = smartMatch.resolveLinkedSmartDisplay?()
            let fallbackDisplay = linkedInfo ?? DisplayAudioControllerMatcher.matchSystemDisplay(
                for: ep,
                systemDisplays: systemDisplays,
                excluding: usedPhysicalDisplayKeys
            )
            let resolvedPhysicalDisplayKey = fallbackDisplay?.stableSettingsKey
                ?? smartMatch.profile.linkedDisplayUUID
            markPhysicalDisplayKeyUsed(resolvedPhysicalDisplayKey)
            var resolvedInterfaceLabel = Self.interfaceLabel(for: ep.transport)
            if resolvedInterfaceLabel == nil, let family = fallbackDisplay?.transportFamily {
                resolvedInterfaceLabel = Self.interfaceLabel(for: family)
            }
            let resolvedOrientation = Self.resolveDisplayOrientation(
                displayId: smartMatch.resolveLinkedDisplayId?() ?? fallbackDisplay?.id,
                info: fallbackDisplay
            )
            return DisplaySpeakerBindingResult(
                gainMode: resolvedGainMode,
                linkedDisplayKey: resolvedLinkedKey,
                physicalDisplayKey: resolvedPhysicalDisplayKey,
                displayName: resolvedName,
                interfaceLabel: resolvedInterfaceLabel,
                orientation: resolvedOrientation
            )
        }

        func bindToExternalController(
            _ extMatch: ExternalDisplayController,
            ep: LocalAudioEndpointSnapshot,
            baseOut: AudioEndpointDescriptor
        ) -> DisplaySpeakerBindingResult {
            usedExternalDisplayKeys.insert(extMatch.displayKey)
            markPhysicalDisplayKeyUsed(extMatch.displayKey)
            let resolvedGainMode: OutputGainControlMode = (extMatch.backendKind == .ddc && extMatch.capabilities.supportsVolume)
                ? .ddcHardwareVcp62
                : .pureSoftwareDigital
            let resolvedLinkedKey = extMatch.displayKey
            let resolvedName = !extMatch.displayName.isEmpty ? extMatch.displayName : baseOut.displayName
            var resolvedInterfaceLabel = Self.interfaceLabel(for: ep.transport)
            if resolvedInterfaceLabel == nil, let family = extMatch.display.transportFamily {
                resolvedInterfaceLabel = Self.interfaceLabel(for: family)
            }
            let resolvedOrientation = Self.resolveDisplayOrientation(
                displayId: extMatch.displayId,
                info: extMatch.display
            )
            return DisplaySpeakerBindingResult(
                gainMode: resolvedGainMode,
                linkedDisplayKey: resolvedLinkedKey,
                physicalDisplayKey: extMatch.displayKey,
                displayName: resolvedName,
                interfaceLabel: resolvedInterfaceLabel,
                orientation: resolvedOrientation
            )
        }

        func bindToSystemDisplay(
            _ matchedSysDisplay: SystemDisplayInfo,
            ep: LocalAudioEndpointSnapshot,
            baseOut: AudioEndpointDescriptor
        ) -> DisplaySpeakerBindingResult {
            markPhysicalDisplayKeyUsed(matchedSysDisplay.stableSettingsKey)
            var resolvedInterfaceLabel = Self.interfaceLabel(for: ep.transport)
            if resolvedInterfaceLabel == nil, let family = matchedSysDisplay.transportFamily {
                resolvedInterfaceLabel = Self.interfaceLabel(for: family)
            }
            let resolvedOrientation = Self.resolveDisplayOrientation(
                displayId: matchedSysDisplay.id,
                info: matchedSysDisplay
            )
            let resolvedGainMode: OutputGainControlMode = ep.supportsHardwareVolume
                ? baseOut.gainMode
                : .pureSoftwareDigital
            return DisplaySpeakerBindingResult(
                gainMode: resolvedGainMode,
                linkedDisplayKey: baseOut.linkedDisplayKey,
                physicalDisplayKey: matchedSysDisplay.stableSettingsKey,
                displayName: baseOut.displayName,
                interfaceLabel: resolvedInterfaceLabel,
                orientation: resolvedOrientation
            )
        }

        func hasConflictFreeSoftDisconnectedExactDateMatch(for ep: LocalAudioEndpointSnapshot) -> Bool {
            if smartCandidates.contains(where: { cand in
                !usedSmartControllerIds.contains(cand.id)
                    && cand.linkedDisplayId != nil
                    && cand.isSoftDisconnected
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: cand.linkedManufactureWeek,
                        year: cand.linkedManufactureYear,
                        transportIsHdmi: cand.linkedTransportIsHdmi
                    )
            }) {
                return true
            }
            if externalCandidates.contains(where: { cand in
                !usedExternalDisplayKeys.contains(cand.displayKey)
                    && cand.isPhysicallyPresent
                    && !cand.isActive
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: cand.manufactureWeek,
                        year: cand.manufactureYear,
                        transportIsHdmi: cand.transportIsHdmi
                    )
            }) {
                return true
            }
            if inactiveSystemDisplays.contains(where: { disp in
                !disp.stableSettingsKey.isEmpty
                    && !usedPhysicalDisplayKeys.contains(disp.stableSettingsKey)
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: disp.manufactureWeek,
                        year: disp.manufactureYear,
                        transportIsHdmi: disp.transportFamily.map { $0 == .hdmi }
                    )
            }) {
                return true
            }
            return false
        }

        func hasConflictFreeActiveExactDateMatch(for ep: LocalAudioEndpointSnapshot) -> Bool {
            if smartCandidates.contains(where: { cand in
                !usedSmartControllerIds.contains(cand.id)
                    && cand.linkedDisplayId != nil
                    && !cand.isSoftDisconnected
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: cand.linkedManufactureWeek,
                        year: cand.linkedManufactureYear,
                        transportIsHdmi: cand.linkedTransportIsHdmi
                    )
            }) {
                return true
            }
            if externalCandidates.contains(where: { cand in
                !usedExternalDisplayKeys.contains(cand.displayKey)
                    && cand.isPhysicallyPresent
                    && cand.isActive
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: cand.manufactureWeek,
                        year: cand.manufactureYear,
                        transportIsHdmi: cand.transportIsHdmi
                    )
            }) {
                return true
            }
            if activeSystemDisplays.contains(where: { disp in
                !disp.stableSettingsKey.isEmpty
                    && !usedPhysicalDisplayKeys.contains(disp.stableSettingsKey)
                    && DisplayAudioControllerMatcher.hasConflictFreeExactEdidDateMatch(
                        endpoint: ep,
                        week: disp.manufactureWeek,
                        year: disp.manufactureYear,
                        transportIsHdmi: disp.transportFamily.map { $0 == .hdmi }
                    )
            }) {
                return true
            }
            return false
        }

        func hasAnySoftDisconnectedExactDateMatch(for ep: LocalAudioEndpointSnapshot) -> Bool {
            if smartCandidates.contains(where: { cand in
                !usedSmartControllerIds.contains(cand.id)
                    && cand.linkedDisplayId != nil
                    && cand.isSoftDisconnected
                    && DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(
                        week: cand.linkedManufactureWeek,
                        year: cand.linkedManufactureYear,
                        deviceUid: ep.deviceUid
                    ) == true
            }) {
                return true
            }
            if externalCandidates.contains(where: { cand in
                !usedExternalDisplayKeys.contains(cand.displayKey)
                    && cand.isPhysicallyPresent
                    && !cand.isActive
                    && DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(
                        week: cand.manufactureWeek,
                        year: cand.manufactureYear,
                        deviceUid: ep.deviceUid
                    ) == true
            }) {
                return true
            }
            if inactiveSystemDisplays.contains(where: { disp in
                !disp.stableSettingsKey.isEmpty
                    && !usedPhysicalDisplayKeys.contains(disp.stableSettingsKey)
                    && DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(
                        week: disp.manufactureWeek,
                        year: disp.manufactureYear,
                        deviceUid: ep.deviceUid
                    ) == true
            }) {
                return true
            }
            return false
        }

        func hasUnboundActiveExternalPhysicalDisplay() -> Bool {
            smartCandidates.contains(where: {
                !usedSmartControllerIds.contains($0.id) && $0.linkedDisplayId != nil && !$0.isSoftDisconnected
            })
            || externalCandidates.contains(where: {
                !usedExternalDisplayKeys.contains($0.displayKey) && $0.isPhysicallyPresent && $0.isActive
            })
            || activeSystemDisplays.contains(where: {
                !$0.stableSettingsKey.isEmpty && !usedPhysicalDisplayKeys.contains($0.stableSettingsKey)
            })
        }

        // Phase 1A: 严格无冲突活跃外接屏绑定（跳过精确命中软断开屏 EDID 生产日期的端点）
        for idx in displaySpeakerIndices {
            let (ep, baseOut) = pendingOutputs[idx]
            if hasConflictFreeSoftDisconnectedExactDateMatch(for: ep)
                && !hasConflictFreeActiveExactDateMatch(for: ep) {
                continue
            }
            if let smartMatch = matchSmartMonitorController(
                for: ep,
                controllers: smartControllers,
                excluding: usedSmartControllerIds,
                allowTransportConflictFallback: false
            ) {
                bindingsByOutputIndex[idx] = bindToSmartController(smartMatch, ep: ep, baseOut: baseOut)
            } else if let extMatch = matchExternalDisplayController(
                for: ep,
                controllers: activeExternalControllers,
                excluding: usedExternalDisplayKeys,
                allowTransportConflictFallback: false
            ) {
                bindingsByOutputIndex[idx] = bindToExternalController(extMatch, ep: ep, baseOut: baseOut)
            } else if let matchedSysDisplay = DisplayAudioControllerMatcher.matchSystemDisplay(
                for: ep,
                systemDisplays: activeSystemDisplays,
                excluding: usedPhysicalDisplayKeys,
                allowTransportConflictFallback: false
            ) {
                bindingsByOutputIndex[idx] = bindToSystemDisplay(matchedSysDisplay, ep: ep, baseOut: baseOut)
            }
        }

        // Phase 1B: 传输冲突安全放宽回退（仅当仍有未绑定活跃外接物理屏且仍有未绑定端点，解决扩展坞/转接头 HDMI vs DP 错报）
        if hasUnboundActiveExternalPhysicalDisplay() {
            for idx in displaySpeakerIndices where bindingsByOutputIndex[idx] == nil {
                guard hasUnboundActiveExternalPhysicalDisplay() else { break }
                let (ep, baseOut) = pendingOutputs[idx]
                if hasAnySoftDisconnectedExactDateMatch(for: ep) {
                    continue
                }
                if let smartMatch = matchSmartMonitorController(
                    for: ep,
                    controllers: smartControllers,
                    excluding: usedSmartControllerIds,
                    allowTransportConflictFallback: true
                ) {
                    bindingsByOutputIndex[idx] = bindToSmartController(smartMatch, ep: ep, baseOut: baseOut)
                } else if let extMatch = matchExternalDisplayController(
                    for: ep,
                    controllers: activeExternalControllers,
                    excluding: usedExternalDisplayKeys,
                    allowTransportConflictFallback: true
                ) {
                    bindingsByOutputIndex[idx] = bindToExternalController(extMatch, ep: ep, baseOut: baseOut)
                } else if let matchedSysDisplay = DisplayAudioControllerMatcher.matchSystemDisplay(
                    for: ep,
                    systemDisplays: activeSystemDisplays,
                    excluding: usedPhysicalDisplayKeys,
                    allowTransportConflictFallback: true
                ) {
                    bindingsByOutputIndex[idx] = bindToSystemDisplay(matchedSysDisplay, ep: ep, baseOut: baseOut)
                }
            }
        }

        // Phase 2: 软断开 / 非活跃兜底（仅针对 Phase 1 结束后仍未绑定的 .displaySpeaker 端点）
        for idx in displaySpeakerIndices where bindingsByOutputIndex[idx] == nil {
            let (ep, baseOut) = pendingOutputs[idx]
            if let softDiscMatch = matchSoftDisconnectedSmartMonitorController(
                for: ep,
                controllers: smartControllers,
                excluding: usedSmartControllerIds,
                hasOtherUnboundActiveExternalDisplays: false
            ) {
                bindingsByOutputIndex[idx] = bindToSmartController(softDiscMatch, ep: ep, baseOut: baseOut)
            } else if let extMatch = matchExternalDisplayController(
                for: ep,
                controllers: inactiveExternalControllers,
                excluding: usedExternalDisplayKeys,
                allowTransportConflictFallback: true
            ) {
                bindingsByOutputIndex[idx] = bindToExternalController(extMatch, ep: ep, baseOut: baseOut)
            } else if let matchedSysDisplay = DisplayAudioControllerMatcher.matchSystemDisplay(
                for: ep,
                systemDisplays: inactiveSystemDisplays,
                excluding: usedPhysicalDisplayKeys,
                allowTransportConflictFallback: true
            ) {
                bindingsByOutputIndex[idx] = bindToSystemDisplay(matchedSysDisplay, ep: ep, baseOut: baseOut)
            } else {
                let resolvedGainMode: OutputGainControlMode = ep.supportsHardwareVolume
                    ? baseOut.gainMode
                    : .pureSoftwareDigital
                bindingsByOutputIndex[idx] = DisplaySpeakerBindingResult(
                    gainMode: resolvedGainMode,
                    linkedDisplayKey: baseOut.linkedDisplayKey,
                    physicalDisplayKey: nil,
                    displayName: baseOut.displayName,
                    interfaceLabel: Self.interfaceLabel(for: ep.transport),
                    orientation: nil
                )
            }
        }

        for (idx, entry) in pendingOutputs.enumerated() {
            let ep = entry.ep
            let baseOut = entry.baseOut
            var resolvedGainMode = baseOut.gainMode
            var resolvedLinkedKey = baseOut.linkedDisplayKey
            var resolvedPhysicalDisplayKey: String? = nil
            var resolvedName = baseOut.displayName

            if baseOut.kind == .displaySpeaker, let bound = bindingsByOutputIndex[idx] {
                resolvedGainMode = bound.gainMode
                resolvedLinkedKey = bound.linkedDisplayKey
                resolvedPhysicalDisplayKey = bound.physicalDisplayKey
                resolvedName = bound.displayName
                displayDisambiguationMeta[baseOut.globalId] = DisplayAudioDisambiguationMeta(
                    interfaceLabel: bound.interfaceLabel,
                    orientation: bound.orientation
                )
            }

            // 铁律：严禁给 .displaySpeaker 设置 isSuspendedByDisconnect = true（专用于耳机断连防社死保护）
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
                physicalDisplayKey: resolvedPhysicalDisplayKey,
                isOnline: true,
                isSuspendedByDisconnect: false
            )
            builtOutputs.append(descriptor)

            // Seed initial output volume/mute state if unseen, restore suspended personal headphones
            // on physical reconnect (without ever auto-unmuting builtInSpeaker), or sync hardware volume
            // when upgrading from .pureSoftwareDigital -> .smartMonitorBleAdb before any user mutation.
            // Per-Output Routing v2: 非默认输出不再强制置 muted=true，仅反映底层物理硬件真实静音态；
            // 未接入路由的设备依靠 outputRoutes == [] 天然静默，连线即可直接出声。
            if previouslySuspendedHeadphoneIds.contains(descriptor.globalId) {
                let stamp = nextStamp()
                let restored = AudioMixerStateReducer.handlePersonalHeadphoneReconnected(
                    state: &mixerState,
                    globalId: descriptor.globalId,
                    hardwareVolumePercent: ep.volumePercent,
                    hardwareIsMuted: ep.isMuted,
                    supportsHardwareVolume: ep.supportsHardwareVolume,
                    nowStamp: stamp
                )
                reconnectedHeadphoneMutations.append((descriptor.globalId, restored))
                AudioDiagnosticsLog.info(
                    "personal headphone reconnected globalId=\(descriptor.globalId) vol=\(restored.volume) muted=\(restored.muted) hwVol=\(ep.volumePercent) hwMuted=\(ep.isMuted)"
                )
            } else if mixerState.outputDevices[descriptor.globalId] == nil {
                let initialVol: Int
                let initialMuted: Bool
                switch resolvedGainMode {
                case .smartMonitorBleAdb:
                    if let smart = smartControllers.first(where: { $0.id.uuidString == resolvedLinkedKey }) {
                        let maxV = max(smart.volumeMax, 1)
                        initialVol = max(0, min(100, Int((smart.volume / maxV * 100.0).rounded())))
                        initialMuted = smart.isMuted
                    } else {
                        initialVol = ep.volumePercent
                        initialMuted = ep.isMuted
                    }
                case .ddcHardwareVcp62:
                    if let ext = externalControllers.first(where: { $0.displayKey == resolvedLinkedKey }) {
                        initialVol = max(0, min(100, Int(ext.volume.rounded())))
                        initialMuted = ext.isMuted
                    } else {
                        initialVol = ep.volumePercent
                        initialMuted = ep.isMuted
                    }
                case .osEndpointHardware:
                    initialVol = ep.volumePercent
                    initialMuted = ep.isMuted
                case .pureSoftwareDigital:
                    initialVol = 70
                    initialMuted = false
                }

                mixerState.outputDevices[descriptor.globalId] = VolumeMuteState(
                    volume: initialVol,
                    preMuteVolume: initialVol > 0 ? initialVol : AudioMixerStateReducer.outputDefaultVolume,
                    muted: initialMuted,
                    stamp: .zero
                )
            } else if prevOutputGainModes[descriptor.globalId] == .pureSoftwareDigital,
                      resolvedGainMode == .smartMonitorBleAdb,
                      let existing = mixerState.outputDevices[descriptor.globalId],
                      existing.stamp == .zero,
                      let smart = smartControllers.first(where: { $0.id.uuidString == resolvedLinkedKey }) {
                let maxV = max(smart.volumeMax, 1)
                let hwVol = max(0, min(100, Int((smart.volume / maxV * 100.0).rounded())))
                mixerState.outputDevices[descriptor.globalId] = VolumeMuteState(
                    volume: hwVol,
                    preMuteVolume: hwVol > 0 ? hwVol : existing.preMuteVolume,
                    muted: existing.muted,
                    stamp: .zero
                )
            }
        }

        // 同名外接显示器音频输出自动按接口类型 + 屏幕方向生成单色区分后缀（严禁 Emoji）
        builtOutputs = disambiguateDuplicateDisplayAudioNames(
            builtOutputs,
            metadataByGlobalId: displayDisambiguationMeta
        )

        // Preserve any disconnected-suspended local headphones in catalog so UI displays "已断连挂起"
        let currentLocalOutIds = Set(builtOutputs.map(\.globalId))
        for prev in localOutputs where prev.kind.isPersonalHeadphoneOutput && prev.isSuspendedByDisconnect && !currentLocalOutIds.contains(prev.globalId) {
            builtOutputs.append(prev)
        }

        localMics = builtMics
        localOutputs = builtOutputs

        // 10s 热插拔路由承接优先于默认路由播种：即使 savedRoutes 为空也要显式写 []，绝不误开音频
        let transferNow = Date()
        let resolvedTopology = currentResolvedPhysicalTopology()
        var pendingTransferMutations: [(globalId: String, routes: [String], stamp: EntityVersionStamp)] = []
        for desc in builtOutputs where desc.hostId == hostId && desc.kind == .displaySpeaker && desc.isOnline {
            if let transfer = topologyTransferTracker.consumePendingTransfer(for: desc, now: transferNow) {
                let normalizedRoutes = AudioMixerStateReducer.normalizeRoutedHostIds(Array(transfer.routedHostIds))
                let stamp = nextStamp()
                mixerState.outputRoutes[desc.globalId] = normalizedRoutes
                mixerState.outputRouteStamps[desc.globalId] = stamp
                pendingTransferMutations.append((desc.globalId, normalizedRoutes, stamp))
                if transfer.wasFocused {
                    focusedOutputId = desc.globalId
                }
                AudioDiagnosticsLog.info(
                    "topology audio hotplug transfer applied globalId=\(desc.globalId) ep=\(transfer.targetEndpointKey) routes=\(normalizedRoutes) wasFocused=\(transfer.wasFocused)"
                )
            }
        }

        // Owner-Authoritative 默认路由播种：
        // 仅对本机归属输出（desc.hostId == hostId）且 outputRouteStamps 缺失时播种；
        // 跳过物理拓扑中已判定为 inactive 的显示器扬声器，本机默认活跃输出播种 [hostId] + nextStamp()，其余播种 [] + .zero。
        let onlineSpeakerEpsForSeeding = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
            from: builtOutputs + allEndpointsCatalog.filter { $0.hostId != hostId }
        )
        let onlineLocalOutputs = builtOutputs.filter {
            $0.isOnline
                && !$0.isSuspendedByDisconnect
                && !PhysicalTopologyAudioResolver.isEndpointInactive(
                    $0,
                    in: resolvedTopology,
                    onlineCatalogCanonicalEndpoints: onlineSpeakerEpsForSeeding
                )
        }
        let defaultLocalGlobalId: String? = {
            if let defaultOutputUid,
               let match = onlineLocalOutputs.first(where: { $0.platformUid == defaultOutputUid }) {
                return match.globalId
            }
            return onlineLocalOutputs.first?.globalId
        }()
        for desc in builtOutputs where desc.hostId == hostId {
            guard mixerState.outputRouteStamps[desc.globalId] == nil else { continue }
            if desc.globalId == defaultLocalGlobalId {
                mixerState.outputRoutes[desc.globalId] = [hostId]
                mixerState.outputRouteStamps[desc.globalId] = nextStamp()
            } else {
                mixerState.outputRoutes[desc.globalId] = []
                mixerState.outputRouteStamps[desc.globalId] = .zero
            }
        }

        // 仅当设备由离线/不存在重新热插拔上线时清除其退避冷却，避免睡眠设备被无关目录事件反复重置重试
        let currentOnlineOutputUids = Set(builtOutputs.filter(\.isOnline).map(\.platformUid))
        let newlyOnlineOutputUids = currentOnlineOutputUids.subtracting(knownOnlineLocalOutputUids)
        for uid in newlyOnlineOutputUids {
            let key = Self.sinkBackoffKey(uid)
            if failureBackoff.reset(key: key) {
                AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(key)")
                AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(key)")
                AudioDiagnosticsLog.info("sink backoff cleared on hotplug reappearance uid=\(uid)")
            }
            let gid = AudioEndpointDescriptor.makeGlobalId(hostId: hostId, platformUid: uid)
            degradedOutputGlobalIds.remove(gid)
        }
        knownOnlineLocalOutputUids = currentOnlineOutputUids
        for uid in Array(pendingBluetoothMuteDebounce.keys) where !currentOnlineOutputUids.contains(uid) {
            cancelBluetoothMuteDebounce(forUid: uid)
        }

        let currentOnlineMicUids = Set(builtMics.filter(\.isOnline).map(\.platformUid))
        let newlyOnlineMicUids = currentOnlineMicUids.subtracting(knownOnlineLocalMicUids)
        for uid in newlyOnlineMicUids {
            let key = Self.micBackoffKey(uid)
            if failureBackoff.reset(key: key) {
                AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(key)")
                AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(key)")
                AudioDiagnosticsLog.info("mic backoff cleared on hotplug reappearance uid=\(uid)")
            }
        }
        knownOnlineLocalMicUids = currentOnlineMicUids

        // Seed local host source at 100% unmuted (enables DirectHardwareBypass by default)
        if mixerState.hostSources[hostId] == nil {
            mixerState.hostSources[hostId] = VolumeMuteState(
                volume: 100,
                preMuteVolume: 100,
                muted: false,
                stamp: .zero
            )
        }

        rebuildMergedCatalog()

        // 严格遵循麦克风单一真源与无默认激活契约：
        // - 冷启动保持 activeMicGlobalId == nil、micReceivers == [:]，绝不自动选中 onlineLocalMics.first（杜绝未点 + 时唤醒 iPhone 连续互通麦）；
        // - 若当前激活本机麦已离线（拔出），立即清空 activeMicGlobalId 与 micReceivers 并还原默认输入设备。
        var activeMicClearedDueToOffline = false
        let onlineLocalMics = localMics.filter(\.isOnline)
        let localPrefix = "\(hostId)::"
        if let activeId = mixerState.activeMicGlobalId,
           activeId.hasPrefix(localPrefix),
           !onlineLocalMics.contains(where: { $0.globalId == activeId }) {
            let stamp = nextStamp()
            for priorHost in Set(mixerState.micReceivers.keys).union(mixerState.micReceiverStamps.keys) {
                mixerState.micReceiverStamps[priorHost] = stamp
            }
            mixerState.activeMicGlobalId = nil
            mixerState.activeMicSelectionStamp = stamp
            mixerState.micReceivers = [:]
            activeMicClearedDueToOffline = true
            AudioDiagnosticsLog.info("active local mic offline (\(activeId)); cleared active mic and receivers")
        }

        if virtualMicStatus.isAvailable && micHint == "需安装 BlackHole 虚拟声卡" {
            micHint = ""
        }

        publishViewState()
        for item in pendingTransferMutations where !item.routes.isEmpty {
            _ = resetOutputBackoffIfNeeded(forGlobalId: item.globalId)
            if let st = mixerState.outputDevices[item.globalId], !st.muted {
                applyOutputGainAndMute(globalId: item.globalId, state: st)
            }
        }
        for item in reconnectedHeadphoneMutations {
            _ = resetOutputBackoffIfNeeded(forGlobalId: item.globalId)
            applyOutputGainAndMute(globalId: item.globalId, state: item.state)
        }
        if activeMicClearedDueToOffline {
            applyLocalMicGainAndSoftwareMute()
            reconcileLocalDefaultInputDevice()
        }
        if hasCompletedInitialCatalogProbe {
            reconcileAudioPipeline(forceHalReconcile: !pendingTransferMutations.isEmpty || !reconnectedHeadphoneMutations.isEmpty)
        }

        if broadcastToPeer && peerLink?.isConnected == true {
            sendLocalCatalogSync()
        }
        for item in pendingTransferMutations {
            sendOutputRouteMutationImmediately(
                outputGlobalId: item.globalId,
                routedHostIds: item.routes,
                stamp: item.stamp
            )
        }
        for item in reconnectedHeadphoneMutations {
            sendTileMutationImmediately(entityKind: "output", entityId: item.globalId, state: item.state)
        }
        if (activeMicClearedDueToOffline || !reconnectedHeadphoneMutations.isEmpty) && peerLink?.isConnected == true {
            broadcastFullMixerState()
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

        // Seed default states for newly discovered remote hosts (never seed remote outputRoutes or fake muted outputDevices)
        for (remoteHostId, _) in remoteCatalogsByHostId {
            if mixerState.hostSources[remoteHostId] == nil {
                mixerState.hostSources[remoteHostId] = VolumeMuteState(
                    volume: 80,
                    preMuteVolume: 80,
                    muted: false,
                    stamp: .zero
                )
            }
        }
        // 仅兜底本机输出缺失 VolumeMuteState；远端输出由归属方 0x42 权威同步，绝不写本地 stamp 或假静音。
        for ep in localOutputs where mixerState.outputDevices[ep.globalId] == nil {
            mixerState.outputDevices[ep.globalId] = VolumeMuteState(
                volume: AudioMixerStateReducer.outputDefaultVolume,
                preMuteVolume: AudioMixerStateReducer.outputDefaultVolume,
                muted: false,
                stamp: .zero
            )
        }
    }

    private func buildSmartDisplayAudioCandidates(
        from controllers: [MonitorController]
    ) -> [SmartDisplayAudioCandidate] {
        controllers.map { ctrl in
            let linkedDid = ctrl.resolveLinkedDisplayId?()
            let linkedInfo = ctrl.resolveLinkedSmartDisplay?()
            let vendorId = linkedInfo?.vendorId ?? (linkedDid.map { CGDisplayVendorNumber($0) } ?? 0)
            let modelId = linkedInfo?.modelId ?? (linkedDid.map { CGDisplayModelNumber($0) } ?? 0)
            let transportIsHdmi: Bool? = linkedInfo?.transportFamily.map { $0 == .hdmi }
            let isSoftDisconnected = ctrl.isAutoSoftDisconnected
                || (linkedInfo != nil && !linkedInfo!.isActive)
            return SmartDisplayAudioCandidate(
                id: ctrl.id,
                displayName: ctrl.profile.displayName,
                linkedDisplayId: linkedDid,
                linkedDisplayName: linkedInfo?.name,
                linkedVendorId: vendorId,
                linkedModelId: modelId,
                linkedManufactureWeek: linkedInfo?.manufactureWeek,
                linkedManufactureYear: linkedInfo?.manufactureYear,
                linkedTransportIsHdmi: transportIsHdmi,
                isAutoSoftDisconnected: ctrl.isAutoSoftDisconnected,
                isSoftDisconnected: isSoftDisconnected,
                online: ctrl.online,
                hasKnownVolume: ctrl.hasKnownVolume
            )
        }
    }

    private func buildExternalDisplayAudioCandidates(
        from controllers: [ExternalDisplayController]
    ) -> [ExternalDisplayAudioCandidate] {
        controllers.map { ext in
            let transportIsHdmi: Bool? = ext.display.transportFamily.map { $0 == .hdmi }
            return ExternalDisplayAudioCandidate(
                displayKey: ext.displayKey,
                displayName: ext.displayName,
                systemDisplayName: ext.display.name,
                vendorId: ext.display.vendorId,
                modelId: ext.display.modelId,
                manufactureWeek: ext.display.manufactureWeek,
                manufactureYear: ext.display.manufactureYear,
                transportIsHdmi: transportIsHdmi,
                isPhysicallyPresent: ext.display.isActive || ext.display.isOnline,
                isActive: ext.display.isActive,
                online: ext.online
            )
        }
    }

    private func matchSoftDisconnectedSmartMonitorController(
        for endpoint: LocalAudioEndpointSnapshot,
        controllers: [MonitorController],
        excluding usedIds: Set<UUID>,
        hasOtherUnboundActiveExternalDisplays: Bool = false
    ) -> MonitorController? {
        let candidates = buildSmartDisplayAudioCandidates(from: controllers)
        guard let matched = DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(
            for: endpoint,
            candidates: candidates,
            excluding: usedIds,
            hasOtherUnboundActiveExternalDisplays: hasOtherUnboundActiveExternalDisplays
        ) else {
            return nil
        }
        return controllers.first(where: { $0.id == matched.id })
    }

    private func matchSmartMonitorController(
        for endpoint: LocalAudioEndpointSnapshot,
        controllers: [MonitorController],
        excluding usedIds: Set<UUID>,
        allowTransportConflictFallback: Bool = false
    ) -> MonitorController? {
        let candidates = buildSmartDisplayAudioCandidates(from: controllers)
        guard let matched = DisplayAudioControllerMatcher.matchSmartDisplay(
            for: endpoint,
            candidates: candidates,
            excluding: usedIds,
            allowTransportConflictFallback: allowTransportConflictFallback
        ) else {
            return nil
        }
        return controllers.first(where: { $0.id == matched.id })
    }

    private func matchExternalDisplayController(
        for endpoint: LocalAudioEndpointSnapshot,
        controllers: [ExternalDisplayController],
        excluding usedKeys: Set<String>,
        allowTransportConflictFallback: Bool = true
    ) -> ExternalDisplayController? {
        let candidates = buildExternalDisplayAudioCandidates(from: controllers)
        guard let matched = DisplayAudioControllerMatcher.matchExternalDisplay(
            for: endpoint,
            candidates: candidates,
            excluding: usedKeys,
            allowTransportConflictFallback: allowTransportConflictFallback
        ) else {
            return nil
        }
        return controllers.first(where: { $0.displayKey == matched.displayKey })
    }

    // MARK: Publish View State (Fixed Physical-Host Grouping & Stable Sorting)

    private func publishViewState() {
        let hostId = localHostId
        let defaultUid = audioOutputMonitor.cachedDefaultOutputDeviceUid

        // 1. Mics (fixed physical-host order; never jumps on selection/mute/volume change)
        mics = AudioEndpointStableOrdering.sortMics(
            allEndpointsCatalog.filter(\.isInput),
            localHostId: hostId
        )

        if let activeId = mixerState.activeMicGlobalId {
            activeMicGlobalId = activeId
            let st = mixerState.micStates[activeId]
            micMuted = st?.muted ?? false
            micVolume = st?.volume ?? AudioMixerStateReducer.micDefaultVolume
            if let activeDesc = allEndpointsCatalog.first(where: { $0.globalId == activeId && $0.isInput }),
               activeDesc.hostId != hostId,
               AudioMixerStateReducer.resolveMicReceiveEnabled(micReceivers: mixerState.micReceivers, hostId: hostId),
               !virtualMicStatus.isAvailable {
                micHint = "需安装 BlackHole 虚拟声卡"
            } else if virtualMicStatus.isAvailable && micHint == "需安装 BlackHole 虚拟声卡" {
                micHint = ""
            }
        } else {
            activeMicGlobalId = nil
            micMuted = false
            micVolume = 0
        }

        // 2. Hosts (always includes local MacBook + connected peer)
        var hostRows: [AudioMixerHostRow] = []
        let localSourceState = AudioMixerStateReducer.normalizeHostState(
            mixerState.hostSources[hostId] ?? VolumeMuteState(volume: 100, muted: false)
        )
        let activeMicIsRemote: Bool = {
            guard let activeId = mixerState.activeMicGlobalId,
                  let desc = allEndpointsCatalog.first(where: { $0.globalId == activeId && $0.isInput }) else {
                return false
            }
            return desc.hostId != hostId
        }()
        let localEffectiveReceivesMic = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: mixerState.micReceivers,
            hostId: hostId
        ) && !(activeMicIsRemote && !virtualMicStatus.isAvailable)
        hostRows.append(AudioMixerHostRow(
            hostId: hostId,
            name: localHostName,
            shortName: localHostShortName,
            osLabel: isDirectHardwareBypass ? "本机直出" : "macOS",
            volume: localSourceState.volume,
            muted: localSourceState.muted,
            receivesActiveMic: localEffectiveReceivesMic,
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
            let remoteSource = AudioMixerStateReducer.normalizeHostState(
                mixerState.hostSources[remoteHostId] ?? VolumeMuteState(volume: 80, muted: false)
            )
            let remoteCatalog = remoteCatalogsByHostId[remoteHostId]

            hostRows.append(AudioMixerHostRow(
                hostId: remoteHostId,
                name: remoteName,
                shortName: remoteShort,
                osLabel: remoteOsLabel,
                volume: remoteSource.volume,
                muted: remoteSource.muted,
                receivesActiveMic: AudioMixerStateReducer.resolveMicReceiveEnabled(
                    micReceivers: mixerState.micReceivers,
                    hostId: remoteHostId
                ),
                hasVirtualMicSink: remoteCatalog?.hasVirtualMicSink ?? false,
                virtualMicName: remoteCatalog?.virtualMicName ?? "",
                isLocal: false,
                isDirectBypass: false,
                captureUnavailableHint: nil
            ))
        }
        hosts = hostRows

        // 3. Outputs (physical topology dedup + M.name projection + fixed physical-host grouping & stable sort)
        let onlineHostIds = currentOnlineHostIds()
        let resolvedTopology = currentResolvedPhysicalTopology()
        let visibleOutputDescriptors = PhysicalTopologyAudioResolver.resolveOutputs(
            allEndpointsCatalog.filter { !$0.isInput },
            topology: resolvedTopology,
            localHostId: hostId
        )

        // 签名去重诊断日志：记录全部 .displaySpeaker 的物理绑定与拓扑可见性/投影名
        let visibleByGlobalId = Dictionary(uniqueKeysWithValues: visibleOutputDescriptors.map { ($0.globalId, $0) })
        let localTransportByUid = Dictionary(
            localEndpointsRaw.filter(\.isOutput).map { ($0.deviceUid, $0.transport.rawValue) },
            uniquingKeysWith: { first, _ in first }
        )
        let allDisplaySpeakers = allEndpointsCatalog
            .filter { !$0.isInput && $0.kind == .displaySpeaker }
            .sorted { PhysicalTopologyConfig.asciiLessThan($0.globalId, $1.globalId) }
        let topoBindSummary: String = allDisplaySpeakers.isEmpty
            ? "none"
            : allDisplaySpeakers.map { desc in
                let transport = (desc.hostId == hostId)
                    ? (localTransportByUid[desc.platformUid] ?? "unknown")
                    : "remote"
                let physKey = desc.physicalDisplayKey ?? "nil"
                let projected = visibleByGlobalId[desc.globalId]
                let topoVisible = (projected != nil)
                let projectedName = projected?.displayName ?? "-"
                return "host=\(desc.hostShortName)(\(desc.hostId)) uid=\(desc.platformUid) transport=\(transport) physicalDisplayKey=\(physKey) topoVisible=\(topoVisible) projectedName=\"\(projectedName)\""
            }.joined(separator: " | ")
        if topoBindSummary != lastLoggedDisplaySpeakerTopoDiagSummary {
            lastLoggedDisplaySpeakerTopoDiagSummary = topoBindSummary
            AudioDiagnosticsLog.info("[AudioTopoBind] \(topoBindSummary)")
        }
        let rawOutputRows: [AudioMixerOutputRow] = visibleOutputDescriptors
            .map { desc in
                let st = mixerState.outputDevices[desc.globalId] ?? VolumeMuteState(
                    volume: AudioMixerStateReducer.outputDefaultVolume,
                    muted: false
                )
                let isLocal = (desc.hostId == hostId)
                let routed = AudioMixerStateReducer.resolveEffectiveRoutedHosts(
                    state: mixerState,
                    outputGlobalId: desc.globalId,
                    onlineHostIds: onlineHostIds
                )
                return AudioMixerOutputRow(
                    descriptor: desc,
                    volume: st.volume,
                    muted: st.muted,
                    isLocal: isLocal,
                    isDefaultSystemOutput: isLocal && (desc.platformUid == defaultUid),
                    routedHostIds: routed
                )
            }

        outputs = rawOutputRows.sorted { lhs, rhs in
            AudioEndpointStableOrdering.isOutputOrderedBefore(
                lhs.descriptor,
                rhs.descriptor,
                localHostId: hostId
            )
        }

        syncMicLevelTimerAndState()
    }

    // MARK: Hardware & Digital Gain Application (Anti-Double-Attenuation Invariant)

    private func applyOutputGainAndMute(globalId: String, state: VolumeMuteState) {
        guard let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && !$0.isInput }) else {
            return
        }
        guard desc.hostId == localHostId else {
            return // Remote host applies its own hardware gain
        }
        cancelBluetoothMuteDebounce(forUid: desc.platformUid)

        // 铁律：共享物理显示器转为非活跃端口时绝对禁止调用 BLE/ADB/DDC 或系统硬件静音/改音量
        let onlineSpeakerEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
            from: allEndpointsCatalog
        )
        if PhysicalTopologyAudioResolver.shouldSkipHardwareMute(
            for: desc,
            resolvedTopology: currentResolvedPhysicalTopology(),
            onlineCatalogCanonicalEndpoints: onlineSpeakerEps
        ) {
            applyDigitalGainsToLocalSinks()
            return
        }

        // 防社死硬件静音守护门控：R(O) 为空时严禁主动解除硬件静音
        let hasEffectiveRoutes = !effectiveRoutedHosts(for: globalId).isEmpty
        let effectiveHardwareMuted = state.muted || !hasEffectiveRoutes

        let localHostState = mixerState.hostSources[localHostId] ?? VolumeMuteState(volume: 100, muted: false)
        let split = AudioCascadeGainCalculator.compute(
            hostVolume: localHostState.volume,
            hostMuted: localHostState.muted,
            outputVolume: state.volume,
            outputMuted: effectiveHardwareMuted,
            gainMode: desc.gainMode
        )

        switch desc.gainMode {
        case .osEndpointHardware:
            if let hwTarget = split.hardwareTargetPercent {
                let monitor = audioOutputMonitor
                let uid = desc.platformUid
                hardwareControlQueue.async {
                    if !effectiveHardwareMuted {
                        _ = monitor.setHardwareVolumeAndMute(
                            deviceUid: uid,
                            volumePercent: hwTarget,
                            muted: false
                        )
                    } else if state.muted {
                        _ = monitor.setHardwareVolumeAndMute(
                            deviceUid: uid,
                            volumePercent: hwTarget,
                            muted: true
                        )
                    }
                }
            }

        case .smartMonitorBleAdb:
            if let key = desc.linkedDisplayKey,
               let ctrl = smartControllersProvider().first(where: { $0.id.uuidString == key }) {
                if state.muted {
                    if !ctrl.isMuted {
                        ctrl.toggleMute(showHUD: false)
                    }
                } else if hasEffectiveRoutes, let hwTarget = split.hardwareTargetPercent {
                    let scaled = Int((Double(hwTarget) / 100.0 * Double(max(ctrl.volumeMax, 1))).rounded())
                    if scaled > 0 {
                        // Android BLE VOLUME 内置 ADJUST_UNMUTE，避免先调翻转式 toggleMute 产生静音状态竞态
                        ctrl.setVolume(scaled)
                    } else if ctrl.isMuted {
                        ctrl.toggleMute(showHUD: false)
                    }
                }
            }

        case .ddcHardwareVcp62:
            if let key = desc.linkedDisplayKey,
               let ext = externalControllersProvider().first(where: { $0.displayKey == key }) {
                if state.muted {
                    if !ext.isMuted {
                        ext.toggleMute()
                    }
                } else if hasEffectiveRoutes {
                    if ext.isMuted {
                        ext.toggleMute()
                    }
                    if let hwTarget = split.hardwareTargetPercent {
                        ext.setVolume(hwTarget)
                    }
                }
            }

        case .pureSoftwareDigital:
            // No hardware volume write; digitalStreamMultiplier carries full product.
            break
        }

        applyDigitalGainsToLocalSinks()
    }

    private func applyDigitalGainsToLocalSinks() {
        let localId = localHostId
        for (outGlobalId, sink) in localOutputSinks {
            guard let desc = allEndpointsCatalog.first(where: { $0.globalId == outGlobalId }),
                  let outState = mixerState.outputDevices[outGlobalId] else {
                continue
            }
            let routedSet = Set(effectiveRoutedHosts(for: outGlobalId))
            let rustSlot = rustRuntime.flatMap {
                rustOutputSlotsByGlobalId[outGlobalId] ?? $0.outputSlot(forGlobalId: outGlobalId)
            }
            let hwVolControlled = (desc.gainMode != .pureSoftwareDigital)

            for host in hosts {
                let isRouted = routedSet.contains(host.hostId)
                if !isRouted {
                    sink.updateSourceGain(sourceId: host.hostId, targetGain: 0.0)
                } else {
                    let split = AudioCascadeGainCalculator.compute(
                        hostVolume: host.volume,
                        hostMuted: host.muted,
                        outputVolume: outState.volume,
                        outputMuted: outState.muted,
                        gainMode: desc.gainMode
                    )
                    sink.updateSourceGain(sourceId: host.hostId, targetGain: split.digitalStreamMultiplier)
                }

                if let rt = rustRuntime, let slot = rustSlot {
                    let sourceShortId: UInt32? = (host.hostId == localId)
                        ? rt.localHostShortId
                        : peerShortIdByHostId[host.hostId]
                    if let sourceShortId, sourceShortId != 0 {
                        try? rt.setRouteGain(
                            sourceHostShortId: sourceShortId,
                            endpointSlot: slot,
                            hostVolPct: UInt8(max(0, min(100, host.volume))),
                            hostMuted: host.muted || !isRouted,
                            outVolPct: UInt8(max(0, min(100, outState.volume))),
                            outMuted: outState.muted,
                            hwVolControlled: hwVolControlled
                        )
                    }
                }
            }
        }
    }

    private var activeLocalMicSupportsHardwareInputVolume: Bool {
        guard let activeMicId = mixerState.activeMicGlobalId,
              let micDesc = allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput && $0.hostId == localHostId }),
              let ep = localEndpointsRaw.first(where: { $0.deviceUid == micDesc.platformUid && $0.isInput }) else {
            return false
        }
        return ep.supportsHardwareInputVolume
    }

    /// 调整本机活跃物理麦克风的软件采集增益/软件闭麦，并在非闭麦态执行单向硬件解静音保护与可选硬件输入音量同步；
    /// **严守 I-4 红线**：当 `isMicMuted == true` 时绝不调用任何硬件静音或音量写 API（仅靠纯软件零帧门控闭麦）。
    private func applyLocalMicGainAndSoftwareMute() {
        guard let activeMicId = mixerState.activeMicGlobalId,
              let micDesc = allEndpointsCatalog.first(where: {
                  $0.globalId == activeMicId && $0.isInput && $0.hostId == localHostId && $0.isOnline
              }) else {
            OSMemoryBarrier()
            if pumpBox.calibrationOnlyMicFlag.pointee == 0 {
                micCaptureEngine.setSoftwareGain(volumePercent: 0, globalMuted: true)
            }
            return
        }

        let ep = localEndpointsRaw.first(where: { $0.deviceUid == micDesc.platformUid && $0.isInput })
        let supportsHwInputVol = ep?.supportsHardwareInputVolume ?? false
        let st = mixerState.micStates[activeMicId]
        let isMicMuted = st?.muted ?? false
        let targetMicVolume = max(0, min(100, st?.volume ?? AudioMixerStateReducer.micDefaultVolume))
        let effectiveSwGainPercent = supportsHwInputVol ? 100 : targetMicVolume
        micCaptureEngine.setSoftwareGain(volumePercent: effectiveSwGainPercent, globalMuted: isMicMuted)

        guard !isMicMuted else { return }
        let monitor = audioOutputMonitor
        let uid = micDesc.platformUid
        let logBox = localMicHwLogBox
        hardwareControlQueue.async {
            let unmuteOk = monitor.setHardwareInputMute(
                deviceUid: uid,
                muted: false,
                restoreVolumePercent: targetMicVolume
            )
            if supportsHwInputVol {
                _ = monitor.setHardwareInputVolume(deviceUid: uid, volumePercent: targetMicVolume)
            }
            let summary = "localMic gain apply uid=\(uid) vol=\(targetMicVolume) hwVolSupported=\(supportsHwInputVol) unmutedHw=\(unmuteOk) (osHwMuteDisabled=true)"
            if logBox.lastSummary != summary {
                logBox.lastSummary = summary
                AudioDiagnosticsLog.info(summary)
            }
        }
    }

    /// 协调 macOS 系统默认输入设备（支持远端 Windows 麦接管虚拟麦、本机麦仅发远端不切系统输入、WAL 崩溃恢复与自动还原）。
    /// 锁序铁律：`@MainActor` 提取不可变快照 -> `hardwareControlQueue` 串行执行 HAL 读写，严禁反向 `sync` 回 `@MainActor`。
    private func reconcileLocalDefaultInputDevice() {
        let hostId = localHostId
        let activeMicDesc: AudioEndpointDescriptor? = {
            guard let activeMicId = mixerState.activeMicGlobalId else { return nil }
            return allEndpointsCatalog.first(where: {
                $0.globalId == activeMicId && $0.isInput && $0.isOnline
            })
        }()
        let localMacReceives = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: mixerState.micReceivers,
            hostId: hostId
        )
        let isMicMuted: Bool = {
            guard let activeMicId = activeMicDesc?.globalId else { return true }
            return mixerState.micStates[activeMicId]?.muted ?? false
        }()
        let request = DefaultInputReconcileRequest(
            activeMicHostId: activeMicDesc?.hostId,
            activeMicPlatformUid: activeMicDesc?.platformUid,
            localHostId: hostId,
            micMuted: isMicMuted,
            localMacReceives: localMacReceives,
            virtualMicAvailable: virtualMicBridge.status.isAvailable,
            virtualMicRunning: virtualMicBridge.isRunning,
            virtualMicUid: virtualMicBridge.targetDeviceUid
        )

        let reconciler = defaultInputReconciler
        hardwareControlQueue.async {
            let outcome = reconciler.reconcile(request)
            if outcome != .unchanged {
                AudioDiagnosticsLog.info("defaultInput reconcile -> \(outcome)")
            }
        }
    }

    private func armBluetoothProfileGuardIfNeeded(micUid: String?) {
        guard let micUid, !micUid.isEmpty else { return }
        let isBt = localEndpointsRaw.first(where: { $0.deviceUid == micUid && $0.isInput })?.transport == .bluetooth
            || micUid.lowercased().hasSuffix(":input")
        guard isBt else { return }
        let now = ProcessInfo.processInfo.systemUptime
        bluetoothProfileTransitionGuard.arm(bluetoothDeviceUid: micUid, nowUptime: now)
    }

    private var activeMicHasEffectiveRoute: Bool {
        guard let activeMicId = mixerState.activeMicGlobalId,
              let micDesc = allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput && $0.isOnline }) else {
            return false
        }
        let hostId = localHostId
        for onlineHost in currentOnlineHostIds() {
            guard AudioMixerStateReducer.resolveMicReceiveEnabled(
                micReceivers: mixerState.micReceivers,
                hostId: onlineHost
            ) else {
                continue
            }
            if micDesc.hostId != hostId && onlineHost == hostId && !virtualMicStatus.isAvailable {
                continue
            }
            return true
        }
        return false
    }

    private func cancelMicLevelTimer() {
        micLevelTimer?.setEventHandler {}
        micLevelTimer?.cancel()
        micLevelTimer = nil
    }

    private func syncMicLevelTimerAndState() {
        let shouldRun = activeMicHasEffectiveRoute && !micMuted
        if shouldRun {
            if micLevelTimer == nil {
                let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.main)
                timer.schedule(deadline: .now() + .milliseconds(40), repeating: .milliseconds(40), leeway: .milliseconds(5))
                timer.setEventHandler { [weak self] in
                    Task { @MainActor [weak self] in
                        self?.stepMicLevelTick()
                    }
                }
                micLevelTimer = timer
                timer.resume()
            }
        } else {
            cancelMicLevelTimer()
            micLevelBox.resetLocal()
            micLevelBox.resetRemoteRx()
            remotePeerDiagMicLevelPermille = 0
            let shouldNotifyUi = micLevelUiThrottle.reset()
            let uiVisible = isMicLevelUiVisibleProvider?() ?? true
            if micLevel != 0.0 || shouldNotifyUi {
                micLevel = 0.0
                if uiVisible {
                    objectWillChange.send()
                }
            }
            let now = ProcessInfo.processInfo.systemUptime
            if let finalZero = micLevelTxGate.evaluate(
                isCapturingAndUnmuted: false,
                currentPermille: 0,
                nowUptime: now
            ) {
                sendMicLevelDiagnosticStats(activeMicLevelPermille: finalZero)
            }
        }
    }

    private func stepMicLevelTick() {
        guard activeMicHasEffectiveRoute && !micMuted,
              let activeMicId = mixerState.activeMicGlobalId,
              let micDesc = allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput && $0.isOnline }) else {
            syncMicLevelTimerAndState()
            return
        }

        let hostId = localHostId
        let now = ProcessInfo.processInfo.systemUptime
        let curPermille: UInt16

        if micDesc.hostId == hostId {
            OSMemoryBarrier()
            let capturingNormally = micCaptureEngine.isRunning && (pumpBox.calibrationOnlyMicFlag.pointee == 0)
            curPermille = capturingNormally ? micLevelBox.readLocalPermille() : 0
            if let txPermille = micLevelTxGate.evaluate(
                isCapturingAndUnmuted: capturingNormally && !micMuted,
                currentPermille: curPermille,
                nowUptime: now
            ) {
                sendMicLevelDiagnosticStats(activeMicLevelPermille: txPermille)
            }
        } else {
            let localReceives = AudioMixerStateReducer.resolveMicReceiveEnabled(
                micReceivers: mixerState.micReceivers,
                hostId: hostId
            ) && virtualMicStatus.isAvailable
            if localReceives {
                curPermille = micLevelBox.readRemoteRxPermille()
            } else {
                curPermille = remotePeerDiagMicLevelPermille
            }
            if let finalZero = micLevelTxGate.evaluate(
                isCapturingAndUnmuted: false,
                currentPermille: 0,
                nowUptime: now
            ) {
                sendMicLevelDiagnosticStats(activeMicLevelPermille: finalZero)
            }
        }

        let clampedPermille = min(1000, curPermille)
        micLevel = Float(clampedPermille) / 1000.0
        let uiVisible = isMicLevelUiVisibleProvider?() ?? true
        if micLevelUiThrottle.shouldNotifyUi(currentPermille: clampedPermille, isUiVisible: uiVisible) {
            objectWillChange.send()
        }
    }

    private func sendMicLevelDiagnosticStats(activeMicLevelPermille: UInt16) {
        guard peerLink?.isConnected == true else { return }
        let (delayMs, erleDb) = aecEngine.metrics()
        let baseStats = udpEngine.makeDiagnosticStats(
            aecDelayMs: delayMs,
            aecErleDb: Double(erleDb)
        )
        let extPacket = AudioDiagnosticStatsWithMicLevelPacket(
            base: baseStats,
            activeMicLevelPermille: min(1000, activeMicLevelPermille)
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioDiagnosticStats, value: extPacket)
    }

    private func handleExternalHardwareInputVolumeChange(
        deviceUid: String,
        volumePercent: Int,
        isMuted: Bool
    ) {
        let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)
        guard allEndpointsCatalog.contains(where: { $0.globalId == globalId && $0.isInput }) else {
            return
        }
        let existing = mixerState.micStates[globalId]
        let isBluetoothInput = localEndpointsRaw.first(where: {
            $0.deviceUid == deviceUid && $0.isInput
        })?.transport == .bluetooth || deviceUid.lowercased().hasSuffix(":input")
        let userHasActiveUnmutedMic = (mixerState.activeMicGlobalId == globalId)
            && ((existing?.muted ?? false) == false)
        if isMuted && isBluetoothInput && userHasActiveUnmutedMic {
            AudioDiagnosticsLog.warn(
                "active bluetooth mic observed external hardware mute=1 (coreaudiod HFP transient); keeping UI unmuted and re-applying one-way hw unmute uid=\(deviceUid)"
            )
            applyLocalMicGainAndSoftwareMute()
            return
        }
        let stamp = nextStamp()
        let clampedVol = max(0, min(100, volumePercent))
        let resolvedPreMute = clampedVol > 0
            ? clampedVol
            : (existing?.preMuteVolume ?? AudioMixerStateReducer.micDefaultVolume)
        let updated = VolumeMuteState(
            volume: clampedVol,
            preMuteVolume: resolvedPreMute,
            muted: isMuted,
            stamp: stamp
        )
        mixerState.micStates[globalId] = updated
        publishViewState()
        reconcileAudioPipeline()
        sendTileMutationImmediately(entityKind: "mic", entityId: globalId, state: updated)
    }

    // MARK: Bidirectional Hardware Sync (AirPods Stem / System Volume)

    private func cancelBluetoothMuteDebounce(forUid deviceUid: String) {
        if let entry = pendingBluetoothMuteDebounce.removeValue(forKey: deviceUid) {
            entry.workItem.cancel()
        }
    }

    private func cancelBluetoothMuteDebounce(forGlobalId globalId: String) {
        if let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && !$0.isInput }) {
            cancelBluetoothMuteDebounce(forUid: desc.platformUid)
            return
        }
        let prefix = "\(localHostId)::"
        if globalId.hasPrefix(prefix) {
            cancelBluetoothMuteDebounce(forUid: String(globalId.dropFirst(prefix.count)))
        }
    }

    private func cancelAllBluetoothMuteDebounces() {
        for entry in pendingBluetoothMuteDebounce.values {
            entry.workItem.cancel()
        }
        pendingBluetoothMuteDebounce.removeAll()
    }

    private func applyObservedExternalOutputHardwareState(
        globalId: String,
        volumePercent: Int,
        isMuted: Bool
    ) {
        let stamp = nextStamp()
        let existing = mixerState.outputDevices[globalId]
        let clampedVol = max(0, min(100, volumePercent))
        let updated = VolumeMuteState(
            volume: clampedVol,
            preMuteVolume: clampedVol > 0 ? clampedVol : (existing?.preMuteVolume ?? AudioMixerStateReducer.outputDefaultVolume),
            muted: isMuted,
            stamp: stamp
        )
        mixerState.outputDevices[globalId] = updated
        publishViewState()
        reconcileAudioPipeline()
        sendTileMutationImmediately(entityKind: "output", entityId: globalId, state: updated)
    }

    private func handleExternalHardwareVolumeChange(
        deviceUid: String,
        volumePercent: Int,
        isMuted: Bool
    ) {
        let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)
        guard allEndpointsCatalog.contains(where: { $0.globalId == globalId && !$0.isInput }) else {
            return
        }
        let clampedVol = max(0, min(100, volumePercent))
        let existing = mixerState.outputDevices[globalId]
        let isBluetooth = localEndpointsRaw.first(where: { $0.deviceUid == deviceUid && $0.isOutput })?.transport == .bluetooth
        let isBypassDefaultActive = isDirectHardwareBypass
            && audioOutputMonitor.cachedDefaultOutputDeviceUid == deviceUid
            && (existing?.muted == false)
        let isActivelyPlaying = !effectiveRoutedHosts(for: globalId).isEmpty
            && (isBypassDefaultActive || localOutputSinks[globalId] != nil || inFlightSinkStartsByGlobalId[globalId] != nil)

        let decision = BluetoothHardwareMuteDebouncePolicy.evaluate(
            existingVolume: existing?.volume,
            existingMuted: existing?.muted,
            observedVolume: clampedVol,
            observedMuted: isMuted,
            isBluetooth: isBluetooth,
            isActivelyPlaying: isActivelyPlaying
        )

        switch decision {
        case .ignoreNoChange:
            if !isMuted {
                cancelBluetoothMuteDebounce(forUid: deviceUid)
            }
            return

        case .applyImmediately(let cancelPending):
            if cancelPending {
                cancelBluetoothMuteDebounce(forUid: deviceUid)
            }
            applyObservedExternalOutputHardwareState(
                globalId: globalId,
                volumePercent: clampedVol,
                isMuted: isMuted
            )

        case .debounceBluetoothTransientMute(let delayMs):
            cancelBluetoothMuteDebounce(forUid: deviceUid)
            nextBtDebounceToken &+= 1
            let token = nextBtDebounceToken
            let monitor = audioOutputMonitor
            let work = DispatchWorkItem { [weak self] in
                guard let self,
                      self.pendingBluetoothMuteDebounce[deviceUid]?.token == token else {
                    return
                }
                self.hardwareControlQueue.async { [weak self] in
                    let rechecked = monitor.readCurrentHardwareOutputVolumeAndMute(deviceUid: deviceUid)
                    Task { @MainActor [weak self] in
                        guard let self,
                              self.pendingBluetoothMuteDebounce[deviceUid]?.token == token else {
                            return
                        }
                        self.pendingBluetoothMuteDebounce.removeValue(forKey: deviceUid)
                        guard self.allEndpointsCatalog.contains(where: { $0.globalId == globalId && !$0.isInput && $0.isOnline }),
                              let rechecked else {
                            return
                        }
                        if rechecked.isMuted {
                            self.applyObservedExternalOutputHardwareState(
                                globalId: globalId,
                                volumePercent: rechecked.volumePercent,
                                isMuted: true
                            )
                        } else {
                            AudioDiagnosticsLog.info(
                                "suppressed transient bluetooth hardware mute glitch uid=\(deviceUid) recheckedVol=\(rechecked.volumePercent) recheckedMuted=false"
                            )
                            if self.mixerState.outputDevices[globalId]?.volume != rechecked.volumePercent {
                                self.applyObservedExternalOutputHardwareState(
                                    globalId: globalId,
                                    volumePercent: rechecked.volumePercent,
                                    isMuted: false
                                )
                            }
                        }
                    }
                }
            }
            pendingBluetoothMuteDebounce[deviceUid] = (token: token, workItem: work)
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(delayMs), execute: work)
        }
    }

    // MARK: Anti-Embarrassment Headphone Disconnect Hard Guard (§4.4)

    private func handleLocalHeadphoneDisconnected(deviceUid: String, displayName: String) {
        let nowUptime = ProcessInfo.processInfo.systemUptime
        bluetoothProfileTransitionGuard.pruneExpired(nowUptime: nowUptime)
        if bluetoothProfileTransitionGuard.isProtected(outputDeviceUid: deviceUid, nowUptime: nowUptime) {
            AudioDiagnosticsLog.info(
                "bluetooth HFP/A2DP 3s transition guard suppressed disconnect mute uid=\(deviceUid) name=\(displayName); scheduling 250ms re-reconcile"
            )
            let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)
            inFlightSinkStartsByGlobalId.removeValue(forKey: globalId)
            rustOutputSlotsByGlobalId.removeValue(forKey: globalId)
            halExecutor.cancelDevice(deviceKey: deviceUid)
            if let sink = localOutputSinks.removeValue(forKey: globalId) {
                retiredSinkUnderrunCount &+= sink.underrunCount
                detachRemoteRing(forOutputGlobalId: globalId, sink: sink)
                let registry = halSinkRegistry
                let rustRt = rustRuntime
                halExecutor.enqueueDeviceCleanup(deviceKey: sink.deviceUid) {
                    sink.detachRustRenderContext()
                    registry.stopAndRemove(sink)
                    rustRt?.releaseOutputEndpointSlot(globalId: globalId)
                }
            }
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(250)) { [weak self] in
                guard let self else { return }
                self.audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: true)
                self.reconcileAudioPipeline(forceHalReconcile: true)
            }
            return
        }

        cancelBluetoothMuteDebounce(forUid: deviceUid)
        let globalId = AudioEndpointDescriptor.makeGlobalId(hostId: localHostId, platformUid: deviceUid)

        // 1. Immediately detach bound AUHAL sink off MainActor and stop asynchronously on its per-device HAL queue
        inFlightSinkStartsByGlobalId.removeValue(forKey: globalId)
        rustOutputSlotsByGlobalId.removeValue(forKey: globalId)
        halExecutor.cancelDevice(deviceKey: deviceUid)
        if let sink = localOutputSinks.removeValue(forKey: globalId) {
            retiredSinkUnderrunCount &+= sink.underrunCount
            detachRemoteRing(forOutputGlobalId: globalId, sink: sink)
            let registry = halSinkRegistry
            let rustRt = rustRuntime
            halExecutor.enqueueDeviceCleanup(deviceKey: sink.deviceUid) {
                sink.detachRustRenderContext()
                registry.stopAndRemove(sink)
                rustRt?.releaseOutputEndpointSlot(globalId: globalId)
            }
        }
        degradedOutputGlobalIds.remove(globalId)

        // 2. Apply pure reducer disconnect guard (NEVER auto-unmutes builtInSpeaker or transfers routes)
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.handleEndpointDisconnected(
            state: &mixerState,
            catalog: &allEndpointsCatalog,
            globalId: globalId,
            localHostId: localHostId,
            nowStamp: stamp,
            onlineHostIds: currentOnlineHostIds()
        )

        // Reflect suspended flag in localOutputs cache
        if let idx = localOutputs.firstIndex(where: { $0.globalId == globalId }) {
            localOutputs[idx].isOnline = false
            localOutputs[idx].isSuspendedByDisconnect = result.suspendedByDisconnect
        }

        // 3. If no other local outputs are active, idempotently enforce hardware mute on all muted built-in speakers & default output!
        if result.shouldEngageLocalMuteGuard {
            enforceMutedLocalSpeakersHardwareGuard(defaultUid: audioOutputMonitor.cachedDefaultOutputDeviceUid)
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
                autoHideDelay: 2.0,
                targetDisplayId: cursorDisplayIdProvider()
            )
            AudioDiagnosticsLog.info("防社死保护已触发：耳机「\(displayName)」断连，已挂起并静默默认扬声器")
        }
    }

    // MARK: Pipeline Reconciliation (DirectHardwareBypass / ManagedMixerGraph / AEC3 / Subscriptions)

    private func reconcileAudioPipeline(forceHalReconcile: Bool = false) {
        // 冷启首次默认输出端点探测完成前，禁止因空目录误判 bypass=false 而创建/销毁 CATap 聚合设备
        guard hasCompletedInitialCatalogProbe
            || !localEndpointsRaw.isEmpty
            || audioOutputMonitor.cachedDefaultOutputDeviceUid != nil else {
            return
        }
        syncUdpSubscribersFromCachedSubscriptions()

        let hostId = localHostId
        let defaultUid = audioOutputMonitor.cachedDefaultOutputDeviceUid
        let defaultGlobalId = defaultUid.map { AudioEndpointDescriptor.makeGlobalId(hostId: hostId, platformUid: $0) }
        let peerId = (peerLink?.isConnected == true) ? peerLink?.connectedPeerHostId : nil
        let onlineHostIds = currentOnlineHostIds()
        let resolvedTopology = currentResolvedPhysicalTopology()
        let onlineSpeakerEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
            from: allEndpointsCatalog
        )
        let topologyIndex = resolvedTopology.map {
            PhysicalTopologyAudioResolver.buildIndex(
                resolved: $0,
                onlineCatalogCanonicalEndpoints: onlineSpeakerEps
            )
        } ?? [:]

        // 仅当输出在线、未断连挂起、在物理拓扑下处于活跃端口、未静音且 effectiveRoutedHosts 非空时视为活跃输出；
        // 若正在对该本机输出执行 Log-Chirp 标定（calibratingOutputGlobalId），亦允许启动其 Sink 以注册 renderSlot。
        let activeLocalOutputs = allEndpointsCatalog.filter { desc in
            guard !desc.isInput,
                  desc.hostId == hostId,
                  desc.isOnline,
                  !desc.isSuspendedByDisconnect,
                  !PhysicalTopologyAudioResolver.isEndpointInactive(desc, in: topologyIndex) else {
                return false
            }
            if calibratingOutputGlobalId == desc.globalId {
                return true
            }
            return (mixerState.outputDevices[desc.globalId]?.muted == false)
                && !effectiveRoutedHosts(for: desc.globalId).isEmpty
        }
        // 清理已离线、已断连或已被用户静音/断开路由的陈旧瞬态降级标记，保证 degradedOutputGlobalIds 仅含仍需自动恢复的活跃输出
        let activeLocalIdSet = Set(activeLocalOutputs.map(\.globalId))
        degradedOutputGlobalIds = degradedOutputGlobalIds.intersection(activeLocalIdSet)

        let healthyActiveLocalOutputs = activeLocalOutputs.filter { !degradedOutputGlobalIds.contains($0.globalId) }
        let hasTransientDegradedOutputs = !degradedOutputGlobalIds.isEmpty
        let defaultOutputSupportsHardwareMute = currentDefaultOutputSupportsHardwareMute(defaultUid: defaultUid)
        let defaultOutputEffectiveRoutedHosts: [String] = defaultGlobalId.map { effectiveRoutedHosts(for: $0) } ?? []
        let defaultIsHealthyActive = defaultGlobalId.map { gid in
            healthyActiveLocalOutputs.contains { $0.globalId == gid }
        } ?? false

        let activeAllOutputs = allEndpointsCatalog.filter { desc in
            !desc.isInput
                && desc.isOnline
                && !desc.isSuspendedByDisconnect
                && !PhysicalTopologyAudioResolver.isEndpointInactive(desc, in: topologyIndex)
                && onlineHostIds.contains(desc.hostId)
                && (mixerState.outputDevices[desc.globalId]?.muted == false)
                && ((mixerState.outputDevices[desc.globalId]?.volume ?? 0) > 0)
                && !degradedOutputGlobalIds.contains(desc.globalId)
                && !effectiveRoutedHosts(for: desc.globalId).isEmpty
        }
        let remoteActiveLoudspeakers = activeAllOutputs.filter { desc in
            desc.hostId != hostId && desc.isLoudspeakerOutput
        }
        let remoteActiveLoudspeakersRoutingPeer = remoteActiveLoudspeakers.filter { desc in
            guard let peerId else { return false }
            return effectiveRoutedHosts(for: desc.globalId).contains(peerId)
        }
        let remoteActiveLoudspeakersRoutingLocal = remoteActiveLoudspeakers.filter { desc in
            effectiveRoutedHosts(for: desc.globalId).contains(hostId)
        }

        let isLocalActiveMic: Bool = {
            guard let micId = mixerState.activeMicGlobalId,
                  let micDesc = allEndpointsCatalog.first(where: { $0.globalId == micId && $0.isInput }) else {
                return false
            }
            return micDesc.hostId == hostId && micDesc.isOnline
        }()

        let localHostState = mixerState.hostSources[hostId] ?? VolumeMuteState(volume: 100, muted: false)

        // AEC3 zero-config decision: 区分全局拓扑是否需要 AEC 与本机管线是否真的需要运行本地 AEC3
        // 当活跃麦克风位于远端主机（如 Windows 端）时，Mac 本机不跑本地 AEC3，绝不误拦 DirectHardwareBypass
        let shouldAec = AudioAecDecision.shouldActivateAec3(
            state: mixerState,
            catalog: allEndpointsCatalog,
            onlineHostIds: onlineHostIds,
            autoSpeakerAecEnabled: autoSpeakerAec,
            degradedOutputGlobalIds: degradedOutputGlobalIds
        )
        let localShouldEngageAec = AudioAecDecision.shouldEngageLocalAec3(
            globalShouldActivateAec3: shouldAec,
            isLocalActiveMic: isLocalActiveMic
        )
        aecEngine.setEngaged(localShouldEngageAec)
        if aecCurrentlyActive != localShouldEngageAec {
            aecCurrentlyActive = localShouldEngageAec
        }

        let hasRemoteSubscribersToLocalSystemAudio = peerSubscriptionByHostId.values.contains { $0.wantSystemAudio }
        let anyPeerWantsMic = (peerLink?.isConnected == true)
            && peerSubscriptionByHostId.values.contains { $0.wantActiveMic }
        let wantRemoteSystemAudio = AudioStreamSubscriptionPolicy.shouldSubscribeRemoteSystemAudio(
            state: mixerState,
            catalog: allEndpointsCatalog,
            onlineHostIds: onlineHostIds,
            localHostId: hostId,
            peerHostId: peerId,
            anyPeerWantsMic: anyPeerWantsMic,
            localHasVirtualMicSink: virtualMicStatus.isAvailable,
            autoSpeakerAecEnabled: autoSpeakerAec,
            degradedOutputGlobalIds: degradedOutputGlobalIds
        )

        let defaultOutputDesc = defaultGlobalId.flatMap { gid in
            allEndpointsCatalog.first(where: { $0.globalId == gid && !$0.isInput })
        }
        let defaultOutputGainMode = defaultOutputDesc?.gainMode
        let defaultOutputVolume = defaultGlobalId.flatMap { mixerState.outputDevices[$0]?.volume } ?? 100

        let bypass = AudioBypassPolicy.shouldUseDirectHardwareBypass(
            hasIncomingRemoteStreams: wantRemoteSystemAudio,
            hasRemoteSubscribersToLocalSystemAudio: hasRemoteSubscribersToLocalSystemAudio,
            activeLocalOutputGlobalIds: healthyActiveLocalOutputs.map(\.globalId),
            systemDefaultOutputGlobalId: defaultGlobalId,
            localHostSourceVolume: localHostState.volume,
            localHostSourceMuted: localHostState.muted,
            defaultOutputSupportsHardwareMute: defaultOutputSupportsHardwareMute,
            hasTransientDegradedOutputs: hasTransientDegradedOutputs,
            localHostId: hostId,
            defaultOutputEffectiveRoutedHosts: defaultOutputEffectiveRoutedHosts,
            shouldActivateAec3: localShouldEngageAec,
            defaultOutputGainMode: defaultOutputGainMode,
            defaultOutputVolume: defaultOutputVolume,
            isCalibrating: calibratingOutputGlobalId != nil
        )

        if isDirectHardwareBypass != bypass {
            isDirectHardwareBypass = bypass
            AudioDiagnosticsLog.info(
                "pipeline mode switched -> \(bypass ? "DirectHardwareBypass" : "ManagedMixerGraph") (healthyLocalOutputs=\(healthyActiveLocalOutputs.count), degradedLocalOutputs=\(degradedOutputGlobalIds.count), defaultRouted=\(defaultOutputEffectiveRoutedHosts), defaultHwMute=\(defaultOutputSupportsHardwareMute), aec=\(localShouldEngageAec))"
            )
            publishViewState()
        }

        // 解静音兜底闭环：无论处于 ManagedMixerGraph 还是 DirectHardwareBypass，只要本机
        // osEndpointHardware 输出属于健康活跃输出（已严格满足 !muted && !R(O).isEmpty && !degraded），
        // 当管线模式切换或新进入活跃集合时统一执行一次原子解静音 + 音量同步，
        // 根绝 UI 活跃但 CoreAudio HAL 锁死 Mute=1 的分裂态（含瞬态降级恢复直入 Bypass 路径）。
        let currentActiveOsHardwareGlobalIds = Set(
            healthyActiveLocalOutputs
                .filter { $0.gainMode == .osEndpointHardware }
                .map(\.globalId)
        )
        let pipelineModeChanged = (lastWasDirectHardwareBypass != bypass)
        let newlyActiveOsHardwareIds = pipelineModeChanged
            ? currentActiveOsHardwareGlobalIds
            : currentActiveOsHardwareGlobalIds.subtracting(lastManagedActiveOsHardwareGlobalIds)
        lastWasDirectHardwareBypass = bypass
        lastManagedActiveOsHardwareGlobalIds = currentActiveOsHardwareGlobalIds
        for gid in newlyActiveOsHardwareIds {
            if let st = mixerState.outputDevices[gid],
               !st.muted,
               !effectiveRoutedHosts(for: gid).isEmpty {
                applyOutputGainAndMute(globalId: gid, state: st)
            }
        }

        var sinksToStop: [CoreAudioDirectedOutputSink] = []
        var desiredSinksToStart: [DesiredSinkSpec] = []
        let wantProcessTap: Bool
        let suppressNativeDirectOut: Bool

        if bypass {
            wantProcessTap = false
            suppressNativeDirectOut = false
            for (id, sink) in localOutputSinks {
                retiredSinkUnderrunCount &+= sink.underrunCount
                rustOutputSlotsByGlobalId.removeValue(forKey: id)
                detachRemoteRing(forOutputGlobalId: id, sink: sink)
                sinksToStop.append(sink)
            }
            localOutputSinks.removeAll()
            sinkRemoteAttachments.removeAll()
            detachRemoteAecRefRing()
        } else {
            let anyActiveLocalOutputRoutesLocal = healthyActiveLocalOutputs.contains { desc in
                effectiveRoutedHosts(for: desc.globalId).contains(hostId)
            }
            let defaultOutputRoutesLocalHost = defaultOutputEffectiveRoutedHosts.contains(hostId)
            // 默认输出仅接入远端 {Remote} 时，强制开启 ProcessTap(suppressNativeDirectOutput: true) 静默 Mac 原生直出（零本机漏音）
            let defaultOutputIsActiveAndRemoteOnly = defaultIsHealthyActive
                && !defaultOutputRoutesLocalHost
            let defaultOutputNeedsTapSuppression = !defaultIsHealthyActive
                && (hasTransientDegradedOutputs || !defaultOutputSupportsHardwareMute)
            let needSilenceSuppressionTap = defaultOutputNeedsTapSuppression || defaultOutputIsActiveAndRemoteOnly
            let needLocalCapture = (!localHostState.muted && (hasRemoteSubscribersToLocalSystemAudio || anyActiveLocalOutputRoutesLocal))
                || (localHostState.muted && (anyActiveLocalOutputRoutesLocal || !defaultOutputSupportsHardwareMute))
                || (localShouldEngageAec && !remoteActiveLoudspeakersRoutingLocal.isEmpty)
                || needSilenceSuppressionTap
            wantProcessTap = needLocalCapture && systemCaptureCapability.isCaptureSupported
            suppressNativeDirectOut = AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
                defaultOutputIsHealthyActiveLocalSink: defaultIsHealthyActive,
                needSilenceSuppressionTap: needSilenceSuppressionTap,
                defaultOutputRoutesLocalHost: defaultOutputRoutesLocalHost
            )

            let (removedSinks, toStartSpecs) = prepareLocalOutputSinksPlan(activeLocalOutputs: activeLocalOutputs)
            sinksToStop.append(contentsOf: removedSinks)
            desiredSinksToStart = toStartSpecs

            applyDigitalGainsToLocalSinks()
            reconcileRemoteAecRefRing(
                shouldAec: localShouldEngageAec && wantRemoteSystemAudio,
                isLocalActiveMic: isLocalActiveMic,
                peerId: peerId,
                remoteActiveLoudspeakers: remoteActiveLoudspeakersRoutingPeer
            )
        }

        // 无健康激活本地输出或默认输出本身未路由/已静音时，幂等补齐本地静音/未连接扬声器与默认输出硬件静音，严防社死外放；
        // 若 ProcessTap 已启用 mutedWhenTapped 干净静默原生直出且未降级失败，则避免多此一举把默认扬声器硬件设为 muted（不污染菜单栏静音图标）
        if healthyActiveLocalOutputs.isEmpty || !defaultIsHealthyActive {
            let tapCoversDefaultSilence = !bypass
                && wantProcessTap
                && suppressNativeDirectOut
                && !failureBackoff.isDegraded(key: Self.processTapBackoffKey)
            enforceMutedLocalSpeakersHardwareGuard(
                defaultUid: defaultUid,
                defaultSilencedByProcessTap: tapCoversDefaultSilence
            )
        }

        let micPlan = prepareMicPipelinePlan()

        // 蓝牙麦启停时武装 3.0s HFP/A2DP 切换保护窗，防止同副耳机 eSCO 重协商瞬态误触发防外放断连静音
        let nextDesiredLocalMicUid = micPlan.wantLocalMicCapture ? micPlan.localMicDeviceUid : nil
        if lastDesiredLocalMicDeviceUid != nextDesiredLocalMicUid {
            armBluetoothProfileGuardIfNeeded(micUid: lastDesiredLocalMicDeviceUid)
            armBluetoothProfileGuardIfNeeded(micUid: nextDesiredLocalMicUid)
            lastDesiredLocalMicDeviceUid = nextDesiredLocalMicUid
        }
        applyLocalMicGainAndSoftwareMute()
        reconcileLocalDefaultInputDevice()

        // Compute cross-host remote loudspeaker AEC3 weights strictly for loudspeakers routing the respective host
        let remotePeerAecWeight: Float = {
            guard !bypass, localShouldEngageAec, wantRemoteSystemAudio, isLocalActiveMic,
                  let peerId,
                  !remoteActiveLoudspeakersRoutingPeer.isEmpty else { return 0.0 }
            let peerHostState = mixerState.hostSources[peerId] ?? VolumeMuteState(volume: 80, muted: false)
            guard !peerHostState.muted else { return 0.0 }
            let hostGain = Float(max(0, min(100, peerHostState.volume))) / 100.0
            var sum: Float = 0.0
            for desc in remoteActiveLoudspeakersRoutingPeer {
                let outVol = mixerState.outputDevices[desc.globalId]?.volume ?? AudioMixerStateReducer.outputDefaultVolume
                sum += hostGain * (Float(max(0, min(100, outVol))) / 100.0)
            }
            return min(2.0, sum)
        }()

        let remoteLocalHostAecWeight: Float = {
            guard !bypass, localShouldEngageAec, isLocalActiveMic,
                  !localHostState.muted,
                  hasRemoteSubscribersToLocalSystemAudio,
                  !remoteActiveLoudspeakersRoutingLocal.isEmpty else { return 0.0 }
            let hostGain = Float(max(0, min(100, localHostState.volume))) / 100.0
            var sum: Float = 0.0
            for desc in remoteActiveLoudspeakersRoutingLocal {
                let outVol = mixerState.outputDevices[desc.globalId]?.volume ?? AudioMixerStateReducer.outputDefaultVolume
                sum += hostGain * (Float(max(0, min(100, outVol))) / 100.0)
            }
            return min(2.0, sum)
        }()

        syncPumpBoxSnapshot(
            bypass: bypass,
            shouldAec: localShouldEngageAec,
            remotePeerAecWeight: remotePeerAecWeight,
            remoteLocalHostAecWeight: remoteLocalHostAecWeight
        )

        updateRustSyncGroupBudget(
            activeAllOutputs: activeAllOutputs,
            onlineHostIds: onlineHostIds
        )

        var pumpThreadToDrain: Thread?
        if !bypass || micPlan.needRemoteMicPump {
            ensureAudioPumpThreadRunning()
        } else {
            pumpThreadToDrain = detachAudioPumpThreadForAsyncStop()
        }

        // 1. Cancel obsolete per-device sink starts and stop removed sinks on their own device queues
        //    so a 10s AudioOutputUnitStart hang on a faulty HDMI monitor NEVER stalls ProcessTap or healthy sinks.
        if bypass {
            halExecutor.cancelAllDevices()
            inFlightSinkStartsByGlobalId.removeAll()
        } else {
            let desiredGlobalIds = Set(activeLocalOutputs.map(\.globalId))
            for (gId, entry) in inFlightSinkStartsByGlobalId where !desiredGlobalIds.contains(gId) {
                halExecutor.cancelDevice(deviceKey: entry.deviceUid)
                inFlightSinkStartsByGlobalId.removeValue(forKey: gId)
            }
        }

        if let threadToDrain = pumpThreadToDrain {
            let drainBox = UncheckedSendableThreadBox(thread: threadToDrain)
            halExecutor.enqueueCleanup {
                Self.drainAudioPumpThread(drainBox.thread)
            }
        }

        if !sinksToStop.isEmpty {
            let registry = halSinkRegistry
            let rustRt = rustRuntime
            let stopHostId = hostId
            for sink in sinksToStop {
                let gId = AudioEndpointDescriptor.makeGlobalId(hostId: stopHostId, platformUid: sink.deviceUid)
                inFlightSinkStartsByGlobalId.removeValue(forKey: gId)
                rustOutputSlotsByGlobalId.removeValue(forKey: gId)
                halExecutor.cancelDevice(deviceKey: sink.deviceUid)
                halExecutor.enqueueDeviceCleanup(deviceKey: sink.deviceUid) {
                    sink.detachRustRenderContext()
                    registry.stopAndRemove(sink)
                    rustRt?.releaseOutputEndpointSlot(globalId: gId)
                }
            }
        }

        // 2. Build hardware topology signature (excluding software volume/gain) & tracked backoff keys
        let targetSinkTopologySpecs: [AudioHalSinkTopologySpec] = bypass ? [] : activeLocalOutputs.compactMap { desc in
            guard let ep = localEndpointsRaw.first(where: { $0.deviceUid == desc.platformUid && $0.isOutput }) else {
                return nil
            }
            return AudioHalSinkTopologySpec(
                globalId: desc.globalId,
                deviceId: ep.deviceId,
                channelCount: max(1, min(2, ep.outputChannelCount)),
                isLoudspeaker: desc.isLoudspeakerOutput
            )
        }
        let topologySignature = AudioHalTopologySignature(
            bypass: bypass,
            wantProcessTap: wantProcessTap,
            suppressNativeDirectOut: suppressNativeDirectOut,
            targetSinks: targetSinkTopologySpecs,
            wantLocalMicCapture: micPlan.wantLocalMicCapture,
            localMicDeviceId: micPlan.localMicDeviceId,
            wantVirtualMicBridge: micPlan.wantVirtualMicBridge,
            virtualMicDeviceUid: micPlan.virtualMicDeviceUid
        )

        let activeHostCount = (localHostState.muted ? 0 : 1)
            + (peerId.flatMap { (mixerState.hostSources[$0]?.muted ?? false) ? nil : 1 } ?? 0)
        let activeOutputsText = healthyActiveLocalOutputs
            .sorted { $0.platformUid < $1.platformUid }
            .map { "\($0.platformUid)(\($0.gainMode.rawValue))" }
            .joined(separator: ",")
        let degradedOutputsText = activeLocalOutputs
            .filter { degradedOutputGlobalIds.contains($0.globalId) }
            .sorted { $0.platformUid < $1.platformUid }
            .map(\.platformUid)
            .joined(separator: ",")
        let tapText = "\(topologySignature.wantProcessTap ? "on" : "off")(suppress=\(topologySignature.suppressNativeDirectOut))"
        let micText: String = {
            guard let activeMicId = mixerState.activeMicGlobalId else { return "none" }
            return allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput })?.platformUid ?? activeMicId
        }()
        let vmicText = topologySignature.virtualMicDeviceUid ?? "none"
        let routingSummary = "routing changed: mode=\(topologySignature.bypass ? "bypass" : "managed") activeHosts=\(activeHostCount) activeOutputs=[\(activeOutputsText)] degraded=[\(degradedOutputsText)] tap=\(tapText) mic=\(micText) vmic=\(vmicText)"
        if routingSummary != lastLoggedRoutingSummary {
            lastLoggedRoutingSummary = routingSummary
            AudioDiagnosticsLog.info(routingSummary)
        }

        var trackedBackoffKeys: [String] = []
        if !bypass && wantProcessTap {
            trackedBackoffKeys.append(Self.processTapBackoffKey)
        }
        if !bypass {
            for desc in activeLocalOutputs {
                trackedBackoffKeys.append(Self.sinkBackoffKey(desc.platformUid))
            }
        }
        if micPlan.wantLocalMicCapture, let micUid = micPlan.localMicDeviceUid {
            trackedBackoffKeys.append(Self.micBackoffKey(micUid))
        }
        if micPlan.wantVirtualMicBridge, let vmicUid = micPlan.virtualMicDeviceUid {
            trackedBackoffKeys.append(Self.virtualMicBackoffKey(vmicUid))
        }
        lastTrackedBackoffKeys = trackedBackoffKeys

        // 3. Topology signature debounce: skip halExecutor.enqueueLatest if hardware topology is unchanged,
        // no backoff cooldown has expired for retry, and all required active components are already ready or in-flight.
        let halInFlight = (halReconcileInFlightGeneration != nil)
            && (halReconcileInFlightGeneration == lastDispatchedGeneration)
            && halExecutor.isCurrent(lastDispatchedGeneration)
        let signatureUnchanged = (lastDispatchedTopologySignature == topologySignature)
            && halExecutor.isCurrent(lastDispatchedGeneration)
        let hasExpiredBackoff = failureBackoff.hasExpiredDegradedEntry(for: trackedBackoffKeys)
        let pendingSinksToStart = desiredSinksToStart.filter { spec in
            inFlightSinkStartsByGlobalId[spec.globalId] == nil
        }

        let hasUnstartedAttemptableComponent: Bool = {
            if !bypass && !pendingSinksToStart.isEmpty {
                return true
            }
            if halInFlight { return false }
            if !bypass && wantProcessTap && !processTapCapture.isRunning
                && failureBackoff.canAttempt(key: Self.processTapBackoffKey) {
                return true
            }
            if micPlan.wantLocalMicCapture,
               let micDevId = micPlan.localMicDeviceId,
               let micUid = micPlan.localMicDeviceUid,
               (!micCaptureEngine.isRunning || micCaptureEngine.currentDeviceId != micDevId),
               failureBackoff.canAttempt(key: Self.micBackoffKey(micUid)) {
                return true
            }
            if micPlan.wantVirtualMicBridge,
               let vmicUid = micPlan.virtualMicDeviceUid,
               !virtualMicBridge.isRunning,
               failureBackoff.canAttempt(key: Self.virtualMicBackoffKey(vmicUid)) {
                return true
            }
            return false
        }()

        let shouldDispatchHal = forceHalReconcile
            || !signatureUnchanged
            || !sinksToStop.isEmpty
            || pumpThreadToDrain != nil
            || hasExpiredBackoff
            || hasUnstartedAttemptableComponent

        if shouldDispatchHal {
            let plan = AudioHalReconcilePlan(
                localHostId: hostId,
                bypass: bypass,
                wantProcessTap: wantProcessTap,
                suppressNativeDirectOut: suppressNativeDirectOut,
                desiredSinks: pendingSinksToStart,
                wantLocalMicCapture: micPlan.wantLocalMicCapture,
                localMicDeviceId: micPlan.localMicDeviceId,
                localMicDeviceUid: micPlan.localMicDeviceUid,
                wantVirtualMicBridge: micPlan.wantVirtualMicBridge,
                virtualMicDeviceUid: micPlan.virtualMicDeviceUid
            )
            scheduleAsyncHalReconcile(plan, signature: topologySignature)
        }

        scheduleBackoffRetryTimerIfNeeded(for: trackedBackoffKeys)

        sendStreamSubscriptionIfNeeded(
            wantRemoteSystemAudio: wantRemoteSystemAudio
        )
    }

    private func syncPumpBoxSnapshot(
        bypass: Bool? = nil,
        shouldAec: Bool? = nil,
        remotePeerAecWeight: Float? = nil,
        remoteLocalHostAecWeight: Float? = nil
    ) {
        let activeSinks = Array(localOutputSinks.values)
        let localFeedRings = activeSinks.compactMap { $0.ringBuffer(forSourceId: localHostId) }
        let localReceivesMic = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: mixerState.micReceivers,
            hostId: localHostId
        )
        var peerHostByShort: [UInt32: String] = [:]
        for (hostId, shortId) in peerShortIdByHostId {
            peerHostByShort[shortId] = hostId
        }

        // Compute Rust sync render slot mappings for local pump fan-out & remote UDP ingest
        var localRenderSlotMask: UInt32 = 0
        var slotsByPeerShort: [UInt32: [UInt32]] = [:]
        if let rt = rustRuntime {
            for (outGlobalId, _) in localOutputSinks {
                guard let slot = rustOutputSlotsByGlobalId[outGlobalId] ?? rt.outputSlot(forGlobalId: outGlobalId) else {
                    continue
                }
                let routed = Set(effectiveRoutedHosts(for: outGlobalId))
                if routed.contains(localHostId), slot < 16 {
                    localRenderSlotMask |= (UInt32(1) << slot)
                }
                for (peerId, shortId) in peerShortIdByHostId where routed.contains(peerId) {
                    slotsByPeerShort[shortId, default: []].append(slot)
                }
            }
        }

        pumpBox.lock.lock()
        pumpBox.sinks = activeSinks
        pumpBox.peerHostIdByShortId = peerHostByShort
        pumpBox.localHostFeedRings = localFeedRings
        pumpBox.rustLocalRenderSlotMask = localRenderSlotMask
        pumpBox.rustRenderSlotsByPeerShortId = slotsByPeerShort
        if let bypass, let shouldAec {
            pumpBox.aecEnabled = (!bypass && shouldAec)
        }
        pumpBox.remoteAecRefRing = remoteAecRefAttachment?.ring
        if let remotePeerAecWeight {
            pumpBox.remotePeerAecWeight = remotePeerAecWeight
        }
        if let remoteLocalHostAecWeight {
            pumpBox.remoteLocalHostAecWeight = remoteLocalHostAecWeight
        }
        pumpBox.remoteMicRing = remoteMicAttachment?.ring
        pumpBox.localReceivesMic = localReceivesMic
        if bypass == true {
            pumpBox.lastActiveCodec = "idle"
        }
        pumpBox.lock.unlock()
        pumpBox.signalWake()
    }

    private func scheduleAsyncHalReconcile(
        _ plan: AudioHalReconcilePlan,
        signature: AudioHalTopologySignature
    ) {
        let tap = processTapCapture
        let mic = micCaptureEngine
        let vmic = virtualMicBridge
        let backoff = failureBackoff
        let executor = halExecutor
        let registry = halSinkRegistry
        let rustRt = rustRuntime
        let wakePumpBox = pumpBox
        let savedOffsetsByGlobalId = Dictionary(
            uniqueKeysWithValues: plan.desiredSinks.map { ($0.globalId, userAcousticOffsetMs(for: $0.globalId)) }
        )

        let dispatchedGen = halExecutor.enqueueLatest(onSkippedStale: { staleGen in
            AudioDiagnosticsLog.info("skipped stale HAL reconcile gen=\(staleGen)")
        }) { [weak self] gen, isCurrent in
            defer {
                Task { @MainActor [weak self] in
                    self?.markHalReconcileCompleted(generation: gen)
                }
            }

            // --- A. ProcessTap Capture ---
            if plan.bypass || !plan.wantProcessTap {
                if tap.isRunning {
                    tap.stop()
                }
            } else if isCurrent() {
                let tapKey = Self.processTapBackoffKey
                if !backoff.canAttempt(key: tapKey) {
                    let rem = backoff.remainingCooldownSeconds(key: tapKey)
                    AudioDiagnosticsLog.throttledWarn(key: "backoff::\(tapKey)") { suppressed in
                        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                        return String(format: "processTap start skipped (backoff cooldown=%.1fs)%@", rem, suffix)
                    }
                } else {
                    let startNs = DispatchTime.now().uptimeNanoseconds
                    do {
                        if !tap.isRunning {
                            try tap.start(suppressNativeDirectOutput: plan.suppressNativeDirectOut)
                            wakePumpBox.signalWake()
                        } else if tap.suppressNativeDirectOutput != plan.suppressNativeDirectOut {
                            try tap.setSuppressNativeDirectOutput(plan.suppressNativeDirectOut)
                            wakePumpBox.signalWake()
                        }
                        if !isCurrent() {
                            AudioDiagnosticsLog.info("discarding stale processTap start gen=\(gen)")
                            tap.stop()
                            return
                        }
                        AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(tapKey)")
                        AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(tapKey)")
                        if backoff.recordSuccess(key: tapKey) {
                            AudioDiagnosticsLog.info("processTap recovered from previous failure gen=\(gen)")
                        }
                    } catch {
                        tap.stop()
                        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                        let errText = AudioHalStatusFormatter.describeError(error)
                        let statusTag = AudioHalStatusFormatter.statusTag(for: error)
                        let outcome = backoff.recordFailure(key: tapKey, errorDescription: errText)
                        AudioDiagnosticsLog.throttledError(key: "fail::\(tapKey)::\(statusTag)") { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return String(
                                format: "processTap start/reconfig failed gen=%llu elapsed=%dms failures=%d cooldown=%.1fs err=%@%@",
                                gen, ms, outcome.failureCount, outcome.cooldownSeconds, errText, suffix
                            )
                        }
                        Task { @MainActor [weak self] in
                            self?.handleNonSinkHalFailure()
                        }
                    }
                }
            }

            // --- B. Directed Output Sinks (per-device isolated serial queues dispatched below) ---

            // --- C. Local Microphone Capture Engine ---
            if !plan.wantLocalMicCapture {
                if mic.isRunning {
                    mic.stop()
                }
            } else if isCurrent(), let micDevId = plan.localMicDeviceId, let micUid = plan.localMicDeviceUid {
                let micKey = Self.micBackoffKey(micUid)
                let needsRestart = !mic.isRunning || (mic.currentDeviceId != micDevId)
                if needsRestart {
                    if !backoff.canAttempt(key: micKey) {
                        let rem = backoff.remainingCooldownSeconds(key: micKey)
                        AudioDiagnosticsLog.throttledWarn(key: "backoff::\(micKey)") { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return String(format: "micCapture start skipped (backoff cooldown=%.1fs) deviceID=%u uid=%@%@", rem, micDevId, micUid, suffix)
                        }
                    } else {
                        let startNs = DispatchTime.now().uptimeNanoseconds
                        do {
                            try mic.start(deviceId: micDevId, deviceUid: micUid)
                            if !isCurrent() {
                                AudioDiagnosticsLog.info("discarding stale micCapture start gen=\(gen) deviceID=\(micDevId)")
                                mic.stop()
                                return
                            }
                            AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(micKey)")
                            AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(micKey)")
                            if backoff.recordSuccess(key: micKey) {
                                AudioDiagnosticsLog.info("micCapture recovered deviceID=\(micDevId) uid=\(micUid)")
                            }
                        } catch {
                            mic.stop()
                            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                            let errText = AudioHalStatusFormatter.describeError(error)
                            let statusTag = AudioHalStatusFormatter.statusTag(for: error)
                            let outcome = backoff.recordFailure(key: micKey, errorDescription: errText)
                            AudioDiagnosticsLog.throttledError(key: "fail::\(micKey)::\(statusTag)") { suppressed in
                                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                                return String(
                                    format: "micCapture start failed gen=%llu deviceID=%u uid=%@ elapsed=%dms failures=%d cooldown=%.1fs err=%@%@",
                                    gen, micDevId, micUid, ms, outcome.failureCount, outcome.cooldownSeconds, errText, suffix
                                )
                            }
                            Task { @MainActor [weak self] in
                                self?.handleNonSinkHalFailure()
                            }
                        }
                    }
                }
            }

            // --- D. Virtual Mic Bridge ---
            if !plan.wantVirtualMicBridge {
                if vmic.isRunning {
                    vmic.stop()
                    Task { @MainActor [weak self] in
                        self?.reconcileLocalDefaultInputDevice()
                    }
                }
            } else if isCurrent(), let vmicUid = plan.virtualMicDeviceUid {
                let vmicKey = Self.virtualMicBackoffKey(vmicUid)
                if !vmic.isRunning {
                    if !backoff.canAttempt(key: vmicKey) {
                        let rem = backoff.remainingCooldownSeconds(key: vmicKey)
                        AudioDiagnosticsLog.throttledWarn(key: "backoff::\(vmicKey)") { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return String(format: "virtualMicBridge start skipped (backoff cooldown=%.1fs) uid=%@%@", rem, vmicUid, suffix)
                        }
                    } else {
                        let startNs = DispatchTime.now().uptimeNanoseconds
                        do {
                            try vmic.start()
                            if !isCurrent() {
                                AudioDiagnosticsLog.info("discarding stale virtualMicBridge start gen=\(gen) uid=\(vmicUid)")
                                vmic.stop()
                                return
                            }
                            AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(vmicKey)")
                            AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(vmicKey)")
                            if backoff.recordSuccess(key: vmicKey) {
                                AudioDiagnosticsLog.info("virtualMicBridge recovered uid=\(vmicUid)")
                            }
                            Task { @MainActor [weak self] in
                                self?.reconcileLocalDefaultInputDevice()
                            }
                        } catch {
                            vmic.stop()
                            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                            let errText = AudioHalStatusFormatter.describeError(error)
                            let statusTag = AudioHalStatusFormatter.statusTag(for: error)
                            let outcome = backoff.recordFailure(key: vmicKey, errorDescription: errText)
                            AudioDiagnosticsLog.throttledError(key: "fail::\(vmicKey)::\(statusTag)") { suppressed in
                                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                                return String(
                                    format: "virtualMicBridge start failed gen=%llu uid=%@ elapsed=%dms failures=%d cooldown=%.1fs err=%@%@",
                                    gen, vmicUid, ms, outcome.failureCount, outcome.cooldownSeconds, errText, suffix
                                )
                            }
                            Task { @MainActor [weak self] in
                                self?.handleNonSinkHalFailure()
                            }
                        }
                    }
                }
            }
        }

        lastDispatchedTopologySignature = signature
        lastDispatchedGeneration = dispatchedGen
        halReconcileInFlightGeneration = dispatchedGen

        // --- B. Per-device isolated Directed Output Sink starts ---
        // Each output device runs on its own serial DispatchQueue so a 10s AudioOutputUnitStart('stop')
        // hang on a faulty HDMI/DP monitor NEVER blocks ProcessTap, Mic, or healthy speakers.
        if !plan.bypass {
            for spec in plan.desiredSinks {
                let sinkKey = Self.sinkBackoffKey(spec.deviceUid)
                if !backoff.canAttempt(key: sinkKey) {
                    let rem = backoff.remainingCooldownSeconds(key: sinkKey)
                    AudioDiagnosticsLog.throttledWarn(key: "backoff::\(sinkKey)") { suppressed in
                        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                        return String(
                            format: "sink start skipped (backoff cooldown=%.1fs) deviceID=%u uid=%@ name=%@%@",
                            rem, spec.deviceId, spec.deviceUid, spec.displayName, suffix
                        )
                    }
                    continue
                }

                let savedOffsetMs = savedOffsetsByGlobalId[spec.globalId] ?? 0.0
                let localHostIdCopy = plan.localHostId
                let devGen = executor.enqueueDeviceLatest(deviceKey: spec.deviceUid) { [weak self] deviceGen, isDeviceCurrent in
                    defer {
                        Task { @MainActor [weak self] in
                            if let cur = self?.inFlightSinkStartsByGlobalId[spec.globalId],
                               cur.deviceGen == deviceGen {
                                self?.inFlightSinkStartsByGlobalId.removeValue(forKey: spec.globalId)
                            }
                        }
                    }

                    guard isDeviceCurrent() else { return }

                    // 设备级单实例串行化：同 deviceId 若存在未提交/旧实例，先在本设备队列内同步停流并移除，绝不双 AUHAL 并发
                    registry.stopAndRemoveIfPresent(deviceId: spec.deviceId)

                    let sink = CoreAudioDirectedOutputSink(
                        deviceId: spec.deviceId,
                        deviceUid: spec.deviceUid,
                        isLoudspeaker: spec.isLoudspeaker,
                        initialChannelCount: spec.channelCount
                    )
                    sink.onDeviceInvalidated = { [weak self] uid in
                        Task { @MainActor [weak self] in
                            self?.handleLocalHeadphoneDisconnected(deviceUid: uid, displayName: spec.displayName)
                        }
                    }

                    let startNs = DispatchTime.now().uptimeNanoseconds
                    do {
                        let initialLatency = CoreAudioLatencyProbe.probe(deviceId: spec.deviceId, isInput: false)
                        var assignedRustSlot: UInt32? = nil
                        if let rt = rustRt {
                            let handles = try rt.ensureOutputEndpointSlot(
                                globalId: spec.globalId,
                                sampleRate: 48_000,
                                channels: 2,
                                initialHwLatencyUs: initialLatency.totalLatencyUs
                            )
                            try? rt.updateEndpointLatency(
                                slot: handles.endpointSlot,
                                hwLatencyUs: initialLatency.totalLatencyUs
                            )
                            if abs(savedOffsetMs) > 1e-3 {
                                try? rt.setUserAcousticOffsetMs(
                                    endpointSlot: handles.endpointSlot,
                                    offsetMs: savedOffsetMs
                                )
                            }
                            sink.attachRustRenderContext(
                                handles.renderContext,
                                endpointSlot: handles.endpointSlot,
                                hwLatencyUs: initialLatency.totalLatencyUs,
                                postHostTimeLatencyUs: initialLatency.postHostTimeLatencyUs
                            )
                            // Sink 启动前预先对 Rust 输出槽位下发初始路由静音态与数字增益，
                            // 杜绝 sink.start() 后前几次 RT 回调打空假欠载或混入未授权本地音频
                            for route in spec.initialRustRoutes {
                                try? rt.setRouteGain(
                                    sourceHostShortId: route.sourceHostShortId,
                                    endpointSlot: handles.endpointSlot,
                                    hostVolPct: route.hostVolPct,
                                    hostMuted: route.hostMuted,
                                    outVolPct: route.outVolPct,
                                    outMuted: route.outMuted,
                                    hwVolControlled: route.hwVolControlled
                                )
                            }
                            assignedRustSlot = handles.endpointSlot
                            let boundSlot = handles.endpointSlot
                            sink.onLatencyChanged = { [weak self] _, measurement in
                                try? rt.updateEndpointLatency(slot: boundSlot, hwLatencyUs: measurement.totalLatencyUs)
                                Task { @MainActor [weak self] in
                                    guard let self else { return }
                                    self.probedHwLatencyUsByGlobalId[spec.globalId] = measurement.totalLatencyUs
                                    self.updateRustSyncGroupBudget()
                                    if self.peerLink?.isConnected == true
                                        && (self.lastWantRemoteSystemAudio
                                            || self.lastSentSubscriptionToPeer?.wantSystemAudio == true
                                            || self.lastSentSubscriptionToPeer?.wantActiveMic == true) {
                                        self.sendStreamSubscriptionIfNeeded(
                                            wantRemoteSystemAudio: self.lastWantRemoteSystemAudio
                                        )
                                    }
                                }
                            }
                        } else if spec.wantsLocalSlot {
                            _ = try sink.acquireSlot(
                                forSourceId: localHostIdCopy,
                                targetGain: spec.initialLocalGain,
                                targetLevelMs: 10.0
                            )
                        }
                        try sink.start(shouldAbort: { !isDeviceCurrent() })

                        let postStartLatencyUs = sink.lastProbedLatency?.totalLatencyUs
                        if let rt = rustRt, let slot = assignedRustSlot, let postStartLatencyUs, postStartLatencyUs > 0 {
                            try? rt.updateEndpointLatency(slot: slot, hwLatencyUs: postStartLatencyUs)
                        }

                        guard isDeviceCurrent() else {
                            AudioDiagnosticsLog.info("discarding stale sink start devGen=\(deviceGen) deviceID=\(spec.deviceId) uid=\(spec.deviceUid)")
                            sink.detachRustRenderContext()
                            registry.stopAndRemove(sink)
                            rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
                            Task { @MainActor [weak self] in
                                if self?.localOutputSinks[spec.globalId] == nil {
                                    self?.rustOutputSlotsByGlobalId.removeValue(forKey: spec.globalId)
                                }
                            }
                            return
                        }

                        registry.register(sink)
                        AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(sinkKey)")
                        AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(sinkKey)")
                        if backoff.recordSuccess(key: sinkKey) {
                            AudioDiagnosticsLog.info("sink recovered deviceID=\(spec.deviceId) uid=\(spec.deviceUid) name=\(spec.displayName)")
                        }

                        let committedSlot = assignedRustSlot
                        let preStartLatencyUs = initialLatency.totalLatencyUs
                        Task { @MainActor [weak self, executor, registry, rustRt] in
                            guard let self else {
                                executor.enqueueDeviceCleanup(deviceKey: spec.deviceUid) {
                                    sink.detachRustRenderContext()
                                    registry.stopAndRemove(sink)
                                    rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
                                }
                                return
                            }
                            self.commitStartedLocalOutputSink(
                                sink,
                                spec: spec,
                                deviceGeneration: deviceGen,
                                committedSlot: committedSlot,
                                preStartLatencyUs: preStartLatencyUs,
                                postStartLatencyUs: postStartLatencyUs
                            )
                        }
                    } catch CoreAudioDirectedRendererError.cancelled {
                        AudioDiagnosticsLog.info("sink start cancelled (stale) devGen=\(deviceGen) deviceID=\(spec.deviceId) uid=\(spec.deviceUid)")
                        sink.detachRustRenderContext()
                        registry.stopAndRemove(sink)
                        rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
                        Task { @MainActor [weak self] in
                            if self?.localOutputSinks[spec.globalId] == nil {
                                self?.rustOutputSlotsByGlobalId.removeValue(forKey: spec.globalId)
                            }
                        }
                    } catch {
                        sink.detachRustRenderContext()
                        registry.stopAndRemove(sink)
                        rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
                        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                        let errText = AudioHalStatusFormatter.describeError(error)
                        let statusTag = AudioHalStatusFormatter.statusTag(for: error)
                        let outcome = backoff.recordFailure(key: sinkKey, errorDescription: errText)
                        AudioDiagnosticsLog.throttledError(key: "fail::\(sinkKey)::\(statusTag)") { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return String(
                                format: "sink start failed -> fallback degrade devGen=%llu deviceID=%u uid=%@ name=%@ elapsed=%dms failures=%d cooldown=%.1fs err=%@%@",
                                deviceGen, spec.deviceId, spec.deviceUid, spec.displayName, ms, outcome.failureCount, outcome.cooldownSeconds, errText, suffix
                            )
                        }
                        let currentAtCatch = isDeviceCurrent()
                        Task { @MainActor [weak self] in
                            guard let self else { return }
                            if self.localOutputSinks[spec.globalId] == nil {
                                self.rustOutputSlotsByGlobalId.removeValue(forKey: spec.globalId)
                            }
                            if currentAtCatch {
                                self.handleFailedLocalOutputSinkStart(spec: spec, outcome: outcome, errorDescription: errText)
                            }
                        }
                    }
                }
                inFlightSinkStartsByGlobalId[spec.globalId] = (deviceUid: spec.deviceUid, deviceGen: devGen)
            }
        }
    }

    private func markHalReconcileCompleted(generation: UInt64) {
        if halReconcileInFlightGeneration == generation {
            halReconcileInFlightGeneration = nil
        }
    }

    private func handleNonSinkHalFailure() {
        if failureBackoff.isDegraded(key: Self.processTapBackoffKey) {
            enforceMutedLocalSpeakersHardwareGuard(
                defaultUid: audioOutputMonitor.cachedDefaultOutputDeviceUid,
                defaultSilencedByProcessTap: false
            )
        }
        scheduleBackoffRetryTimerIfNeeded(for: lastTrackedBackoffKeys)
    }

    private func hasUncatalogedRemotePlaybackSubscriber(onlineHostIds: Set<String>) -> Bool {
        for (peerHostId, sub) in peerSubscriptionByHostId {
            guard onlineHostIds.contains(peerHostId),
                  sub.wantSystemAudio,
                  (sub.maxActiveHwLatencyUs ?? 0) > 0 else {
                continue
            }
            let peerHasCatalogOutputs = allEndpointsCatalog.contains {
                !$0.isInput && $0.hostId == peerHostId
            }
            if !peerHasCatalogOutputs {
                return true
            }
        }
        return false
    }

    private func updateRustSyncGroupBudget(
        activeAllOutputs: [AudioEndpointDescriptor]? = nil,
        onlineHostIds: Set<String>? = nil,
        hasRemoteSubscription: Bool? = nil
    ) {
        guard let rt = rustRuntime else { return }
        let hostId = localHostId
        let resolvedOnlineHostIds = onlineHostIds ?? currentOnlineHostIds()
        let resolvedActiveOutputs: [AudioEndpointDescriptor]
        if let activeAllOutputs {
            resolvedActiveOutputs = activeAllOutputs
        } else {
            let resolvedTopology = currentResolvedPhysicalTopology()
            let onlineSpeakerEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
                from: allEndpointsCatalog
            )
            let topologyIndex = resolvedTopology.map {
                PhysicalTopologyAudioResolver.buildIndex(
                    resolved: $0,
                    onlineCatalogCanonicalEndpoints: onlineSpeakerEps
                )
            } ?? [:]
            resolvedActiveOutputs = allEndpointsCatalog.filter { desc in
                !desc.isInput
                    && desc.isOnline
                    && !desc.isSuspendedByDisconnect
                    && !PhysicalTopologyAudioResolver.isEndpointInactive(desc, in: topologyIndex)
                    && resolvedOnlineHostIds.contains(desc.hostId)
                    && (mixerState.outputDevices[desc.globalId]?.muted == false)
                    && ((mixerState.outputDevices[desc.globalId]?.volume ?? 0) > 0)
                    && !degradedOutputGlobalIds.contains(desc.globalId)
                    && !effectiveRoutedHosts(for: desc.globalId).isEmpty
            }
        }
        let resolvedHasRemoteSub = hasRemoteSubscription
            ?? hasUncatalogedRemotePlaybackSubscriber(onlineHostIds: resolvedOnlineHostIds)
        let isWifi = !(peerLink?.isWiredLink ?? true)
        let peerMaxActiveHwLatencyUs: UInt32 = peerSubscriptionByHostId.reduce(UInt32(0)) { currentMax, entry in
            guard resolvedOnlineHostIds.contains(entry.key) else { return currentMax }
            return max(currentMax, entry.value.maxActiveHwLatencyUs ?? 0)
        }
        let syncEval = AudioSyncGroupPolicy.evaluate(
            state: mixerState,
            activeOutputs: resolvedActiveOutputs,
            onlineHostIds: resolvedOnlineHostIds,
            localHostId: hostId,
            hasRemoteSubscription: resolvedHasRemoteSub,
            isWifi: isWifi,
            peerMaxActiveHwLatencyUs: peerMaxActiveHwLatencyUs
        )
        try? rt.setSyncGroup(
            activeOutputCount: syncEval.maxOutputsPerSource,
            maxRemoteBudgetUs: syncEval.maxRemoteBudgetUs,
            isWifi: isWifi
        )
    }

    private func commitStartedLocalOutputSink(
        _ sink: CoreAudioDirectedOutputSink,
        spec: DesiredSinkSpec,
        deviceGeneration: UInt64,
        committedSlot: UInt32?,
        preStartLatencyUs: UInt32,
        postStartLatencyUs: UInt32?
    ) {
        let isCalibratingTarget = (calibratingOutputGlobalId == spec.globalId)
        let stillWanted: Bool = {
            guard halExecutor.isDeviceCurrent(deviceKey: spec.deviceUid, deviceGeneration),
                  !isDirectHardwareBypass else { return false }
            guard let desc = allEndpointsCatalog.first(where: { $0.globalId == spec.globalId && !$0.isInput }) else {
                return false
            }
            guard desc.isOnline && !desc.isSuspendedByDisconnect && localOutputSinks[spec.globalId] == nil else {
                return false
            }
            if isCalibratingTarget {
                return true
            }
            return (mixerState.outputDevices[spec.globalId]?.muted == false)
                && !effectiveRoutedHosts(for: spec.globalId).isEmpty
        }()

        guard stillWanted else {
            AudioDiagnosticsLog.info("discarding obsolete sink commit on MainActor devGen=\(deviceGeneration) deviceID=\(spec.deviceId) uid=\(spec.deviceUid)")
            let shouldReleaseSlot = (localOutputSinks[spec.globalId] == nil)
                && (inFlightSinkStartsByGlobalId[spec.globalId] == nil)
            if shouldReleaseSlot {
                rustOutputSlotsByGlobalId.removeValue(forKey: spec.globalId)
            }
            let registry = halSinkRegistry
            let rustRt = rustRuntime
            halExecutor.enqueueDeviceCleanup(deviceKey: spec.deviceUid) {
                sink.detachRustRenderContext()
                registry.stopAndRemove(sink)
                if shouldReleaseSlot {
                    rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
                }
            }
            return
        }

        if let committedSlot {
            rustOutputSlotsByGlobalId[spec.globalId] = committedSlot
        }
        let latestObservedUs = sink.lastProbedLatency?.totalLatencyUs ?? probedHwLatencyUsByGlobalId[spec.globalId]
        let effectiveLatencyUs = CalibrationMicPlanSelector.resolveEffectivePostStartLatencyUs(
            preStartLatencyUs: preStartLatencyUs,
            postStartLatencyUs: postStartLatencyUs,
            latestObservedLatencyUs: latestObservedUs
        )
        probedHwLatencyUsByGlobalId[spec.globalId] = effectiveLatencyUs
        if let rt = rustRuntime, let committedSlot {
            try? rt.updateEndpointLatency(slot: committedSlot, hwLatencyUs: effectiveLatencyUs)
        }

        let wasDegraded = (degradedOutputGlobalIds.remove(spec.globalId) != nil)
        localOutputSinks[spec.globalId] = sink
        mountFanoutSlotsForActiveSinks()
        applyDigitalGainsToLocalSinks()
        syncPumpBoxSnapshot()
        updateRustSyncGroupBudget()

        // 若正在等待此输出完成异步槽位注册以启动 20ms Log-Chirp 标定，立即拉起
        if pendingChirpOutputGlobalId == spec.globalId,
           calibratingOutputGlobalId == spec.globalId,
           let rt = rustRuntime,
           let slot = committedSlot {
            pendingChirpOutputGlobalId = nil
            do {
                try rt.startChirpCalibration(renderSlot: slot)
                pumpBox.calibrationActiveFlag.pointee = 1
                OSMemoryBarrier()
                AudioDiagnosticsLog.info("rustAudioSync deferred chirp calibration started globalId=\(spec.globalId) slot=\(slot)")
            } catch {
                AudioDiagnosticsLog.warn("rustAudioSync deferred chirp calibration start failed globalId=\(spec.globalId) slot=\(slot) err=\(error)")
                calibrationPollTimer?.invalidate()
                calibrationPollTimer = nil
                calibrationStartedAt = nil
                calibratingOutputGlobalId = nil
                pumpBox.calibrationActiveFlag.pointee = 0
                pumpBox.calibrationOnlyMicFlag.pointee = 0
                OSMemoryBarrier()
                calibrationStatus = "failed"
                reconcileAudioPipeline(forceHalReconcile: true)
                objectWillChange.send()
            }
        }

        let activeDesc = allEndpointsCatalog.first(where: { $0.globalId == spec.globalId && !$0.isInput })
        let activeState = mixerState.outputDevices[spec.globalId]
        let hasActiveRoutes = !effectiveRoutedHosts(for: spec.globalId).isEmpty

        if wasDegraded {
            AudioDiagnosticsLog.info("transient degraded output auto-recovered globalId=\(spec.globalId) deviceID=\(spec.deviceId) uid=\(spec.deviceUid)")
            if let st = activeState, !st.muted, hasActiveRoutes {
                applyOutputGainAndMute(globalId: spec.globalId, state: st)
            }
            publishViewState()
            reconcileAudioPipeline()
        } else {
            if let desc = activeDesc,
               desc.gainMode == .osEndpointHardware,
               let st = activeState,
               !st.muted,
               hasActiveRoutes {
                applyOutputGainAndMute(globalId: spec.globalId, state: st)
            }
            if peerLink?.isConnected == true
                && (lastWantRemoteSystemAudio
                    || lastSentSubscriptionToPeer?.wantSystemAudio == true
                    || lastSentSubscriptionToPeer?.wantActiveMic == true) {
                sendStreamSubscriptionIfNeeded(wantRemoteSystemAudio: lastWantRemoteSystemAudio)
            }
            scheduleBackoffRetryTimerIfNeeded(for: lastTrackedBackoffKeys)
        }
    }

    private func handleFailedLocalOutputSinkStart(
        spec: DesiredSinkSpec,
        outcome: AudioFailureBackoffOutcome,
        errorDescription: String
    ) {
        // Clean up any stale attachment off MainActor
        rustOutputSlotsByGlobalId.removeValue(forKey: spec.globalId)
        if let existing = localOutputSinks.removeValue(forKey: spec.globalId) {
            retiredSinkUnderrunCount &+= existing.underrunCount
            detachRemoteRing(forOutputGlobalId: spec.globalId, sink: existing)
            let registry = halSinkRegistry
            let rustRt = rustRuntime
            halExecutor.enqueueDeviceCleanup(deviceKey: existing.deviceUid) {
                existing.detachRustRenderContext()
                registry.stopAndRemove(existing)
                rustRt?.releaseOutputEndpointSlot(globalId: spec.globalId)
            }
        } else {
            detachRemoteRing(forOutputGlobalId: spec.globalId, sink: nil)
        }

        if outcome.failureCount < Self.persistentFallbackFailureThreshold {
            // 阶段 1（failureCount < 5，冷却 2s/4s/8s/16s 覆盖 30s 显示器 DP/HDMI 唤醒窗口）：
            // 不修改 mixerState.outputDevices[id].muted，仅标记瞬态降级、加固防社死静音、暂停无效 0x45 订阅并由定时器自动重试。
            degradedOutputGlobalIds.insert(spec.globalId)
            let tapSuppressing = processTapCapture.isRunning && processTapCapture.suppressNativeDirectOutput
            enforceMutedLocalSpeakersHardwareGuard(
                defaultUid: audioOutputMonitor.cachedDefaultOutputDeviceUid,
                defaultSilencedByProcessTap: tapSuppressing
            )

            AudioDiagnosticsLog.warn(
                String(
                    format: "output transient degrade (stage 1) globalId=%@ deviceID=%u uid=%@ name=%@ failures=%d/%d nextRetry=%.1fs err=%@",
                    spec.globalId, spec.deviceId, spec.deviceUid, spec.displayName,
                    outcome.failureCount, Self.persistentFallbackFailureThreshold, outcome.cooldownSeconds, errorDescription
                )
            )

            syncPumpBoxSnapshot()
            publishViewState()
            reconcileAudioPipeline()
        } else {
            // 阶段 2（failureCount >= 5，持续硬件故障）：
            // 落盘静音回退（保留 preMuteVolume），广播 0x43，停止后台轮询直至唤醒/热插拔/用户手动操作。
            degradedOutputGlobalIds.remove(spec.globalId)
            var degradedMuted = false
            if var st = mixerState.outputDevices[spec.globalId], !st.muted {
                if st.volume > 0 {
                    st.preMuteVolume = st.volume
                }
                st.muted = true
                st.stamp = nextStamp()
                mixerState.outputDevices[spec.globalId] = st
                degradedMuted = true
                sendTileMutationImmediately(entityKind: "output", entityId: spec.globalId, state: st)
            }
            enforceMutedLocalSpeakersHardwareGuard(defaultUid: audioOutputMonitor.cachedDefaultOutputDeviceUid)

            AudioDiagnosticsLog.warn(
                String(
                    format: "output persistent fallback muted (stage 2) globalId=%@ deviceID=%u uid=%@ name=%@ mutedFallback=%@ failures=%d err=%@",
                    spec.globalId, spec.deviceId, spec.deviceUid, spec.displayName,
                    degradedMuted ? "true" : "false", outcome.failureCount, errorDescription
                )
            )

            syncPumpBoxSnapshot()
            publishViewState()
            reconcileAudioPipeline()
        }
    }

    private func detachRemoteRing(forOutputGlobalId globalId: String, sink: CoreAudioDirectedOutputSink? = nil) {
        if let peerMap = sinkRemoteAttachments.removeValue(forKey: globalId) {
            for (_, attachment) in peerMap {
                udpEngine.removeReceiveRingBuffer(attachment.ring, for: attachment.key)
                sink?.releaseSlot(forSourceId: attachment.peerId)
            }
        }
    }

    private func detachRemoteRing(
        forOutputGlobalId globalId: String,
        peerId: String,
        sink: CoreAudioDirectedOutputSink? = nil
    ) {
        guard var peerMap = sinkRemoteAttachments[globalId] else {
            sink?.releaseSlot(forSourceId: peerId)
            return
        }
        if let attachment = peerMap.removeValue(forKey: peerId) {
            udpEngine.removeReceiveRingBuffer(attachment.ring, for: attachment.key)
        }
        if peerMap.isEmpty {
            sinkRemoteAttachments.removeValue(forKey: globalId)
        } else {
            sinkRemoteAttachments[globalId] = peerMap
        }
        sink?.releaseSlot(forSourceId: peerId)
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

    private func prepareLocalOutputSinksPlan(
        activeLocalOutputs: [AudioEndpointDescriptor]
    ) -> (sinksToStop: [CoreAudioDirectedOutputSink], specsToStart: [DesiredSinkSpec]) {
        let activeIds = Set(activeLocalOutputs.map(\.globalId))
        var sinksToStop: [CoreAudioDirectedOutputSink] = []

        // Detach sinks no longer active (or whose CoreAudio deviceID changed)
        for (id, sink) in localOutputSinks {
            let matchingEp = activeIds.contains(id)
                ? activeLocalOutputs.first(where: { $0.globalId == id }).flatMap { desc in
                    localEndpointsRaw.first(where: { $0.deviceUid == desc.platformUid && $0.isOutput })
                }
                : nil
            if matchingEp == nil || matchingEp?.deviceId != sink.deviceId {
                retiredSinkUnderrunCount &+= sink.underrunCount
                rustOutputSlotsByGlobalId.removeValue(forKey: id)
                detachRemoteRing(forOutputGlobalId: id, sink: sink)
                sinksToStop.append(sink)
                localOutputSinks.removeValue(forKey: id)
            }
        }

        // Collect newly active outputs that need async AUHAL start (skipping those in backoff cooldown)
        let localHostState = mixerState.hostSources[localHostId] ?? VolumeMuteState(volume: 100, muted: false)
        var specsToStart: [DesiredSinkSpec] = []
        for desc in activeLocalOutputs where localOutputSinks[desc.globalId] == nil {
            guard let ep = localEndpointsRaw.first(where: { $0.deviceUid == desc.platformUid && $0.isOutput }) else {
                continue
            }
            let sinkKey = Self.sinkBackoffKey(ep.deviceUid)
            if !failureBackoff.canAttempt(key: sinkKey) {
                let rem = failureBackoff.remainingCooldownSeconds(key: sinkKey)
                AudioDiagnosticsLog.throttledWarn(key: "backoff::\(sinkKey)") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return String(
                        format: "sink reconcile skipped (backoff cooldown=%.1fs) deviceID=%u uid=%@ name=%@%@",
                        rem, ep.deviceId, ep.deviceUid, desc.displayName, suffix
                    )
                }
                continue
            }
            let routed = effectiveRoutedHosts(for: desc.globalId)
            let routedSet = Set(routed)
            let wantsLocalSlot = routedSet.contains(localHostId)
            let outState = mixerState.outputDevices[desc.globalId] ?? VolumeMuteState(
                volume: AudioMixerStateReducer.outputDefaultVolume,
                muted: false
            )
            let initialLocalGain: Float = wantsLocalSlot
                ? AudioCascadeGainCalculator.compute(
                    hostVolume: localHostState.volume,
                    hostMuted: localHostState.muted,
                    outputVolume: outState.volume,
                    outputMuted: outState.muted,
                    gainMode: desc.gainMode
                ).digitalStreamMultiplier
                : 0.0

            var initialRustRoutes: [InitialRustRouteGainSpec] = []
            if let rt = rustRuntime {
                let hwVolControlled = (desc.gainMode != .pureSoftwareDigital)
                let outVolPct = UInt8(max(0, min(100, outState.volume)))
                let localShortId = rt.localHostShortId
                if localShortId != 0 {
                    initialRustRoutes.append(InitialRustRouteGainSpec(
                        sourceHostShortId: localShortId,
                        hostVolPct: UInt8(max(0, min(100, localHostState.volume))),
                        hostMuted: localHostState.muted || !wantsLocalSlot,
                        outVolPct: outVolPct,
                        outMuted: outState.muted,
                        hwVolControlled: hwVolControlled
                    ))
                }
                for (peerId, peerShortId) in peerShortIdByHostId where peerShortId != 0 {
                    let peerState = mixerState.hostSources[peerId] ?? VolumeMuteState(volume: 80, muted: false)
                    let peerRouted = routedSet.contains(peerId)
                    initialRustRoutes.append(InitialRustRouteGainSpec(
                        sourceHostShortId: peerShortId,
                        hostVolPct: UInt8(max(0, min(100, peerState.volume))),
                        hostMuted: peerState.muted || !peerRouted,
                        outVolPct: outVolPct,
                        outMuted: outState.muted,
                        hwVolControlled: hwVolControlled
                    ))
                }
            }

            specsToStart.append(DesiredSinkSpec(
                globalId: desc.globalId,
                deviceId: ep.deviceId,
                deviceUid: ep.deviceUid,
                displayName: desc.displayName,
                isLoudspeaker: desc.isLoudspeakerOutput,
                channelCount: max(1, min(2, ep.outputChannelCount)),
                wantsLocalSlot: wantsLocalSlot,
                initialLocalGain: initialLocalGain,
                initialRustRoutes: initialRustRoutes
            ))
        }

        mountFanoutSlotsForActiveSinks()
        return (sinksToStop, specsToStart)
    }

    private func mountFanoutSlotsForActiveSinks() {
        let localId = localHostId
        let localHostState = mixerState.hostSources[localId] ?? VolumeMuteState(volume: 100, muted: false)
        let isPeerConnected = (peerLink?.isConnected == true)

        for (globalId, sink) in localOutputSinks {
            let routedHosts = effectiveRoutedHosts(for: globalId)
            let routedSet = Set(routedHosts)
            let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId })
            let outState = mixerState.outputDevices[globalId] ?? VolumeMuteState(
                volume: AudioMixerStateReducer.outputDefaultVolume,
                muted: false
            )

            // 1. 本机音源槽：严格按 R(globalId) 独立挂载或释放（零本机漏音）
            if routedSet.contains(localId) {
                if sink.ringBuffer(forSourceId: localId) == nil {
                    let gainMode = desc?.gainMode ?? .osEndpointHardware
                    let initialLocalGain = AudioCascadeGainCalculator.compute(
                        hostVolume: localHostState.volume,
                        hostMuted: localHostState.muted,
                        outputVolume: outState.volume,
                        outputMuted: outState.muted,
                        gainMode: gainMode
                    ).digitalStreamMultiplier
                    do {
                        _ = try sink.acquireSlot(forSourceId: localId, targetGain: initialLocalGain, targetLevelMs: 10.0)
                    } catch {
                        AudioDiagnosticsLog.throttledWarn(key: "sink::acquireSlot::\(globalId)::local") { suppressed in
                            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                            return "mountFanoutSlots acquireSlot(local) failed globalId=\(globalId) deviceID=\(sink.deviceId) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                        }
                    }
                }
            } else if sink.ringBuffer(forSourceId: localId) != nil {
                sink.releaseSlot(forSourceId: localId)
            }

            // 2. 远端主机音源槽：解绑未路由或已离线对端，逐个挂载当前已路由对端
            let desiredRemotePeers = isPeerConnected
                ? routedHosts.filter { $0 != localId && peerShortIdByHostId[$0] != nil }
                : []
            let desiredRemoteSet = Set(desiredRemotePeers)

            if let existingPeers = sinkRemoteAttachments[globalId] {
                for existingPeerId in Array(existingPeers.keys) where !desiredRemoteSet.contains(existingPeerId) {
                    detachRemoteRing(forOutputGlobalId: globalId, peerId: existingPeerId, sink: sink)
                }
            }

            for remotePeerId in desiredRemotePeers {
                guard let peerShortId = peerShortIdByHostId[remotePeerId] else { continue }
                let targetKey = AudioStreamKey(sourceHostShortId: peerShortId, streamKind: .hostSystemAudio)
                if let existing = sinkRemoteAttachments[globalId]?[remotePeerId],
                   existing.key == targetKey,
                   sink.ringBuffer(forSourceId: remotePeerId) != nil {
                    continue
                }
                detachRemoteRing(forOutputGlobalId: globalId, peerId: remotePeerId, sink: sink)
                let peerHostState = mixerState.hostSources[remotePeerId] ?? VolumeMuteState(volume: 80, muted: false)
                let gainMode = desc?.gainMode ?? .osEndpointHardware
                let initialPeerGain = AudioCascadeGainCalculator.compute(
                    hostVolume: peerHostState.volume,
                    hostMuted: peerHostState.muted,
                    outputVolume: outState.volume,
                    outputMuted: outState.muted,
                    gainMode: gainMode
                ).digitalStreamMultiplier
                do {
                    let (_, ring) = try sink.acquireSlot(forSourceId: remotePeerId, targetGain: initialPeerGain, targetLevelMs: 10.0)
                    udpEngine.addReceiveRingBuffer(ring, for: targetKey)
                    var peerMap = sinkRemoteAttachments[globalId] ?? [:]
                    peerMap[remotePeerId] = RemoteSinkRingAttachment(
                        peerId: remotePeerId,
                        key: targetKey,
                        ring: ring
                    )
                    sinkRemoteAttachments[globalId] = peerMap
                } catch {
                    AudioDiagnosticsLog.throttledWarn(key: "sink::acquireSlot::\(globalId)::peer::\(remotePeerId)") { suppressed in
                        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                        return "mountFanoutSlots acquireSlot(peer) failed globalId=\(globalId) peerId=\(remotePeerId) deviceID=\(sink.deviceId) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                    }
                }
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

    private struct MicPipelinePlan {
        let wantLocalMicCapture: Bool
        let localMicDeviceId: AudioDeviceID?
        let localMicDeviceUid: String?
        let wantVirtualMicBridge: Bool
        let virtualMicDeviceUid: String?
        let needRemoteMicPump: Bool
    }

    private func prepareMicPipelinePlan() -> MicPipelinePlan {
        let hostId = localHostId
        let localReceivesMic = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: mixerState.micReceivers,
            hostId: hostId
        )
        let bridgeStatus = virtualMicBridge.status
        let bridgeAvailable = bridgeStatus.isAvailable
        let bridgeUid = bridgeStatus.targetDeviceUid
        virtualMicBridge.setLocalReceiveEnabled(localReceivesMic)

        OSMemoryBarrier()
        let isCalibrating = (pumpBox.calibrationActiveFlag.pointee != 0) || (calibratingOutputGlobalId != nil)

        // 先评估常规激活麦管线；若无激活麦或常规未采本机麦且正处于 Log-Chirp 标定态，则前置借用本机内置/首台物理麦
        let peerConnected = (peerLink?.isConnected == true)
        let activeMicDesc: AudioEndpointDescriptor? = {
            guard let activeMicId = mixerState.activeMicGlobalId else { return nil }
            return allEndpointsCatalog.first(where: { $0.globalId == activeMicId && $0.isInput && $0.isOnline })
        }()

        var normalWantLocalMic = false
        var normalLocalMicDeviceId: AudioDeviceID? = nil
        var normalLocalMicDeviceUid: String? = nil
        var normalWantVirtualBridge = false
        var normalVirtualBridgeUid: String? = nil
        var normalNeedRemoteMicPump = false

        if let micDesc = activeMicDesc {
            let isLocalMic = (micDesc.hostId == hostId)
            let remoteWantsMic = peerConnected && peerSubscriptionByHostId.values.contains { $0.wantActiveMic }
            if isLocalMic {
                detachRemoteMicRing()
                let normalNeedMicCapture: Bool
                if !peerConnected && !localReceivesMic {
                    normalNeedMicCapture = false
                } else {
                    normalNeedMicCapture = !micMuted && (remoteWantsMic || localReceivesMic)
                }
                let localMicEp = localEndpointsRaw.first(where: { $0.deviceUid == micDesc.platformUid && $0.isInput })
                let effectiveSwGainPercent = (localMicEp?.supportsHardwareInputVolume == true) ? 100 : micVolume
                micCaptureEngine.setSoftwareGain(volumePercent: effectiveSwGainPercent, globalMuted: micMuted)
                if normalNeedMicCapture, let ep = localMicEp {
                    normalWantLocalMic = true
                    normalLocalMicDeviceId = ep.deviceId
                    normalLocalMicDeviceUid = ep.deviceUid
                    normalWantVirtualBridge = localReceivesMic && bridgeAvailable
                    normalVirtualBridgeUid = bridgeUid
                }
            } else {
                let peerId = peerConnected ? peerLink?.connectedPeerHostId : nil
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
                    normalWantVirtualBridge = true
                    normalVirtualBridgeUid = bridgeUid
                    normalNeedRemoteMicPump = true
                } else {
                    detachRemoteMicRing()
                }
            }
        } else {
            detachRemoteMicRing()
        }

        if isCalibrating && !normalWantLocalMic {
            if let calMic = CalibrationMicPlanSelector.selectLocalMicForCalibration(
                activeMicGlobalId: mixerState.activeMicGlobalId,
                activeMicAlreadyCapturingNormally: false,
                catalog: allEndpointsCatalog,
                localEndpoints: localEndpointsRaw,
                localHostId: hostId
            ) {
                pumpBox.calibrationOnlyMicFlag.pointee = 1
                OSMemoryBarrier()
                micCaptureEngine.setSoftwareGain(volumePercent: 100, globalMuted: false)
                return MicPipelinePlan(
                    wantLocalMicCapture: true,
                    localMicDeviceId: calMic.deviceId,
                    localMicDeviceUid: calMic.deviceUid,
                    wantVirtualMicBridge: normalWantVirtualBridge,
                    virtualMicDeviceUid: normalVirtualBridgeUid,
                    needRemoteMicPump: normalNeedRemoteMicPump
                )
            }
        }

        pumpBox.calibrationOnlyMicFlag.pointee = 0
        OSMemoryBarrier()
        return MicPipelinePlan(
            wantLocalMicCapture: normalWantLocalMic,
            localMicDeviceId: normalLocalMicDeviceId,
            localMicDeviceUid: normalLocalMicDeviceUid,
            wantVirtualMicBridge: normalWantVirtualBridge,
            virtualMicDeviceUid: normalVirtualBridgeUid,
            needRemoteMicPump: normalNeedRemoteMicPump
        )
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

    private func detachAudioPumpThreadForAsyncStop() -> Thread? {
        pumpBox.stopFlag.pointee = 1
        OSMemoryBarrier()
        pumpBox.signalWake()
        let thread = pumpThread
        pumpThread = nil
        return thread
    }

    nonisolated private static func drainAudioPumpThread(_ thread: Thread?) {
        guard let thread else { return }
        let deadline = Date().addingTimeInterval(0.25)
        while !thread.isFinished && Date() < deadline {
            usleep(2_000)
        }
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
        var packetLengths = [UInt16](repeating: 0, count: 64)
        var mda2ScratchBuf = [UInt8](repeating: 0, count: 16_384)
        var aecMonoScratch = [Float](repeating: 0.0, count: frameSamples)
        var remoteAecDrainScratch = [Float](repeating: 0.0, count: frameSamples * 2)
        var remoteMicMonoBuf = [Float](repeating: 0.0, count: micChunkFrames)
        let silenceMonoBuf = [Float](repeating: 0.0, count: micChunkFrames)

        var timebase = mach_timebase_info_data_t()
        let tbStatus = mach_timebase_info(&timebase)
        let tbNumer: UInt64 = (tbStatus == KERN_SUCCESS && timebase.numer > 0) ? UInt64(timebase.numer) : 1
        let tbDenom: UInt64 = (tbStatus == KERN_SUCCESS && timebase.denom > 0) ? UInt64(timebase.denom) : 1
        // 5ms frame cadence in Mach absolute ticks: 5_000_000 ns * denom / numer
        let framePeriodTicks: UInt64 = max(1, (5_000_000 &* tbDenom) / tbNumer)
        var nextDeadlineTicks: UInt64 = 0

        while true {
            OSMemoryBarrier()
            if box.stopFlag.pointee != 0 { break }

            box.lock.lock()
            let aecOn = box.aecEnabled
            let sinks = box.sinks
            let localHostFeedRings = box.localHostFeedRings
            let rustLocalRenderSlotMask = box.rustLocalRenderSlotMask
            let remoteAecRefRing = box.remoteAecRefRing
            let remotePeerAecWeight = box.remotePeerAecWeight
            let remoteLocalHostAecWeight = box.remoteLocalHostAecWeight
            let remoteMicRing = box.remoteMicRing
            let localReceivesMic = box.localReceivesMic
            box.lock.unlock()

            var didWork = false
            var readLocalTapFrame = false

            if box.audioBackend == .rustSyncV3, let rt = box.rustRuntime {
                if processTapCapture.isRunning {
                    if let datagrams = try? rt.pumpSystemDatagrams(localRenderSlotMask: rustLocalRenderSlotMask,
                        scratch: &mda2ScratchBuf, lengths: &packetLengths), !datagrams.isEmpty {
                        didWork = true
                        if let firstPkt = datagrams.first, firstPkt.count >= 40 {
                            let codecLabel = ((firstPkt[4] & 0x03) == 1) ? "opus" : "pcm16"
                            box.lock.lock()
                            box.lastActiveCodec = codecLabel
                            box.lock.unlock()
                        }
                        _ = udpEngine.sendSystemMda2Datagrams(datagrams)
                        let needsLegacy = udpEngine.needsLegacySystemAudio
                        // Decode PCM16 payload for legacy MDA1 peers and/or cross-host AEC3 reference
                        if needsLegacy || (aecOn && remoteLocalHostAecWeight > 1e-6) {
                            for pkt in datagrams where pkt.count == 40 + frameSamples * 2 * 2 {
                                let payload = pkt.subdata(in: 40..<pkt.count)
                                if let decoded = try? AudioMediaWireCodec.decodeFloat32Samples(from: payload),
                                   decoded.count == frameSamples * 2 {
                                    stereoBuf = decoded
                                    readLocalTapFrame = true
                                    if needsLegacy {
                                        _ = udpEngine.sendSystemAudioFrame(interleavedStereo240: decoded)
                                    }
                                }
                            }
                        }
                    }
                }
            } else if processTapCapture.isRunning,
               processTapCapture.ringBuffer.availableToReadFrames >= frameSamples {
                let read = stereoBuf.withUnsafeMutableBufferPointer { ptr -> Int in
                    guard let base = ptr.baseAddress else { return 0 }
                    return processTapCapture.ringBuffer.read(into: base, frameCount: frameSamples)
                }
                if read == frameSamples {
                    didWork = true
                    readLocalTapFrame = true
                    box.lock.lock()
                    box.lastActiveCodec = "pcm16"
                    box.lock.unlock()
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
                let hasRealtimeHalSource = processTapCapture.isRunning || (aecOn && !sinks.isEmpty)
                if !hasRealtimeHalSource {
                    // 待机无本地实时采集/无活跃路由（或仅由 UDP 回调唤醒的远端流）时挂起条件变量（0 Hz 唤醒）
                    nextDeadlineTicks = 0
                    box.waitForWorkOrStop()
                } else {
                    // 存在活跃实时采集/AEC 参考流时，使用 mach_wait_until 对齐精确 5ms 帧节拍
                    let nowTicks = mach_absolute_time()
                    if nextDeadlineTicks == 0 || nextDeadlineTicks <= nowTicks {
                        nextDeadlineTicks = nowTicks &+ framePeriodTicks
                    }
                    mach_wait_until(nextDeadlineTicks)
                    nextDeadlineTicks &+= framePeriodTicks
                }
            }
        }
    }

    // MARK: Peer Control Protocol (0x40..0x46)

    private func scheduleMediaProbeBurst(toHostId hostId: String, reason: String) {
        guard peerLink?.isConnected == true, !hostId.isEmpty else { return }
        if let ip = peerLink?.connectedPeerUdpTarget, !ip.isEmpty {
            let port = peerUdpPortByHostId[hostId] ?? AudioUdpMediaEngine.defaultPort
            udpEngine.updatePeerUdpEndpoint(hostId: hostId, ip: ip, port: port)
        }
        let sentNow = udpEngine.sendMediaProbe(toHostId: hostId)
        if sentNow {
            AudioDiagnosticsLog.info("udp media probe burst[0ms] peer=\(hostId) reason=\(reason)")
        }
        let targetGen = peerSessionGeneration
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(60)) { [weak self] in
            guard let self,
                  self.peerSessionGeneration == targetGen,
                  self.peerLink?.isConnected == true,
                  self.peerLink?.connectedPeerHostId == hostId else {
                return
            }
            _ = self.udpEngine.sendMediaProbe(toHostId: hostId)
        }
    }

    private func cancelPendingZeroRxProbeRetry() {
        pendingZeroRxProbeRetryWorkItem?.cancel()
        pendingZeroRxProbeRetryWorkItem = nil
    }

    private func startMediaProbeKeepaliveTimerIfNeeded() {
        guard mediaProbeKeepaliveTimer == nil else { return }
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.main)
        timer.schedule(deadline: .now() + .seconds(15), repeating: .seconds(15), leeway: .seconds(1))
        timer.setEventHandler { [weak self] in
            Task { @MainActor [weak self] in
                guard let self, self.peerLink?.isConnected == true else { return }
                _ = self.udpEngine.sendMediaProbesToAllSecurePeers()
            }
        }
        mediaProbeKeepaliveTimer = timer
        timer.resume()
    }

    private func cancelMediaProbeKeepaliveTimer() {
        mediaProbeKeepaliveTimer?.setEventHandler {}
        mediaProbeKeepaliveTimer?.cancel()
        mediaProbeKeepaliveTimer = nil
    }

    private func refreshPeerMediaKeys() {
        let peerIp = peerLink?.connectedPeerUdpTarget
        for (id, short) in peerShortIdByHostId {
            guard let key = peerSessionKeyByHostId[id], let publicHex = peerMediaPublicHex[id] else { continue }
            let port = peerUdpPortByHostId[id] ?? AudioUdpMediaEngine.defaultPort
            if let ip = peerIp, !ip.isEmpty {
                udpEngine.updatePeerUdpEndpoint(hostId: id, ip: ip, port: port)
            }
            let session = AudioUdpPeerSession(hostId: id, hostShortId: short, sessionKey: key,
                                              isWiredLink: peerLink?.isWiredLink ?? true)
            try? udpEngine.registerPeerSession(
                session,
                secureLocalKey: localSessionKey,
                peerPublicHex: publicHex,
                syncClock: mediaClockPeers.contains(id),
                peerIp: peerIp,
                peerPort: port
            )
        }
        syncUdpSubscribersFromCachedSubscriptions()
    }

    private func handlePeerConnected() {
        if disableLanBind {
            AudioDiagnosticsLog.info("audioMixer 已启用 --no-lan-bind，跳过 UDP 49530 媒体端口绑定")
            return
        }
        let currentPeerId = peerLink?.connectedPeerHostId
        let needsKeyRotation = (activeConnectedPeerHostId == nil)
            || (currentPeerId != nil && activeConnectedPeerHostId != currentPeerId)
        peerSessionGeneration &+= 1
        let myPeerGen = peerSessionGeneration
        let udp = udpEngine
        let backoff = failureBackoff

        halExecutor.enqueueCleanup { [weak self] in
            let udpKey = Self.udpBackoffKey
            let startNs = DispatchTime.now().uptimeNanoseconds
            let resolvedPort: UInt16
            let udpStartedOk: Bool
            do {
                resolvedPort = try udp.start()
                udpStartedOk = true
                AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(udpKey)")
                if backoff.recordSuccess(key: udpKey) {
                    AudioDiagnosticsLog.info("udpEngine recovered port=\(resolvedPort)")
                }
            } catch {
                udpStartedOk = false
                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                let errText = AudioHalStatusFormatter.describeError(error)
                let statusTag = AudioHalStatusFormatter.statusTag(for: error)
                let outcome = backoff.recordFailure(key: udpKey, errorDescription: errText)
                AudioDiagnosticsLog.throttledError(key: "fail::\(udpKey)::\(statusTag)") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return String(
                        format: "udpEngine start failed elapsed=%dms failures=%d cooldown=%.1fs err=%@%@",
                        ms, outcome.failureCount, outcome.cooldownSeconds, errText, suffix
                    )
                }
                resolvedPort = AudioUdpMediaEngine.defaultPort
            }

            Task { @MainActor [weak self] in
                guard let self,
                      self.peerSessionGeneration == myPeerGen,
                      self.peerLink?.isConnected == true else {
                    return
                }
                // 仅在真正新会话建立且 udp.start() 成功后、即将发出 0x40 时再原子提交新密钥并刷新 TX 会话，
                // 最小化对端仍持有旧密钥期间的竞态窗口；同一会话重复触发不无谓轮换密钥
                if needsKeyRotation && udpStartedOk {
                    self.localSessionKey = Self.generateSessionKey()
                }
                self.activeConnectedPeerHostId = self.peerLink?.connectedPeerHostId
                self.sendLocalAudioHello(resolvedPort: resolvedPort, requestReply: false, reason: "peer_connected")
                self.refreshPeerMediaKeys()
                self.startMediaProbeKeepaliveTimerIfNeeded()
                if let peerId = self.peerLink?.connectedPeerHostId,
                   self.udpEngine.hasActiveSecureMedia(forHostId: peerId) {
                    self.scheduleMediaProbeBurst(toHostId: peerId, reason: "peer_connected")
                }
                self.lastSentLocalCatalogSnapshot = nil
                self.lastSentSubscriptionToPeer = nil
                self.sendLocalCatalogSync(force: true)
                self.broadcastFullMixerState()
                self.startDiagTimerIfNeeded()
                self.publishViewState()
                self.applyLocalMicGainAndSoftwareMute()
                self.reconcileLocalDefaultInputDevice()
                self.reconcileAudioPipeline()
            }
        }
    }

    private func sendLocalAudioHello(resolvedPort: UInt16? = nil, requestReply: Bool, reason: String) {
        guard peerLink?.isConnected == true else { return }
        let port: UInt16 = {
            if let resolvedPort, resolvedPort > 0 { return resolvedPort }
            let bound = udpEngine.boundPort
            return bound > 0 ? bound : AudioUdpMediaEngine.defaultPort
        }()
        var caps = ["pcm16_5ms", "dtx", "aec3"]
        if rustRuntime != nil, let cap = RustMediaSession.capability { caps.append(contentsOf: [cap, "m2-udp-v1"]) }
        let hello = AudioSessionHelloPacket(
            v: 1,
            hostId: localHostId,
            hostShortId: udpEngine.localHostShortId,
            udpMediaPort: port,
            sessionKeyHex: Self.hexString(from: localSessionKey),
            capabilities: caps,
            osVersion: ProcessInfo.processInfo.operatingSystemVersionString,
            requestReply: requestReply ? true : nil
        )
        if peerLink?.sendAudioControlJSON(type: .audioSessionHello, value: hello) == true {
            AudioDiagnosticsLog.info(
                "ctrl tx 0x40 hello hostId=\(hello.hostId) shortId=\(hello.hostShortId) udpPort=\(hello.udpMediaPort) reqReply=\(requestReply) reason=\(reason)"
            )
        }
    }

    private func maybeSelfHealMissingPeerSession(reason: String) {
        guard peerLink?.isConnected == true else { return }
        if let peerId = peerLink?.connectedPeerHostId,
           !peerId.isEmpty,
           peerShortIdByHostId[peerId] != nil,
           peerSessionKeyByHostId[peerId] != nil {
            return
        }
        let now = ProcessInfo.processInfo.systemUptime
        guard AudioSessionHandshakePolicy.shouldSendSelfHealHello(
            nowUptime: now,
            lastAttemptUptime: lastAudioHelloSelfHealUptime
        ) else {
            return
        }
        lastAudioHelloSelfHealUptime = now
        if !udpEngine.isRunning {
            handlePeerConnected()
            return
        }
        sendLocalAudioHello(requestReply: true, reason: "self_heal:\(reason)")
    }

    private func handlePeerDisconnected() {
        peerSessionGeneration &+= 1
        activeConnectedPeerHostId = nil
        diagTimer?.invalidate()
        diagTimer = nil
        cancelMediaProbeKeepaliveTimer()
        cancelPendingZeroRxProbeRetry()
        lastZeroRxProbeRetryUptime = 0
        lastWantRemoteSystemAudio = false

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
        mediaClockPeers.removeAll()
        peerMediaPublicHex.removeAll()
        remoteCatalogsByHostId.removeAll()
        lastAudioHelloSelfHealUptime = 0
        lastSentSubscriptionToPeer = nil
        lastSentLocalCatalogSnapshot = nil
        subscriptionLogDedup.reset()
        remotePeerDiagMicLevelPermille = 0
        micLevelBox.resetRemoteRx()
        micLevelTxGate.reset()
        seenRemoteVolumeEvents.removeAll()

        // 若断连前激活的是远端麦克风，清空激活状态并立即还原系统默认输入设备
        if let activeId = mixerState.activeMicGlobalId, !activeId.hasPrefix("\(localHostId)::") {
            mixerState.activeMicGlobalId = nil
            mixerState.micReceivers = [:]
            micHint = ""
        }

        let udp = udpEngine
        halExecutor.enqueueCleanup {
            udp.stop()
        }

        rebuildMergedCatalog()
        reconcilePhysicalTopologyAudio()
        applyLocalMicGainAndSoftwareMute()
        reconcileLocalDefaultInputDevice()
    }

    private func handlePeerEndpointChanged() {
        guard peerLink?.isConnected == true else { return }
        let isWired = peerLink?.isWiredLink ?? true
        let peerIp = peerLink?.connectedPeerUdpTarget
        var updatedPeerHostIds: [String] = []
        for (hostId, shortId) in peerShortIdByHostId {
            guard let sessionKey = peerSessionKeyByHostId[hostId] else { continue }
            let port = peerUdpPortByHostId[hostId] ?? AudioUdpMediaEngine.defaultPort
            if let ip = peerIp, !ip.isEmpty {
                udpEngine.updatePeerUdpEndpoint(hostId: hostId, ip: ip, port: port)
            }
            let session = AudioUdpPeerSession(
                hostId: hostId,
                hostShortId: shortId,
                sessionKey: sessionKey,
                isWiredLink: isWired
            )
            do {
                try udpEngine.registerPeerSession(
                    session,
                    secureLocalKey: localSessionKey,
                    peerPublicHex: peerMediaPublicHex[session.hostId],
                    syncClock: mediaClockPeers.contains(session.hostId),
                    peerIp: peerIp,
                    peerPort: port
                )
                updatedPeerHostIds.append(hostId)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "udp::reregisterPeer::\(hostId)") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "udpEngine refresh peer session failed hostId=\(hostId) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
            }
        }
        syncUdpSubscribersFromCachedSubscriptions()
        for hostId in updatedPeerHostIds where udpEngine.hasActiveSecureMedia(forHostId: hostId) {
            scheduleMediaProbeBurst(toHostId: hostId, reason: "peer_endpoint_changed")
        }
        reconcileAudioPipeline()
        AudioDiagnosticsLog.info(
            "peer audio endpoint refreshed target=\(peerLink?.connectedPeerUdpTarget ?? "nil") wired=\(isWired)"
        )
    }

    private func syncUdpSubscribersFromCachedSubscriptions() {
        guard let ip = peerLink?.connectedPeerUdpTarget, !ip.isEmpty else { return }
        for (hostId, port) in peerUdpPortByHostId {
            udpEngine.updatePeerUdpEndpoint(hostId: hostId, ip: ip, port: port)
        }
        let localSupportsMda2 = (rustRuntime != nil && RustMediaSession.capability != nil)
        for (hostId, sub) in peerSubscriptionByHostId {
            let port = sub.targetUdpPort > 0
                ? sub.targetUdpPort
                : (peerUdpPortByHostId[hostId] ?? AudioUdpMediaEngine.defaultPort)
            udpEngine.updatePeerUdpEndpoint(hostId: sub.subscriberHostId, ip: ip, port: port)
            let hasReceivedPeerHello = (peerSessionKeyByHostId[sub.subscriberHostId] != nil)
            let peerSupportsMda2 = (peerMediaPublicHex[sub.subscriberHostId] != nil)
            let hasSecureMedia = udpEngine.hasActiveSecureMedia(forHostId: sub.subscriberHostId)
            let allowSystemAudioTx = AudioSessionHandshakePolicy.shouldAllowSystemAudioTx(
                localSupportsMda2: localSupportsMda2,
                hasReceivedPeerHello: hasReceivedPeerHello,
                peerSupportsMda2: peerSupportsMda2,
                hasActiveSecureMedia: hasSecureMedia
            )
            let allowLegacyFallback = AudioSessionHandshakePolicy.shouldAllowLegacyMda1SystemAudioFallback(
                localSupportsMda2: localSupportsMda2,
                hasReceivedPeerHello: hasReceivedPeerHello,
                peerSupportsMda2: peerSupportsMda2
            )
            let subscriber = AudioUdpSubscriber(
                hostId: sub.subscriberHostId,
                ip: ip,
                port: port,
                sessionKey: localSessionKey,
                wantSystemAudio: sub.wantSystemAudio && allowSystemAudioTx,
                wantActiveMic: sub.wantActiveMic,
                allowLegacySystemAudioFallback: allowLegacyFallback
            )
            do {
                try udpEngine.upsertSubscriber(subscriber)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "udp::upsertSubscriber::\(sub.subscriberHostId)") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "udpEngine upsertSubscriber failed hostId=\(sub.subscriberHostId) ip=\(ip) port=\(port) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
            }
        }
    }

    private func handleIncomingAudioControlMessage(type: PeerMessageType, payload: Data) {
        let decoder = JSONDecoder()
        switch type {
        case .audioSessionHello:
            let hello: AudioSessionHelloPacket
            do {
                hello = try decoder.decode(AudioSessionHelloPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x40") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x40 audioSessionHello decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            guard let keyData = Self.dataFromHex(hello.sessionKeyHex),
                  keyData.count == AudioMediaWireCodec.sessionKeyByteCount else {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::invalidKey::0x40") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x40 audioSessionHello invalid sessionKeyHex hostId=\(hello.hostId) len=\(hello.sessionKeyHex.count)\(suffix)"
                }
                return
            }
            let prevPort = peerUdpPortByHostId[hello.hostId]
            let prevShortId = peerShortIdByHostId[hello.hostId]
            let prevKey = peerSessionKeyByHostId[hello.hostId]
            let shouldReplyHello = AudioSessionHandshakePolicy.shouldReplyToHello(
                previousKey: prevKey,
                previousUdpPort: prevPort,
                previousShortId: prevShortId,
                incomingKey: keyData,
                incomingUdpPort: hello.udpMediaPort,
                incomingShortId: hello.hostShortId,
                incomingRequestReply: hello.requestReply
            )

            peerUdpPortByHostId[hello.hostId] = hello.udpMediaPort
            peerShortIdByHostId[hello.hostId] = hello.hostShortId
            peerSessionKeyByHostId[hello.hostId] = keyData
            let prefix = RustMediaSession.prefix
            let cap = hello.capabilities.first { $0.hasPrefix(prefix) }
            if hello.capabilities.contains("m2-udp-v1") { mediaClockPeers.insert(hello.hostId) }
            else { mediaClockPeers.remove(hello.hostId) }
            peerMediaPublicHex[hello.hostId] = rustRuntime == nil ? nil : cap.map { String($0.dropFirst(prefix.count)) }
            AudioDiagnosticsLog.info("ctrl rx 0x40 hello hostId=\(hello.hostId) shortId=\(hello.hostShortId) udpPort=\(hello.udpMediaPort) mda2=\(peerMediaPublicHex[hello.hostId] != nil) reqReply=\(hello.requestReply == true)")
            let session = AudioUdpPeerSession(
                hostId: hello.hostId,
                hostShortId: hello.hostShortId,
                sessionKey: keyData,
                isWiredLink: peerLink?.isWiredLink ?? true
            )
            let peerIp = peerLink?.connectedPeerUdpTarget
            if let ip = peerIp, !ip.isEmpty {
                udpEngine.updatePeerUdpEndpoint(hostId: hello.hostId, ip: ip, port: hello.udpMediaPort)
            }
            do {
                try udpEngine.registerPeerSession(
                    session,
                    secureLocalKey: localSessionKey,
                    peerPublicHex: peerMediaPublicHex[session.hostId],
                    syncClock: mediaClockPeers.contains(session.hostId),
                    peerIp: peerIp,
                    peerPort: hello.udpMediaPort
                )
                AudioDiagnosticsLog.info("udpEngine registered peer session hostId=\(hello.hostId) shortId=\(hello.hostShortId) udpPort=\(hello.udpMediaPort)")
                if udpEngine.hasActiveSecureMedia(forHostId: hello.hostId) {
                    scheduleMediaProbeBurst(toHostId: hello.hostId, reason: "rx_0x40")
                }
            } catch {
                AudioDiagnosticsLog.warn("udpEngine registerPeerSession failed hostId=\(hello.hostId) err=\(AudioHalStatusFormatter.describeError(error))")
            }
            if shouldReplyHello {
                if !udpEngine.isRunning {
                    handlePeerConnected()
                } else {
                    sendLocalAudioHello(
                        requestReply: false,
                        reason: hello.requestReply == true ? "reply_requested" : "peer_hello_changed"
                    )
                }
            }
            syncUdpSubscribersFromCachedSubscriptions()
            reconcileAudioPipeline()

        case .audioCatalogSync:
            let catalog: AudioCatalogSyncPacket
            do {
                catalog = try decoder.decode(AudioCatalogSyncPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x41") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x41 audioCatalogSync decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            let prevCatalog = remoteCatalogsByHostId[catalog.hostId]
            let catalogListChanged = prevCatalog == nil
                || prevCatalog?.outputs != catalog.outputs
                || prevCatalog?.mics != catalog.mics
            remoteCatalogsByHostId[catalog.hostId] = catalog
            if catalogListChanged {
                AudioDiagnosticsLog.info("ctrl rx 0x41 catalog peer=\(catalog.hostId) outputs=\(catalog.outputs.count) mics=\(catalog.mics.count)")
            }
            rebuildMergedCatalog()
            if let activeId = mixerState.activeMicGlobalId,
               activeId.hasPrefix("\(catalog.hostId)::"),
               !catalog.mics.contains(where: { $0.globalId == activeId && $0.isOnline }) {
                let stamp = nextStamp()
                for priorHost in Set(mixerState.micReceivers.keys).union(mixerState.micReceiverStamps.keys) {
                    mixerState.micReceiverStamps[priorHost] = stamp
                }
                mixerState.activeMicGlobalId = nil
                mixerState.activeMicSelectionStamp = stamp
                mixerState.micReceivers = [:]
                micHint = ""
                reconcileLocalDefaultInputDevice()
            }
            publishViewState()
            reconcileAudioPipeline()

        case .audioMixerStateSync:
            let packet: AudioMixerStateSyncPacket
            do {
                packet = try decoder.decode(AudioMixerStateSyncPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x42") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x42 audioMixerStateSync decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            // [XPLAT-P0-1] 按全量实体最大 lamportSeq 单调推进本地 Lamport 时钟
            let maxLamport = packet.maxEntityLamportSeq
            lamportClock = max(lamportClock, packet.stateEpoch, maxLamport)
            AudioDiagnosticsLog.info("ctrl rx 0x42 stateSync peer=\(packet.writerHostId) epoch=\(packet.stateEpoch) maxLamport=\(maxLamport) clock=\(lamportClock)")
            let prevLocalActiveById = Dictionary(
                uniqueKeysWithValues: localOutputs.map { out in
                    let wasMuted = mixerState.outputDevices[out.globalId]?.muted ?? true
                    let wasRouted = !effectiveRoutedHosts(for: out.globalId).isEmpty
                    return (out.globalId, !wasMuted && wasRouted)
                }
            )
            let prevActiveMicId = mixerState.activeMicGlobalId
            let prevMicStates = mixerState.micStates
            let prevMicReceivers = mixerState.micReceivers
            let changed = AudioMixerStateReducer.mergeRemoteStatePacket(local: &mixerState, packet: packet)
            if changed {
                var didResetBackoff = false
                for out in localOutputs {
                    if let st = mixerState.outputDevices[out.globalId] {
                        let wasActive = prevLocalActiveById[out.globalId] ?? false
                        let nowRouted = !effectiveRoutedHosts(for: out.globalId).isEmpty
                        let nowActive = !st.muted && nowRouted
                        if nowActive && (!wasActive || degradedOutputGlobalIds.contains(out.globalId)) {
                            if resetOutputBackoffIfNeeded(forGlobalId: out.globalId) {
                                didResetBackoff = true
                            }
                        }
                        if nowActive || st.muted {
                            applyOutputGainAndMute(globalId: out.globalId, state: st)
                        }
                    }
                }
                let activeMicChanged = (prevActiveMicId != mixerState.activeMicGlobalId)
                let micControlChanged = activeMicChanged
                    || prevMicStates != mixerState.micStates
                    || prevMicReceivers != mixerState.micReceivers
                if micControlChanged {
                    applyLocalMicGainAndSoftwareMute()
                    reconcileLocalDefaultInputDevice()
                }
                publishViewState()
                reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
            }

        case .audioTileMutation:
            let mutation: AudioTileMutationPacket
            do {
                mutation = try decoder.decode(AudioTileMutationPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x43") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x43 audioTileMutation decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            lamportClock = max(lamportClock, mutation.lamportSeq)
            let applied = AudioMixerStateReducer.applyRemoteMutation(state: &mixerState, mutation: mutation)
            if applied {
                var didResetBackoff = false
                if mutation.entityKind == AudioTileMutationPacket.EntityKind.output.rawValue,
                   let st = mixerState.outputDevices[mutation.entityId] {
                    if !st.muted && !effectiveRoutedHosts(for: mutation.entityId).isEmpty {
                        didResetBackoff = resetOutputBackoffIfNeeded(forGlobalId: mutation.entityId)
                    }
                    applyOutputGainAndMute(globalId: mutation.entityId, state: st)
                } else if mutation.entityKind == AudioTileMutationPacket.EntityKind.outputRoute.rawValue {
                    if !effectiveRoutedHosts(for: mutation.entityId).isEmpty {
                        didResetBackoff = resetOutputBackoffIfNeeded(forGlobalId: mutation.entityId)
                        if let st = mixerState.outputDevices[mutation.entityId], !st.muted {
                            applyOutputGainAndMute(globalId: mutation.entityId, state: st)
                        }
                    }
                } else if mutation.entityKind == AudioTileMutationPacket.EntityKind.mic.rawValue {
                    if !mutation.muted,
                       let desc = allEndpointsCatalog.first(where: { $0.globalId == mutation.entityId && $0.isInput }) {
                        let micKey = Self.micBackoffKey(desc.platformUid)
                        if failureBackoff.reset(key: micKey) {
                            AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(micKey)")
                            AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(micKey)")
                            didResetBackoff = true
                        }
                    }
                    applyLocalMicGainAndSoftwareMute()
                    reconcileLocalDefaultInputDevice()
                } else if mutation.entityKind == AudioTileMutationPacket.EntityKind.micReceiver.rawValue {
                    applyLocalMicGainAndSoftwareMute()
                    reconcileLocalDefaultInputDevice()
                }
                publishViewState()
                reconcileAudioPipeline(forceHalReconcile: didResetBackoff)
            }

        case .audioGlobalVolumeStep:
            let step: AudioGlobalVolumeStepPacket
            do {
                step = try decoder.decode(AudioGlobalVolumeStepPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x44") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x44 audioGlobalVolumeStep decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            handleRemoteGlobalVolumeStep(step)

        case .audioStreamSubscription:
            let sub: AudioStreamSubscriptionPacket
            do {
                sub = try decoder.decode(AudioStreamSubscriptionPacket.self, from: payload)
            } catch {
                AudioDiagnosticsLog.throttledWarn(key: "ctrl::decode::0x45") { suppressed in
                    let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                    return "control 0x45 audioStreamSubscription decode failed bytes=\(payload.count) err=\(AudioHalStatusFormatter.describeError(error))\(suffix)"
                }
                return
            }
            let prevHwLatencyUs = peerSubscriptionByHostId[sub.subscriberHostId]?.maxActiveHwLatencyUs
            let prevRemoteWantsMic = peerSubscriptionByHostId.values.contains { $0.wantActiveMic }
            peerSubscriptionByHostId[sub.subscriberHostId] = sub
            let nowRemoteWantsMic = peerSubscriptionByHostId.values.contains { $0.wantActiveMic }
            if let logLine = subscriptionLogDedup.logMessageIfChanged(
                direction: "rx",
                peerId: sub.subscriberHostId,
                wantSystemAudio: sub.wantSystemAudio,
                wantActiveMic: sub.wantActiveMic
            ) {
                let hwTag = sub.maxActiveHwLatencyUs.map { " hwLatencyUs=\($0)" } ?? ""
                AudioDiagnosticsLog.info(logLine + hwTag)
            } else if prevHwLatencyUs != sub.maxActiveHwLatencyUs {
                AudioDiagnosticsLog.info(
                    "ctrl rx 0x45 hwLatency changed peer=\(sub.subscriberHostId) hwLatencyUs=\(sub.maxActiveHwLatencyUs ?? 0)"
                )
            }
            if prevRemoteWantsMic != nowRemoteWantsMic {
                applyLocalMicGainAndSoftwareMute()
                reconcileLocalDefaultInputDevice()
            }
            if peerShortIdByHostId[sub.subscriberHostId] == nil || peerSessionKeyByHostId[sub.subscriberHostId] == nil {
                maybeSelfHealMissingPeerSession(reason: "rx_0x45_missing_session")
            }
            syncUdpSubscribersFromCachedSubscriptions()
            reconcileAudioPipeline()

        case .audioDiagnosticStats:
            if let diag = try? decoder.decode(AudioDiagnosticStatsWithMicLevelPacket.self, from: payload),
               diag.hostId != localHostId,
               let remoteLevel = diag.activeMicLevelPermille {
                remotePeerDiagMicLevelPermille = min(1000, remoteLevel)
            }

        default:
            break
        }
    }

    private func sendLocalCatalogSync(force: Bool = false) {
        let snapshot = LocalCatalogSyncSnapshot(
            hasVirtualMicSink: virtualMicStatus.isAvailable,
            virtualMicName: virtualMicStatus.deviceName,
            mics: localMics,
            outputs: localOutputs
        )
        if !force && snapshot == lastSentLocalCatalogSnapshot {
            return
        }
        lastSentLocalCatalogSnapshot = snapshot
        catalogRevision &+= 1
        let packet = AudioCatalogSyncPacket(
            hostId: localHostId,
            catalogRev: catalogRevision,
            hasVirtualMicSink: snapshot.hasVirtualMicSink,
            virtualMicName: snapshot.virtualMicName,
            mics: snapshot.mics,
            outputs: snapshot.outputs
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
            outputStates: mixerState.outputDevices,
            outputRoutes: mixerState.outputRoutes,
            outputRouteStamps: mixerState.outputRouteStamps
        )
        _ = peerLink?.sendAudioControlJSON(type: .audioMixerStateSync, value: packet)
    }

    private func computeLocalMaxActiveHwLatencyUs(routingSourceHostId peerId: String?) -> UInt32? {
        guard let peerId, !peerId.isEmpty else { return nil }
        let hostId = localHostId
        let resolvedTopology = currentResolvedPhysicalTopology()
        let onlineSpeakerEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
            from: allEndpointsCatalog
        )
        let topologyIndex = resolvedTopology.map {
            PhysicalTopologyAudioResolver.buildIndex(
                resolved: $0,
                onlineCatalogCanonicalEndpoints: onlineSpeakerEps
            )
        } ?? [:]

        var maxRawLatencyUs: UInt32 = 0
        var foundActiveOutput = false
        for desc in allEndpointsCatalog {
            guard !desc.isInput,
                  desc.hostId == hostId,
                  desc.isOnline,
                  !desc.isSuspendedByDisconnect,
                  !PhysicalTopologyAudioResolver.isEndpointInactive(desc, in: topologyIndex),
                  !degradedOutputGlobalIds.contains(desc.globalId),
                  mixerState.outputDevices[desc.globalId]?.muted == false,
                  effectiveRoutedHosts(for: desc.globalId).contains(peerId) else {
                continue
            }
            foundActiveOutput = true
            let probed = probedHwLatencyUsByGlobalId[desc.globalId] ?? 0
            let latencyUs: UInt32
            if probed > 0 {
                latencyUs = probed
            } else {
                let transport = localEndpointsRaw.first(where: { $0.deviceUid == desc.platformUid && $0.isOutput })?.transport
                latencyUs = (transport == .bluetooth) ? 180_000 : 25_000
            }
            if latencyUs > maxRawLatencyUs {
                maxRawLatencyUs = latencyUs
            }
        }
        guard foundActiveOutput else { return nil }
        let quantized = AudioSyncGroupPolicy.quantizeHwLatencyUs(maxRawLatencyUs)
        return quantized > 0 ? quantized : nil
    }

    private func sendStreamSubscriptionIfNeeded(
        wantRemoteSystemAudio: Bool
    ) {
        lastWantRemoteSystemAudio = wantRemoteSystemAudio
        guard peerLink?.isConnected == true,
              let peerId = peerLink?.connectedPeerHostId else {
            cancelPendingZeroRxProbeRetry()
            return
        }

        let activeMicOnRemote: Bool = {
            guard let micId = mixerState.activeMicGlobalId,
                  let desc = allEndpointsCatalog.first(where: { $0.globalId == micId }) else {
                return false
            }
            return desc.hostId == peerId
        }()
        let localReceivesMic = AudioMixerStateReducer.resolveMicReceiveEnabled(
            micReceivers: mixerState.micReceivers,
            hostId: localHostId
        )
        let wantRemoteMic = activeMicOnRemote && !micMuted && localReceivesMic && virtualMicStatus.isAvailable

        let localMaxHwLatencyUs = computeLocalMaxActiveHwLatencyUs(routingSourceHostId: peerId)
        let packet = AudioStreamSubscriptionPacket(
            subscriberHostId: localHostId,
            wantSystemAudio: wantRemoteSystemAudio,
            wantActiveMic: wantRemoteMic,
            targetUdpPort: udpEngine.boundPort > 0 ? udpEngine.boundPort : AudioUdpMediaEngine.defaultPort,
            maxActiveHwLatencyUs: localMaxHwLatencyUs
        )
        let wantsAnyStream = packet.wantSystemAudio || packet.wantActiveMic
        if !wantsAnyStream {
            cancelPendingZeroRxProbeRetry()
        }
        guard packet != lastSentSubscriptionToPeer else { return }
        let prevSub = lastSentSubscriptionToPeer
        let prevHwLatencyUs = prevSub?.maxActiveHwLatencyUs
        let streamNewlyActivated = (prevSub == nil && wantsAnyStream)
            || (prevSub?.wantSystemAudio != true && packet.wantSystemAudio)
            || (prevSub?.wantActiveMic != true && packet.wantActiveMic)
        lastSentSubscriptionToPeer = packet
        if peerLink?.sendAudioControlJSON(type: .audioStreamSubscription, value: packet) == true {
            if let logLine = subscriptionLogDedup.logMessageIfChanged(
                direction: "tx",
                peerId: peerId,
                wantSystemAudio: packet.wantSystemAudio,
                wantActiveMic: packet.wantActiveMic
            ) {
                let hwTag = packet.maxActiveHwLatencyUs.map { " hwLatencyUs=\($0)" } ?? ""
                AudioDiagnosticsLog.info(logLine + hwTag)
            } else if prevHwLatencyUs != packet.maxActiveHwLatencyUs {
                AudioDiagnosticsLog.info(
                    "ctrl tx 0x45 hwLatency changed peer=\(peerId) hwLatencyUs=\(packet.maxActiveHwLatencyUs ?? 0)"
                )
            }

            if streamNewlyActivated {
                scheduleMediaProbeBurst(toHostId: peerId, reason: "tx_0x45")
                let baselineRx = udpEngine.metricsSnapshot().packetsReceived
                cancelPendingZeroRxProbeRetry()
                let targetGen = peerSessionGeneration
                let work = DispatchWorkItem { [weak self] in
                    guard let self else { return }
                    self.pendingZeroRxProbeRetryWorkItem = nil
                    guard self.peerSessionGeneration == targetGen,
                          self.peerLink?.isConnected == true,
                          self.peerLink?.connectedPeerHostId == peerId,
                          let latestSub = self.lastSentSubscriptionToPeer,
                          (latestSub.wantSystemAudio || latestSub.wantActiveMic) else {
                        return
                    }
                    let currentRx = self.udpEngine.metricsSnapshot().packetsReceived
                    guard currentRx == baselineRx else { return }
                    let now = ProcessInfo.processInfo.systemUptime
                    guard now - self.lastZeroRxProbeRetryUptime >= 1.5 else { return }
                    self.lastZeroRxProbeRetryUptime = now
                    let resent = self.udpEngine.sendMediaProbe(toHostId: peerId)
                    AudioDiagnosticsLog.info(
                        "udp 500ms zero-rx probe self-heal peer=\(peerId) baselineRx=\(baselineRx) sent=\(resent)"
                    )
                }
                pendingZeroRxProbeRetryWorkItem = work
                DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(500), execute: work)
            }
        }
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

    private func scheduleThrottledMicApply(entityId: String, state: VolumeMuteState) {
        let key = "mic::\(entityId)"
        let packet = AudioTileMutationPacket(
            entityKind: "mic",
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
                self.applyLocalMicGainAndSoftwareMute()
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

    private func sendOutputRouteMutationImmediately(
        outputGlobalId: String,
        routedHostIds: [String],
        stamp: EntityVersionStamp
    ) {
        guard peerLink?.isConnected == true else { return }
        let packet = AudioTileMutationPacket.outputRoute(
            outputGlobalId: outputGlobalId,
            routedHostIds: routedHostIds,
            lamportSeq: stamp.lamportSeq,
            writerHostId: stamp.writerHostId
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
                let baseStats = self.udpEngine.makeDiagnosticStats(
                    aecDelayMs: delayMs,
                    aecErleDb: Double(erleDb)
                )
                OSMemoryBarrier()
                let localCapturingUnmuted = self.micCaptureEngine.isRunning
                    && !self.micMuted
                    && (self.pumpBox.calibrationOnlyMicFlag.pointee == 0)
                let extStats = AudioDiagnosticStatsWithMicLevelPacket(
                    base: baseStats,
                    activeMicLevelPermille: localCapturingUnmuted ? self.micLevelBox.readLocalPermille() : nil
                )
                _ = self.peerLink?.sendAudioControlJSON(type: .audioDiagnosticStats, value: extStats)
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        diagTimer = timer
    }

    // MARK: Active-Only 30s Telemetry Heartbeat Timer

    private func startTelemetryHeartbeatTimerIfNeeded() {
        guard telemetryHeartbeatTimer == nil else { return }
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.main)
        timer.schedule(deadline: .now() + .seconds(30), repeating: .seconds(30), leeway: .seconds(2))
        timer.setEventHandler { [weak self] in
            Task { @MainActor [weak self] in
                self?.emitTelemetryHeartbeatIfActive()
            }
        }
        telemetryHeartbeatTimer = timer
        timer.resume()
    }

    private func cancelTelemetryHeartbeatTimer() {
        telemetryHeartbeatTimer?.setEventHandler {}
        telemetryHeartbeatTimer?.cancel()
        telemetryHeartbeatTimer = nil
    }

    private func emitTelemetryHeartbeatIfActive() {
        let udpSnap = udpEngine.telemetrySnapshot()
        let tapSnap = processTapCapture.telemetrySnapshot
        let micStats = micCaptureEngine.micCaptureFrameStats()
        let rustTelemetry = rustRuntime?.readEndpointTelemetry(slot: UInt32.max)
        let activeSinkUnderruns = localOutputSinks.values.reduce(UInt64(0)) { $0 &+ $1.underrunCount }
        let totalSinkUnderruns = retiredSinkUnderrunCount &+ activeSinkUnderruns
        let mergedPlcFrames = udpSnap.plcFrames &+ (rustTelemetry?.plcFrames ?? 0)
        let rustJitterMs = rustTelemetry.map { Double($0.jitterUs) / 1000.0 } ?? 0.0
        let mergedJitterMs = max(udpSnap.jitterMs, rustJitterMs)
        let lateDrops = rustTelemetry?.lateDrops ?? 0
        let current = AudioTelemetryHeartbeatSnapshot(
            mode: isDirectHardwareBypass ? "bypass" : "managed",
            boundPort: udpSnap.boundPort,
            activeSinkCount: localOutputSinks.count,
            txPackets: udpSnap.txPackets,
            rxPackets: udpSnap.rxPackets,
            txDtxHeartbeats: udpSnap.txDtxHeartbeats,
            rxAuthDrops: udpSnap.rxAuthDrops,
            rxUnknownPeerDrops: udpSnap.rxUnknownPeerDrops,
            plcFrames: mergedPlcFrames,
            jitterMs: mergedJitterMs,
            captureCallbacks: tapSnap.capturedCallbacks,
            captureNonZeroCallbacks: tapSnap.capturedNonZeroCallbacks,
            sinkUnderruns: totalSinkUnderruns,
            aecActive: aecCurrentlyActive,
            txMicPackets: udpSnap.txMicPackets,
            rxMicPackets: udpSnap.rxMicPackets,
            micNonZeroFrames: micStats.nonZeroFrames,
            micTotalFrames: micStats.totalFrames,
            lateDrops: lateDrops
        )
        let previous = lastTelemetryHeartbeatSnapshot
        lastTelemetryHeartbeatSnapshot = current
        if let line = AudioTelemetryHeartbeatFormatter.format(current: current, previous: previous) {
            AudioDiagnosticsLog.info(line)
        }
    }

    // MARK: Anti-Embarrassment Hardware Guard, Backoff Timer & System Wake Recovery

    private func currentDefaultOutputSupportsHardwareMute(defaultUid: String?) -> Bool {
        guard let defaultUid else { return false }
        if let desc = localOutputs.first(where: { $0.platformUid == defaultUid }) {
            switch desc.gainMode {
            case .osEndpointHardware:
                return true
            case .smartMonitorBleAdb, .ddcHardwareVcp62:
                if let ep = localEndpointsRaw.first(where: { $0.deviceUid == defaultUid && $0.isOutput }) {
                    return ep.supportsHardwareVolume
                }
                return false
            case .pureSoftwareDigital:
                return false
            }
        }
        if let ep = localEndpointsRaw.first(where: { $0.deviceUid == defaultUid && $0.isOutput }) {
            return ep.supportsHardwareVolume
        }
        return false
    }

    private func enforceMutedLocalSpeakersHardwareGuard(
        defaultUid: String?,
        defaultSilencedByProcessTap: Bool = false
    ) {
        let hostId = localHostId
        let resolvedTopology = currentResolvedPhysicalTopology()
        let onlineSpeakerEps = PhysicalTopologyAudioResolver.onlineDisplaySpeakerCanonicalEndpoints(
            from: allEndpointsCatalog
        )
        var uidsToMute: [String] = []
        var seenUids: Set<String> = []

        for desc in localOutputs where desc.isOnline && desc.gainMode == .osEndpointHardware {
            // 铁律：共享物理显示器非活跃端口严禁硬件静音
            if PhysicalTopologyAudioResolver.shouldSkipHardwareMute(
                for: desc,
                resolvedTopology: resolvedTopology,
                onlineCatalogCanonicalEndpoints: onlineSpeakerEps
            ) {
                continue
            }
            // 仅对已在 mixerState 纳管的输出执行硬件静音守护，避免未播种/未静音默认扬声器在空载时被误静音
            guard let outState = mixerState.outputDevices[desc.globalId] else { continue }
            let isExplicitlyUnrouted = (mixerState.outputRoutes[desc.globalId] != nil)
                && effectiveRoutedHosts(for: desc.globalId).isEmpty
            let isInactiveOrDegraded = outState.muted
                || isExplicitlyUnrouted
                || degradedOutputGlobalIds.contains(desc.globalId)
            guard isInactiveOrDegraded else { continue }

            let isBuiltInSpeaker = (desc.kind == .builtInSpeaker)
            let isCurrentDefault = (defaultUid != nil && desc.platformUid == defaultUid)
            if isCurrentDefault && defaultSilencedByProcessTap && !outState.muted {
                // ProcessTap 已通过 mutedWhenTapped 干净静默原生直出且用户未显式静音该默认输出，
                // 不再将其硬件设为 muted，避免污染系统菜单栏扬声器静音图标
                continue
            }
            if (isBuiltInSpeaker || isCurrentDefault) && seenUids.insert(desc.platformUid).inserted {
                uidsToMute.append(desc.platformUid)
            }
        }

        if let defaultUid,
           seenUids.insert(defaultUid).inserted,
           localEndpointsRaw.contains(where: { $0.deviceUid == defaultUid && $0.isOutput && $0.supportsHardwareVolume }) {
            let gid = AudioEndpointDescriptor.makeGlobalId(hostId: hostId, platformUid: defaultUid)
            let skipSharedDisplayMute = localOutputs
                .first(where: { $0.platformUid == defaultUid })
                .map {
                    PhysicalTopologyAudioResolver.shouldSkipHardwareMute(
                        for: $0,
                        resolvedTopology: resolvedTopology,
                        onlineCatalogCanonicalEndpoints: onlineSpeakerEps
                    )
                } ?? false
            if !skipSharedDisplayMute, let outState = mixerState.outputDevices[gid] {
                let isExplicitlyUnrouted = (mixerState.outputRoutes[gid] != nil)
                    && effectiveRoutedHosts(for: gid).isEmpty
                let shouldGuardDefault = outState.muted
                    || isExplicitlyUnrouted
                    || degradedOutputGlobalIds.contains(gid)
                if shouldGuardDefault && !(defaultSilencedByProcessTap && !outState.muted) {
                    uidsToMute.append(defaultUid)
                }
            }
        }

        guard !uidsToMute.isEmpty else { return }
        let monitor = audioOutputMonitor
        hardwareControlQueue.async {
            for uid in uidsToMute {
                _ = monitor.setHardwareMute(deviceUid: uid, muted: true)
            }
        }
    }

    @discardableResult
    private func resetOutputBackoffIfNeeded(forGlobalId globalId: String) -> Bool {
        var didReset = (degradedOutputGlobalIds.remove(globalId) != nil)
        if let desc = allEndpointsCatalog.first(where: { $0.globalId == globalId && !$0.isInput }) {
            let key = Self.sinkBackoffKey(desc.platformUid)
            if failureBackoff.reset(key: key) {
                AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(key)")
                AudioDiagnosticsLog.resetThrottle(prefix: "backoff::\(key)")
                didReset = true
            }
        }
        return didReset
    }

    private func cancelBackoffRetryTimer() {
        backoffRetryTimer?.setEventHandler {}
        backoffRetryTimer?.cancel()
        backoffRetryTimer = nil
    }

    private func scheduleBackoffRetryTimerIfNeeded(for keys: [String]) {
        guard let minCooldown = failureBackoff.minRemainingCooldown(for: keys) else {
            cancelBackoffRetryTimer()
            return
        }
        cancelBackoffRetryTimer()
        let delayMs = max(50, Int(((minCooldown + 0.05) * 1000.0).rounded()))
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.main)
        timer.schedule(deadline: .now() + .milliseconds(delayMs), repeating: .never, leeway: .milliseconds(25))
        timer.setEventHandler { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.cancelBackoffRetryTimer()
                self.reconcileAudioPipeline(forceHalReconcile: true)
            }
        }
        backoffRetryTimer = timer
        timer.resume()
    }

    private func installWakeObserversIfNeeded() {
        guard wakeObservers.isEmpty else { return }
        let center = NSWorkspace.shared.notificationCenter
        let names: [Notification.Name] = [
            NSWorkspace.didWakeNotification,
            NSWorkspace.screensDidWakeNotification,
        ]
        for name in names {
            let token = center.addObserver(forName: name, object: nil, queue: nil) { [weak self] note in
                let eventName = note.name.rawValue
                Task { @MainActor [weak self] in
                    self?.handleSystemOrScreenWake(reason: eventName)
                }
            }
            wakeObservers.append(token)
        }
    }

    private func removeWakeObservers() {
        let center = NSWorkspace.shared.notificationCenter
        for token in wakeObservers {
            center.removeObserver(token)
        }
        wakeObservers.removeAll()
        postWakeRecheckWorkItem?.cancel()
        postWakeRecheckWorkItem = nil
    }

    private func handleSystemOrScreenWake(reason: String) {
        AudioDiagnosticsLog.info("system/screen wake detected (\(reason)); clearing audio backoff and re-reconciling")
        failureBackoff.resetAll()
        degradedOutputGlobalIds.removeAll()
        AudioDiagnosticsLog.resetThrottle(prefix: "fail::")
        AudioDiagnosticsLog.resetThrottle(prefix: "backoff::")
        cancelBackoffRetryTimer()
        lastDispatchedTopologySignature = nil

        audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: true)
        reconcileAudioPipeline(forceHalReconcile: true)

        postWakeRecheckWorkItem?.cancel()
        let recheck = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.audioOutputMonitor.refreshCatalogAsync(notifyIfChanged: true)
                self.reconcileAudioPipeline(forceHalReconcile: true)
            }
        }
        postWakeRecheckWorkItem = recheck
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5, execute: recheck)
    }

    // MARK: Helpers

    nonisolated private static let processTapBackoffKey = "processTap"
    nonisolated private static let udpBackoffKey = "udpEngine"

    nonisolated private static func sinkBackoffKey(_ deviceUid: String) -> String {
        "sink::\(deviceUid)"
    }

    nonisolated private static func micBackoffKey(_ deviceUid: String) -> String {
        "mic::\(deviceUid)"
    }

    nonisolated private static func virtualMicBackoffKey(_ deviceUid: String) -> String {
        "virtualMic::\(deviceUid)"
    }

    private func nextStamp() -> EntityVersionStamp {
        lamportClock &+= 1
        return EntityVersionStamp(lamportSeq: lamportClock, writerHostId: localHostId)
    }

    private func currentOnlineHostIds() -> Set<String> {
        var ids: Set<String> = [localHostId]
        if peerLink?.isConnected == true,
           let peerId = peerLink?.connectedPeerHostId,
           !peerId.isEmpty {
            ids.insert(peerId)
        }
        return ids
    }

    private func handleRemoteGlobalVolumeStep(_ step: AudioGlobalVolumeStepPacket) {
        let dedupKey = "\(step.senderHostId)::\(step.eventId)"
        guard step.senderHostId != localHostId,
              !seenRemoteVolumeEvents.contains(dedupKey) else {
            return
        }
        guard let action = GlobalVolumeAction(rawValue: step.action) else {
            AudioDiagnosticsLog.throttledWarn(key: "ctrl::invalidAction::0x44") { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return "control 0x44 audioGlobalVolumeStep unknown action=\(step.action)\(suffix)"
            }
            return
        }
        seenRemoteVolumeEvents.insert(dedupKey)
        if seenRemoteVolumeEvents.count > 256 {
            seenRemoteVolumeEvents.removeAll()
            seenRemoteVolumeEvents.insert(dedupKey)
        }

        let onlineHostIds = currentOnlineHostIds()
        let resolvedTopology = currentResolvedPhysicalTopology()
        let stamp = nextStamp()
        let result = AudioMixerStateReducer.applyGlobalVolumeStep(
            state: &mixerState,
            action: action,
            deltaPct: step.deltaPct,
            targetHostId: step.targetHostId,
            catalog: allEndpointsCatalog,
            onlineHostIds: onlineHostIds,
            localHostId: localHostId,
            resolvedTopology: resolvedTopology,
            lastActiveOutputSetByHost: &lastActiveOutputSetByHost,
            legacyLastActiveOutputSet: &lastActiveOutputSet,
            nowStamp: stamp
        )

        var didResetBackoff = false
        for outId in result.updatedOutputIds {
            if let st = mixerState.outputDevices[outId] {
                if !st.muted, resetOutputBackoffIfNeeded(forGlobalId: outId) {
                    didResetBackoff = true
                }
                applyOutputGainAndMute(globalId: outId, state: st)
            }
        }
        publishViewState()
        reconcileAudioPipeline(forceHalReconcile: didResetBackoff)

        // Receiver HUD display gate: ONLY present on this host when packet.targetHostId == localHostId
        if AudioVolumeHudDisplayGate.shouldPresentHudOnReceiver(
            packetTargetHostId: step.targetHostId,
            localHostId: localHostId
        ) {
            presentVolumeHud(
                forTargetHostId: localHostId,
                focusedOutputId: focusedOutputId.isEmpty ? nil : focusedOutputId,
                targetDisplayId: cursorDisplayIdProvider(),
                force: true
            )
        }
    }

    private func effectiveRoutedHosts(for outputGlobalId: String) -> [String] {
        AudioMixerStateReducer.resolveEffectiveRoutedHosts(
            state: mixerState,
            outputGlobalId: outputGlobalId,
            onlineHostIds: currentOnlineHostIds()
        )
    }

    private static func interfaceLabel(for transport: AudioOutputTransportCategory) -> String? {
        switch transport {
        case .displayPort: return "DP"
        case .hdmi: return "HDMI"
        case .thunderbolt: return "USB-C"
        case .bluetooth, .usb, .builtIn, .virtual, .unknown: return nil
        }
    }

    private static func interfaceLabel(for family: DisplayTransportFamily) -> String? {
        switch family {
        case .dp: return "DP"
        case .hdmi: return "HDMI"
        }
    }

    private static func resolveDisplayOrientation(
        displayId: CGDirectDisplayID?,
        info: SystemDisplayInfo?
    ) -> DisplayAudioOrientation? {
        if let info {
            if info.rotationDegrees == 90 || info.rotationDegrees == 270 {
                return .portrait
            }
            if info.bounds.width > 0 && info.bounds.height > 0 {
                return info.bounds.height > info.bounds.width ? .portrait : .landscape
            }
            if info.width > 0 && info.height > 0 {
                return info.height > info.width ? .portrait : .landscape
            }
        }
        if let displayId, displayId != 0 {
            let bounds = CGDisplayBounds(displayId)
            if bounds.width > 0 && bounds.height > 0 {
                return bounds.height > bounds.width ? .portrait : .landscape
            }
        }
        return nil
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
