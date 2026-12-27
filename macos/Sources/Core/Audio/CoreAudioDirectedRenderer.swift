import AudioToolbox
import CoreAudio
import Darwin
import Foundation

// MARK: - Directed Renderer Errors & Constants

public enum CoreAudioDirectedRendererError: AudioOSStatusError, Equatable, CustomStringConvertible, Sendable {
    case halComponentNotFound
    case failedToInstantiateAudioUnit(OSStatus)
    case failedToConfigureAudioUnit(String, OSStatus)
    case failedToInitializeAudioUnit(OSStatus)
    case failedToStartAudioUnit(OSStatus)
    case deviceNotAvailable
    case sourceSlotExhausted
    case cancelled

    public var audioOSStatus: OSStatus? {
        switch self {
        case .failedToInstantiateAudioUnit(let s),
             .failedToConfigureAudioUnit(_, let s),
             .failedToInitializeAudioUnit(let s),
             .failedToStartAudioUnit(let s):
            return s
        case .halComponentNotFound, .deviceNotAvailable, .sourceSlotExhausted, .cancelled:
            return nil
        }
    }

    public var description: String {
        switch self {
        case .halComponentNotFound:
            return "kAudioUnitSubType_HALOutput component not found"
        case .failedToInstantiateAudioUnit(let status):
            return "AudioComponentInstanceNew failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToConfigureAudioUnit(let step, let status):
            return "AUHAL configuration failed at \(step): OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToInitializeAudioUnit(let status):
            return "AudioUnitInitialize failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .failedToStartAudioUnit(let status):
            return "AudioOutputUnitStart failed: OSStatus=\(AudioHalStatusFormatter.formatOSStatus(status))"
        case .deviceNotAvailable:
            return "target audio device is not available"
        case .sourceSlotExhausted:
            return "all directed output sink mixer slots are occupied"
        case .cancelled:
            return "AUHAL sink start cancelled (stale)"
        }
    }
}

/// 纯策略选择器：将多声道（如 HDMI 8ch LPCM）、非紧缩/24-bit HDMI/DP 或非 LPCM 物理输出流安全协商为立体声 2ch LPCM，
/// 并在 HDMI/DP 设备冷启前主动切换到另一种合法 `2ch 48kHz LPCM` 物理格式以重武装 AppleDCP 硬件音频时钟。
///
/// 实机诊断证实：Apple Silicon 上 AppleDCP 驱动对 HDMI/DP 输出设备在冷启前若未通过
/// `AudioObjectSetPropertyData(kAudioStreamPropertyPhysicalFormat)` 实际写入一种不同的合法 `2ch 48kHz LPCM` 格式，
/// `AudioOutputUnitStart` 会卡死 ~10.5s 并返回 `OSStatus=0x73746F70 ('stop')`；切换（`24->16bit` 或 `16->24bit`）后可在 20–286ms 内稳定启动。
public enum CoreAudioPhysicalFormatSelector {
    public static func isHdmiOrDisplayPortTransport(_ transportType: UInt32) -> Bool {
        transportType == kAudioDeviceTransportTypeHDMI
            || transportType == kAudioDeviceTransportTypeDisplayPort
    }

    public static func selectPreferredStereoPhysicalFormat(
        current: AudioStreamBasicDescription,
        available: [AudioStreamRangedDescription],
        targetSampleRate: Double = 48_000.0,
        prefer16Bit: Bool = false,
        transportType: UInt32 = 0,
        preferPacked16BitForHdmiDp: Bool = false,
        rearmHdmiDpDifferentFormat: Bool = true
    ) -> AudioStreamBasicDescription? {
        let isHdmiDp = preferPacked16BitForHdmiDp || isHdmiOrDisplayPortTransport(transportType)
        let currentIsStereoLpcm = current.mFormatID == kAudioFormatLinearPCM
            && current.mChannelsPerFrame >= 1
            && current.mChannelsPerFrame <= 2
        let currentIsPacked16BitTargetRate = current.mFormatID == kAudioFormatLinearPCM
            && current.mChannelsPerFrame == 2
            && current.mBitsPerChannel == 16
            && (current.mFormatFlags & kAudioFormatFlagIsPacked) != 0
            && abs(current.mSampleRate - targetSampleRate) < 1.0
        let currentIsNonPackedOr24Bit = ((current.mFormatFlags & kAudioFormatFlagIsPacked) == 0)
            || current.mBitsPerChannel == 24

        func resolveCandidateSampleRate(_ ranged: AudioStreamRangedDescription) -> AudioStreamBasicDescription? {
            var candidate = ranged.mFormat
            guard candidate.mFormatID == kAudioFormatLinearPCM,
                  candidate.mChannelsPerFrame == 2 else {
                return nil
            }
            let minRate = ranged.mSampleRateRange.mMinimum
            let maxRate = ranged.mSampleRateRange.mMaximum
            let rangeCoversTarget = minRate > 0 && maxRate >= minRate
                && targetSampleRate >= (minRate - 1.0)
                && targetSampleRate <= (maxRate + 1.0)
            let exactTarget = abs(candidate.mSampleRate - targetSampleRate) < 1.0
            if candidate.mSampleRate <= 0 {
                if rangeCoversTarget {
                    candidate.mSampleRate = targetSampleRate
                } else if minRate > 0 {
                    candidate.mSampleRate = minRate
                } else {
                    return nil
                }
            } else if !exactTarget && rangeCoversTarget {
                candidate.mSampleRate = targetSampleRate
            }
            return candidate
        }

        func isSameFormat(_ lhs: AudioStreamBasicDescription, _ rhs: AudioStreamBasicDescription) -> Bool {
            abs(lhs.mSampleRate - rhs.mSampleRate) < 1.0
                && lhs.mFormatID == rhs.mFormatID
                && lhs.mFormatFlags == rhs.mFormatFlags
                && lhs.mChannelsPerFrame == rhs.mChannelsPerFrame
                && lhs.mBitsPerChannel == rhs.mBitsPerChannel
        }

        let hasPacked16BitTarget: Bool = isHdmiDp
            && (currentIsNonPackedOr24Bit || !currentIsPacked16BitTargetRate)
            && available.contains { ranged in
                guard let candidate = resolveCandidateSampleRate(ranged),
                      candidate.mBitsPerChannel == 16,
                      (candidate.mFormatFlags & kAudioFormatFlagIsPacked) != 0,
                      abs(candidate.mSampleRate - targetSampleRate) < 1.0 else {
                    return false
                }
                return !isSameFormat(candidate, current)
            }

        let shouldRearmHdmiDp = isHdmiDp && rearmHdmiDpDifferentFormat
        let requireTargetRateForRearm = shouldRearmHdmiDp && currentIsStereoLpcm
        let effectivePrefer16Bit: Bool
        if shouldRearmHdmiDp && currentIsPacked16BitTargetRate {
            effectivePrefer16Bit = false
        } else {
            effectivePrefer16Bit = prefer16Bit || hasPacked16BitTarget
        }

        if !effectivePrefer16Bit && !shouldRearmHdmiDp && currentIsStereoLpcm {
            return nil
        }

        var bestFormat: AudioStreamBasicDescription?
        var bestScore = Int.min

        for ranged in available {
            guard let candidate = resolveCandidateSampleRate(ranged) else {
                continue
            }
            if requireTargetRateForRearm && abs(candidate.mSampleRate - targetSampleRate) >= 1.0 {
                continue
            }
            if isSameFormat(candidate, current) {
                continue
            }

            var score = 0
            if abs(candidate.mSampleRate - targetSampleRate) < 1.0 {
                score += 300
            } else if current.mSampleRate > 0 && abs(candidate.mSampleRate - current.mSampleRate) < 1.0 {
                score += 200
            } else if abs(candidate.mSampleRate - 44_100.0) < 1.0 {
                score += 100
            }

            if effectivePrefer16Bit {
                switch candidate.mBitsPerChannel {
                case 16: score += 40
                case 24: score += 30
                case 20: score += 20
                case 32: score += 10
                default: break
                }
                if (candidate.mFormatFlags & kAudioFormatFlagIsPacked) != 0 {
                    score += 20
                }
            } else {
                switch candidate.mBitsPerChannel {
                case 24: score += 40
                case 32: score += 30
                case 20: score += 20
                case 16: score += 10
                default: break
                }
            }

            if candidate.mFormatFlags == current.mFormatFlags {
                score += 5
            }

            if score > bestScore {
                bestScore = score
                bestFormat = candidate
            }
        }

        return bestFormat
    }
}

// MARK: - RT-Safe Preallocated Render Slot & Context (Zero Locks, Zero Allocations, Zero ObjC)

private struct DirectedRenderSlot {
    var enabled: Int32
    var targetGainBits: UInt32
    var targetLevelMsBits: UInt32
    var freezeAsrc: Int32
    var dtxSleeping: Int32
    var resetEpoch: UInt32
    var appliedResetEpoch: UInt32
    var drainToWriteCursor: UInt64
    var ringBufferRef: Unmanaged<LockFreeAudioRingBuffer>
    var asrcRef: Unmanaged<PiAsrcResampler>
    var gainRamp: LinearGainRamp
}

private struct DirectedOutputRenderContext {
    var active: Int32
    var outputChannels: Int32
    var isLoudspeaker: Int32
    var hasAecRefBuffer: Int32
    var rustRenderBox: UnsafeMutablePointer<RustRtRenderBox>
    var slotCount: Int
    var slots: UnsafeMutablePointer<DirectedRenderSlot>
    var maxFramesPerChunk: Int
    var mixScratchInterleaved: UnsafeMutablePointer<Float>
    var slotScratchInterleaved: UnsafeMutablePointer<Float>
    var aecRefScratchMono: UnsafeMutablePointer<Float>
    var aecRefRingBufferRef: Unmanaged<LockFreeAudioRingBuffer>
    var softLimiter: SoftKneeLimiter
    var renderedFrames: UInt64
    var underrunCallbacks: UInt64
}

/// Core RT-safe DSP mixing kernel shared by `AURenderCallback` and offline unit tests.
/// Zero locks, zero heap allocations, zero ObjC calls.
private func renderDirectedOutputChunk(
    _ ctx: UnsafeMutablePointer<DirectedOutputRenderContext>,
    leftOut: UnsafeMutablePointer<Float>,
    rightOut: UnsafeMutablePointer<Float>?,
    interleavedOut: UnsafeMutablePointer<Float>?,
    frameCount: Int,
    hostTime: UInt64 = 0
) {
    guard frameCount > 0 else { return }
    let chunkCap = ctx.pointee.maxFramesPerChunk
    let slotCount = ctx.pointee.slotCount
    let slots = ctx.pointee.slots
    let mixBuf = ctx.pointee.mixScratchInterleaved
    let slotBuf = ctx.pointee.slotScratchInterleaved
    let aecBuf = ctx.pointee.aecRefScratchMono

    OSMemoryBarrier()
    let isActive = ctx.pointee.active != 0
    let outCh = Int(ctx.pointee.outputChannels)
    let mirrorToAec = (ctx.pointee.isLoudspeaker != 0) && (ctx.pointee.hasAecRefBuffer != 0)
    let rustBox = ctx.pointee.rustRenderBox
    let useRustRender = rustBox.pointee.enabled != 0

    var offset = 0
    var hadAnySlotUnderrun = false
    while offset < frameCount {
        let count = min(frameCount - offset, chunkCap)
        let stereoFloats = count * 2

        if !isActive {
            if let interleaved = interleavedOut {
                interleaved.advanced(by: offset * 2).update(repeating: 0.0, count: stereoFloats)
            } else {
                leftOut.advanced(by: offset).update(repeating: 0.0, count: count)
                rightOut?.advanced(by: offset).update(repeating: 0.0, count: count)
            }
            offset += count
            continue
        }

        if useRustRender {
            // Strictly RT-safe pure-C path into Rust `md_audio_render_mix_f32`:
            // zero locks, zero heap allocations, zero Swift retain/release, zero ObjC/logs.
            let chunkHostTime: UInt64 = (offset == 0) ? hostTime : 0
            let res = rustRtRenderMixInterleavedF32(
                rustBox,
                outInterleavedLR: mixBuf,
                frameCount: UInt32(count),
                hostTime: chunkHostTime
            )
            if res.underrun_occurred != 0 {
                hadAnySlotUnderrun = true
            }
        } else {
            mixBuf.update(repeating: 0.0, count: stereoFloats)

            for s in 0..<slotCount {
                let slotPtr = slots.advanced(by: s)
                OSMemoryBarrier()
                guard slotPtr.pointee.enabled != 0 else { continue }

                let targetGain = Float(bitPattern: slotPtr.pointee.targetGainBits)
                let targetLevelMs = Double(Float(bitPattern: slotPtr.pointee.targetLevelMsBits))
                let clampedLevelMs = max(2.0, targetLevelMs.isFinite ? targetLevelMs : 10.0)
                let freeze = slotPtr.pointee.freezeAsrc != 0
                let dtxSleeping = slotPtr.pointee.dtxSleeping != 0
                let ring = slotPtr.pointee.ringBufferRef.takeUnretainedValue()
                let asrc = slotPtr.pointee.asrcRef.takeUnretainedValue()

                let desiredResetEpoch = slotPtr.pointee.resetEpoch
                if desiredResetEpoch != slotPtr.pointee.appliedResetEpoch {
                    let drainTarget = slotPtr.pointee.drainToWriteCursor
                    slotPtr.pointee.appliedResetEpoch = desiredResetEpoch
                    ring.advanceReadCursorAtLeast(to: drainTarget)
                    asrc.targetLevelMs = clampedLevelMs
                    asrc.reset()
                    slotPtr.pointee.gainRamp.setImmediate(targetGain)
                } else {
                    if abs(asrc.targetLevelMs - clampedLevelMs) > 1e-4 {
                        asrc.targetLevelMs = clampedLevelMs
                    }
                    if abs(slotPtr.pointee.gainRamp.targetGain - targetGain) > 1e-6 {
                        slotPtr.pointee.gainRamp.setTarget(targetGain)
                    }
                }

                if dtxSleeping && ring.availableToReadFrames == 0 {
                    continue
                }

                let underrunsBefore = asrc.underrunCount
                asrc.process(
                    from: ring,
                    into: slotBuf,
                    outputFrameCount: count,
                    freezeIntegrator: freeze
                )
                if targetGain > 1e-6 && !freeze && !dtxSleeping && asrc.isPrimed && asrc.underrunCount != underrunsBefore {
                    hadAnySlotUnderrun = true
                }
                slotPtr.pointee.gainRamp.apply(to: slotBuf, frameCount: count, channels: 2)

                for i in 0..<stereoFloats {
                    mixBuf[i] += slotBuf[i]
                }
            }

            // Soft-knee limiter protects against multi-source +6 dBFS clipping without hard distortion
            ctx.pointee.softLimiter.process(buffer: mixBuf, frameCount: count, channels: 2)
        }

        // Write to device output buffers (2ch non-interleaved, 2ch interleaved, or 1ch equal-power mono downmix)
        if let interleaved = interleavedOut {
            interleaved.advanced(by: offset * 2).update(from: mixBuf, count: stereoFloats)
        } else if outCh == 1 || rightOut == nil {
            let dstL = leftOut.advanced(by: offset)
            for f in 0..<count {
                dstL[f] = 0.5 * (mixBuf[f * 2] + mixBuf[f * 2 + 1])
            }
        } else if let rightOut {
            let dstL = leftOut.advanced(by: offset)
            let dstR = rightOut.advanced(by: offset)
            for f in 0..<count {
                dstL[f] = mixBuf[f * 2]
                dstR[f] = mixBuf[f * 2 + 1]
            }
        }

        // Lock-free mirror to AEC3 render reference ring buffer for loudspeaker outputs
        if mirrorToAec {
            for f in 0..<count {
                aecBuf[f] = 0.5 * (mixBuf[f * 2] + mixBuf[f * 2 + 1])
            }
            let aecRing = ctx.pointee.aecRefRingBufferRef.takeUnretainedValue()
            _ = aecRing.write(from: aecBuf, frameCount: count)
        }

        ctx.pointee.renderedFrames &+= UInt64(count)
        offset += count
    }
    if isActive && hadAnySlotUnderrun {
        ctx.pointee.underrunCallbacks &+= 1
        OSMemoryBarrier()
    }
}

/// Strictly RT-safe C-compatible AUHAL output render callback.
private func directedOutputRenderCallback(
    inRefCon: UnsafeMutableRawPointer,
    ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
    inTimeStamp: UnsafePointer<AudioTimeStamp>,
    inBusNumber: UInt32,
    inNumberFrames: UInt32,
    ioData: UnsafeMutablePointer<AudioBufferList>?
) -> OSStatus {
    guard let ioData, inNumberFrames > 0 else {
        return noErr
    }
    let ctx = inRefCon.assumingMemoryBound(to: DirectedOutputRenderContext.self)
    let buffers = UnsafeMutableAudioBufferListPointer(ioData)
    let frameCount = Int(inNumberFrames)

    guard buffers.count > 0, let firstRaw = buffers[0].mData else {
        return noErr
    }

    let hostTime: UInt64 = (inTimeStamp.pointee.mFlags.rawValue & AudioTimeStampFlags.hostTimeValid.rawValue) != 0
        ? inTimeStamp.pointee.mHostTime
        : 0
    if buffers.count >= 2, let secondRaw = buffers[1].mData {
        let left = firstRaw.assumingMemoryBound(to: Float.self)
        let right = secondRaw.assumingMemoryBound(to: Float.self)
        renderDirectedOutputChunk(ctx, leftOut: left, rightOut: right, interleavedOut: nil, frameCount: frameCount, hostTime: hostTime)
    } else if buffers[0].mNumberChannels >= 2 {
        let interleaved = firstRaw.assumingMemoryBound(to: Float.self)
        renderDirectedOutputChunk(ctx, leftOut: interleaved, rightOut: nil, interleavedOut: interleaved, frameCount: frameCount, hostTime: hostTime)
    } else {
        let mono = firstRaw.assumingMemoryBound(to: Float.self)
        renderDirectedOutputChunk(ctx, leftOut: mono, rightOut: nil, interleavedOut: nil, frameCount: frameCount, hostTime: hostTime)
    }
    return noErr
}

// MARK: - 1. CoreAudioDirectedOutputSink (AUHAL Targeted Output + AirPods A2DP<->HFP Hot-Reconfig)

/// 定向 `AUHAL` 输出渲染器（§4.2）：
/// - 绑定指定 `AudioDeviceID`，绝不修改操作系统默认输出设备；
/// - 预分配最多 6 路音源混音槽（每槽独立 `LockFreeAudioRingBuffer` + `PiAsrcResampler` + `LinearGainRamp`），末端接 `SoftKneeLimiter`；
/// - 若为非耳机外放（`isLoudspeaker == true`），在渲染回调中零锁镜像一份单声道参考流写入 `aecRenderRefRingBuffer`；
/// - 监听设备采样率/声道配置/在线状态，在独立串行控制队列上热重配 AirPods `A2DP (48kHz 2ch) <-> HFP (16/24kHz 1ch)` 并在断连时触发防社死回调。
public final class CoreAudioDirectedOutputSink {
    public static let maxSourceSlots: Int = 6
    public static let sampleRate: Double = 48_000.0
    public static let maxFramesPerChunk: Int = 4096
    public static let slotRingCapacityFrames: Int = 8192
    public static let formatReconfigRetryDelaysMs: [Int] = [60, 140, 300, 600]

    /// 当目标输出设备物理通道数 `deviceChannelCount > 2`（如 BlackHole 16ch / 64ch）时，
    /// 构造 `[0, 1, -1, -1, ...]` 通道映射，确保 ch0/ch1 承载双声道镜像、ch2..chN-1 严格清零。
    public static func buildStereoChannelMap(deviceChannelCount: Int) -> [Int32]? {
        guard deviceChannelCount > 2 else { return nil }
        var channelMap = [Int32](repeating: -1, count: deviceChannelCount)
        channelMap[0] = 0
        channelMap[1] = 1
        return channelMap
    }

    public let deviceId: AudioDeviceID
    public let deviceUid: String
    public let aecRenderRefRingBuffer: LockFreeAudioRingBuffer

    private let controlQueue: DispatchQueue
    private let stateLock = NSLock()

    private let slotRingBuffers: [LockFreeAudioRingBuffer]
    private let slotResamplers: [PiAsrcResampler]
    private let slotsPtr: UnsafeMutablePointer<DirectedRenderSlot>
    private let mixScratchPtr: UnsafeMutablePointer<Float>
    private let slotScratchPtr: UnsafeMutablePointer<Float>
    private let aecRefScratchPtr: UnsafeMutablePointer<Float>
    private let rustRenderBoxPtr: UnsafeMutablePointer<RustRtRenderBox>
    private let contextPtr: UnsafeMutablePointer<DirectedOutputRenderContext>

    private var sourceIdToSlot: [String: Int] = [:]
    private var audioUnit: AudioComponentInstance?
    private var deviceListenerBlock: AudioObjectPropertyListenerBlock?
    private var registeredListenerAddresses: [AudioObjectPropertyAddress] = []
    private var registeredStreamListeners: [(streamId: AudioStreamID, address: AudioObjectPropertyAddress, block: AudioObjectPropertyListenerBlock)] = []
    private var reconfigEpoch: UInt64 = 0
    private var preferred16BitNegotiated: Bool = false

    private var _isRunning: Bool = false
    private var _isInvalidated: Bool = false
    private var _outputChannelCount: Int = 2
    private var _reconfigureCount: Int = 0
    private var _lastProbedLatency: CoreAudioLatencyMeasurement?
    private var _onDeviceInvalidated: ((String) -> Void)?
    private var _onFormatReconfigured: ((_ channelCount: Int, _ nominalSampleRate: Double) -> Void)?
    private var _onLatencyChanged: ((_ deviceId: AudioDeviceID, _ measurement: CoreAudioLatencyMeasurement) -> Void)?

    public var isRunning: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isRunning
    }

    public var isInvalidated: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isInvalidated
    }

    public var outputChannelCount: Int {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _outputChannelCount
    }

    public var reconfigureCount: Int {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _reconfigureCount
    }

    public var lastProbedLatency: CoreAudioLatencyMeasurement? {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _lastProbedLatency
    }

    public var renderedFrameCount: UInt64 {
        OSMemoryBarrier()
        return contextPtr.pointee.renderedFrames
    }

    public var underrunCount: UInt64 {
        OSMemoryBarrier()
        return contextPtr.pointee.underrunCallbacks
    }

    public var onDeviceInvalidated: ((String) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onDeviceInvalidated
        }
        set {
            stateLock.lock()
            _onDeviceInvalidated = newValue
            stateLock.unlock()
        }
    }

    public var onFormatReconfigured: ((_ channelCount: Int, _ nominalSampleRate: Double) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onFormatReconfigured
        }
        set {
            stateLock.lock()
            _onFormatReconfigured = newValue
            stateLock.unlock()
        }
    }

    public var onLatencyChanged: ((_ deviceId: AudioDeviceID, _ measurement: CoreAudioLatencyMeasurement) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onLatencyChanged
        }
        set {
            stateLock.lock()
            _onLatencyChanged = newValue
            stateLock.unlock()
        }
    }

    public var rustLastSyncErrorUs: Int32 {
        OSMemoryBarrier()
        return rustRenderBoxPtr.pointee.lastSyncErrorUs
    }

    public var rustLastSyncModeActive: Bool {
        OSMemoryBarrier()
        return rustRenderBoxPtr.pointee.lastSyncModeActive != 0
    }

    public var isRustRenderAttached: Bool {
        OSMemoryBarrier()
        return rustRenderBoxPtr.pointee.enabled != 0 && rustRenderBoxPtr.pointee.renderContext != nil
    }

    public init(
        deviceId: AudioDeviceID,
        deviceUid: String,
        isLoudspeaker: Bool,
        initialChannelCount: Int = 2,
        aecRenderRefRingBuffer: LockFreeAudioRingBuffer? = nil
    ) {
        self.deviceId = deviceId
        self.deviceUid = deviceUid
        self.controlQueue = DispatchQueue(
            label: "com.midisplay.auhal-sink.\(deviceId)",
            qos: .userInitiated
        )
        let clampedCh = max(1, min(2, initialChannelCount))
        self._outputChannelCount = clampedCh

        let refBuf = aecRenderRefRingBuffer ?? LockFreeAudioRingBuffer(
            requestedFrameCapacity: 8192,
            channels: 1,
            sampleRate: Self.sampleRate
        )
        self.aecRenderRefRingBuffer = refBuf

        var rings: [LockFreeAudioRingBuffer] = []
        var resamplers: [PiAsrcResampler] = []
        rings.reserveCapacity(Self.maxSourceSlots)
        resamplers.reserveCapacity(Self.maxSourceSlots)
        for _ in 0..<Self.maxSourceSlots {
            rings.append(LockFreeAudioRingBuffer(
                requestedFrameCapacity: Self.slotRingCapacityFrames,
                channels: 2,
                sampleRate: Self.sampleRate
            ))
            resamplers.append(PiAsrcResampler(channels: 2, sampleRate: Self.sampleRate, targetLevelMs: 10.0))
        }
        self.slotRingBuffers = rings
        self.slotResamplers = resamplers

        self.slotsPtr = UnsafeMutablePointer<DirectedRenderSlot>.allocate(capacity: Self.maxSourceSlots)
        for i in 0..<Self.maxSourceSlots {
            self.slotsPtr.advanced(by: i).initialize(to: DirectedRenderSlot(
                enabled: 0,
                targetGainBits: Float(1.0).bitPattern,
                targetLevelMsBits: Float(10.0).bitPattern,
                freezeAsrc: 0,
                dtxSleeping: 0,
                resetEpoch: 0,
                appliedResetEpoch: 0,
                drainToWriteCursor: 0,
                ringBufferRef: Unmanaged.passUnretained(rings[i]),
                asrcRef: Unmanaged.passUnretained(resamplers[i]),
                gainRamp: LinearGainRamp(initialGain: 0.0)
            ))
        }

        let stereoCap = Self.maxFramesPerChunk * 2
        self.mixScratchPtr = UnsafeMutablePointer<Float>.allocate(capacity: stereoCap)
        self.mixScratchPtr.initialize(repeating: 0.0, count: stereoCap)

        self.slotScratchPtr = UnsafeMutablePointer<Float>.allocate(capacity: stereoCap)
        self.slotScratchPtr.initialize(repeating: 0.0, count: stereoCap)

        self.aecRefScratchPtr = UnsafeMutablePointer<Float>.allocate(capacity: Self.maxFramesPerChunk)
        self.aecRefScratchPtr.initialize(repeating: 0.0, count: Self.maxFramesPerChunk)

        self.rustRenderBoxPtr = UnsafeMutablePointer<RustRtRenderBox>.allocate(capacity: 1)
        self.rustRenderBoxPtr.initialize(to: RustRtRenderBox(
            enabled: 0,
            endpointSlot: 0,
            hwLatencyUs: 0,
            renderContext: nil
        ))

        self.contextPtr = UnsafeMutablePointer<DirectedOutputRenderContext>.allocate(capacity: 1)
        self.contextPtr.initialize(to: DirectedOutputRenderContext(
            active: 0,
            outputChannels: Int32(clampedCh),
            isLoudspeaker: isLoudspeaker ? 1 : 0,
            hasAecRefBuffer: isLoudspeaker ? 1 : 0,
            rustRenderBox: self.rustRenderBoxPtr,
            slotCount: Self.maxSourceSlots,
            slots: self.slotsPtr,
            maxFramesPerChunk: Self.maxFramesPerChunk,
            mixScratchInterleaved: self.mixScratchPtr,
            slotScratchInterleaved: self.slotScratchPtr,
            aecRefScratchMono: self.aecRefScratchPtr,
            aecRefRingBufferRef: Unmanaged.passUnretained(refBuf),
            softLimiter: SoftKneeLimiter(sampleRate: Self.sampleRate),
            renderedFrames: 0,
            underrunCallbacks: 0
        ))
    }

    deinit {
        stop()
        contextPtr.deinitialize(count: 1)
        contextPtr.deallocate()
        rustRenderBoxPtr.deinitialize(count: 1)
        rustRenderBoxPtr.deallocate()
        slotsPtr.deinitialize(count: Self.maxSourceSlots)
        slotsPtr.deallocate()
        mixScratchPtr.deinitialize(count: Self.maxFramesPerChunk * 2)
        mixScratchPtr.deallocate()
        slotScratchPtr.deinitialize(count: Self.maxFramesPerChunk * 2)
        slotScratchPtr.deallocate()
        aecRefScratchPtr.deinitialize(count: Self.maxFramesPerChunk)
        aecRefScratchPtr.deallocate()
    }

    // MARK: Rust RT Render Attachment (Control Plane Only)

    /// 绑定 Rust `MdAudioRenderContext` 与槽位号，AUHAL 回调将零锁直调 `md_audio_render_mix_f32`。
    public func attachRustRenderContext(
        _ renderContext: OpaquePointer?,
        endpointSlot: UInt32,
        hwLatencyUs: UInt32,
        postHostTimeLatencyUs: UInt32 = 0
    ) {
        if let renderContext {
            rustRenderBoxPtr.pointee.enabled = 0
            OSMemoryBarrier()
            rustRenderBoxPtr.pointee.renderContext = renderContext
            rustRenderBoxPtr.pointee.endpointSlot = endpointSlot
            rustRenderBoxPtr.pointee.hwLatencyUs = hwLatencyUs
            rustRenderBoxPtr.pointee.postHostTimeLatencyUs = postHostTimeLatencyUs
            rustRenderBoxPtr.pointee.lastSyncErrorUs = 0
            rustRenderBoxPtr.pointee.lastSyncModeActive = 0
            OSMemoryBarrier()
            rustRenderBoxPtr.pointee.enabled = 1
            OSMemoryBarrier()
        } else {
            detachRustRenderContext()
        }
    }

    public func updateRustHardwareLatencyUs(_ hwLatencyUs: UInt32, postHostTimeLatencyUs: UInt32? = nil) {
        rustRenderBoxPtr.pointee.hwLatencyUs = hwLatencyUs
        if let postHostTimeLatencyUs {
            rustRenderBoxPtr.pointee.postHostTimeLatencyUs = postHostTimeLatencyUs
        }
        OSMemoryBarrier()
    }

    public func detachRustRenderContext() {
        rustRenderBoxPtr.pointee.enabled = 0
        OSMemoryBarrier()
        rustRenderBoxPtr.pointee.renderContext = nil
        OSMemoryBarrier()
    }

    // MARK: Source Slot Management (Control Plane -> Lock-Free Atomics)

    public func setLoudspeakerMirroring(_ isLoudspeaker: Bool) {
        contextPtr.pointee.isLoudspeaker = isLoudspeaker ? 1 : 0
        contextPtr.pointee.hasAecRefBuffer = isLoudspeaker ? 1 : 0
        OSMemoryBarrier()
    }

    /// 绑定或获取某音源（如 `hostId`）专属的无锁环形缓冲槽位。
    public func acquireSlot(
        forSourceId sourceId: String,
        targetGain: Float = 1.0,
        targetLevelMs: Double = 10.0
    ) throws -> (slotIndex: Int, ringBuffer: LockFreeAudioRingBuffer) {
        stateLock.lock()
        defer { stateLock.unlock() }

        if let existing = sourceIdToSlot[sourceId] {
            slotsPtr[existing].targetLevelMsBits = Float(max(2.0, targetLevelMs)).bitPattern
            slotsPtr[existing].targetGainBits = max(0.0, targetGain).bitPattern
            slotsPtr[existing].dtxSleeping = 0
            slotsPtr[existing].freezeAsrc = 0
            OSMemoryBarrier()
            slotsPtr[existing].enabled = 1
            OSMemoryBarrier()
            return (existing, slotRingBuffers[existing])
        }

        let used = Set(sourceIdToSlot.values)
        guard let freeSlot = (0..<Self.maxSourceSlots).first(where: { !used.contains($0) }) else {
            throw CoreAudioDirectedRendererError.sourceSlotExhausted
        }

        sourceIdToSlot[sourceId] = freeSlot
        // 仅通过原子/单写者槽位字段提交目标参数与重置代数，由 RT 渲染线程在切片开头安全完成排空与重置，消除跨线程数据竞争。
        slotsPtr[freeSlot].drainToWriteCursor = slotRingBuffers[freeSlot].currentWriteCursor
        slotsPtr[freeSlot].targetLevelMsBits = Float(max(2.0, targetLevelMs)).bitPattern
        slotsPtr[freeSlot].targetGainBits = max(0.0, targetGain).bitPattern
        slotsPtr[freeSlot].freezeAsrc = 0
        slotsPtr[freeSlot].dtxSleeping = 0
        OSMemoryBarrier()
        slotsPtr[freeSlot].resetEpoch &+= 1
        OSMemoryBarrier()
        slotsPtr[freeSlot].enabled = 1
        OSMemoryBarrier()
        return (freeSlot, slotRingBuffers[freeSlot])
    }

    /// 线程安全只读查找已分配音源槽对应的无锁环形缓冲区（不分配新槽、不修改增益）。
    public func ringBuffer(forSourceId sourceId: String) -> LockFreeAudioRingBuffer? {
        stateLock.lock()
        defer { stateLock.unlock() }
        guard let slot = sourceIdToSlot[sourceId] else { return nil }
        return slotRingBuffers[slot]
    }

    /// 无锁更新某音源的目标数字乘子（由 `LinearGainRamp` 在渲染线程内 5ms 线性斜坡平滑过渡）。
    public func updateSourceGain(sourceId: String, targetGain: Float, freezeAsrc: Bool? = nil) {
        stateLock.lock()
        let slot = sourceIdToSlot[sourceId]
        stateLock.unlock()
        guard let slot else { return }

        slotsPtr[slot].targetGainBits = max(0.0, targetGain).bitPattern
        if let freezeAsrc {
            slotsPtr[slot].freezeAsrc = freezeAsrc ? 1 : 0
        }
        OSMemoryBarrier()
    }

    /// 线程安全更新某音源的 DTX 静音休眠状态（同步冻结/恢复 ASRC 积分器，零 RT 锁）。
    public func setSourceDtxSleeping(sourceId: String, sleeping: Bool) {
        stateLock.lock()
        let slot = sourceIdToSlot[sourceId]
        stateLock.unlock()
        guard let slot else { return }

        let flag: Int32 = sleeping ? 1 : 0
        slotsPtr[slot].dtxSleeping = flag
        slotsPtr[slot].freezeAsrc = flag
        OSMemoryBarrier()
    }

    public func setSourceTargetLevelMs(sourceId: String, targetLevelMs: Double) {
        stateLock.lock()
        let slot = sourceIdToSlot[sourceId]
        stateLock.unlock()
        guard let slot else { return }
        slotsPtr[slot].targetLevelMsBits = Float(max(2.0, targetLevelMs)).bitPattern
        OSMemoryBarrier()
    }

    public func releaseSlot(forSourceId sourceId: String) {
        stateLock.lock()
        let slot = sourceIdToSlot.removeValue(forKey: sourceId)
        stateLock.unlock()
        guard let slot else { return }

        slotsPtr[slot].enabled = 0
        slotsPtr[slot].dtxSleeping = 0
        slotsPtr[slot].freezeAsrc = 0
        slotsPtr[slot].targetGainBits = Float(0.0).bitPattern
        OSMemoryBarrier()
    }

    /// 供无硬件单元测试直接驱动与 `AURenderCallback` 完全一致的 RT-Safe 混音与镜像管线。
    public func renderFramesForTesting(
        left: UnsafeMutablePointer<Float>,
        right: UnsafeMutablePointer<Float>?,
        frameCount: Int,
        outputChannels: Int? = nil,
        hostTime: UInt64 = 0
    ) {
        if let outputChannels {
            contextPtr.pointee.outputChannels = Int32(max(1, min(2, outputChannels)))
        }
        contextPtr.pointee.active = 1
        OSMemoryBarrier()
        renderDirectedOutputChunk(
            contextPtr,
            leftOut: left,
            rightOut: right,
            interleavedOut: nil,
            frameCount: frameCount,
            hostTime: hostTime
        )
    }

    // MARK: AUHAL Lifecycle

    public func start(shouldAbort: (() -> Bool)? = nil) throws {
        try controlQueue.sync {
            try startLocked(shouldAbort: shouldAbort)
        }
    }

    public func stop() {
        controlQueue.sync {
            stopLocked()
        }
    }

    private static func formatPhysicalAsbdSummary(_ asbd: AudioStreamBasicDescription) -> String {
        let packed = (asbd.mFormatFlags & kAudioFormatFlagIsPacked) != 0 ? "packed" : "unpacked"
        return "\(asbd.mChannelsPerFrame)ch/\(asbd.mBitsPerChannel)bit/\(Int(asbd.mSampleRate))Hz(\(packed),flags=0x\(String(asbd.mFormatFlags, radix: 16)))"
    }

    private func startLocked(shouldAbort: (() -> Bool)?) throws {
        let startNs = DispatchTime.now().uptimeNanoseconds
        stopLocked()

        if shouldAbort?() == true {
            throw CoreAudioDirectedRendererError.cancelled
        }

        guard Self.isDeviceAlive(deviceId) else {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.warn("sink start aborted deviceID=\(deviceId) uid=\(deviceUid) elapsed=\(ms)ms reason=deviceNotAlive")
            throw CoreAudioDirectedRendererError.deviceNotAvailable
        }

        // 启动 AUHAL 前对多声道或 HDMI/DP 外接屏主动切换至另一种合法 2ch 48kHz LPCM 物理格式以重武装 AppleDCP 硬件音频时钟，
        // 彻底规避隔一次冷启卡死 ~10.5s 报 'stop' 的乒乓死锁
        preferred16BitNegotiated = false
        _ = negotiateStereoPhysicalFormatIfNeededLocked(
            prefer16Bit: false,
            rearmHdmiDpDifferentFormat: true,
            shouldAbort: shouldAbort
        )

        if shouldAbort?() == true {
            throw CoreAudioDirectedRendererError.cancelled
        }

        let stopTimeoutStatus: OSStatus = 0x7374_6F70 // 'stop' (kAudioHardwareNotRunningError)
        var didRetryAlternateFormat = false

        while true {
            if shouldAbort?() == true {
                stopLocked()
                throw CoreAudioDirectedRendererError.cancelled
            }

            let unit: AudioComponentInstance
            do {
                unit = try createAndConfigureAudioUnitLocked()
            } catch {
                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                AudioDiagnosticsLog.error("sink configure/init failed deviceID=\(deviceId) uid=\(deviceUid) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
                throw error
            }
            audioUnit = unit

            if shouldAbort?() == true {
                stopLocked()
                throw CoreAudioDirectedRendererError.cancelled
            }

            contextPtr.pointee.active = 1
            OSMemoryBarrier()

            let startStatus = AudioOutputUnitStart(unit)
            if startStatus == noErr {
                if shouldAbort?() == true {
                    stopLocked()
                    throw CoreAudioDirectedRendererError.cancelled
                }
                break
            }

            contextPtr.pointee.active = 0
            OSMemoryBarrier()
            AudioUnitUninitialize(unit)
            AudioComponentInstanceDispose(unit)
            audioUnit = nil

            if shouldAbort?() == true {
                throw CoreAudioDirectedRendererError.cancelled
            }

            if startStatus == stopTimeoutStatus,
               !didRetryAlternateFormat,
               let negotiatedFmt = negotiateStereoPhysicalFormatIfNeededLocked(
                   prefer16Bit: true,
                   rearmHdmiDpDifferentFormat: true,
                   shouldAbort: shouldAbort
               ) {
                if shouldAbort?() == true {
                    throw CoreAudioDirectedRendererError.cancelled
                }
                didRetryAlternateFormat = true
                AudioDiagnosticsLog.warn(
                    "sink start hit 'stop' -> retrying once with negotiated physical format \(Self.formatPhysicalAsbdSummary(negotiatedFmt)) deviceID=\(deviceId) uid=\(deviceUid)"
                )
                continue
            }

            if shouldAbort?() == true {
                throw CoreAudioDirectedRendererError.cancelled
            }

            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            let err = CoreAudioDirectedRendererError.failedToStartAudioUnit(startStatus)
            AudioDiagnosticsLog.error("sink start failed deviceID=\(deviceId) uid=\(deviceUid) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(err))")
            throw err
        }

        let initialLatency = CoreAudioLatencyProbe.probe(deviceId: deviceId, isInput: false, audioUnit: audioUnit)
        rustRenderBoxPtr.pointee.hwLatencyUs = initialLatency.totalLatencyUs
        rustRenderBoxPtr.pointee.postHostTimeLatencyUs = initialLatency.postHostTimeLatencyUs
        OSMemoryBarrier()

        installDeviceListenersLocked()

        stateLock.lock()
        _isRunning = true
        _isInvalidated = false
        _lastProbedLatency = initialLatency
        let latencyCb = _onLatencyChanged
        stateLock.unlock()

        latencyCb?(deviceId, initialLatency)

        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
        let ch = contextPtr.pointee.outputChannels
        let loudspeaker = contextPtr.pointee.isLoudspeaker != 0
        AudioDiagnosticsLog.info("sink start ok deviceID=\(deviceId) uid=\(deviceUid) ch=\(ch) loudspeaker=\(loudspeaker) hwLatUs=\(initialLatency.totalLatencyUs) elapsed=\(ms)ms")
    }

    /// 将非虚拟多声道（如 HDMI 8ch）或 HDMI/DP 输出设备的物理流格式切换为目标立体声 2ch 48kHz LPCM。
    /// 若发生物理格式切换则返回实际生效的 `AudioStreamBasicDescription`，否则返回 `nil`。
    private func negotiateStereoPhysicalFormatIfNeededLocked(
        prefer16Bit: Bool,
        rearmHdmiDpDifferentFormat: Bool = true,
        shouldAbort: (() -> Bool)? = nil
    ) -> AudioStreamBasicDescription? {
        if shouldAbort?() == true {
            return nil
        }
        var transAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyTransportType,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var transportType: UInt32 = 0
        var transSize = UInt32(MemoryLayout<UInt32>.size)
        if AudioObjectGetPropertyData(deviceId, &transAddr, 0, nil, &transSize, &transportType) == noErr {
            if transportType == kAudioDeviceTransportTypeVirtual
                || transportType == kAudioDeviceTransportTypeAggregate {
                return nil
            }
        }

        var streamsAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreams,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var streamsSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceId, &streamsAddr, 0, nil, &streamsSize) == noErr,
              streamsSize >= UInt32(MemoryLayout<AudioStreamID>.size) else {
            return nil
        }
        let streamCount = Int(streamsSize) / MemoryLayout<AudioStreamID>.size
        var streamIds = [AudioStreamID](repeating: 0, count: streamCount)
        guard AudioObjectGetPropertyData(deviceId, &streamsAddr, 0, nil, &streamsSize, &streamIds) == noErr else {
            return nil
        }

        var appliedFormat: AudioStreamBasicDescription?
        for streamId in streamIds {
            if shouldAbort?() == true {
                return nil
            }
            var physAddr = AudioObjectPropertyAddress(
                mSelector: kAudioStreamPropertyPhysicalFormat,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            var currentFmt = AudioStreamBasicDescription()
            var physSize = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
            guard AudioObjectGetPropertyData(streamId, &physAddr, 0, nil, &physSize, &currentFmt) == noErr else {
                continue
            }

            var availAddr = AudioObjectPropertyAddress(
                mSelector: kAudioStreamPropertyAvailablePhysicalFormats,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            var availSize: UInt32 = 0
            guard AudioObjectGetPropertyDataSize(streamId, &availAddr, 0, nil, &availSize) == noErr,
                  availSize >= UInt32(MemoryLayout<AudioStreamRangedDescription>.size) else {
                continue
            }
            let availCount = Int(availSize) / MemoryLayout<AudioStreamRangedDescription>.size
            var available = [AudioStreamRangedDescription](repeating: AudioStreamRangedDescription(), count: availCount)
            guard AudioObjectGetPropertyData(streamId, &availAddr, 0, nil, &availSize, &available) == noErr else {
                continue
            }

            guard var targetFmt = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
                current: currentFmt,
                available: available,
                targetSampleRate: Self.sampleRate,
                prefer16Bit: prefer16Bit,
                transportType: transportType,
                rearmHdmiDpDifferentFormat: rearmHdmiDpDifferentFormat
            ) else {
                if CoreAudioPhysicalFormatSelector.isHdmiOrDisplayPortTransport(transportType),
                   currentFmt.mFormatID == kAudioFormatLinearPCM,
                   currentFmt.mChannelsPerFrame == 2,
                   currentFmt.mBitsPerChannel == 16,
                   (currentFmt.mFormatFlags & kAudioFormatFlagIsPacked) != 0 {
                    preferred16BitNegotiated = true
                }
                continue
            }

            var settable: DarwinBoolean = false
            guard AudioObjectIsPropertySettable(streamId, &physAddr, &settable) == noErr,
                  settable.boolValue else {
                continue
            }

            if shouldAbort?() == true {
                return nil
            }

            let setStatus = AudioObjectSetPropertyData(
                streamId,
                &physAddr,
                0,
                nil,
                UInt32(MemoryLayout<AudioStreamBasicDescription>.size),
                &targetFmt
            )
            guard setStatus == noErr else {
                AudioDiagnosticsLog.warn(
                    "negotiate output physical format failed deviceID=\(deviceId) uid=\(deviceUid) stream=\(streamId) target=\(Self.formatPhysicalAsbdSummary(targetFmt)) status=\(AudioHalStatusFormatter.formatOSStatus(setStatus))"
                )
                continue
            }

            var appliedFmt = currentFmt
            for _ in 0..<10 {
                if shouldAbort?() == true {
                    return nil
                }
                usleep(15_000)
                var checkSize = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
                if AudioObjectGetPropertyData(streamId, &physAddr, 0, nil, &checkSize, &appliedFmt) == noErr,
                   appliedFmt.mChannelsPerFrame == targetFmt.mChannelsPerFrame,
                   appliedFmt.mBitsPerChannel == targetFmt.mBitsPerChannel,
                   appliedFmt.mFormatFlags == targetFmt.mFormatFlags,
                   abs(appliedFmt.mSampleRate - targetFmt.mSampleRate) < 1.0 {
                    break
                }
            }
            if shouldAbort?() == true {
                return nil
            }
            usleep(30_000)
            if appliedFmt.mBitsPerChannel == 16 || targetFmt.mBitsPerChannel == 16 {
                preferred16BitNegotiated = true
            }
            appliedFormat = appliedFmt
            AudioDiagnosticsLog.info(
                "negotiated output physical format deviceID=\(deviceId) uid=\(deviceUid) stream=\(streamId) \(Self.formatPhysicalAsbdSummary(currentFmt)) -> \(Self.formatPhysicalAsbdSummary(appliedFmt))"
            )
        }
        return appliedFormat
    }

    private func stopLocked() {
        let hadUnit = (audioUnit != nil)
        let startNs = DispatchTime.now().uptimeNanoseconds
        reconfigEpoch &+= 1
        contextPtr.pointee.active = 0
        OSMemoryBarrier()

        removeDeviceListenersLocked()

        if let unit = audioUnit {
            let stopStatus = AudioOutputUnitStop(unit)
            _ = AudioUnitUninitialize(unit)
            _ = AudioComponentInstanceDispose(unit)
            audioUnit = nil
            if stopStatus != noErr {
                AudioDiagnosticsLog.warn("sink AudioOutputUnitStop non-zero deviceID=\(deviceId) uid=\(deviceUid) status=\(AudioHalStatusFormatter.formatOSStatus(stopStatus))")
            }
        }

        stateLock.lock()
        _isRunning = false
        stateLock.unlock()

        if hadUnit {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("sink stop ok deviceID=\(deviceId) uid=\(deviceUid) elapsed=\(ms)ms")
        }
    }

    private func createAndConfigureAudioUnitLocked() throws -> AudioComponentInstance {
        var desc = AudioComponentDescription(
            componentType: kAudioUnitType_Output,
            componentSubType: kAudioUnitSubType_HALOutput,
            componentManufacturer: kAudioUnitManufacturer_Apple,
            componentFlags: 0,
            componentFlagsMask: 0
        )
        guard let component = AudioComponentFindNext(nil, &desc) else {
            throw CoreAudioDirectedRendererError.halComponentNotFound
        }

        var unitOpt: AudioComponentInstance?
        let instStatus = AudioComponentInstanceNew(component, &unitOpt)
        guard instStatus == noErr, let unit = unitOpt else {
            throw CoreAudioDirectedRendererError.failedToInstantiateAudioUnit(instStatus)
        }

        do {
            try configureAudioUnitPropertiesLocked(unit)
            let initStatus = AudioUnitInitialize(unit)
            guard initStatus == noErr else {
                throw CoreAudioDirectedRendererError.failedToInitializeAudioUnit(initStatus)
            }
            return unit
        } catch {
            AudioComponentInstanceDispose(unit)
            throw error
        }
    }

    private func configureAudioUnitPropertiesLocked(_ unit: AudioComponentInstance) throws {
        // Bind strictly to the target AudioDeviceID (never modifies system default output)
        var targetDevice = deviceId
        let devStatus = AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &targetDevice,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        )
        guard devStatus == noErr else {
            throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("CurrentDevice", devStatus)
        }

        var maxFrames = UInt32(Self.maxFramesPerChunk)
        _ = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_MaximumFramesPerSlice,
            kAudioUnitScope_Global,
            0,
            &maxFrames,
            UInt32(MemoryLayout<UInt32>.size)
        )

        let rawPhysicalCh = CoreAudioEndpointCatalogReader.readChannelCount(
            deviceId: deviceId,
            scope: kAudioObjectPropertyScopeOutput
        )
        let physicalCh = max(1, min(2, rawPhysicalCh))
        try applyInputStreamFormatLocked(unit: unit, channelCount: physicalCh)
        applyMultiChannelMapIfNeededLocked(unit: unit, deviceChannelCount: rawPhysicalCh)

        var cbStruct = AURenderCallbackStruct(
            inputProc: directedOutputRenderCallback,
            inputProcRefCon: UnsafeMutableRawPointer(contextPtr)
        )
        let cbStatus = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_SetRenderCallback,
            kAudioUnitScope_Input,
            0,
            &cbStruct,
            UInt32(MemoryLayout<AURenderCallbackStruct>.size)
        )
        guard cbStatus == noErr else {
            throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("SetRenderCallback", cbStatus)
        }
    }

    private func applyInputStreamFormatLocked(unit: AudioComponentInstance, channelCount: Int) throws {
        let ch = UInt32(max(1, min(2, channelCount)))
        var asbd = AudioStreamBasicDescription(
            mSampleRate: Self.sampleRate,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved,
            mBytesPerPacket: 4,
            mFramesPerPacket: 1,
            mBytesPerFrame: 4,
            mChannelsPerFrame: ch,
            mBitsPerChannel: 32,
            mReserved: 0
        )
        let status = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input,
            0,
            &asbd,
            UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        )
        guard status == noErr else {
            throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("StreamFormat(\(ch)ch)", status)
        }

        contextPtr.pointee.outputChannels = Int32(ch)
        OSMemoryBarrier()

        stateLock.lock()
        _outputChannelCount = Int(ch)
        stateLock.unlock()
    }

    private func applyMultiChannelMapIfNeededLocked(unit: AudioComponentInstance, deviceChannelCount: Int) {
        guard var channelMap = Self.buildStereoChannelMap(deviceChannelCount: deviceChannelCount) else {
            return
        }
        let status = channelMap.withUnsafeMutableBufferPointer { buf -> OSStatus in
            guard let base = buf.baseAddress else { return kAudioHardwareUnspecifiedError }
            return AudioUnitSetProperty(
                unit,
                kAudioOutputUnitProperty_ChannelMap,
                kAudioUnitScope_Output,
                0,
                base,
                UInt32(buf.count * MemoryLayout<Int32>.size)
            )
        }
        if status != noErr {
            AudioDiagnosticsLog.warn(
                "sink ChannelMap(\(deviceChannelCount)ch) failed deviceID=\(deviceId) uid=\(deviceUid) status=\(AudioHalStatusFormatter.formatOSStatus(status))"
            )
        }
    }

    // MARK: AirPods A2DP <-> HFP Hot-Reconfiguration & Device Disconnect Listener (Control Queue Only)

    private func probeAndNotifyLatencyLocked() {
        guard Self.isDeviceAlive(deviceId) else { return }
        let measurement = CoreAudioLatencyProbe.probe(deviceId: deviceId, isInput: false, audioUnit: audioUnit)
        rustRenderBoxPtr.pointee.hwLatencyUs = measurement.totalLatencyUs
        rustRenderBoxPtr.pointee.postHostTimeLatencyUs = measurement.postHostTimeLatencyUs
        OSMemoryBarrier()
        stateLock.lock()
        _lastProbedLatency = measurement
        let latencyCb = _onLatencyChanged
        stateLock.unlock()
        latencyCb?(deviceId, measurement)
    }

    private func readOutputStreamIdsLocked() -> [AudioStreamID] {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreams,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return [] }
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceId, &address, 0, nil, &dataSize) == noErr,
              dataSize >= UInt32(MemoryLayout<AudioStreamID>.size) else {
            return []
        }
        let count = Int(dataSize) / MemoryLayout<AudioStreamID>.size
        var streamIds = [AudioStreamID](repeating: AudioStreamID(kAudioObjectUnknown), count: count)
        let status = streamIds.withUnsafeMutableBufferPointer { buf -> OSStatus in
            guard let base = buf.baseAddress else { return kAudioHardwareUnspecifiedError }
            return AudioObjectGetPropertyData(deviceId, &address, 0, nil, &dataSize, base)
        }
        guard status == noErr else { return [] }
        return streamIds.filter { $0 != AudioStreamID(kAudioObjectUnknown) }
    }

    private func reinstallOutputStreamLatencyListenersLocked() {
        removeOutputStreamLatencyListenersLocked()
        let streamIds = readOutputStreamIdsLocked()
        guard !streamIds.isEmpty else { return }
        var latencyAddr = AudioObjectPropertyAddress(
            mSelector: kAudioStreamPropertyLatency,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        for sid in streamIds {
            guard AudioObjectHasProperty(sid, &latencyAddr) else { continue }
            var copy = latencyAddr
            let streamBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
                guard let self, self.audioUnit != nil else { return }
                self.probeAndNotifyLatencyLocked()
            }
            if AudioObjectAddPropertyListenerBlock(sid, &copy, controlQueue, streamBlock) == noErr {
                registeredStreamListeners.append((streamId: sid, address: copy, block: streamBlock))
            }
        }
    }

    private func removeOutputStreamLatencyListenersLocked() {
        guard !registeredStreamListeners.isEmpty else { return }
        for entry in registeredStreamListeners {
            var copy = entry.address
            _ = AudioObjectRemovePropertyListenerBlock(entry.streamId, &copy, controlQueue, entry.block)
        }
        registeredStreamListeners.removeAll()
    }

    private func installDeviceListenersLocked() {
        removeDeviceListenersLocked()

        let addresses: [AudioObjectPropertyAddress] = [
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyNominalSampleRate,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyStreamConfiguration,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyBufferFrameSize,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyLatency,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertySafetyOffset,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyStreams,
                mScope: kAudioObjectPropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceIsAlive,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            ),
        ]

        let block: AudioObjectPropertyListenerBlock = { [weak self] numAddresses, addressesPtr in
            guard let self else { return }
            var aliveChanged = false
            var formatChanged = false
            var streamsChanged = false
            var latencyChanged = false
            for i in 0..<Int(numAddresses) {
                let sel = addressesPtr[i].mSelector
                if sel == kAudioDevicePropertyDeviceIsAlive {
                    aliveChanged = true
                } else if sel == kAudioDevicePropertyNominalSampleRate
                    || sel == kAudioDevicePropertyStreamConfiguration {
                    formatChanged = true
                    latencyChanged = true
                } else if sel == kAudioDevicePropertyStreams {
                    streamsChanged = true
                    latencyChanged = true
                } else if sel == kAudioDevicePropertyBufferFrameSize
                    || sel == kAudioDevicePropertyLatency
                    || sel == kAudioDevicePropertySafetyOffset {
                    latencyChanged = true
                }
            }

            // Already dispatched on controlQueue (never inside IOProc)
            if aliveChanged && !Self.isDeviceAlive(self.deviceId) {
                self.handleDeviceInvalidatedLocked()
                return
            }
            if streamsChanged && Self.isDeviceAlive(self.deviceId) {
                self.reinstallOutputStreamLatencyListenersLocked()
            }
            if formatChanged {
                self.reconfigureForDeviceFormatChangeLocked()
            }
            if latencyChanged && Self.isDeviceAlive(self.deviceId) {
                self.probeAndNotifyLatencyLocked()
            }
        }

        var installed: [AudioObjectPropertyAddress] = []
        for addr in addresses {
            var copy = addr
            if AudioObjectHasProperty(deviceId, &copy),
               AudioObjectAddPropertyListenerBlock(deviceId, &copy, controlQueue, block) == noErr {
                installed.append(copy)
            }
        }
        deviceListenerBlock = block
        registeredListenerAddresses = installed
        reinstallOutputStreamLatencyListenersLocked()
    }

    private func removeDeviceListenersLocked() {
        removeOutputStreamLatencyListenersLocked()
        guard let block = deviceListenerBlock else { return }
        for addr in registeredListenerAddresses {
            var copy = addr
            _ = AudioObjectRemovePropertyListenerBlock(deviceId, &copy, controlQueue, block)
        }
        deviceListenerBlock = nil
        registeredListenerAddresses.removeAll()
    }

    private func scheduleFormatReconfigRetryOrInvalidateLocked(
        retryAttempt: Int,
        currentEpoch: UInt64,
        reason: String
    ) {
        if Self.isDeviceAlive(deviceId), retryAttempt < Self.formatReconfigRetryDelaysMs.count {
            let delayMs = Self.formatReconfigRetryDelaysMs[retryAttempt]
            AudioDiagnosticsLog.warn(
                "sink reconfig transient failure (\(reason)) -> scheduling backoff retry \(retryAttempt + 1)/\(Self.formatReconfigRetryDelaysMs.count) in \(delayMs)ms deviceID=\(deviceId) uid=\(deviceUid)"
            )
            controlQueue.asyncAfter(deadline: .now() + .milliseconds(delayMs)) { [weak self] in
                self?.reconfigureForDeviceFormatChangeLocked(
                    retryAttempt: retryAttempt + 1,
                    expectedEpoch: currentEpoch
                )
            }
            return
        }
        handleDeviceInvalidatedLocked()
    }

    /// 热重配状态机（独立控制串行队列执行）：`Stop -> Uninitialize -> 重新查询物理声道与格式 -> Initialize -> Start`。
    /// 遇蓝牙 eSCO（HFP 16/24kHz 1ch <-> A2DP 48kHz 2ch）切换瞬态失败且设备仍在线时，执行最多 4 次指数退避重配
    /// （`60ms -> 140ms -> 300ms -> 600ms`），避免误判耳机断连触发防外放静音。
    private func reconfigureForDeviceFormatChangeLocked(
        retryAttempt: Int = 0,
        expectedEpoch: UInt64? = nil
    ) {
        if let expectedEpoch, expectedEpoch != reconfigEpoch {
            return
        }
        let currentEpoch: UInt64
        if let expectedEpoch {
            currentEpoch = expectedEpoch
        } else {
            reconfigEpoch &+= 1
            currentEpoch = reconfigEpoch
        }

        guard let unit = audioUnit else { return }
        let startNs = DispatchTime.now().uptimeNanoseconds
        guard Self.isDeviceAlive(deviceId) else {
            AudioDiagnosticsLog.warn("sink reconfig aborted deviceID=\(deviceId) uid=\(deviceUid) reason=deviceNotAlive")
            handleDeviceInvalidatedLocked()
            return
        }

        contextPtr.pointee.active = 0
        OSMemoryBarrier()

        _ = AudioOutputUnitStop(unit)
        _ = AudioUnitUninitialize(unit)

        _ = negotiateStereoPhysicalFormatIfNeededLocked(
            prefer16Bit: preferred16BitNegotiated,
            rearmHdmiDpDifferentFormat: false
        )

        let stopTimeoutStatus: OSStatus = 0x7374_6F70 // 'stop' (kAudioHardwareNotRunningError)
        var didRetryAlternateFormat = false
        var newChannels = 2
        var newRate = Self.sampleRate

        while true {
            let rawPhysicalCh = CoreAudioEndpointCatalogReader.readChannelCount(
                deviceId: deviceId,
                scope: kAudioObjectPropertyScopeOutput
            )
            newChannels = max(1, min(2, rawPhysicalCh))
            newRate = CoreAudioEndpointCatalogReader.readNominalSampleRate(deviceId: deviceId)

            do {
                try applyInputStreamFormatLocked(unit: unit, channelCount: newChannels)
                applyMultiChannelMapIfNeededLocked(unit: unit, deviceChannelCount: rawPhysicalCh)
                let initStatus = AudioUnitInitialize(unit)
                guard initStatus == noErr else {
                    let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                    let statusDesc = AudioHalStatusFormatter.formatOSStatus(initStatus)
                    AudioDiagnosticsLog.error("sink reconfig init failed deviceID=\(deviceId) uid=\(deviceUid) ch=\(newChannels) rate=\(Int(newRate)) attempt=\(retryAttempt) elapsed=\(ms)ms status=\(statusDesc)")
                    scheduleFormatReconfigRetryOrInvalidateLocked(
                        retryAttempt: retryAttempt,
                        currentEpoch: currentEpoch,
                        reason: "init:\(statusDesc)"
                    )
                    return
                }
                contextPtr.pointee.active = 1
                OSMemoryBarrier()
                let startStatus = AudioOutputUnitStart(unit)
                if startStatus == noErr {
                    break
                }
                contextPtr.pointee.active = 0
                OSMemoryBarrier()
                _ = AudioUnitUninitialize(unit)

                if startStatus == stopTimeoutStatus,
                   !didRetryAlternateFormat,
                   let negotiatedFmt = negotiateStereoPhysicalFormatIfNeededLocked(
                       prefer16Bit: true,
                       rearmHdmiDpDifferentFormat: true
                   ) {
                    didRetryAlternateFormat = true
                    AudioDiagnosticsLog.warn(
                        "sink reconfig hit 'stop' -> retrying once with negotiated physical format \(Self.formatPhysicalAsbdSummary(negotiatedFmt)) deviceID=\(deviceId) uid=\(deviceUid)"
                    )
                    continue
                }

                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                let statusDesc = AudioHalStatusFormatter.formatOSStatus(startStatus)
                AudioDiagnosticsLog.error("sink reconfig start failed deviceID=\(deviceId) uid=\(deviceUid) ch=\(newChannels) rate=\(Int(newRate)) attempt=\(retryAttempt) elapsed=\(ms)ms status=\(statusDesc)")
                scheduleFormatReconfigRetryOrInvalidateLocked(
                    retryAttempt: retryAttempt,
                    currentEpoch: currentEpoch,
                    reason: "start:\(statusDesc)"
                )
                return
            } catch {
                let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
                let errDesc = AudioHalStatusFormatter.describeError(error)
                AudioDiagnosticsLog.error("sink reconfig failed deviceID=\(deviceId) uid=\(deviceUid) ch=\(newChannels) rate=\(Int(newRate)) attempt=\(retryAttempt) elapsed=\(ms)ms err=\(errDesc)")
                scheduleFormatReconfigRetryOrInvalidateLocked(
                    retryAttempt: retryAttempt,
                    currentEpoch: currentEpoch,
                    reason: "err:\(errDesc)"
                )
                return
            }
        }

        let callback: ((Int, Double) -> Void)?
        stateLock.lock()
        _reconfigureCount += 1
        callback = _onFormatReconfigured
        stateLock.unlock()

        probeAndNotifyLatencyLocked()

        let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
        AudioDiagnosticsLog.info("sink reconfig ok deviceID=\(deviceId) uid=\(deviceUid) ch=\(newChannels) rate=\(Int(newRate)) attempt=\(retryAttempt) elapsed=\(ms)ms")
        callback?(newChannels, newRate)
    }

    private func handleDeviceInvalidatedLocked() {
        AudioDiagnosticsLog.warn("sink invalidated deviceID=\(deviceId) uid=\(deviceUid)")
        stopLocked()

        let callback: ((String) -> Void)?
        stateLock.lock()
        let wasAlreadyInvalidated = _isInvalidated
        _isInvalidated = true
        callback = wasAlreadyInvalidated ? nil : _onDeviceInvalidated
        stateLock.unlock()

        callback?(deviceUid)
    }

    private static func isDeviceAlive(_ deviceId: AudioDeviceID) -> Bool {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceIsAlive,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return false }
        var alive: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &alive) == noErr else {
            return false
        }
        return alive != 0
    }
}

// MARK: - 2. CoreAudioMicCaptureEngine (Input Mode AUHAL + Dedicated High-Priority DSP Thread)

private struct MicCaptureIoContext {
    var active: Int32
    var audioUnit: AudioComponentInstance?
    var captureChannels: Int32
    var maxFramesPerSlice: Int
    var rawRenderBuffer: UnsafeMutablePointer<Float>
    var inputBufferListPtr: UnsafeMutablePointer<AudioBufferList>
    var monoScratch: UnsafeMutablePointer<Float>
    var ringBufferRef: Unmanaged<LockFreeAudioRingBuffer>
    var rustCaptureBox: UnsafeMutablePointer<RustRtCaptureBox>
    var wakeWriteFd: Int32
    var consumerSleeping: Int32
    var captureSampleRateHz: Double
    var inputHwLatencyUs: Int64
    var latestBlockEndMonoUs: Int64
    var capturedFrames: UInt64
    var droppedFrames: UInt64
    var renderErrorCount: UInt64
    var lastRenderStatus: OSStatus
}

/// Strictly RT-safe C-compatible AUHAL Bus 1 Input callback.
/// Zero locks, zero heap allocations, zero ObjC calls.
private func micCaptureInputCallback(
    inRefCon: UnsafeMutableRawPointer,
    ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
    inTimeStamp: UnsafePointer<AudioTimeStamp>,
    inBusNumber: UInt32,
    inNumberFrames: UInt32,
    ioData: UnsafeMutablePointer<AudioBufferList>?
) -> OSStatus {
    let ctx = inRefCon.assumingMemoryBound(to: MicCaptureIoContext.self)
    OSMemoryBarrier()
    guard ctx.pointee.active != 0, let unit = ctx.pointee.audioUnit else {
        return noErr
    }

    let frameCount = Int(inNumberFrames)
    guard frameCount > 0, frameCount <= ctx.pointee.maxFramesPerSlice else {
        return noErr
    }

    let ablPtr = ctx.pointee.inputBufferListPtr
    let ch = max(1, Int(ctx.pointee.captureChannels))
    let byteCount = UInt32(frameCount * MemoryLayout<Float>.size * ch)
    ablPtr.pointee.mNumberBuffers = 1
    ablPtr.pointee.mBuffers.mNumberChannels = UInt32(ch)
    ablPtr.pointee.mBuffers.mDataByteSize = byteCount
    ablPtr.pointee.mBuffers.mData = UnsafeMutableRawPointer(ctx.pointee.rawRenderBuffer)

    let status = AudioUnitRender(unit, ioActionFlags, inTimeStamp, 1, inNumberFrames, ablPtr)
    guard status == noErr, let dataRaw = ablPtr.pointee.mBuffers.mData else {
        ctx.pointee.lastRenderStatus = status
        ctx.pointee.renderErrorCount &+= 1
        return status
    }

    let src = dataRaw.assumingMemoryBound(to: Float.self)
    let ring = ctx.pointee.ringBufferRef.takeUnretainedValue()
    let rustBox = ctx.pointee.rustCaptureBox

    let hostTime: UInt64 = (inTimeStamp.pointee.mFlags.rawValue & AudioTimeStampFlags.hostTimeValid.rawValue) != 0
        ? inTimeStamp.pointee.mHostTime
        : 0

    let firstSampleMonoUs: Int64 = {
        let nowContUs = rustRtNowMonotonicMicros(
            numer: rustBox.pointee.timebaseNumer,
            denom: rustBox.pointee.timebaseDenom
        )
        let hostUs = rustRtResolveValidatedHostMonoUs(
            hostTime: hostTime,
            nowContUs: nowContUs,
            numer: rustBox.pointee.timebaseNumer,
            denom: rustBox.pointee.timebaseDenom
        ) ?? nowContUs
        return hostUs &- ctx.pointee.inputHwLatencyUs
    }()

    let written: Int
    if ch == 1 {
        if rustBox.pointee.enabled != 0 {
            _ = rustRtPushCaptureInterleavedF32(rustBox, samples: src, frameCount: UInt32(frameCount), hostTime: hostTime)
        }
        written = ring.write(from: src, frameCount: frameCount)
    } else {
        let mono = ctx.pointee.monoScratch
        let invCh = 1.0 / Float(ch)
        for f in 0..<frameCount {
            var sum: Float = 0.0
            let base = f * ch
            for c in 0..<ch {
                sum += src[base + c]
            }
            mono[f] = sum * invCh
        }
        if rustBox.pointee.enabled != 0 {
            _ = rustRtPushCaptureInterleavedF32(rustBox, samples: mono, frameCount: UInt32(frameCount), hostTime: hostTime)
        }
        written = ring.write(from: mono, frameCount: frameCount)
    }

    if written > 0 {
        let rate = ctx.pointee.captureSampleRateHz > 1.0 ? ctx.pointee.captureSampleRateHz : 48_000.0
        let blockDurUs = Int64((Double(written) * 1_000_000.0 / rate).rounded())
        ctx.pointee.latestBlockEndMonoUs = firstSampleMonoUs &+ blockDurUs
        OSMemoryBarrier()
        if ctx.pointee.consumerSleeping != 0 {
            let wfd = ctx.pointee.wakeWriteFd
            if wfd >= 0 {
                var wakeByte: UInt8 = 1
                _ = Darwin.write(wfd, &wakeByte, 1)
            }
        }
    }
    ctx.pointee.capturedFrames &+= UInt64(written)
    if written < frameCount {
        ctx.pointee.droppedFrames &+= UInt64(frameCount - written)
    }
    return noErr
}

/// Bluetooth HFP / Apple AirPods TiPi Smart Route 零帧死锁自愈策略（纯状态机，便于确定性单测）：
/// macOS `BTAudio` 对支持自动切换（TiPi）的 AirPods 首次 Input-Only `StartIO` 时，若尚未完成所有权接管（`owned == 0`），
/// `HFPInputShimDevice::StartIO` 会提前返回（`StartIO without owning airpod, return`）而不建 eSCO、不分配共享内存、不递增 `activeIO`，
/// 导致即使 15ms 后所有权切换为 `1`，当前 AUHAL 仍永远读出 IEEE-754 精确全零（`0.0`），且无法在外部录音软件停止后保活 eSCO。
/// 当蓝牙输入设备未闭麦且连续出现精确全零原始帧达到退避阈值（默认 150 / 250 / 400 帧 ≈ 1.5s / 2.5s / 4.0s，
/// 彻底避开 macOS `bluetoothd` 500–1000ms Sniff 模式退出 + TiPi 所有权移交 + eSCO 建链窗口）时，
/// 触发一次干净的 AUHAL Stop → 80ms → Start 重拉，在 `owned == 1` 下正式建立 eSCO 并持有 `activeIO` 引用；
/// 一旦收到任意非零原始样本立即清零计数与重试预算（上限 3 次，杜绝无限循环）。
public struct BluetoothHfpZeroStallDetector: Equatable, Sendable {
    public static let defaultThresholdFrames: [Int] = [150, 250, 400]

    public let thresholdFrames: [Int]
    public private(set) var consecutiveExactZeroFrames: Int = 0
    public private(set) var attemptsUsed: Int

    public init(
        thresholdFrames: [Int] = BluetoothHfpZeroStallDetector.defaultThresholdFrames,
        initialAttemptsUsed: Int = 0
    ) {
        self.thresholdFrames = thresholdFrames.isEmpty ? Self.defaultThresholdFrames : thresholdFrames
        self.attemptsUsed = max(0, initialAttemptsUsed)
    }

    public var maxAttempts: Int {
        thresholdFrames.count
    }

    /// 观测一帧 10ms 原始麦克风采集样本（经 DSP/软闭麦之前的最大绝对值 `maxAbsRaw`）；
    /// 需要触发 eSCO 重拉时返回 1-based 重试序号（1...maxAttempts），否则返回 `nil`。
    public mutating func observeRawFrame(maxAbsRaw: Float, isGloballyMuted: Bool) -> Int? {
        if isGloballyMuted {
            consecutiveExactZeroFrames = 0
            return nil
        }
        if maxAbsRaw > 0.0 {
            consecutiveExactZeroFrames = 0
            attemptsUsed = 0
            return nil
        }
        guard attemptsUsed < thresholdFrames.count else {
            return nil
        }
        consecutiveExactZeroFrames += 1
        let threshold = max(1, thresholdFrames[attemptsUsed])
        if consecutiveExactZeroFrames >= threshold {
            attemptsUsed += 1
            consecutiveExactZeroFrames = 0
            return attemptsUsed
        }
        return nil
    }
}

/// 物理麦克风采集与前处理引擎（§4.3）：
/// - Input Mode `AUHAL`（启用 Bus 1 Input、禁用 Bus 0 Output），绑定选定输入 `AudioDeviceID`；
/// - 严禁修改物理麦克风硬件 ADC 静音位或硬件输入增益（彻底规避 §4.3.2 硬件 ADC 静音陷阱）；
/// - RT-safe 回调写入预分配 SPSC 缓冲，独立高优先级 DSP 线程按 10ms（480 样本）消费：
///   `AcousticEchoCanceller`（按需）→ `LinearGainRamp` / 全局闭麦归零 → `SoftKneeLimiter` → 分发至本机虚拟麦与跨机 UDP。
public final class CoreAudioMicCaptureEngine {
    public static let sampleRate: Double = 48_000.0
    public static let dspFrameSamples: Int = 480 // 10ms @ 48 kHz
    public static let maxFramesPerSlice: Int = 4096

    public let rawCaptureRingBuffer: LockFreeAudioRingBuffer

    private let controlQueue = DispatchQueue(label: "com.midisplay.mic-capture-control", qos: .userInitiated)
    private let stateLock = NSLock()

    private let rawRenderBuffer: UnsafeMutablePointer<Float>
    private let monoScratch: UnsafeMutablePointer<Float>
    private let inputBufferListPtr: UnsafeMutablePointer<AudioBufferList>
    private let rustCaptureBoxPtr: UnsafeMutablePointer<RustRtCaptureBox>
    private let ioContextPtr: UnsafeMutablePointer<MicCaptureIoContext>

    private var audioUnit: AudioComponentInstance?
    private var activeDeviceId: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var activeDeviceUid: String = ""
    private var listenerDeviceId: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var startEpoch: UInt64 = 0
    private var captureSampleRate: Double = CoreAudioMicCaptureEngine.sampleRate
    private var deviceListenerBlock: AudioObjectPropertyListenerBlock?
    private var registeredListenerAddresses: [AudioObjectPropertyAddress] = []

    private var dspThread: Thread?
    private let dspRunningFlag: UnsafeMutablePointer<Int32>
    private let gainTargetBits: UnsafeMutablePointer<UInt32>
    private let globalMuteFlag: UnsafeMutablePointer<Int32>
    private var wakeReadFd: Int32 = -1
    private var wakeWriteFd: Int32 = -1

    private var gainRamp = LinearGainRamp(initialGain: 0.7)
    private var softLimiter = SoftKneeLimiter(sampleRate: CoreAudioMicCaptureEngine.sampleRate)

    private var _aec: AcousticEchoCanceller?
    private var _onProcessedMicFrame: ((UnsafePointer<Float>, Int) -> Void)?
    private var _onRaw48kMicFrameForCalibration: ((UnsafePointer<Float>, Int, Int64) -> Void)?
    private var _onDeviceInvalidated: ((AudioDeviceID) -> Void)?
    private var _isRunning: Bool = false
    private var _currentDeviceId: AudioDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var _micNonZeroFrames: UInt64 = 0
    private var _micTotalFrames: UInt64 = 0

    public var isRunning: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _isRunning
    }

    public var currentDeviceId: AudioDeviceID {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _currentDeviceId
    }

    /// 锁安全只读麦克风采集帧统计（RMS > 1e-6 记为非零帧），供 30s 遥测心跳诊断使用。
    public func micCaptureFrameStats() -> (nonZeroFrames: UInt64, totalFrames: UInt64) {
        stateLock.lock()
        defer { stateLock.unlock() }
        return (_micNonZeroFrames, _micTotalFrames)
    }

    public var aec: AcousticEchoCanceller? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _aec
        }
        set {
            stateLock.lock()
            _aec = newValue
            stateLock.unlock()
        }
    }

    public var onProcessedMicFrame: ((UnsafePointer<Float>, Int) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onProcessedMicFrame
        }
        set {
            stateLock.lock()
            _onProcessedMicFrame = newValue
            stateLock.unlock()
        }
    }

    /// 非 RT 48 kHz 原始单声道麦帧回调（在 AEC3 之前触发），供 20 ms Log-Chirp 声学延迟标定采集使用。
    public var onRaw48kMicFrameForCalibration: ((UnsafePointer<Float>, Int, Int64) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onRaw48kMicFrameForCalibration
        }
        set {
            stateLock.lock()
            _onRaw48kMicFrameForCalibration = newValue
            stateLock.unlock()
        }
    }

    public var onDeviceInvalidated: ((AudioDeviceID) -> Void)? {
        get {
            stateLock.lock()
            defer { stateLock.unlock() }
            return _onDeviceInvalidated
        }
        set {
            stateLock.lock()
            _onDeviceInvalidated = newValue
            stateLock.unlock()
        }
    }

    public init(aec: AcousticEchoCanceller? = nil) {
        self._aec = aec
        self.rawCaptureRingBuffer = LockFreeAudioRingBuffer(
            requestedFrameCapacity: 8192,
            channels: 1,
            sampleRate: Self.sampleRate
        )

        self.rawRenderBuffer = UnsafeMutablePointer<Float>.allocate(capacity: Self.maxFramesPerSlice * 2)
        self.rawRenderBuffer.initialize(repeating: 0.0, count: Self.maxFramesPerSlice * 2)

        self.monoScratch = UnsafeMutablePointer<Float>.allocate(capacity: Self.maxFramesPerSlice)
        self.monoScratch.initialize(repeating: 0.0, count: Self.maxFramesPerSlice)

        self.inputBufferListPtr = UnsafeMutablePointer<AudioBufferList>.allocate(capacity: 1)
        self.inputBufferListPtr.initialize(to: AudioBufferList(
            mNumberBuffers: 1,
            mBuffers: AudioBuffer(
                mNumberChannels: 1,
                mDataByteSize: UInt32(Self.maxFramesPerSlice * MemoryLayout<Float>.size),
                mData: UnsafeMutableRawPointer(self.rawRenderBuffer)
            )
        ))

        self.rustCaptureBoxPtr = UnsafeMutablePointer<RustRtCaptureBox>.allocate(capacity: 1)
        self.rustCaptureBoxPtr.initialize(to: RustRtCaptureBox(enabled: 0, isMic: 1, captureRing: nil))

        var pipeFds: [Int32] = [-1, -1]
        if Darwin.pipe(&pipeFds) == 0 {
            for fd in pipeFds {
                let fl = Darwin.fcntl(fd, F_GETFL, 0)
                if fl >= 0 { _ = Darwin.fcntl(fd, F_SETFL, fl | O_NONBLOCK) }
                let fdFlags = Darwin.fcntl(fd, F_GETFD, 0)
                if fdFlags >= 0 { _ = Darwin.fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC) }
            }
            self.wakeReadFd = pipeFds[0]
            self.wakeWriteFd = pipeFds[1]
        }

        self.ioContextPtr = UnsafeMutablePointer<MicCaptureIoContext>.allocate(capacity: 1)
        self.ioContextPtr.initialize(to: MicCaptureIoContext(
            active: 0,
            audioUnit: nil,
            captureChannels: 1,
            maxFramesPerSlice: Self.maxFramesPerSlice,
            rawRenderBuffer: self.rawRenderBuffer,
            inputBufferListPtr: self.inputBufferListPtr,
            monoScratch: self.monoScratch,
            ringBufferRef: Unmanaged.passUnretained(self.rawCaptureRingBuffer),
            rustCaptureBox: self.rustCaptureBoxPtr,
            wakeWriteFd: self.wakeWriteFd,
            consumerSleeping: 0,
            captureSampleRateHz: Self.sampleRate,
            inputHwLatencyUs: 0,
            latestBlockEndMonoUs: 0,
            capturedFrames: 0,
            droppedFrames: 0,
            renderErrorCount: 0,
            lastRenderStatus: noErr
        ))

        self.dspRunningFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
        self.dspRunningFlag.initialize(to: 0)

        self.gainTargetBits = UnsafeMutablePointer<UInt32>.allocate(capacity: 1)
        self.gainTargetBits.initialize(to: Float(0.7).bitPattern)

        self.globalMuteFlag = UnsafeMutablePointer<Int32>.allocate(capacity: 1)
        self.globalMuteFlag.initialize(to: 0)
    }

    deinit {
        stop()
        ioContextPtr.pointee.wakeWriteFd = -1
        OSMemoryBarrier()
        if wakeReadFd >= 0 {
            Darwin.close(wakeReadFd)
            wakeReadFd = -1
        }
        if wakeWriteFd >= 0 {
            Darwin.close(wakeWriteFd)
            wakeWriteFd = -1
        }
        ioContextPtr.deinitialize(count: 1)
        ioContextPtr.deallocate()
        rustCaptureBoxPtr.deinitialize(count: 1)
        rustCaptureBoxPtr.deallocate()
        inputBufferListPtr.deinitialize(count: 1)
        inputBufferListPtr.deallocate()
        rawRenderBuffer.deinitialize(count: Self.maxFramesPerSlice * 2)
        rawRenderBuffer.deallocate()
        monoScratch.deinitialize(count: Self.maxFramesPerSlice)
        monoScratch.deallocate()
        dspRunningFlag.deinitialize(count: 1)
        dspRunningFlag.deallocate()
        gainTargetBits.deinitialize(count: 1)
        gainTargetBits.deallocate()
        globalMuteFlag.deinitialize(count: 1)
        globalMuteFlag.deallocate()
    }

    /// 绑定或解绑 Rust `MdAudioCaptureRing` 麦克风采集环（非 RT 控制面调用，RT 回调零锁推送 `md_audio_push_mic_capture_f32`）。
    public func attachRustMicCaptureRing(_ captureRing: OpaquePointer?) {
        if let captureRing {
            rustCaptureBoxPtr.pointee.enabled = 0
            OSMemoryBarrier()
            rustCaptureBoxPtr.pointee.captureRing = captureRing
            rustCaptureBoxPtr.pointee.isMic = 1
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

    /// 设置软件麦克风采集增益（0...100%）与全局软件闭麦标志（绝不触碰物理麦克风硬件 ADC 静音位）。
    public func setSoftwareGain(volumePercent: Int, globalMuted: Bool) {
        let clamped = max(0, min(100, volumePercent))
        let gain: Float = globalMuted ? 0.0 : Float(clamped) / 100.0
        gainTargetBits.pointee = gain.bitPattern
        globalMuteFlag.pointee = globalMuted ? 1 : 0
        OSMemoryBarrier()
    }

    public func start(deviceId: AudioDeviceID, deviceUid: String = "") throws {
        try controlQueue.sync {
            try startLocked(deviceId: deviceId, deviceUid: deviceUid)
        }
    }

    public func stop() {
        controlQueue.sync {
            stopLocked()
        }
    }

    /// 独立的 10ms 麦克风 DSP 管线入口（AEC3 -> 软件增益斜坡 / 全局闭麦归零 -> SoftKneeLimiter），便于单测。
    public func processMicDspFrameInPlace(_ monoBuffer: UnsafeMutablePointer<Float>, frameCount: Int) {
        guard frameCount > 0 else { return }

        // Detect potential ADC clipping saturation for AEC3 hint
        var peak: Float = 0.0
        for i in 0..<frameCount {
            let a = abs(monoBuffer[i])
            if a > peak { peak = a }
        }
        let isSaturated = peak >= 0.995

        stateLock.lock()
        let activeAec = _aec
        stateLock.unlock()

        // 1. WebRTC AEC3 (hard zero-CPU passthrough when bypassed)
        activeAec?.processMicrophoneCapture(monoBuffer, frameCount: frameCount, isSaturated: isSaturated)

        // 2. Software gain ramp & global mute zeroing (never muting hardware ADC)
        OSMemoryBarrier()
        let muted = globalMuteFlag.pointee != 0
        let targetGain: Float = muted ? 0.0 : Float(bitPattern: gainTargetBits.pointee)
        if abs(gainRamp.targetGain - targetGain) > 1e-6 {
            gainRamp.setTarget(targetGain)
        }
        gainRamp.apply(to: monoBuffer, frameCount: frameCount, channels: 1)

        if muted && !gainRamp.isRamping {
            monoBuffer.update(repeating: 0.0, count: frameCount)
        }

        // 3. Soft-knee limiter
        softLimiter.process(buffer: monoBuffer, frameCount: frameCount, channels: 1)
    }

    /// 按 Apple CoreAudio TN2091 规范构建 AUHAL Bus 1 Output 候选格式：
    /// Input-Only AUHAL 在 Bus 1 不做内部采样率转换——即使 `AudioUnitSetProperty`/`AudioUnitInitialize` 返回 `noErr`，
    /// 一旦 `capRate != hwRate`（例如蓝牙 HFP 16kHz / 24kHz），运行时每次 `AudioUnitRender` 都会失败导致 0 帧输出。
    /// 因此有有效硬件采样率时必须优先匹配 `hwRate`（48kHz 物理麦直接命中零重采样，16/24/44.1kHz 由 DSP 线程线性升采样至 48kHz）。
    public static func preferredFormatCandidates(hwRate: Double, hwChannels: Int) -> [(rate: Double, ch: Int)] {
        guard hwRate > 0 else {
            return [(Self.sampleRate, 1)]
        }
        var candidates: [(rate: Double, ch: Int)] = [(hwRate, 1)]
        let fallbackCh = min(2, max(1, hwChannels))
        if fallbackCh > 1 {
            candidates.append((hwRate, fallbackCh))
        }
        if abs(hwRate - Self.sampleRate) > 1.0 {
            candidates.append((Self.sampleRate, 1))
        }
        return candidates
    }

    /// 零堆分配单声道线性重采样（供非 48kHz 麦克风如蓝牙 HFP 16kHz / 24kHz 连续产出 48kHz 480-sample 帧，且便于确定性单测）。
    public static func resampleLinearFrame(
        inputBuffer: UnsafeMutablePointer<Float>,
        capacity: Int,
        bufferedCount: inout Int,
        readPos: inout Double,
        step: Double,
        into output: UnsafeMutablePointer<Float>,
        outputFrameCount: Int
    ) -> Bool {
        guard outputFrameCount > 0, step > 0 else { return false }
        let needed = max(
            Int(readPos + Double(outputFrameCount - 1) * step) + 2,
            Int(readPos + Double(outputFrameCount) * step)
        )
        guard needed <= capacity, bufferedCount >= needed else {
            return false
        }
        var pos = readPos
        for i in 0..<outputFrameCount {
            let idx = Int(pos)
            let frac = Float(pos - Double(idx))
            let s0 = inputBuffer[idx]
            let s1 = inputBuffer[idx + 1]
            output[i] = s0 + (s1 - s0) * frac
            pos += step
        }
        let consumed = Int(pos)
        let remaining = bufferedCount - consumed
        if remaining > 0 {
            Darwin.memmove(
                inputBuffer,
                inputBuffer.advanced(by: consumed),
                remaining * MemoryLayout<Float>.size
            )
        }
        bufferedCount = remaining
        readPos = pos - Double(consumed)
        return true
    }

    /// 启动 AUHAL 采集前单向清除 `kAudioDevicePropertyMute (ScopeInput)` 上的非零静音位（遵守 I-4：绝不写 1），
    /// 并读回输入音量与静音位文本供诊断日志输出。
    static func ensureHardwareInputUnmutedAndReadState(
        deviceId: AudioDeviceID
    ) -> (inVolText: String, inMutedText: String, clearedMute: Bool) {
        guard deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return ("n/a", "n/a", false)
        }
        let scope = kAudioDevicePropertyScopeInput
        let elements: [AudioObjectPropertyElement] = [kAudioObjectPropertyElementMain, 1, 2]
        var clearedMute = false

        for element in elements {
            var muteAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &muteAddr) else { continue }
            var muteVal: UInt32 = 0
            var size = UInt32(MemoryLayout<UInt32>.size)
            guard AudioObjectGetPropertyData(deviceId, &muteAddr, 0, nil, &size, &muteVal) == noErr,
                  muteVal != 0 else {
                continue
            }
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &muteAddr, &settable) == noErr,
               settable.boolValue {
                var zero: UInt32 = 0
                if AudioObjectSetPropertyData(deviceId, &muteAddr, 0, nil, size, &zero) == noErr {
                    clearedMute = true
                }
            }
        }

        return readHardwareInputStateForDiagnostics(deviceId: deviceId, clearedMute: clearedMute)
    }

    static func readHardwareInputStateForDiagnostics(
        deviceId: AudioDeviceID,
        clearedMute: Bool = false
    ) -> (inVolText: String, inMutedText: String, clearedMute: Bool) {
        guard deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return ("n/a", "n/a", clearedMute)
        }
        let scope = kAudioDevicePropertyScopeInput
        let elements: [AudioObjectPropertyElement] = [kAudioObjectPropertyElementMain, 1, 2]

        var volScalar: Float32? = nil
        var virtAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &virtAddr) {
            var v: Float32 = 0
            var size = UInt32(MemoryLayout<Float32>.size)
            if AudioObjectGetPropertyData(deviceId, &virtAddr, 0, nil, &size, &v) == noErr {
                volScalar = v
            }
        }
        if volScalar == nil {
            for element in elements {
                var scalarAddr = AudioObjectPropertyAddress(
                    mSelector: kAudioDevicePropertyVolumeScalar,
                    mScope: scope,
                    mElement: element
                )
                guard AudioObjectHasProperty(deviceId, &scalarAddr) else { continue }
                var v: Float32 = 0
                var size = UInt32(MemoryLayout<Float32>.size)
                if AudioObjectGetPropertyData(deviceId, &scalarAddr, 0, nil, &size, &v) == noErr {
                    volScalar = v
                    break
                }
            }
        }

        var observedMute: UInt32? = nil
        for element in elements {
            var muteAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &muteAddr) else { continue }
            var m: UInt32 = 0
            var size = UInt32(MemoryLayout<UInt32>.size)
            if AudioObjectGetPropertyData(deviceId, &muteAddr, 0, nil, &size, &m) == noErr {
                observedMute = m
                if m != 0 { break }
            }
        }

        let inVolText = volScalar.map { String(format: "%.2f", max(0.0, min(1.0, $0))) } ?? "n/a"
        let inMutedText = observedMute.map { $0 != 0 ? "1" : "0" } ?? "n/a"
        return (inVolText, inMutedText, clearedMute)
    }

    // MARK: Private AUHAL Input Setup & High-Priority DSP Consumer Thread

    private func startLocked(
        deviceId: AudioDeviceID,
        deviceUid: String = "",
        initialRearmAttempts: Int = 0
    ) throws {
        let startNs = DispatchTime.now().uptimeNanoseconds
        let resolvedUid = deviceUid.isEmpty ? "deviceID:\(deviceId)" : deviceUid
        stopLocked()
        rawCaptureRingBuffer.reset()
        softLimiter.reset()
        ioContextPtr.pointee.capturedFrames = 0
        ioContextPtr.pointee.droppedFrames = 0
        ioContextPtr.pointee.renderErrorCount = 0
        ioContextPtr.pointee.lastRenderStatus = noErr

        var desc = AudioComponentDescription(
            componentType: kAudioUnitType_Output,
            componentSubType: kAudioUnitSubType_HALOutput,
            componentManufacturer: kAudioUnitManufacturer_Apple,
            componentFlags: 0,
            componentFlagsMask: 0
        )
        guard let component = AudioComponentFindNext(nil, &desc) else {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.error("micCapture start failed deviceID=\(deviceId) uid=\(resolvedUid) elapsed=\(ms)ms err=halComponentNotFound")
            throw CoreAudioDirectedRendererError.halComponentNotFound
        }

        var unitOpt: AudioComponentInstance?
        let instStatus = AudioComponentInstanceNew(component, &unitOpt)
        guard instStatus == noErr, let unit = unitOpt else {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            let err = CoreAudioDirectedRendererError.failedToInstantiateAudioUnit(instStatus)
            AudioDiagnosticsLog.error("micCapture start failed deviceID=\(deviceId) uid=\(resolvedUid) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(err))")
            throw err
        }

        do {
            // Enable Bus 1 Input, Disable Bus 0 Output
            var enableInput: UInt32 = 1
            var disableOutput: UInt32 = 0
            let inStatus = AudioUnitSetProperty(
                unit,
                kAudioOutputUnitProperty_EnableIO,
                kAudioUnitScope_Input,
                1,
                &enableInput,
                UInt32(MemoryLayout<UInt32>.size)
            )
            guard inStatus == noErr else {
                throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("EnableIO(Input/1)", inStatus)
            }
            let outStatus = AudioUnitSetProperty(
                unit,
                kAudioOutputUnitProperty_EnableIO,
                kAudioUnitScope_Output,
                0,
                &disableOutput,
                UInt32(MemoryLayout<UInt32>.size)
            )
            guard outStatus == noErr else {
                throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("EnableIO(Output/0)", outStatus)
            }

            // Bind selected physical input AudioDeviceID (never write hardware mute=1 / ADC gain; one-way unmute only)
            var targetDevice = deviceId
            let devStatus = AudioUnitSetProperty(
                unit,
                kAudioOutputUnitProperty_CurrentDevice,
                kAudioUnitScope_Global,
                0,
                &targetDevice,
                UInt32(MemoryLayout<AudioDeviceID>.size)
            )
            guard devStatus == noErr else {
                throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("CurrentDevice", devStatus)
            }

            let hwState = Self.ensureHardwareInputUnmutedAndReadState(deviceId: deviceId)

            var maxFrames = UInt32(Self.maxFramesPerSlice)
            _ = AudioUnitSetProperty(
                unit,
                kAudioUnitProperty_MaximumFramesPerSlice,
                kAudioUnitScope_Global,
                0,
                &maxFrames,
                UInt32(MemoryLayout<UInt32>.size)
            )

            // Query Bus 1 Input native hardware StreamFormat for non-48kHz / multi-channel fallback
            var hwFormat = AudioStreamBasicDescription()
            var hwFormatSize = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
            let hwFmtStatus = AudioUnitGetProperty(
                unit,
                kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Input,
                1,
                &hwFormat,
                &hwFormatSize
            )
            let hwRate: Double = (hwFmtStatus == noErr && hwFormat.mSampleRate > 0)
                ? hwFormat.mSampleRate
                : CoreAudioEndpointCatalogReader.readNominalSampleRate(deviceId: deviceId)
            let hwCh: Int = (hwFmtStatus == noErr && hwFormat.mChannelsPerFrame > 0)
                ? Int(hwFormat.mChannelsPerFrame)
                : max(1, CoreAudioEndpointCatalogReader.readChannelCount(deviceId: deviceId, scope: kAudioObjectPropertyScopeInput))

            ioContextPtr.pointee.audioUnit = unit

            var cbStruct = AURenderCallbackStruct(
                inputProc: micCaptureInputCallback,
                inputProcRefCon: UnsafeMutableRawPointer(ioContextPtr)
            )
            let cbStatus = AudioUnitSetProperty(
                unit,
                kAudioOutputUnitProperty_SetInputCallback,
                kAudioUnitScope_Global,
                0,
                &cbStruct,
                UInt32(MemoryLayout<AURenderCallbackStruct>.size)
            )
            guard cbStatus == noErr else {
                throw CoreAudioDirectedRendererError.failedToConfigureAudioUnit("SetInputCallback", cbStatus)
            }

            // 严格匹配硬件原生采样率优先（TN2091）：蓝牙 HFP 16/24kHz 必须用 hwRate 打开 AUHAL 再由 DSP 线程升采样至 48kHz
            let formatCandidates = Self.preferredFormatCandidates(hwRate: hwRate, hwChannels: hwCh)

            var chosenRate = Self.sampleRate
            var chosenCh = 1
            var initialized = false
            var lastError: Error = CoreAudioDirectedRendererError.failedToInitializeAudioUnit(-1)

            for candidate in formatCandidates {
                let chU32 = UInt32(candidate.ch)
                let bytesPerFrame = UInt32(MemoryLayout<Float>.size) * chU32
                var clientFormat = AudioStreamBasicDescription(
                    mSampleRate: candidate.rate,
                    mFormatID: kAudioFormatLinearPCM,
                    mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
                    mBytesPerPacket: bytesPerFrame,
                    mFramesPerPacket: 1,
                    mBytesPerFrame: bytesPerFrame,
                    mChannelsPerFrame: chU32,
                    mBitsPerChannel: 32,
                    mReserved: 0
                )
                let fmtStatus = AudioUnitSetProperty(
                    unit,
                    kAudioUnitProperty_StreamFormat,
                    kAudioUnitScope_Output,
                    1,
                    &clientFormat,
                    UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
                )
                guard fmtStatus == noErr else {
                    lastError = CoreAudioDirectedRendererError.failedToConfigureAudioUnit(
                        "StreamFormat(Output/1,\(Int(candidate.rate.rounded()))Hz,\(candidate.ch)ch)",
                        fmtStatus
                    )
                    continue
                }

                ioContextPtr.pointee.captureChannels = Int32(candidate.ch)
                OSMemoryBarrier()

                let initStatus = AudioUnitInitialize(unit)
                if initStatus == noErr {
                    chosenRate = candidate.rate
                    chosenCh = candidate.ch
                    initialized = true
                    break
                } else {
                    lastError = CoreAudioDirectedRendererError.failedToInitializeAudioUnit(initStatus)
                }
            }

            guard initialized else {
                throw lastError
            }

            captureSampleRate = chosenRate
            ioContextPtr.pointee.active = 1
            OSMemoryBarrier()

            let startStatus = AudioOutputUnitStart(unit)
            guard startStatus == noErr else {
                ioContextPtr.pointee.active = 0
                OSMemoryBarrier()
                AudioUnitUninitialize(unit)
                throw CoreAudioDirectedRendererError.failedToStartAudioUnit(startStatus)
            }

            audioUnit = unit
            activeDeviceId = deviceId
            activeDeviceUid = resolvedUid
            startEpoch &+= 1
            let currentEpoch = startEpoch
            let isBluetoothInput = (CoreAudioOutputDeviceReader.readTransportCategory(for: deviceId) == .bluetooth)
                || resolvedUid.lowercased().hasSuffix(":input")
            installMicDeviceListenersLocked(deviceId: deviceId)
            startDspConsumerThreadLocked(
                captureSampleRate: chosenRate,
                deviceId: deviceId,
                deviceUid: resolvedUid,
                startEpoch: currentEpoch,
                isBluetoothInput: isBluetoothInput,
                initialRearmAttempts: initialRearmAttempts
            )

            stateLock.lock()
            _isRunning = true
            _currentDeviceId = deviceId
            stateLock.unlock()

            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            let hwUnmutedTag = hwState.clearedMute ? " hwUnmuted=1" : ""
            AudioDiagnosticsLog.info(
                "micCapture start ok deviceID=\(deviceId) uid=\(resolvedUid) hwRate=\(Int(hwRate.rounded())) capRate=\(Int(chosenRate.rounded())) ch=\(chosenCh) bt=\(isBluetoothInput ? 1 : 0) inVol=\(hwState.inVolText) inMuted=\(hwState.inMutedText)\(hwUnmutedTag) elapsed=\(ms)ms"
            )
        } catch {
            ioContextPtr.pointee.active = 0
            ioContextPtr.pointee.audioUnit = nil
            AudioComponentInstanceDispose(unit)
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.error("micCapture start failed deviceID=\(deviceId) uid=\(resolvedUid) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
            throw error
        }
    }

    private func stopLocked() {
        let prevDeviceId = activeDeviceId
        let hadUnit = (audioUnit != nil)
        let startNs = DispatchTime.now().uptimeNanoseconds
        startEpoch &+= 1
        ioContextPtr.pointee.active = 0
        OSMemoryBarrier()

        stopDspConsumerThreadLocked()
        removeMicDeviceListenersLocked()

        if let unit = audioUnit {
            _ = AudioOutputUnitStop(unit)
            _ = AudioUnitUninitialize(unit)
            _ = AudioComponentInstanceDispose(unit)
            audioUnit = nil
        }
        ioContextPtr.pointee.audioUnit = nil
        activeDeviceId = AudioDeviceID(kAudioObjectUnknown)
        activeDeviceUid = ""

        stateLock.lock()
        _isRunning = false
        _currentDeviceId = AudioDeviceID(kAudioObjectUnknown)
        stateLock.unlock()

        if hadUnit {
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("micCapture stop ok deviceID=\(prevDeviceId) elapsed=\(ms)ms")
        }
    }

    private func startDspConsumerThreadLocked(
        captureSampleRate: Double,
        deviceId: AudioDeviceID,
        deviceUid: String,
        startEpoch expectedEpoch: UInt64,
        isBluetoothInput: Bool,
        initialRearmAttempts: Int
    ) {
        stopDspConsumerThreadLocked()
        if wakeReadFd >= 0 {
            var stale = [UInt8](repeating: 0, count: 64)
            while Darwin.read(wakeReadFd, &stale, stale.count) > 0 {}
        }
        ioContextPtr.pointee.consumerSleeping = 0
        dspRunningFlag.pointee = 1
        OSMemoryBarrier()

        let effectiveCapRate = captureSampleRate > 0 ? captureSampleRate : Self.sampleRate
        let inputProbe = CoreAudioLatencyProbe.probe(deviceId: deviceId, isInput: true)
        ioContextPtr.pointee.captureSampleRateHz = effectiveCapRate
        ioContextPtr.pointee.inputHwLatencyUs = Int64(inputProbe.totalLatencyUs)
        ioContextPtr.pointee.latestBlockEndMonoUs = 0
        OSMemoryBarrier()
        let needsResample = abs(effectiveCapRate - Self.sampleRate) > 1.0
        let resampleStep = effectiveCapRate / Self.sampleRate
        let wakeFd = wakeReadFd

        let thread = Thread { [weak self] in
            guard let self else { return }
            let frameBuf = UnsafeMutablePointer<Float>.allocate(capacity: Self.dspFrameSamples)
            frameBuf.initialize(repeating: 0.0, count: Self.dspFrameSamples)
            let resampleInCapacity = 4096
            let resampleInBuf = UnsafeMutablePointer<Float>.allocate(capacity: resampleInCapacity)
            resampleInBuf.initialize(repeating: 0.0, count: resampleInCapacity)
            let wakeDrainCapacity = 64
            let wakeDrainBuf = UnsafeMutablePointer<UInt8>.allocate(capacity: wakeDrainCapacity)
            wakeDrainBuf.initialize(repeating: 0, count: wakeDrainCapacity)
            defer {
                self.ioContextPtr.pointee.consumerSleeping = 0
                OSMemoryBarrier()
                frameBuf.deinitialize(count: Self.dspFrameSamples)
                frameBuf.deallocate()
                resampleInBuf.deinitialize(count: resampleInCapacity)
                resampleInBuf.deallocate()
                wakeDrainBuf.deinitialize(count: wakeDrainCapacity)
                wakeDrainBuf.deallocate()
            }

            var bufferedCount = 0
            var readPos: Double = 0.0
            var lastObservedRenderErrors: UInt64 = 0
            var btStallDetector = BluetoothHfpZeroStallDetector(initialAttemptsUsed: initialRearmAttempts)
            var rearmDispatched = false

            while true {
                OSMemoryBarrier()
                if self.dspRunningFlag.pointee == 0 {
                    break
                }

                let curRenderErrors = self.ioContextPtr.pointee.renderErrorCount
                if curRenderErrors != lastObservedRenderErrors {
                    lastObservedRenderErrors = curRenderErrors
                    let errStatus = self.ioContextPtr.pointee.lastRenderStatus
                    AudioDiagnosticsLog.throttledWarn(key: "micCapture::renderErr::\(deviceId)") { suppressed in
                        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                        return "micCapture AudioUnitRender failed deviceID=\(deviceId) uid=\(deviceUid) capRate=\(Int(effectiveCapRate.rounded())) errors=\(curRenderErrors) status=\(AudioHalStatusFormatter.formatOSStatus(errStatus))\(suffix)"
                    }
                }

                var haveFrame = false
                if !needsResample {
                    if self.rawCaptureRingBuffer.availableToReadFrames >= Self.dspFrameSamples {
                        let read = self.rawCaptureRingBuffer.read(into: frameBuf, frameCount: Self.dspFrameSamples)
                        haveFrame = (read == Self.dspFrameSamples)
                    }
                } else {
                    let avail = self.rawCaptureRingBuffer.availableToReadFrames
                    let space = resampleInCapacity - bufferedCount
                    let toRead = min(avail, space)
                    if toRead > 0 {
                        let got = self.rawCaptureRingBuffer.read(
                            into: resampleInBuf.advanced(by: bufferedCount),
                            frameCount: toRead
                        )
                        bufferedCount += got
                    }

                    haveFrame = Self.resampleLinearFrame(
                        inputBuffer: resampleInBuf,
                        capacity: resampleInCapacity,
                        bufferedCount: &bufferedCount,
                        readPos: &readPos,
                        step: resampleStep,
                        into: frameBuf,
                        outputFrameCount: Self.dspFrameSamples
                    )
                }

                if haveFrame {
                    if isBluetoothInput && !rearmDispatched {
                        var maxAbsRaw: Float = 0.0
                        for i in 0..<Self.dspFrameSamples {
                            let a = abs(frameBuf[i])
                            if a > maxAbsRaw { maxAbsRaw = a }
                        }
                        OSMemoryBarrier()
                        let mutedNow = (self.globalMuteFlag.pointee != 0)
                        if let attempt = btStallDetector.observeRawFrame(maxAbsRaw: maxAbsRaw, isGloballyMuted: mutedNow) {
                            rearmDispatched = true
                            let maxAttempts = btStallDetector.maxAttempts
                            self.controlQueue.async { [weak self] in
                                guard let self else { return }
                                guard self.startEpoch == expectedEpoch,
                                      self.audioUnit != nil,
                                      self.activeDeviceId == deviceId else {
                                    return
                                }
                                let diag = Self.readHardwareInputStateForDiagnostics(deviceId: deviceId)
                                AudioDiagnosticsLog.info(
                                    "micCapture bluetooth HFP exact-zero stall -> re-arming eSCO (attempt=\(attempt)/\(maxAttempts)) deviceID=\(deviceId) uid=\(deviceUid) inVol=\(diag.inVolText) inMuted=\(diag.inMutedText)"
                                )
                                self.stopLocked()
                                usleep(80_000)
                                do {
                                    try self.startLocked(
                                        deviceId: deviceId,
                                        deviceUid: deviceUid,
                                        initialRearmAttempts: attempt
                                    )
                                } catch {
                                    AudioDiagnosticsLog.error(
                                        "micCapture bluetooth HFP eSCO re-arm failed attempt=\(attempt) deviceID=\(deviceId) uid=\(deviceUid) err=\(AudioHalStatusFormatter.describeError(error))"
                                    )
                                }
                            }
                        }
                    }

                    self.stateLock.lock()
                    let calibHandler = self._onRaw48kMicFrameForCalibration
                    self.stateLock.unlock()
                    if let calibHandler {
                        OSMemoryBarrier()
                        let latestEndUs = self.ioContextPtr.pointee.latestBlockEndMonoUs
                        let blockFirstSampleMonoUs: Int64
                        if latestEndUs > 0 {
                            // 精确扣除：当前尚留在 rawRing 与 resampleInBuf 中尚未消费的样本 + 本次 10ms 帧对应的原始采集样本数
                            let remInRing = Double(self.rawCaptureRingBuffer.availableToReadFrames)
                            let remInResample = needsResample ? max(0.0, Double(bufferedCount) - readPos) : 0.0
                            let thisFrameRawSamples = Double(Self.dspFrameSamples) * (needsResample ? resampleStep : 1.0)
                            let lagUs = Int64(((remInRing + remInResample + thisFrameRawSamples) * 1_000_000.0 / effectiveCapRate).rounded())
                            blockFirstSampleMonoUs = latestEndUs &- lagUs
                        } else {
                            let fallbackFrameUs = Int64(Self.dspFrameSamples) * 1_000_000 / Int64(Self.sampleRate)
                            blockFirstSampleMonoUs = RustAudioSyncRuntime.currentMonoMicros() &- fallbackFrameUs &- self.ioContextPtr.pointee.inputHwLatencyUs
                        }
                        calibHandler(UnsafePointer(frameBuf), Self.dspFrameSamples, blockFirstSampleMonoUs)
                    }

                    self.processMicDspFrameInPlace(frameBuf, frameCount: Self.dspFrameSamples)
                    var sumSq: Double = 0.0
                    for i in 0..<Self.dspFrameSamples {
                        let s = Double(frameBuf[i])
                        sumSq += s * s
                    }
                    let isNonZero = sqrt(sumSq / Double(Self.dspFrameSamples)) > 1e-6
                    self.stateLock.lock()
                    self._micTotalFrames &+= 1
                    if isNonZero {
                        self._micNonZeroFrames &+= 1
                    }
                    let handler = self._onProcessedMicFrame
                    self.stateLock.unlock()
                    handler?(UnsafePointer(frameBuf), Self.dspFrameSamples)
                } else {
                    // Event-driven wait on wake pipe (zero busy-wait wakeups; RT callback writes 1 byte on frame arrival)
                    if wakeFd >= 0 {
                        self.ioContextPtr.pointee.consumerSleeping = 1
                        OSMemoryBarrier()
                        if self.dspRunningFlag.pointee == 0 {
                            self.ioContextPtr.pointee.consumerSleeping = 0
                            OSMemoryBarrier()
                            break
                        }
                        let hasNewSamples = needsResample
                            ? (self.rawCaptureRingBuffer.availableToReadFrames > 0)
                            : (self.rawCaptureRingBuffer.availableToReadFrames >= Self.dspFrameSamples)
                        if hasNewSamples {
                            self.ioContextPtr.pointee.consumerSleeping = 0
                            OSMemoryBarrier()
                            continue
                        }
                        var wakePfd = pollfd(fd: wakeFd, events: Int16(POLLIN), revents: 0)
                        let pollRc = Darwin.poll(&wakePfd, 1, -1)
                        self.ioContextPtr.pointee.consumerSleeping = 0
                        OSMemoryBarrier()
                        if pollRc < 0 && errno != EINTR {
                            break
                        }
                        if (wakePfd.revents & Int16(POLLNVAL | POLLERR | POLLHUP)) != 0 {
                            break
                        }
                        if (wakePfd.revents & Int16(POLLIN)) != 0 {
                            while Darwin.read(wakeFd, wakeDrainBuf, wakeDrainCapacity) > 0 {}
                        }
                    } else {
                        // Pipe creation fallback (unreachable under normal fd limits)
                        usleep(10_000)
                    }
                }
            }
        }
        thread.name = "com.midisplay.mic-dsp-worker"
        thread.qualityOfService = .userInteractive
        thread.start()
        dspThread = thread
    }

    private func stopDspConsumerThreadLocked() {
        dspRunningFlag.pointee = 0
        OSMemoryBarrier()
        if wakeWriteFd >= 0 {
            var wakeByte: UInt8 = 1
            _ = Darwin.write(wakeWriteFd, &wakeByte, 1)
        }
        if let thread = dspThread {
            let deadline = Date().addingTimeInterval(0.3)
            while !thread.isFinished && Date() < deadline {
                usleep(2_000)
            }
        }
        dspThread = nil
    }

    private func installMicDeviceListenersLocked(deviceId: AudioDeviceID) {
        removeMicDeviceListenersLocked()
        let addresses: [AudioObjectPropertyAddress] = [
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceIsAlive,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            ),
            AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyNominalSampleRate,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            ),
        ]

        let block: AudioObjectPropertyListenerBlock = { [weak self] numAddresses, addressesPtr in
            guard let self else { return }
            guard self.audioUnit != nil, self.activeDeviceId == deviceId else { return }
            for i in 0..<Int(numAddresses) {
                let sel = addressesPtr[i].mSelector
                if sel == kAudioDevicePropertyDeviceIsAlive {
                    var alive: UInt32 = 0
                    var size = UInt32(MemoryLayout<UInt32>.size)
                    var addr = addressesPtr[i]
                    if AudioObjectGetPropertyData(deviceId, &addr, 0, nil, &size, &alive) != noErr || alive == 0 {
                        AudioDiagnosticsLog.warn("micCapture invalidated deviceID=\(deviceId)")
                        self.stopLocked()
                        self.stateLock.lock()
                        let cb = self._onDeviceInvalidated
                        self.stateLock.unlock()
                        cb?(deviceId)
                        return
                    }
                } else if sel == kAudioDevicePropertyNominalSampleRate {
                    // Hot-reconfigure Input AUHAL on sample rate change (e.g., Bluetooth HFP 16/24 kHz)
                    let dev = self.activeDeviceId
                    let uid = self.activeDeviceUid
                    if dev != AudioDeviceID(kAudioObjectUnknown) {
                        AudioDiagnosticsLog.info("micCapture reconfig triggered by sampleRate change deviceID=\(dev) uid=\(uid)")
                        do {
                            try self.startLocked(deviceId: dev, deviceUid: uid)
                        } catch {
                            AudioDiagnosticsLog.error("micCapture reconfig failed deviceID=\(dev) uid=\(uid) err=\(AudioHalStatusFormatter.describeError(error))")
                        }
                    }
                }
            }
        }

        var installed: [AudioObjectPropertyAddress] = []
        for addr in addresses {
            var copy = addr
            if AudioObjectHasProperty(deviceId, &copy),
               AudioObjectAddPropertyListenerBlock(deviceId, &copy, controlQueue, block) == noErr {
                installed.append(copy)
            }
        }
        if !installed.isEmpty {
            deviceListenerBlock = block
            registeredListenerAddresses = installed
            listenerDeviceId = deviceId
        } else {
            deviceListenerBlock = nil
            registeredListenerAddresses.removeAll()
            listenerDeviceId = AudioDeviceID(kAudioObjectUnknown)
        }
    }

    private func removeMicDeviceListenersLocked() {
        guard let block = deviceListenerBlock, listenerDeviceId != AudioDeviceID(kAudioObjectUnknown) else {
            deviceListenerBlock = nil
            registeredListenerAddresses.removeAll()
            listenerDeviceId = AudioDeviceID(kAudioObjectUnknown)
            return
        }
        for addr in registeredListenerAddresses {
            var copy = addr
            _ = AudioObjectRemovePropertyListenerBlock(listenerDeviceId, &copy, controlQueue, block)
        }
        deviceListenerBlock = nil
        registeredListenerAddresses.removeAll()
        listenerDeviceId = AudioDeviceID(kAudioObjectUnknown)
    }
}

// MARK: - 3. MacVirtualMicBridge ($0 Virtual Loopback Detection & Directed Mic Injection)

public enum VirtualMicBridgeStatus: Equatable, Sendable {
    case available(deviceId: AudioDeviceID, deviceUid: String, name: String)
    case notInstalled

    public var isAvailable: Bool {
        if case .available = self { return true }
        return false
    }

    public var deviceName: String {
        if case .available(_, _, let name) = self { return name }
        return ""
    }

    public var targetDeviceUid: String? {
        if case .available(_, let uid, _) = self { return uid }
        return nil
    }
}

/// $0 虚拟麦自动探测与定向写入桥接器（§4.3.3）：
/// - 自动扫描本机已安装的 `MiDisplay Virtual` / `BlackHole 2ch` / `BlackHole 16ch` / `BlackHole 64ch` / `VB-Cable` / `Soundflower (2ch)` 环回设备，支持热插拔重扫；
/// - 通过定向 `CoreAudioDirectedOutputSink` 写入纯净单声道麦克风流；
/// - 未勾选本机接收（`localReceiveEnabled == false`）时写入纯净静音帧实现本机防串麦软隔离。
public final class MacVirtualMicBridge {
    private static let micSlotSourceId = "midisplay.virtual-mic.feed"
    public static let priorityMatchers: [String] = [
        "midisplay virtual",
        "blackhole 2ch",
        "blackhole 16ch",
        "blackhole 64ch",
        "blackhole",
        "vb-cable",
        "vbcable",
        "vb-audio",
        "soundflower (2ch)",
        "soundflower",
    ]

    private let lock = NSLock()
    private var _status: VirtualMicBridgeStatus = .notInstalled
    private var _localReceiveEnabled: Bool = true
    private var sink: CoreAudioDirectedOutputSink?
    private var feedRingBuffer: LockFreeAudioRingBuffer?

    private let stereoExpandScratch: UnsafeMutablePointer<Float>
    private let scratchCapacityFrames: Int = 4096

    public var status: VirtualMicBridgeStatus {
        lock.lock()
        defer { lock.unlock() }
        return _status
    }

    public var targetDeviceUid: String? {
        status.targetDeviceUid
    }

    public var localReceiveEnabled: Bool {
        lock.lock()
        defer { lock.unlock() }
        return _localReceiveEnabled
    }

    public var isRunning: Bool {
        lock.lock()
        defer { lock.unlock() }
        return sink?.isRunning == true
    }

    public init() {
        self.stereoExpandScratch = UnsafeMutablePointer<Float>.allocate(capacity: scratchCapacityFrames * 2)
        self.stereoExpandScratch.initialize(repeating: 0.0, count: scratchCapacityFrames * 2)
    }

    deinit {
        stop()
        stereoExpandScratch.deinitialize(count: scratchCapacityFrames * 2)
        stereoExpandScratch.deallocate()
    }

    /// 纯函数虚拟麦端点匹配器，供热插拔重扫与无硬件单元测试复用。
    public static func detectVirtualMic(from endpoints: [LocalAudioEndpointSnapshot]) -> VirtualMicBridgeStatus {
        let candidates = endpoints.filter {
            $0.isOutput && !$0.isPrivateAggregate && $0.isVirtualLoopback
        }
        for needle in priorityMatchers {
            if let match = candidates.first(where: {
                $0.name.lowercased().contains(needle) || $0.deviceUid.lowercased().contains(needle)
            }) {
                return .available(deviceId: match.deviceId, deviceUid: match.deviceUid, name: match.name)
            }
        }
        return .notInstalled
    }

    @discardableResult
    public func rescan(
        endpoints: [LocalAudioEndpointSnapshot]? = nil,
        restartIfNeeded: Bool = true
    ) -> VirtualMicBridgeStatus {
        let scanned = endpoints ?? CoreAudioEndpointCatalogReader().readAllEndpoints()
        let detected = Self.detectVirtualMic(from: scanned)

        lock.lock()
        let previous = _status
        _status = detected
        let wasRunning = (sink?.isRunning == true)
        lock.unlock()

        if restartIfNeeded && previous != detected && wasRunning {
            stop()
            if case .available = detected {
                do {
                    try start()
                } catch {
                    AudioDiagnosticsLog.error("virtualMicBridge rescan restart failed err=\(AudioHalStatusFormatter.describeError(error))")
                }
            }
        }
        return detected
    }

    public func setLocalReceiveEnabled(_ enabled: Bool) {
        lock.lock()
        _localReceiveEnabled = enabled
        let activeSink = sink
        lock.unlock()

        activeSink?.updateSourceGain(sourceId: Self.micSlotSourceId, targetGain: enabled ? 1.0 : 0.0)
    }

    public func start() throws {
        let startNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let currentStatus = _status
        let receiveEnabled = _localReceiveEnabled
        lock.unlock()

        guard case .available(let deviceId, let deviceUid, let deviceName) = currentStatus else {
            AudioDiagnosticsLog.warn("virtualMicBridge start aborted reason=notInstalled")
            throw CoreAudioDirectedRendererError.deviceNotAvailable
        }

        stop()
        let newSink = CoreAudioDirectedOutputSink(
            deviceId: deviceId,
            deviceUid: deviceUid,
            isLoudspeaker: false,
            initialChannelCount: 2
        )
        do {
            let (_, ring) = try newSink.acquireSlot(
                forSourceId: Self.micSlotSourceId,
                targetGain: receiveEnabled ? 1.0 : 0.0,
                targetLevelMs: 10.0
            )
            try newSink.start()

            lock.lock()
            sink = newSink
            feedRingBuffer = ring
            lock.unlock()

            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("virtualMicBridge start ok deviceID=\(deviceId) uid=\(deviceUid) name=\(deviceName) elapsed=\(ms)ms")
        } catch {
            newSink.stop()
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.error("virtualMicBridge start failed deviceID=\(deviceId) uid=\(deviceUid) name=\(deviceName) elapsed=\(ms)ms err=\(AudioHalStatusFormatter.describeError(error))")
            throw error
        }
    }

    public func stop() {
        let startNs = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let oldSink = sink
        sink = nil
        feedRingBuffer = nil
        lock.unlock()

        if let oldSink {
            oldSink.stop()
            let ms = AudioHalStatusFormatter.elapsedMs(since: startNs)
            AudioDiagnosticsLog.info("virtualMicBridge stop ok deviceID=\(oldSink.deviceId) uid=\(oldSink.deviceUid) elapsed=\(ms)ms")
        }
    }

    /// 写入纯净单声道麦克风帧到虚拟环回设备；若本机未勾选接收（`localReceiveEnabled == false`），自动写入纯零静音帧实现本机软隔离。
    @discardableResult
    public func writeMonoMicFrame(_ monoSamples: UnsafePointer<Float>, frameCount: Int) -> Int {
        guard frameCount > 0 else { return 0 }
        lock.lock()
        let ring = feedRingBuffer
        let receiveEnabled = _localReceiveEnabled
        lock.unlock()

        guard let ring else { return 0 }

        var writtenTotal = 0
        var offset = 0
        while offset < frameCount {
            let chunk = min(frameCount - offset, scratchCapacityFrames)
            if receiveEnabled {
                for f in 0..<chunk {
                    let s = monoSamples[offset + f]
                    stereoExpandScratch[f * 2] = s
                    stereoExpandScratch[f * 2 + 1] = s
                }
            } else {
                stereoExpandScratch.update(repeating: 0.0, count: chunk * 2)
            }
            writtenTotal += ring.write(from: stereoExpandScratch, frameCount: chunk)
            offset += chunk
        }
        return writtenTotal
    }
}
