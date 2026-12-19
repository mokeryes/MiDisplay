import CoreAudio
import Darwin
import Foundation

// MARK: - System Audio Capture Capability & Errors (§4.1.1)

public enum SystemCaptureCapability: Equatable, Sendable {
    case processTapAvailable
    case blackHoleFallback(deviceId: AudioDeviceID, name: String)
    case unsupportedRequiresMacOS14_2

    public var isCaptureSupported: Bool {
        switch self {
        case .processTapAvailable, .blackHoleFallback:
            return true
        case .unsupportedRequiresMacOS14_2:
            return false
        }
    }

    public var userHint: String? {
        switch self {
        case .processTapAvailable:
            return nil
        case .blackHoleFallback(_, let name):
            return "通过 \(name) 采集系统音频"
        case .unsupportedRequiresMacOS14_2:
            return "跨机发送需 macOS 14.2+"
        }
    }
}

public enum CoreAudioProcessTapError: AudioOSStatusError, Equatable, CustomStringConvertible, Sendable {
    case unsupportedMacOSVersion
    case failedToTranslateSelfPid(OSStatus)
    case failedToCreateProcessTap(OSStatus)
    case failedToCreateAggregateDevice(OSStatus)
    case failedToCreateIOProc(OSStatus)
    case failedToStartDevice(OSStatus)
    case invalidTapState

    public var audioOSStatus: OSStatus? {
        switch self {
        case .failedToTranslateSelfPid(let s),
             .failedToCreateProcessTap(let s),
             .failedToCreateAggregateDevice(let s),
             .failedToCreateIOProc(let s),
             .failedToStartDevice(let s):
            return s
        case .unsupportedMacOSVersion, .invalidTapState:
            return nil
        }
    }

    public var description: String {
        switch self {
        case .unsupportedMacOSVersion:
            return "macOS 14.2+ required for AudioHardwareCreateProcessTap and no BlackHole fallback installed"
        case .failedToTranslateSelfPid(let status):
            return "kAudioHardwarePropertyTranslatePIDToProcessObject failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToCreateProcessTap(let status):
            return "AudioHardwareCreateProcessTap failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToCreateAggregateDevice(let status):
            return "AudioHardwareCreateAggregateDevice failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToCreateIOProc(let status):
            return "AudioDeviceCreateIOProcID failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToStartDevice(let status):
            return "AudioDeviceStart failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .invalidTapState:
            return "invalid process tap state"
        }
    }
}

// MARK: - RT-Safe IOProc Shared Context (Zero Locks, Zero Allocations, Zero ObjC)

public struct ProcessTapTelemetrySnapshot: Equatable, Sendable {
    public let capturedFrames: UInt64
    public let droppedFrames: UInt64
    public let capturedCallbacks: UInt64
    public let capturedNonZeroCallbacks: UInt64

    public init(
        capturedFrames: UInt64,
        droppedFrames: UInt64,
        capturedCallbacks: UInt64,
        capturedNonZeroCallbacks: UInt64
    ) {
        self.capturedFrames = capturedFrames
        self.droppedFrames = droppedFrames
        self.capturedCallbacks = capturedCallbacks
        self.capturedNonZeroCallbacks = capturedNonZeroCallbacks
    }
}

private struct ProcessTapIoContext {
    var active: Int32
    var ringBufferRef: Unmanaged<LockFreeAudioRingBuffer>
    var rustCaptureBox: UnsafeMutablePointer<RustRtCaptureBox>
    var scratchInterleaved: UnsafeMutablePointer<Float>
    var scratchCapacityFrames: Int
    var capturedFrames: UInt64
    var droppedFrames: UInt64
    var capturedCallbacks: UInt64
    var capturedNonZeroCallbacks: UInt64
}

@inline(__always)
private func writeCapturedStereoToActiveBackend(
    _ ctx: UnsafeMutablePointer<ProcessTapIoContext>,
    samples: UnsafePointer<Float>,
    frameCount: Int
) {
    let rustBox = ctx.pointee.rustCaptureBox
    if rustBox.pointee.enabled != 0 {
        let written = Int(rustRtPushCaptureInterleavedF32(
            rustBox,
            samples: samples,
            frameCount: UInt32(frameCount)
        ))
        ctx.pointee.capturedFrames &+= UInt64(written)
        if written < frameCount {
            ctx.pointee.droppedFrames &+= UInt64(frameCount - written)
        }
    } else {
        let ring = ctx.pointee.ringBufferRef.takeUnretainedValue()
        let written = ring.write(from: samples, frameCount: frameCount)
        ctx.pointee.capturedFrames &+= UInt64(written)
        if written < frameCount {
            ctx.pointee.droppedFrames &+= UInt64(frameCount - written)
        }
    }
}

@inline(__always)
private func bufferHasNonZeroSample(_ samples: UnsafePointer<Float>, count: Int) -> Bool {
    guard count > 0 else { return false }
    let stride = max(1, count / 64)
    var idx = 0
    while idx < count {
        if fabsf(samples[idx]) > 1e-6 {
            return true
        }
        idx += stride
    }
    return false
}

/// Strictly RT-safe C-compatible CoreAudio IOProc callback.
/// Zero locks, zero heap allocations, zero ObjC/Swift runtime calls.
private func processTapAudioDeviceIOProc(
    _ inDevice: AudioObjectID,
    _ inNow: UnsafePointer<AudioTimeStamp>,
    _ inInputData: UnsafePointer<AudioBufferList>,
    _ inInputTime: UnsafePointer<AudioTimeStamp>,
    _ outOutputData: UnsafeMutablePointer<AudioBufferList>,
    _ inOutputTime: UnsafePointer<AudioTimeStamp>,
    _ inClientData: UnsafeMutableRawPointer?
) -> OSStatus {
    guard let rawCtx = inClientData else {
        return noErr
    }
    let ctx = rawCtx.assumingMemoryBound(to: ProcessTapIoContext.self)
    OSMemoryBarrier()
    guard ctx.pointee.active != 0 else {
        return noErr
    }

    let abl = UnsafeMutablePointer(mutating: inInputData)
    let bufferList = UnsafeMutableAudioBufferListPointer(abl)
    guard bufferList.count > 0 else {
        return noErr
    }

    let scratch = ctx.pointee.scratchInterleaved
    let maxScratchFrames = ctx.pointee.scratchCapacityFrames

    let firstBuf = bufferList[0]
    guard let firstDataRaw = firstBuf.mData, firstBuf.mDataByteSize > 0 else {
        return noErr
    }

    let bytesPerSample = MemoryLayout<Float>.size
    let firstCh = max(1, Int(firstBuf.mNumberChannels))

    if bufferList.count == 1 && firstCh >= 2 {
        // Interleaved stereo (or multi-channel -> take first 2 channels)
        let totalFrames = Int(firstBuf.mDataByteSize) / (bytesPerSample * firstCh)
        guard totalFrames > 0 else { return noErr }
        let src = firstDataRaw.assumingMemoryBound(to: Float.self)
        ctx.pointee.capturedCallbacks &+= 1
        if bufferHasNonZeroSample(src, count: totalFrames * firstCh) {
            ctx.pointee.capturedNonZeroCallbacks &+= 1
        }

        if firstCh == 2 {
            writeCapturedStereoToActiveBackend(ctx, samples: src, frameCount: totalFrames)
        } else {
            var offset = 0
            while offset < totalFrames {
                let chunk = min(totalFrames - offset, maxScratchFrames)
                for f in 0..<chunk {
                    let sIdx = (offset + f) * firstCh
                    scratch[f * 2] = src[sIdx]
                    scratch[f * 2 + 1] = src[sIdx + 1]
                }
                writeCapturedStereoToActiveBackend(ctx, samples: scratch, frameCount: chunk)
                offset += chunk
            }
        }
        OSMemoryBarrier()
        return noErr
    }

    if bufferList.count >= 2,
       let rightRaw = bufferList[1].mData,
       bufferList[1].mDataByteSize > 0 {
        // Non-interleaved stereo (Buffer 0 = L, Buffer 1 = R)
        let leftFrames = Int(firstBuf.mDataByteSize) / bytesPerSample
        let rightFrames = Int(bufferList[1].mDataByteSize) / bytesPerSample
        let totalFrames = min(leftFrames, rightFrames)
        guard totalFrames > 0 else { return noErr }

        let srcL = firstDataRaw.assumingMemoryBound(to: Float.self)
        let srcR = rightRaw.assumingMemoryBound(to: Float.self)
        ctx.pointee.capturedCallbacks &+= 1
        if bufferHasNonZeroSample(srcL, count: totalFrames) || bufferHasNonZeroSample(srcR, count: totalFrames) {
            ctx.pointee.capturedNonZeroCallbacks &+= 1
        }

        var offset = 0
        while offset < totalFrames {
            let chunk = min(totalFrames - offset, maxScratchFrames)
            for f in 0..<chunk {
                scratch[f * 2] = srcL[offset + f]
                scratch[f * 2 + 1] = srcR[offset + f]
            }
            writeCapturedStereoToActiveBackend(ctx, samples: scratch, frameCount: chunk)
            offset += chunk
        }
        OSMemoryBarrier()
        return noErr
    }

    // Mono fallback -> duplicate to stereo L/R
    let totalFrames = Int(firstBuf.mDataByteSize) / bytesPerSample
    guard totalFrames > 0 else { return noErr }
    let srcMono = firstDataRaw.assumingMemoryBound(to: Float.self)
    ctx.pointee.capturedCallbacks &+= 1
    if bufferHasNonZeroSample(srcMono, count: totalFrames) {
        ctx.pointee.capturedNonZeroCallbacks &+= 1
    }
    var offset = 0
    while offset < totalFrames {
        let chunk = min(totalFrames - offset, maxScratchFrames)
        for f in 0..<chunk {
            let sample = srcMono[offset + f]
            scratch[f * 2] = sample
            scratch[f * 2 + 1] = sample
        }
        writeCapturedStereoToActiveBackend(ctx, samples: scratch, frameCount: chunk)
        offset += chunk
    }
    OSMemoryBarrier()
    return noErr
}

// MARK: - CoreAudioProcessTapCapture (macOS 14.2+ Native Tap + 13.0–14.1 BlackHole Fallback)

/// 系统级零回环音频采集器（§4.1.1）：
/// - macOS 14.2+：使用 `AudioHardwareCreateProcessTap` 排除自身进程 PID，防止自身 AUHAL 渲染流回环自激；
///   支持 `.mutedWhenTapped` / `.unmuted` 动态切换实现本机彻底闭嘴，崩溃或退出时内核自动恢复原生直出；
/// - macOS 13.0–14.1：自动探测本机 `BlackHole 2ch` / `BlackHole 16ch` 作为降级采集源，否则诚实回报 `.unsupportedRequiresMacOS14_2`。
public final class CoreAudioProcessTapCapture {
    public static let defaultSampleRate: Double = 48_000.0
    public static let defaultPreferredBufferFrames: UInt32 = 240 // 5ms @ 48 kHz
    public static let defaultRingCapacityFrames: Int = 8192

    public let ringBuffer: LockFreeAudioRingBuffer

    private let controlQueue = DispatchQueue(label: "com.midisplay.process-tap-control", qos: .userInitiated)
    private let stateLock = NSLock()

    private let ioContextPtr: UnsafeMutablePointer<ProcessTapIoContext>
    private let rustCaptureBoxPtr: UnsafeMutablePointer<RustRtCaptureBox>
    private let scratchPtr: UnsafeMutablePointer<Float>
    private let scratchCapacityFrames: Int = 4096

    private var _isRunning: Bool = false
    private var _suppressNativeDirectOutput: Bool = false
    private var _activeCapability: SystemCaptureCapability = .unsupportedRequiresMacOS14_2

    private var tapObjectID: AudioObjectID = AudioObjectID(kAudioObjectUnknown)
    private var aggregateDeviceID: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var fallbackDeviceID: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var ioProcID: AudioDeviceIOProcID?

    public var isRunning: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isRunning
    }

    public var suppressNativeDirectOutput: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _suppressNativeDirectOutput
    }

    public var activeCapability: SystemCaptureCapability {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _activeCapability
    }

    public var capturedFrameCount: UInt64 {
        OSMemoryBarrier()
        return ioContextPtr.pointee.capturedFrames
    }

    public var droppedFrameCount: UInt64 {
        OSMemoryBarrier()
        return ioContextPtr.pointee.droppedFrames
    }

    public var telemetrySnapshot: ProcessTapTelemetrySnapshot {
        OSMemoryBarrier()
        return ProcessTapTelemetrySnapshot(
            capturedFrames: ioContextPtr.pointee.capturedFrames,
            droppedFrames: ioContextPtr.pointee.droppedFrames,
            capturedCallbacks: ioContextPtr.pointee.capturedCallbacks,
            capturedNonZeroCallbacks: ioContextPtr.pointee.capturedNonZeroCallbacks
        )
    }

    public init(ringCapacityFrames: Int = CoreAudioProcessTapCapture.defaultRingCapacityFrames) {
        self.ringBuffer = LockFreeAudioRingBuffer(
            requestedFrameCapacity: ringCapacityFrames,
            channels: 2,
            sampleRate: Self.defaultSampleRate
        )
        self.scratchPtr = UnsafeMutablePointer<Float>.allocate(capacity: scratchCapacityFrames * 2)
        self.scratchPtr.initialize(repeating: 0.0, count: scratchCapacityFrames * 2)

        self.rustCaptureBoxPtr = UnsafeMutablePointer<RustRtCaptureBox>.allocate(capacity: 1)
        self.rustCaptureBoxPtr.initialize(to: RustRtCaptureBox(enabled: 0, isMic: 0, captureRing: nil))

        self.ioContextPtr = UnsafeMutablePointer<ProcessTapIoContext>.allocate(capacity: 1)
        self.ioContextPtr.initialize(to: ProcessTapIoContext(
            active: 0,
            ringBufferRef: Unmanaged.passUnretained(ringBuffer),
            rustCaptureBox: self.rustCaptureBoxPtr,
            scratchInterleaved: scratchPtr,
            scratchCapacityFrames: scratchCapacityFrames,
            capturedFrames: 0,
            droppedFrames: 0,
            capturedCallbacks: 0,
            capturedNonZeroCallbacks: 0
        ))
    }

    deinit {
        stop()
        ioContextPtr.deinitialize(count: 1)
        ioContextPtr.deallocate()
        rustCaptureBoxPtr.deinitialize(count: 1)
        rustCaptureBoxPtr.deallocate()
        scratchPtr.deinitialize(count: scratchCapacityFrames * 2)
        scratchPtr.deallocate()
    }

    /// 绑定或解绑 Rust `MdAudioCaptureRing` 无锁采集环（非 RT 控制线程调用）。
    /// 绑定后 CoreAudio IOProc 将零锁零分配直写 `md_audio_push_sys_capture_f32`；传 `nil` 恢复 legacy Swift 环。
    public func attachRustCaptureRing(_ captureRing: OpaquePointer?) {
        if let captureRing {
            rustCaptureBoxPtr.pointee.enabled = 0
            OSMemoryBarrier()
            rustCaptureBoxPtr.pointee.captureRing = captureRing
            rustCaptureBoxPtr.pointee.isMic = 0
            rustCaptureBoxPtr.pointee.pushedFrames = 0
            rustCaptureBoxPtr.pointee.overrunFrames = 0
            OSMemoryBarrier()
            rustCaptureBoxPtr.pointee.enabled = 1
            OSMemoryBarrier()
        } else {
            rustCaptureBoxPtr.pointee.enabled = 0
            OSMemoryBarrier()
            rustCaptureBoxPtr.pointee.captureRing = nil
            OSMemoryBarrier()
        }
    }

    public var isRustCaptureAttached: Bool {
        OSMemoryBarrier()
        return rustCaptureBoxPtr.pointee.enabled != 0 && rustCaptureBoxPtr.pointee.captureRing != nil
    }

    // MARK: Capability Detection

    public static func detectCapability(
        endpoints: [LocalAudioEndpointSnapshot]? = nil
    ) -> SystemCaptureCapability {
        if #available(macOS 14.2, *) {
            return .processTapAvailable
        }
        let scanned = endpoints ?? CoreAudioEndpointCatalogReader().readAllEndpoints()
        return detectFallbackCapability(from: scanned)
    }

    /// 纯逻辑版本探测辅助函数（便于在任意 macOS 版本上单测 13.0–14.1 降级分支）。
    public static func detectCapability(
        osMajor: Int,
        osMinor: Int,
        endpoints: [LocalAudioEndpointSnapshot]
    ) -> SystemCaptureCapability {
        if osMajor > 14 || (osMajor == 14 && osMinor >= 2) {
            return .processTapAvailable
        }
        return detectFallbackCapability(from: endpoints)
    }

    private static func detectFallbackCapability(
        from endpoints: [LocalAudioEndpointSnapshot]
    ) -> SystemCaptureCapability {
        let inputCandidates = endpoints.filter { $0.isInput && !$0.isPrivateAggregate }
        let preferredOrder = ["blackhole 2ch", "blackhole 16ch", "blackhole"]
        for needle in preferredOrder {
            if let hit = inputCandidates.first(where: { $0.name.lowercased().contains(needle) }) {
                return .blackHoleFallback(deviceId: hit.deviceId, name: hit.name)
            }
        }
        return .unsupportedRequiresMacOS14_2
    }

    // MARK: Start / Stop / Dynamic Mute Behavior

    public func start(suppressNativeDirectOutput: Bool = false) throws {
        try controlQueue.sync {
            try startLocked(suppressNativeDirectOutput: suppressNativeDirectOutput)
        }
    }

    public func stop() {
        controlQueue.sync {
            stopLocked()
        }
    }

    /// 动态切换是否静默其他 App 向默认硬件的原生直出（`.mutedWhenTapped` vs `.unmuted`）。
    public func setSuppressNativeDirectOutput(_ suppress: Bool) throws {
        try controlQueue.sync {
            stateLock.lock()
            let running = _isRunning
            let previous = _suppressNativeDirectOutput
            stateLock.unlock()

            guard running else {
                stateLock.lock()
                _suppressNativeDirectOutput = suppress
                stateLock.unlock()
                return
            }
            guard suppress != previous else { return }

            if #available(macOS 14.2, *), tapObjectID != AudioObjectID(kAudioObjectUnknown) {
                let startNs = DispatchTime.now().uptimeNanoseconds
                if tryUpdateTapMuteBehaviorInPlace(suppress: suppress) {
                    stateLock.lock()
                    _suppressNativeDirectOutput = suppress
                    stateLock.unlock()
                    let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                    AudioDiagnosticsLog.info("processTap reconfig in-place suppress=\(suppress) elapsed=\(ms)ms")
                    return
                }
                AudioDiagnosticsLog.warn("processTap in-place suppress=\(suppress) failed, rebuilding tap")
                // Fallback: cleanly rebuild tap + aggregate device with updated muteBehavior
                stopLocked()
                try startLocked(suppressNativeDirectOutput: suppress)
            } else {
                stateLock.lock()
                _suppressNativeDirectOutput = suppress
                stateLock.unlock()
            }
        }
    }

    // MARK: Private Control Queue Implementation

    private func startLocked(suppressNativeDirectOutput: Bool) throws {
        let startNs = DispatchTime.now().uptimeNanoseconds
        stopLocked()
        ringBuffer.reset()
        ioContextPtr.pointee.capturedFrames = 0
        ioContextPtr.pointee.droppedFrames = 0
        ioContextPtr.pointee.capturedCallbacks = 0
        ioContextPtr.pointee.capturedNonZeroCallbacks = 0

        if #available(macOS 14.2, *) {
            do {
                try startProcessTapMacOS14_2Locked(suppressNativeDirectOutput: suppressNativeDirectOutput)
                stateLock.lock()
                _isRunning = true
                _suppressNativeDirectOutput = suppressNativeDirectOutput
                _activeCapability = .processTapAvailable
                stateLock.unlock()
                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                AudioDiagnosticsLog.info("processTap start ok mode=processTap14.2 suppress=\(suppressNativeDirectOutput) aggDeviceID=\(aggregateDeviceID) tapID=\(tapObjectID) elapsed=\(ms)ms")
                return
            } catch {
                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                AudioDiagnosticsLog.error("processTap start failed mode=processTap14.2 suppress=\(suppressNativeDirectOutput) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
                throw error
            }
        }

        // macOS 13.0–14.1 fallback: BlackHole 2ch / 16ch input IOProc
        let cap = Self.detectFallbackCapability(from: CoreAudioEndpointCatalogReader().readAllEndpoints())
        guard case .blackHoleFallback(let deviceId, let deviceName) = cap else {
            stateLock.lock()
            _activeCapability = .unsupportedRequiresMacOS14_2
            stateLock.unlock()
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.warn("processTap start unavailable mode=macOS<14.2 elapsed=\(ms)ms reason=no_blackhole")
            throw CoreAudioProcessTapError.unsupportedMacOSVersion
        }

        do {
            try attachAndStartIOProcLocked(deviceId: deviceId)
            fallbackDeviceID = deviceId
            stateLock.lock()
            _isRunning = true
            _suppressNativeDirectOutput = suppressNativeDirectOutput
            _activeCapability = cap
            stateLock.unlock()
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("processTap start ok mode=blackHoleFallback deviceID=\(deviceId) name=\(deviceName) elapsed=\(ms)ms")
        } catch {
            cleanupResourcesLocked()
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.error("processTap start failed mode=blackHoleFallback deviceID=\(deviceId) name=\(deviceName) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
            throw error
        }
    }

    @available(macOS 14.2, *)
    private func startProcessTapMacOS14_2Locked(suppressNativeDirectOutput: Bool) throws {
        let myProcessObjectID = try translateSelfPidToProcessObject()
        let tapUUID = UUID()
        let tapDesc = makeTapDescription(
            excludedProcessObjectID: myProcessObjectID,
            uuid: tapUUID,
            suppressNativeDirectOutput: suppressNativeDirectOutput
        )

        var createdTapID = AudioObjectID(kAudioObjectUnknown)
        let tapStatus = AudioHardwareCreateProcessTap(tapDesc, &createdTapID)
        guard tapStatus == noErr, createdTapID != AudioObjectID(kAudioObjectUnknown) else {
            throw CoreAudioProcessTapError.failedToCreateProcessTap(tapStatus)
        }
        tapObjectID = createdTapID

        let aggregateUID = "com.midisplay.tap.aggregate.\(tapUUID.uuidString)"
        let tapEntry: [String: Any] = [
            kAudioSubTapUIDKey: tapUUID.uuidString,
            kAudioSubTapDriftCompensationKey: true,
        ]
        let aggregateDesc: [String: Any] = [
            kAudioAggregateDeviceNameKey: "MiDisplay Tap Aggregate",
            kAudioAggregateDeviceUIDKey: aggregateUID,
            kAudioAggregateDeviceIsPrivateKey: true,
            kAudioAggregateDeviceTapAutoStartKey: true,
            kAudioAggregateDeviceTapListKey: [tapEntry],
        ]

        var createdAggregateID = AudioDeviceID(kAudioObjectUnknown)
        let aggStatus = AudioHardwareCreateAggregateDevice(aggregateDesc as CFDictionary, &createdAggregateID)
        guard aggStatus == noErr, createdAggregateID != AudioDeviceID(kAudioObjectUnknown) else {
            cleanupResourcesLocked()
            throw CoreAudioProcessTapError.failedToCreateAggregateDevice(aggStatus)
        }
        aggregateDeviceID = createdAggregateID

        // Best-effort low-latency 5ms (240 frames @ 48 kHz) buffer size configuration
        configureLowLatencyBufferFrames(deviceId: createdAggregateID, frames: Self.defaultPreferredBufferFrames)

        do {
            try attachAndStartIOProcLocked(deviceId: createdAggregateID)
        } catch {
            cleanupResourcesLocked()
            throw error
        }
    }

    @available(macOS 14.2, *)
    private func makeTapDescription(
        excludedProcessObjectID: AudioObjectID,
        uuid: UUID,
        suppressNativeDirectOutput: Bool
    ) -> CATapDescription {
        let tapDesc = CATapDescription(stereoGlobalTapButExcludeProcesses: [excludedProcessObjectID])
        tapDesc.name = "MiDisplay System Audio Tap"
        tapDesc.uuid = uuid
        tapDesc.isPrivate = true
        tapDesc.muteBehavior = suppressNativeDirectOutput ? .mutedWhenTapped : .unmuted
        return tapDesc
    }

    @available(macOS 14.2, *)
    private func tryUpdateTapMuteBehaviorInPlace(suppress: Bool) -> Bool {
        guard tapObjectID != AudioObjectID(kAudioObjectUnknown) else { return false }

        var address = AudioObjectPropertyAddress(
            mSelector: kAudioTapPropertyDescription,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var descRef: Unmanaged<CATapDescription>?
        var size = UInt32(MemoryLayout<Unmanaged<CATapDescription>?>.size)
        guard AudioObjectGetPropertyData(tapObjectID, &address, 0, nil, &size, &descRef) == noErr,
              let tapDesc = descRef?.takeRetainedValue() else {
            return false
        }

        tapDesc.muteBehavior = suppress ? .mutedWhenTapped : .unmuted
        var updatedRef = Unmanaged.passUnretained(tapDesc)
        let status = AudioObjectSetPropertyData(
            tapObjectID,
            &address,
            0,
            nil,
            UInt32(MemoryLayout<Unmanaged<CATapDescription>>.size),
            &updatedRef
        )
        return status == noErr
    }

    private func translateSelfPidToProcessObject() throws -> AudioObjectID {
        var pid: pid_t = ProcessInfo.processInfo.processIdentifier
        var processObjectID = AudioObjectID(kAudioObjectUnknown)
        var outSize = UInt32(MemoryLayout<AudioObjectID>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyTranslatePIDToProcessObject,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let status = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            UInt32(MemoryLayout<pid_t>.size),
            &pid,
            &outSize,
            &processObjectID
        )
        guard status == noErr, processObjectID != AudioObjectID(kAudioObjectUnknown) else {
            throw CoreAudioProcessTapError.failedToTranslateSelfPid(status)
        }
        return processObjectID
    }

    private func configureLowLatencyBufferFrames(deviceId: AudioDeviceID, frames: UInt32) {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyBufferFrameSize,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var settable: DarwinBoolean = false
        guard AudioObjectHasProperty(deviceId, &address),
              AudioObjectIsPropertySettable(deviceId, &address, &settable) == noErr,
              settable.boolValue else {
            return
        }
        var targetFrames = frames
        _ = AudioObjectSetPropertyData(
            deviceId,
            &address,
            0,
            nil,
            UInt32(MemoryLayout<UInt32>.size),
            &targetFrames
        )
    }

    private func attachAndStartIOProcLocked(deviceId: AudioDeviceID) throws {
        var procID: AudioDeviceIOProcID?
        let createStatus = AudioDeviceCreateIOProcID(
            deviceId,
            processTapAudioDeviceIOProc,
            UnsafeMutableRawPointer(ioContextPtr),
            &procID
        )
        guard createStatus == noErr, let validProcID = procID else {
            throw CoreAudioProcessTapError.failedToCreateIOProc(createStatus)
        }
        ioProcID = validProcID

        ioContextPtr.pointee.active = 1
        OSMemoryBarrier()

        let startStatus = AudioDeviceStart(deviceId, validProcID)
        guard startStatus == noErr else {
            ioContextPtr.pointee.active = 0
            OSMemoryBarrier()
            _ = AudioDeviceDestroyIOProcID(deviceId, validProcID)
            ioProcID = nil
            throw CoreAudioProcessTapError.failedToStartDevice(startStatus)
        }
    }

    private func stopLocked() {
        let wasActive = (ioProcID != nil) || (aggregateDeviceID != AudioDeviceID(kAudioObjectUnknown)) || (tapObjectID != AudioObjectID(kAudioObjectUnknown))
        let startNs = DispatchTime.now().uptimeNanoseconds
        ioContextPtr.pointee.active = 0
        OSMemoryBarrier()
        cleanupResourcesLocked()

        stateLock.lock()
        _isRunning = false
        stateLock.unlock()

        if wasActive {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("processTap stop ok elapsed=\(ms)ms")
        }
    }

    private func cleanupResourcesLocked() {
        let activeDev: AudioDeviceID
        if aggregateDeviceID != AudioDeviceID(kAudioObjectUnknown) {
            activeDev = aggregateDeviceID
        } else {
            activeDev = fallbackDeviceID
        }

        if let procID = ioProcID, activeDev != AudioDeviceID(kAudioObjectUnknown) {
            _ = AudioDeviceStop(activeDev, procID)
            _ = AudioDeviceDestroyIOProcID(activeDev, procID)
        }
        ioProcID = nil
        fallbackDeviceID = AudioDeviceID(kAudioObjectUnknown)

        if aggregateDeviceID != AudioDeviceID(kAudioObjectUnknown) {
            _ = AudioHardwareDestroyAggregateDevice(aggregateDeviceID)
            aggregateDeviceID = AudioDeviceID(kAudioObjectUnknown)
        }

        if #available(macOS 14.2, *) {
            if tapObjectID != AudioObjectID(kAudioObjectUnknown) {
                _ = AudioHardwareDestroyProcessTap(tapObjectID)
                tapObjectID = AudioObjectID(kAudioObjectUnknown)
            }
        } else {
            tapObjectID = AudioObjectID(kAudioObjectUnknown)
        }
    }
}
