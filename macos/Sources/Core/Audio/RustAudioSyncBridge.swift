import AudioToolbox
import CoreAudio
import CryptoKit
import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - Audio Engine Backend Switch

/// macOS 音频引擎后端选择开关：
/// - `.rustSyncV3`: Phase 1 默认后端，经由 `core-rs` (`MiDisplayCoreFFI`) 无锁同步音频引擎驱动采集、本地延迟同步与渲染；
/// - `.legacy`: 保留既有纯 Swift 音频管线作为回退兜底。
///
/// 支持通过环境变量 `MIDISPLAY_AUDIO_BACKEND=legacy|rust` 覆盖。
public enum AudioEngineBackend: String, Equatable, Hashable, Sendable {
    case legacy
    case rustSyncV3

    public static let environmentVariableName = "MIDISPLAY_AUDIO_BACKEND"

    public static func resolve(
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> AudioEngineBackend {
        guard let raw = environment[environmentVariableName]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
              !raw.isEmpty else {
            return .rustSyncV3
        }
        switch raw {
        case "legacy", "v2", "swift", "0", "false", "off":
            return .legacy
        case "rust", "rustsyncv3", "rust_sync_v3", "v3":
            return .rustSyncV3
        default:
            return .rustSyncV3
        }
    }
}

// MARK: - Audio Opus Fallback Switch

/// 自适应 5 ms CELT Opus 弱网回退开关配置：
/// - 持久化 `UserDefaults` 键：`"AudioOpusFallbackEnabled"`（默认 `true`）；
/// - 支持环境变量 `MIDISPLAY_AUDIO_OPUS_FALLBACK=0|false|off|1|true|on` 覆盖。
public enum AudioOpusFallbackConfig {
    public static let userDefaultsKey = "AudioOpusFallbackEnabled"
    public static let environmentVariableName = "MIDISPLAY_AUDIO_OPUS_FALLBACK"

    public static func resolve(
        defaults: UserDefaults = .standard,
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> Bool {
        if let raw = environment[environmentVariableName]?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
           !raw.isEmpty {
            switch raw {
            case "0", "false", "off":
                return false
            case "1", "true", "on":
                return true
            default:
                break
            }
        }
        if let stored = defaults.object(forKey: userDefaultsKey) as? Bool {
            return stored
        }
        return true
    }

    public static func isEnabled(in defaults: UserDefaults = .standard) -> Bool {
        resolve(defaults: defaults)
    }

    public static func setEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: userDefaultsKey)
    }
}

// MARK: - Pure-C RT-Safe Bridge Contexts (Zero Locks, Zero Allocations, Zero ObjC/ARC)

/// 读取当前进程 `mach_timebase_info`（非 RT 路径调用一次，结果按值写入 RT 结构体）。
public func rustRtQueryMachTimebase() -> (numer: UInt32, denom: UInt32) {
    var info = mach_timebase_info_data_t()
    let rc = mach_timebase_info(&info)
    if rc == KERN_SUCCESS && info.denom > 0 {
        return (info.numer, info.denom)
    }
    return (1, 1)
}

/// 纯算术 RT-safe 单调微秒时钟（与 Rust `OsMonotonicClock::raw_now_us()` 同源，零锁零分配零懒加载）。
@inline(__always)
public func rustRtNowMonotonicMicros(numer: UInt32, denom: UInt32) -> Int64 {
    let ticks = mach_continuous_time()
    let n = UInt64(numer == 0 ? 1 : numer)
    let d = UInt64(denom == 0 ? 1 : denom)
    let nanos = (ticks / d) &* n &+ ((ticks % d) &* n) / d
    let us = nanos / 1_000
    return us > UInt64(Int64.max) ? Int64.max : Int64(us)
}

/// 将 CoreAudio `AudioTimeStamp.mHostTime`（`mach_absolute_time` 域）转换为与
/// `rustRtNowMonotonicMicros` 严格同源的 `mach_continuous_time` 微秒时间戳（零锁零分配，抗睡眠偏移）。
@inline(__always)
public func rustRtHostTimeToMonotonicMicros(
    hostTime: UInt64,
    numer: UInt32,
    denom: UInt32
) -> Int64 {
    let nowContUs = rustRtNowMonotonicMicros(numer: numer, denom: denom)
    guard hostTime != 0 else { return nowContUs }
    let absNow = mach_absolute_time()
    let n = UInt64(numer == 0 ? 1 : numer)
    let d = UInt64(denom == 0 ? 1 : denom)
    if hostTime >= absNow {
        let diffTicks = hostTime &- absNow
        let diffNanos = (diffTicks / d) &* n &+ ((diffTicks % d) &* n) / d
        let diffUs = Int64(min(diffNanos / 1_000, UInt64(Int64.max)))
        return nowContUs &+ diffUs
    } else {
        let diffTicks = absNow &- hostTime
        let diffNanos = (diffTicks / d) &* n &+ ((diffTicks % d) &* n) / d
        let diffUs = Int64(min(diffNanos / 1_000, UInt64(Int64.max)))
        return nowContUs &- diffUs
    }
}

/// 纯 C 内存布局实时采集桥接盒（无任何 Swift 引用类型、无 ARC retain/release、无锁）。
/// 仅供 CoreAudio IOProc / AUHAL Input 回调直接读取并调用 `md_audio_push_*_capture_f32`。
public struct RustRtCaptureBox {
    public var enabled: Int32
    public var isMic: Int32
    public var timebaseNumer: UInt32
    public var timebaseDenom: UInt32
    public var captureRing: OpaquePointer?
    public var pushedFrames: UInt64
    public var overrunFrames: UInt64

    public init(
        enabled: Int32 = 0,
        isMic: Int32 = 0,
        captureRing: OpaquePointer? = nil
    ) {
        let tb = rustRtQueryMachTimebase()
        self.enabled = enabled
        self.isMic = isMic
        self.timebaseNumer = tb.numer
        self.timebaseDenom = tb.denom
        self.captureRing = captureRing
        self.pushedFrames = 0
        self.overrunFrames = 0
    }
}

/// 纯 C 内存布局实时渲染桥接盒（无任何 Swift 引用类型、无 ARC retain/release、无锁）。
/// 仅供 AUHAL Render 回调直接调用 `md_audio_render_mix_f32`。
public struct RustRtRenderBox {
    public var enabled: Int32
    public var endpointSlot: UInt32
    public var hwLatencyUs: UInt32
    /// `inOutputTime.mHostTime` 之后仍需经过的流 + 物理设备延迟（`deviceLatency + streamLatency`）。
    /// AUHAL 回调的 `inTimeStamp.mHostTime` 已包含 `safetyOffset + bufferFrameSize`，不可再叠加全量 `hwLatencyUs`。
    public var postHostTimeLatencyUs: UInt32
    public var timebaseNumer: UInt32
    public var timebaseDenom: UInt32
    public var lastSyncErrorUs: Int32
    public var lastSyncModeActive: UInt8
    public var _pad0: UInt8
    public var _pad1: UInt8
    public var _pad2: UInt8
    public var renderContext: OpaquePointer?
    public var renderedFrames: UInt64
    public var underrunCallbacks: UInt64

    public init(
        enabled: Int32 = 0,
        endpointSlot: UInt32 = 0,
        hwLatencyUs: UInt32 = 0,
        postHostTimeLatencyUs: UInt32 = 0,
        renderContext: OpaquePointer? = nil
    ) {
        let tb = rustRtQueryMachTimebase()
        self.enabled = enabled
        self.endpointSlot = endpointSlot
        self.hwLatencyUs = hwLatencyUs
        self.postHostTimeLatencyUs = postHostTimeLatencyUs
        self.timebaseNumer = tb.numer
        self.timebaseDenom = tb.denom
        self.lastSyncErrorUs = 0
        self.lastSyncModeActive = 0
        self._pad0 = 0
        self._pad1 = 0
        self._pad2 = 0
        self.renderContext = renderContext
        self.renderedFrames = 0
        self.underrunCallbacks = 0
    }
}

/// 严格 RT-safe 的 CoreAudio 硬件 `hostTime` 校验换算：
/// 仅当 `hostTime != 0` 且转换后的单调时间落在 `nowContUs ± 500 ms` 合理窗口内时返回有效微秒锚点，
/// 否则返回 `nil` 由调用方安全回退至 `nowContUs`（防止第三方虚拟声卡/聚合设备切换瞬态返回过期或未初始化时间戳）。
@inline(__always)
public func rustRtResolveValidatedHostMonoUs(
    hostTime: UInt64,
    nowContUs: Int64,
    numer: UInt32,
    denom: UInt32,
    maxDriftUs: Int64 = 500_000
) -> Int64? {
    guard hostTime != 0 else { return nil }
    let hostMonoUs = rustRtHostTimeToMonotonicMicros(
        hostTime: hostTime,
        numer: numer,
        denom: denom
    )
    let diffUs: UInt64 = hostMonoUs >= nowContUs
        ? UInt64(bitPattern: hostMonoUs &- nowContUs)
        : UInt64(bitPattern: nowContUs &- hostMonoUs)
    guard diffUs <= UInt64(max(0, maxDriftUs)) else {
        return nil
    }
    return hostMonoUs
}

/// 严格 RT-safe 采集推送热路径：直接调用 Rust 无锁 SPSC 环写入。
/// 优先使用经 ±500ms 窗口校验的 CoreAudio 硬件 `hostTime` 转换单调微秒锚点（无效/越界时兜底 `rustRtNowMonotonicMicros`）。
/// 零锁、零堆分配、零 Swift 对象引用计数、零日志、零 ObjC 消息发送。
@inline(__always)
@discardableResult
public func rustRtPushCaptureInterleavedF32(
    _ box: UnsafeMutablePointer<RustRtCaptureBox>,
    samples: UnsafePointer<Float>,
    frameCount: UInt32,
    hostTime: UInt64 = 0
) -> UInt32 {
    OSMemoryBarrier()
    guard box.pointee.enabled != 0,
          frameCount > 0,
          let ring = box.pointee.captureRing else {
        return 0
    }
    let nowContUs = rustRtNowMonotonicMicros(
        numer: box.pointee.timebaseNumer,
        denom: box.pointee.timebaseDenom
    )
    let captureMonoUs = rustRtResolveValidatedHostMonoUs(
        hostTime: hostTime,
        nowContUs: nowContUs,
        numer: box.pointee.timebaseNumer,
        denom: box.pointee.timebaseDenom
    ) ?? nowContUs
    let pushed: UInt32
    if box.pointee.isMic != 0 {
        pushed = md_audio_push_mic_capture_f32(ring, samples, frameCount, captureMonoUs)
    } else {
        pushed = md_audio_push_sys_capture_f32(ring, samples, frameCount, captureMonoUs)
    }
    box.pointee.pushedFrames &+= UInt64(pushed)
    if pushed < frameCount {
        box.pointee.overrunFrames &+= UInt64(frameCount - pushed)
    }
    return pushed
}

/// 严格 RT-safe 渲染混音热路径：直接调用 Rust `md_audio_render_mix_f32`。
/// - 当 `hostTime` 有效且通过 ±500ms 窗口校验时，`hostTime` 为 AUHAL `inOutputTime.mHostTime`（已含 `safetyOffset + bufferFrameSize`），
///   仅叠加剩余的 `postHostTimeLatencyUs`（`deviceLatency + streamLatency`），避免双倍计入缓冲延迟；
/// - 当 `hostTime == 0` 或超出合理窗口时，回退至 `nowContUs + hwLatencyUs`。
/// 零锁、零堆分配、零 Swift 对象引用计数、零日志、零 ObjC 消息发送。
@inline(__always)
@discardableResult
public func rustRtRenderMixInterleavedF32(
    _ box: UnsafeMutablePointer<RustRtRenderBox>,
    outInterleavedLR: UnsafeMutablePointer<Float>,
    frameCount: UInt32,
    hostTime: UInt64 = 0
) -> MdRenderResult {
    OSMemoryBarrier()
    guard box.pointee.enabled != 0,
          frameCount > 0,
          let ctx = box.pointee.renderContext else {
        if frameCount > 0 {
            outInterleavedLR.update(repeating: 0.0, count: Int(frameCount) * 2)
        }
        return MdRenderResult(
            frames_written: frameCount,
            sync_error_us: 0,
            sync_mode_active: 0,
            underrun_occurred: 0,
            _reserved: 0
        )
    }
    let nowContUs = rustRtNowMonotonicMicros(
        numer: box.pointee.timebaseNumer,
        denom: box.pointee.timebaseDenom
    )
    let dacOutputMonoUs: Int64
    if let hostMonoUs = rustRtResolveValidatedHostMonoUs(
        hostTime: hostTime,
        nowContUs: nowContUs,
        numer: box.pointee.timebaseNumer,
        denom: box.pointee.timebaseDenom
    ) {
        dacOutputMonoUs = hostMonoUs &+ Int64(box.pointee.postHostTimeLatencyUs)
    } else {
        dacOutputMonoUs = nowContUs &+ Int64(box.pointee.hwLatencyUs)
    }
    let res = md_audio_render_mix_f32(
        ctx,
        box.pointee.endpointSlot,
        outInterleavedLR,
        frameCount,
        dacOutputMonoUs
    )
    box.pointee.lastSyncErrorUs = res.sync_error_us
    box.pointee.lastSyncModeActive = res.sync_mode_active
    box.pointee.renderedFrames &+= UInt64(res.frames_written)
    if res.underrun_occurred != 0 {
        box.pointee.underrunCallbacks &+= 1
    }
    return res
}

// MARK: - CoreAudio Hardware Latency Probe

/// 某 CoreAudio 物理音频设备的硬件管线延迟快照（单位：帧与微秒）。
public struct CoreAudioLatencyMeasurement: Equatable, Sendable {
    public let deviceId: AudioDeviceID
    public let isInput: Bool
    public let deviceLatencyFrames: UInt32
    public let streamLatencyFrames: UInt32
    public let safetyOffsetFrames: UInt32
    public let bufferFrameSize: UInt32
    public let audioUnitLatencyUs: UInt32
    public let sampleRateHz: Double
    public let totalFrames: UInt32
    public let totalLatencyUs: UInt32
    /// 仅包含 `deviceLatencyFrames + streamLatencyFrames` 与 AUHAL 内部延迟 `audioUnitLatencyUs`（`inOutputTime.mHostTime` 之后剩余硬件管线延迟）。
    public let postHostTimeLatencyUs: UInt32

    public init(
        deviceId: AudioDeviceID,
        isInput: Bool,
        deviceLatencyFrames: UInt32,
        streamLatencyFrames: UInt32,
        safetyOffsetFrames: UInt32,
        bufferFrameSize: UInt32,
        sampleRateHz: Double,
        audioUnitLatencyUs: UInt32 = 0
    ) {
        self.deviceId = deviceId
        self.isInput = isInput
        self.deviceLatencyFrames = deviceLatencyFrames
        self.streamLatencyFrames = streamLatencyFrames
        self.safetyOffsetFrames = safetyOffsetFrames
        self.bufferFrameSize = bufferFrameSize
        self.audioUnitLatencyUs = audioUnitLatencyUs
        let safeRate = (sampleRateHz.isFinite && sampleRateHz >= 8_000.0) ? sampleRateHz : 48_000.0
        self.sampleRateHz = safeRate
        let sum64 = UInt64(deviceLatencyFrames)
            + UInt64(streamLatencyFrames)
            + UInt64(safetyOffsetFrames)
            + UInt64(bufferFrameSize)
        self.totalFrames = UInt32(min(sum64, UInt64(UInt32.max)))
        let deviceMicros = (Double(sum64) / safeRate * 1_000_000.0).rounded()
        let totalMicros = (deviceMicros.isFinite && deviceMicros > 0 ? deviceMicros : 0.0) + Double(audioUnitLatencyUs)
        if totalMicros <= 0 || !totalMicros.isFinite {
            self.totalLatencyUs = 0
        } else if totalMicros >= Double(UInt32.max) {
            self.totalLatencyUs = UInt32.max
        } else {
            self.totalLatencyUs = UInt32(totalMicros)
        }
        let postHostFrames64 = UInt64(deviceLatencyFrames) + UInt64(streamLatencyFrames)
        let postHostDeviceMicros = (Double(postHostFrames64) / safeRate * 1_000_000.0).rounded()
        let postHostTotalMicros = (postHostDeviceMicros.isFinite && postHostDeviceMicros > 0 ? postHostDeviceMicros : 0.0)
            + Double(audioUnitLatencyUs)
        if postHostTotalMicros <= 0 || !postHostTotalMicros.isFinite {
            self.postHostTimeLatencyUs = 0
        } else if postHostTotalMicros >= Double(UInt32.max) {
            self.postHostTimeLatencyUs = UInt32.max
        } else {
            self.postHostTimeLatencyUs = UInt32(postHostTotalMicros)
        }
    }
}

/// CoreAudio 硬件管线延迟自动探测工具：
/// 汇总 `kAudioDevicePropertyLatency` + `kAudioStreamPropertyLatency` + `kAudioDevicePropertySafetyOffset` +
/// `kAudioDevicePropertyBufferFrameSize` + 可选 `kAudioUnitProperty_Latency`，按设备标称采样率折算为 `hw_latency_us`。
public enum CoreAudioLatencyProbe {
    public static func readAudioUnitLatencyUs(audioUnit: AudioComponentInstance?) -> UInt32 {
        guard let unit = audioUnit else { return 0 }
        var latencySeconds: Float64 = 0.0
        var size = UInt32(MemoryLayout<Float64>.size)
        let status = AudioUnitGetProperty(
            unit,
            kAudioUnitProperty_Latency,
            kAudioUnitScope_Global,
            0,
            &latencySeconds,
            &size
        )
        guard status == noErr, latencySeconds.isFinite, latencySeconds > 0.0 else {
            return 0
        }
        let micros = (latencySeconds * 1_000_000.0).rounded()
        if micros <= 0 || !micros.isFinite {
            return 0
        } else if micros >= Double(UInt32.max) {
            return UInt32.max
        } else {
            return UInt32(micros)
        }
    }

    public static func probe(
        deviceId: AudioDeviceID,
        isInput: Bool,
        audioUnit: AudioComponentInstance? = nil
    ) -> CoreAudioLatencyMeasurement {
        let auLatencyUs = readAudioUnitLatencyUs(audioUnit: audioUnit)
        guard deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return CoreAudioLatencyMeasurement(
                deviceId: deviceId,
                isInput: isInput,
                deviceLatencyFrames: 0,
                streamLatencyFrames: 0,
                safetyOffsetFrames: 0,
                bufferFrameSize: 0,
                sampleRateHz: 48_000.0,
                audioUnitLatencyUs: auLatencyUs
            )
        }

        let scope: AudioObjectPropertyScope = isInput
            ? kAudioObjectPropertyScopeInput
            : kAudioObjectPropertyScopeOutput

        let deviceLatency = readUInt32Property(
            objectId: deviceId,
            selector: kAudioDevicePropertyLatency,
            scope: scope
        ) ?? 0

        let safetyOffset = readUInt32Property(
            objectId: deviceId,
            selector: kAudioDevicePropertySafetyOffset,
            scope: scope
        ) ?? 0

        let bufferFrames = readUInt32Property(
            objectId: deviceId,
            selector: kAudioDevicePropertyBufferFrameSize,
            scope: scope
        ) ?? readUInt32Property(
            objectId: deviceId,
            selector: kAudioDevicePropertyBufferFrameSize,
            scope: kAudioObjectPropertyScopeGlobal
        ) ?? 0

        let streamLatency = readFirstStreamLatencyFrames(deviceId: deviceId, scope: scope)
        let sampleRate = readNominalSampleRate(deviceId: deviceId) ?? 48_000.0

        return CoreAudioLatencyMeasurement(
            deviceId: deviceId,
            isInput: isInput,
            deviceLatencyFrames: deviceLatency,
            streamLatencyFrames: streamLatency,
            safetyOffsetFrames: safetyOffset,
            bufferFrameSize: bufferFrames,
            sampleRateHz: sampleRate,
            audioUnitLatencyUs: auLatencyUs
        )
    }

    public static func probeDefaultOutput() -> CoreAudioLatencyMeasurement? {
        guard let devId = readDefaultDevice(selector: kAudioHardwarePropertyDefaultOutputDevice) else {
            return nil
        }
        return probe(deviceId: devId, isInput: false)
    }

    public static func probeDefaultInput() -> CoreAudioLatencyMeasurement? {
        guard let devId = readDefaultDevice(selector: kAudioHardwarePropertyDefaultInputDevice) else {
            return nil
        }
        return probe(deviceId: devId, isInput: true)
    }

    private static func readDefaultDevice(selector: AudioObjectPropertySelector) -> AudioDeviceID? {
        var address = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let systemObject = AudioObjectID(kAudioObjectSystemObject)
        guard AudioObjectHasProperty(systemObject, &address) else { return nil }
        var devId = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        let status = AudioObjectGetPropertyData(systemObject, &address, 0, nil, &size, &devId)
        guard status == noErr, devId != AudioDeviceID(kAudioObjectUnknown) else { return nil }
        return devId
    }

    private static func readUInt32Property(
        objectId: AudioObjectID,
        selector: AudioObjectPropertySelector,
        scope: AudioObjectPropertyScope
    ) -> UInt32? {
        var address = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(objectId, &address) else { return nil }
        var value: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        let status = AudioObjectGetPropertyData(objectId, &address, 0, nil, &size, &value)
        guard status == noErr else { return nil }
        return value
    }

    private static func readNominalSampleRate(deviceId: AudioDeviceID) -> Double? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return nil }
        var rate: Float64 = 0.0
        var size = UInt32(MemoryLayout<Float64>.size)
        let status = AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &rate)
        guard status == noErr, rate.isFinite, rate >= 8_000.0 else { return nil }
        return rate
    }

    private static func readFirstStreamLatencyFrames(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope
    ) -> UInt32 {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreams,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return 0 }
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceId, &address, 0, nil, &dataSize) == noErr,
              dataSize >= UInt32(MemoryLayout<AudioStreamID>.size) else {
            return 0
        }
        let count = Int(dataSize) / MemoryLayout<AudioStreamID>.size
        var streamIds = [AudioStreamID](repeating: AudioStreamID(kAudioObjectUnknown), count: count)
        let status = streamIds.withUnsafeMutableBufferPointer { buf -> OSStatus in
            guard let base = buf.baseAddress else { return kAudioHardwareUnspecifiedError }
            return AudioObjectGetPropertyData(deviceId, &address, 0, nil, &dataSize, base)
        }
        guard status == noErr else { return 0 }

        var maxLatency: UInt32 = 0
        for sid in streamIds where sid != AudioStreamID(kAudioObjectUnknown) {
            if let lat = readUInt32Property(
                objectId: sid,
                selector: kAudioStreamPropertyLatency,
                scope: kAudioObjectPropertyScopeGlobal
            ) {
                if lat > maxLatency {
                    maxLatency = lat
                }
            }
        }
        return maxLatency
    }
}

// MARK: - RustAudioSyncRuntime Errors & Result Types

public enum RustAudioSyncError: Error, Equatable, CustomStringConvertible, Sendable {
    case createFailed(Int32)
    case notInitialized
    case invalidArgument(String)
    case ffiError(operation: String, status: Int32)

    public var description: String {
        switch self {
        case .createFailed(let status):
            return "md_core_create failed with MdStatus=\(status)"
        case .notInitialized:
            return "RustAudioSyncRuntime is shut down or not initialized"
        case .invalidArgument(let detail):
            return "invalid argument: \(detail)"
        case .ffiError(let op, let status):
            return "\(op) failed with MdStatus=\(status)"
        }
    }
}

/// 注册本地音频端点后返回的原始非托管 RT 句柄（生命周期与所属 `RustAudioSyncRuntime` 绑定）。
public struct RustRegisteredEndpointHandles: @unchecked Sendable {
    public let endpointSlot: UInt32
    public let isInput: Bool
    public let captureRing: OpaquePointer
    public let renderContext: OpaquePointer

    public init(
        endpointSlot: UInt32,
        isInput: Bool,
        captureRing: OpaquePointer,
        renderContext: OpaquePointer
    ) {
        self.endpointSlot = endpointSlot
        self.isInput = isInput
        self.captureRing = captureRing
        self.renderContext = renderContext
    }
}

public enum RustCalibrationPollResult: Equatable, Sendable {
    case inProgress
    case completed(delayUs: Int32, snrDb: Float)
    case failed
}

/// Rust 端实时 + 网络音频端点遥测快照（对应 C ABI `MdAudioEndpointTelemetry`）。
public struct RustAudioEndpointTelemetry: Equatable, Sendable {
    public let renderedFrames: UInt64
    public let underrunCallbacks: UInt64
    public let plcFrames: UInt64
    public let lateDrops: UInt64
    public let overrunDrops: UInt64
    public let remoteEnqueueRejects: UInt64
    public let jitterUs: UInt32
    public let netP99Us: UInt32
    public let syncErrorUs: Int32
    public let activeBufferedFrames: UInt32
    public let rxPackets: UInt64
    public let lostPackets: UInt64

    public init(
        renderedFrames: UInt64,
        underrunCallbacks: UInt64,
        plcFrames: UInt64,
        lateDrops: UInt64,
        overrunDrops: UInt64,
        remoteEnqueueRejects: UInt64,
        jitterUs: UInt32,
        netP99Us: UInt32,
        syncErrorUs: Int32,
        activeBufferedFrames: UInt32,
        rxPackets: UInt64,
        lostPackets: UInt64
    ) {
        self.renderedFrames = renderedFrames
        self.underrunCallbacks = underrunCallbacks
        self.plcFrames = plcFrames
        self.lateDrops = lateDrops
        self.overrunDrops = overrunDrops
        self.remoteEnqueueRejects = remoteEnqueueRejects
        self.jitterUs = jitterUs
        self.netP99Us = netP99Us
        self.syncErrorUs = syncErrorUs
        self.activeBufferedFrames = activeBufferedFrames
        self.rxPackets = rxPackets
        self.lostPackets = lostPackets
    }
}

// MARK: - RustAudioSyncRuntime (Thread-Safe Control-Plane Facade over MiDisplayCoreFFI)

/// `core-rs` 同步音频与 M2 统一时钟运行时包装器（控制面/泵线程/网络线程使用，严禁在 CoreAudio RT 回调中持锁调用）。
public final class RustAudioSyncRuntime: @unchecked Sendable {
    public static let maxAudioEndpoints: UInt32 = UInt32(MD_MAX_AUDIO_ENDPOINTS)
    public static let disabledLocalRenderSlot: UInt32 = 0xFFFF_FFFF
    public static let systemCaptureSlot: UInt32 = 0
    public static let micCaptureSlot: UInt32 = 1
    public static let firstOutputRenderSlot: UInt32 = 2
    public static let mdc1ProbeByteLength: Int = 37
    public static let capAudioCodecOpus: UInt64 = 1 << 8

    public static var isBundledAec3Enabled: Bool {
        md_audio_bundled_aec3_enabled() != 0
    }

    public var isBundledAec3Enabled: Bool {
        Self.isBundledAec3Enabled
    }

    public static var isBundledOpusEnabled: Bool {
        md_audio_bundled_opus_enabled() != 0
    }

    public var isBundledOpusEnabled: Bool {
        Self.isBundledOpusEnabled
    }

    /// 规范化后的 36 字符小写 UUID 主机 ID（与 Rust `HostId::parse` 契约一致）。
    public let hostId: String
    /// 与 Rust `HostId::short_id()` 一致的 FNV-1a 32 位主机短 ID。
    public let localHostShortId: UInt32

    private let lock = NSLock()
    private var handle: OpaquePointer?
    private var retiredPlcFrames: UInt64 = 0
    private var retiredLateDrops: UInt64 = 0
    private var retiredOverrunDrops: UInt64 = 0
    private var isShutDown: Bool = false
    private var outputSlotsByGlobalId: [String: UInt32] = [:]
    private var registeredHandlesBySlot: [UInt32: RustRegisteredEndpointHandles] = [:]

    /// 将任意 hostId 规范化为合法 36 字符小写 UUID（已是 UUID 则仅小写化，兼容旧 8 字符 hex 配置）。
    public static func canonicalizeHostId(_ rawHostId: String) -> String {
        let trimmed = rawHostId.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if isCanonicalLowercaseUuid(trimmed) {
            return trimmed
        }
        // Deterministically synthesize RFC 4122-shaped lowercase UUID from SHA-256 of rawHostId
        let seed = trimmed.isEmpty ? "midisplay-default-host" : trimmed
        let digest = Array(SHA256.hash(data: Data(seed.utf8)))
        var bytes = Array(digest.prefix(16))
        bytes[6] = (bytes[6] & 0x0F) | 0x50
        bytes[8] = (bytes[8] & 0x3F) | 0x80
        return String(
            format: "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            bytes[0], bytes[1], bytes[2], bytes[3],
            bytes[4], bytes[5],
            bytes[6], bytes[7],
            bytes[8], bytes[9],
            bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
        )
    }

    private static func isCanonicalLowercaseUuid(_ s: String) -> Bool {
        let bytes = Array(s.utf8)
        guard bytes.count == 36 else { return false }
        for (idx, b) in bytes.enumerated() {
            if idx == 8 || idx == 13 || idx == 18 || idx == 23 {
                if b != UInt8(ascii: "-") { return false }
            } else {
                let isDigit = (b >= UInt8(ascii: "0") && b <= UInt8(ascii: "9"))
                let isLowerHex = (b >= UInt8(ascii: "a") && b <= UInt8(ascii: "f"))
                if !isDigit && !isLowerHex { return false }
            }
        }
        return true
    }

    public init(
        hostId: String,
        hostName: String = Host.current().localizedName ?? "MiDisplay-Mac",
        osTag: String = "macos",
        dataDir: String? = nil,
        capabilityFlags: UInt64 = 0,
        discoveryUdpPort: UInt16 = 49527,
        controlTcpPort: UInt16 = 49528,
        bulkTcpPort: UInt16 = 49529,
        mediaUdpPort: UInt16 = 49530,
        agentAuthLevel: UInt8 = 0,
        nowMonoUsOverride: MdHostMonoUsOverrideFn? = nil,
        callbackUserData: UnsafeMutableRawPointer? = nil,
        opusFallbackEnabled: Bool? = nil
    ) throws {
        let canonical = Self.canonicalizeHostId(hostId)
        self.hostId = canonical
        self.localHostShortId = AudioHostShortId.derive(from: canonical)

        let safeHostName = hostName.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            ? "MiDisplay-Mac"
            : hostName
        let safeOsTag = osTag.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            ? "macos"
            : osTag

        var outHandle: OpaquePointer? = nil
        let status: Int32 = canonical.withCString { hostIdPtr in
            safeHostName.withCString { hostNamePtr in
                safeOsTag.withCString { osTagPtr in
                    let createWithDir: (UnsafePointer<CChar>?) -> Int32 = { dataDirPtr in
                        var cfg = MdCoreConfig(
                            abi_version: UInt32(MD_CORE_ABI_VERSION),
                            host_id_utf8: hostIdPtr,
                            host_name_utf8: hostNamePtr,
                            os_tag_utf8: osTagPtr,
                            data_dir_utf8: dataDirPtr,
                            capability_flags: capabilityFlags,
                            discovery_udp_port: discoveryUdpPort,
                            control_tcp_port: controlTcpPort,
                            bulk_tcp_port: bulkTcpPort,
                            media_udp_port: mediaUdpPort,
                            agent_auth_level: agentAuthLevel,
                            _reserved: (0, 0, 0, 0, 0)
                        )
                        let cbs = MdCoreCallbacks(
                            user_data: callbackUserData,
                            on_snapshot_changed: nil,
                            on_inject_ready: nil,
                            on_log: nil,
                            apply_socket_qos: nil,
                            now_mono_us_override: nowMonoUsOverride,
                            shell_vtable: nil
                        )
                        return md_core_create(&cfg, cbs, &outHandle)
                    }
                    if let dataDir, !dataDir.isEmpty {
                        return dataDir.withCString { createWithDir($0) }
                    }
                    return createWithDir(nil)
                }
            }
        }

        guard status == Int32(MD_OK.rawValue), let validHandle = outHandle else {
            throw RustAudioSyncError.createFailed(status)
        }
        let effectiveOpusFallback = opusFallbackEnabled ?? AudioOpusFallbackConfig.resolve()
        if !effectiveOpusFallback {
            let fallbackStatus = md_audio_set_opus_fallback_enabled(validHandle, 0)
            guard fallbackStatus == Int32(MD_OK.rawValue) else {
                _ = md_core_shutdown(validHandle)
                md_core_destroy(validHandle)
                throw RustAudioSyncError.ffiError(
                    operation: "md_audio_set_opus_fallback_enabled",
                    status: fallbackStatus
                )
            }
        }
        self.handle = validHandle
    }

    deinit {
        shutdownAndDestroy()
    }

    /// 幂等关闭底层 Rust 运行时（不销毁句柄，适合先停业务再释放 RT 回调指针）。
    public func shutdown() {
        lock.lock()
        guard let h = handle, !isShutDown else {
            lock.unlock()
            return
        }
        isShutDown = true
        lock.unlock()
        _ = md_core_shutdown(h)
    }

    private func shutdownAndDestroy() {
        lock.lock()
        let h = handle
        let wasShutDown = isShutDown
        handle = nil
        isShutDown = true
        registeredHandlesBySlot.removeAll()
        outputSlotsByGlobalId.removeAll()
        lock.unlock()

        if let h {
            if !wasShutDown {
                _ = md_core_shutdown(h)
            }
            md_core_destroy(h)
        }
    }

    private func withLiveHandle<T>(_ body: (OpaquePointer) throws -> T) throws -> T {
        lock.lock()
        defer { lock.unlock() }
        guard let h = handle, !isShutDown else {
            throw RustAudioSyncError.notInitialized
        }
        return try body(h)
    }

    // MARK: Endpoint Registration & Hardware Latency

    /// 注册或幂等复用本地音频端点槽位，返回可供 RT 回调直接使用的非托管原始句柄。
    @discardableResult
    public func registerLocalEndpoint(
        slot: UInt32,
        isInput: Bool,
        sampleRate: UInt32 = 48_000,
        channels: UInt16 = 2,
        initialHwLatencyUs: UInt32 = 0,
        globalId: String
    ) throws -> RustRegisteredEndpointHandles {
        guard slot < Self.maxAudioEndpoints else {
            throw RustAudioSyncError.invalidArgument("endpoint slot \(slot) >= \(Self.maxAudioEndpoints)")
        }
        return try withLiveHandle { h in
            var captureRing: OpaquePointer? = nil
            var renderCtx: OpaquePointer? = nil
            let status = globalId.withCString { idPtr in
                md_audio_register_local_endpoint(
                    h,
                    slot,
                    isInput ? 1 : 0,
                    sampleRate,
                    channels,
                    initialHwLatencyUs,
                    idPtr,
                    &captureRing,
                    &renderCtx
                )
            }
            guard status == Int32(MD_OK.rawValue),
                  let ring = captureRing,
                  let ctx = renderCtx else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_register_local_endpoint", status: status)
            }
            let handles = RustRegisteredEndpointHandles(
                endpointSlot: slot,
                isInput: isInput,
                captureRing: ring,
                renderContext: ctx
            )
            registeredHandlesBySlot[slot] = handles
            if !isInput {
                outputSlotsByGlobalId[globalId] = slot
            }
            return handles
        }
    }

    /// 为本地输出端点原子分配或复用槽位号（`2 ..< MD_MAX_AUDIO_ENDPOINTS`）并注册到 Rust 运行时。
    /// 选槽与 FFI 注册在单次锁内完成，杜绝并发启动 TOCTOU；停用 Sink 后应调用 `releaseOutputEndpointSlot` 归还槽位。
    @discardableResult
    public func ensureOutputEndpointSlot(
        globalId: String,
        sampleRate: UInt32 = 48_000,
        channels: UInt16 = 2,
        initialHwLatencyUs: UInt32
    ) throws -> RustRegisteredEndpointHandles {
        return try withLiveHandle { h in
            let assignedSlot: UInt32
            if let existing = outputSlotsByGlobalId[globalId] {
                assignedSlot = existing
            } else {
                let used = Set(outputSlotsByGlobalId.values)
                guard let freeSlot = (Self.firstOutputRenderSlot..<Self.maxAudioEndpoints)
                    .first(where: { !used.contains($0) }) else {
                    throw RustAudioSyncError.invalidArgument("all Rust output endpoint slots exhausted")
                }
                assignedSlot = freeSlot
            }

            var ring: OpaquePointer?
            var ctx: OpaquePointer?
            let status: Int32 = globalId.withCString { cId in
                md_audio_register_local_endpoint(
                    h,
                    assignedSlot,
                    0,
                    sampleRate,
                    channels,
                    initialHwLatencyUs,
                    cId,
                    &ring,
                    &ctx
                )
            }
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_register_local_endpoint", status: status)
            }
            guard let ring, let ctx else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_register_local_endpoint(null_out)", status: status)
            }
            let handles = RustRegisteredEndpointHandles(
                endpointSlot: assignedSlot,
                isInput: false,
                captureRing: ring,
                renderContext: ctx
            )
            registeredHandlesBySlot[assignedSlot] = handles
            outputSlotsByGlobalId[globalId] = assignedSlot
            return handles
        }
    }

    /// 停用并解绑本地输出 Sink 后回收其 Rust 渲染槽位，调用底层 `md_audio_release_local_endpoint`
    /// 安全重置 Rust 侧 `RtRenderState`、双 SPSC 环、`RtEndpointAtomics` 与 `rx_pipelines`。
    /// 必须在对应 AUHAL Sink 已 `detachRustRenderContext()` 且停止后再调用。
    public func releaseOutputEndpointSlot(globalId: String) {
        lock.lock()
        defer { lock.unlock() }
        guard let slot = outputSlotsByGlobalId.removeValue(forKey: globalId) else { return }
        registeredHandlesBySlot.removeValue(forKey: slot)
        if let h = handle, !isShutDown {
            var raw = MdAudioEndpointTelemetry()
            if md_audio_read_endpoint_telemetry(h, slot, &raw) == Int32(MD_OK.rawValue) {
                retiredPlcFrames &+= raw.plc_frames
                retiredLateDrops &+= raw.late_drops
                retiredOverrunDrops &+= raw.overrun_drops
            }
            _ = md_audio_release_local_endpoint(h, slot)
        }
    }

    /// 按槽位号显式释放本地音频端点（同步清理 Swift 映射并调用底层 `md_audio_release_local_endpoint`）。
    public func releaseLocalEndpoint(slot: UInt32) {
        lock.lock()
        defer { lock.unlock() }
        registeredHandlesBySlot.removeValue(forKey: slot)
        let matchingIds = outputSlotsByGlobalId.compactMap { $0.value == slot ? $0.key : nil }
        for gid in matchingIds {
            outputSlotsByGlobalId.removeValue(forKey: gid)
        }
        if let h = handle, !isShutDown {
            var raw = MdAudioEndpointTelemetry()
            if md_audio_read_endpoint_telemetry(h, slot, &raw) == Int32(MD_OK.rawValue) {
                retiredPlcFrames &+= raw.plc_frames
                retiredLateDrops &+= raw.late_drops
                retiredOverrunDrops &+= raw.overrun_drops
            }
            _ = md_audio_release_local_endpoint(h, slot)
        }
    }

    /// 读取指定活跃音频端点槽位的无锁 RT + 网络遥测快照；`slot == UInt32.max` 时聚合全部活跃输出端点（含已退役槽位的单调累计 PLC/LateDrop）。
    public func readEndpointTelemetry(slot: UInt32 = UInt32.max) -> RustAudioEndpointTelemetry? {
        lock.lock()
        defer { lock.unlock() }
        guard let h = handle, !isShutDown else { return nil }
        var raw = MdAudioEndpointTelemetry()
        let status = md_audio_read_endpoint_telemetry(h, slot, &raw)
        guard status == Int32(MD_OK.rawValue) else { return nil }
        let includeRetired = (slot == UInt32.max)
        return RustAudioEndpointTelemetry(
            renderedFrames: raw.rendered_frames,
            underrunCallbacks: raw.underrun_callbacks,
            plcFrames: raw.plc_frames &+ (includeRetired ? retiredPlcFrames : 0),
            lateDrops: raw.late_drops &+ (includeRetired ? retiredLateDrops : 0),
            overrunDrops: raw.overrun_drops &+ (includeRetired ? retiredOverrunDrops : 0),
            remoteEnqueueRejects: raw.remote_enqueue_rejects,
            jitterUs: raw.jitter_us,
            netP99Us: raw.net_p99_us,
            syncErrorUs: raw.sync_error_us,
            activeBufferedFrames: raw.active_buffered_frames,
            rxPackets: raw.rx_packets,
            lostPackets: raw.lost_packets
        )
    }

    public func outputSlot(forGlobalId globalId: String) -> UInt32? {
        lock.lock()
        defer { lock.unlock() }
        return outputSlotsByGlobalId[globalId]
    }

    public func registeredHandles(forSlot slot: UInt32) -> RustRegisteredEndpointHandles? {
        lock.lock()
        defer { lock.unlock() }
        return registeredHandlesBySlot[slot]
    }

    /// 更新指定端点的硬件管线延迟（微秒）。
    public func updateEndpointLatency(slot: UInt32, hwLatencyUs: UInt32) throws {
        try withLiveHandle { h in
            let status = md_audio_update_endpoint_latency(h, slot, hwLatencyUs)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_update_endpoint_latency", status: status)
            }
        }
    }

    /// 探测 CoreAudio 设备当前硬件延迟并同步刷新到 Rust 运行时。
    @discardableResult
    public func probeAndUpdateEndpointLatency(
        slot: UInt32,
        deviceId: AudioDeviceID,
        isInput: Bool
    ) throws -> CoreAudioLatencyMeasurement {
        let measurement = CoreAudioLatencyProbe.probe(deviceId: deviceId, isInput: isInput)
        try updateEndpointLatency(slot: slot, hwLatencyUs: measurement.totalLatencyUs)
        return measurement
    }

    // MARK: Non-RT Pump & Remote Packet Ingestion

    /// 泵线程服务（非 RT）：排空 `sourceSlot` 采集环，喂入本地同步延迟环 `localRenderSlot`（消除本机抢跑回声），
    /// 并输出完整 `MDA2` 数据报写入 `outMda2Buffer`，返回写入字节数。
    /// 传入 `localRenderSlot = nil` 时仅生成 `MDA2` 而不喂入本地渲染环。
    @discardableResult
    public func pumpLocalCapture(
        sourceSlot: UInt32,
        localRenderSlot: UInt32?,
        outMda2Buffer: UnsafeMutableBufferPointer<UInt8>
    ) throws -> Int {
        try withLiveHandle { h in
            var writtenLen: Int = 0
            let renderSlot = localRenderSlot ?? Self.disabledLocalRenderSlot
            let status = md_audio_pump_local_capture(
                h,
                sourceSlot,
                renderSlot,
                outMda2Buffer.baseAddress,
                outMda2Buffer.count,
                &writtenLen
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_pump_local_capture", status: status)
            }
            return writtenLen
        }
    }

    /// 便捷版本：自动使用可复用 `[UInt8]` 缓冲调用 `md_audio_pump_local_capture`，返回写入字节数。
    @discardableResult
    public func pumpLocalCapture(
        sourceSlot: UInt32,
        localRenderSlot: UInt32?,
        outMda2Buffer: inout [UInt8]
    ) throws -> Int {
        try outMda2Buffer.withUnsafeMutableBufferPointer { buf in
            try pumpLocalCapture(
                sourceSlot: sourceSlot,
                localRenderSlot: localRenderSlot,
                outMda2Buffer: buf
            )
        }
    }

    /// Batch lengths come from the encoder, including variable-size Opus frames.
    func pumpSystemDatagrams(localRenderSlotMask: UInt32, scratch: inout [UInt8],
                             lengths: inout [UInt16]) throws -> [Data] {
        try withLiveHandle { h in
            var count = 0, total = 0
            return try scratch.withUnsafeMutableBufferPointer { bytes in
                let status = lengths.withUnsafeMutableBufferPointer { sizes in
                    md_audio_pump_local_capture_packets_fanout(h, Self.systemCaptureSlot, localRenderSlotMask,
                        bytes.baseAddress, bytes.count, sizes.baseAddress, sizes.count, &count, &total)
                }
                guard status == Int32(MD_OK.rawValue), count <= lengths.count, total <= bytes.count else {
                    throw RustAudioSyncError.ffiError(operation: "pumpSystemDatagrams", status: status)
                }
                var result: [Data] = []
                result.reserveCapacity(count)
                var offset = 0
                for length in lengths.prefix(count) {
                    let n = Int(length)
                    guard n >= 40, offset + n <= total, let base = bytes.baseAddress else {
                        throw RustAudioSyncError.invalidArgument("Invalid audio packet boundaries")
                    }
                    result.append(Data(bytes: base.advanced(by: offset), count: n))
                    offset += n
                }
                return result
            }
        }
    }

    /// 多输出扇出泵线程服务（非 RT）：通过 16 位 `localRenderSlotMask` 将本机采集同步扇出至所有已路由的本地
    /// `LocalSyncDelayLine`（共享 `max(L_hw_i) + margin` 或 `D_group` 目标时标，杜绝多扬声器第二路无声与自回声拒收），
    /// 并输出完整 `MDA2` 数据报写入 `outMda2Buffer`，返回写入字节数。
    @discardableResult
    public func pumpLocalCaptureFanout(
        sourceSlot: UInt32,
        localRenderSlotMask: UInt32,
        outMda2Buffer: UnsafeMutableBufferPointer<UInt8>
    ) throws -> Int {
        try withLiveHandle { h in
            var writtenLen: Int = 0
            let status = md_audio_pump_local_capture_fanout(
                h,
                sourceSlot,
                localRenderSlotMask,
                outMda2Buffer.baseAddress,
                outMda2Buffer.count,
                &writtenLen
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_pump_local_capture_fanout", status: status)
            }
            return writtenLen
        }
    }

    @discardableResult
    public func pumpLocalCaptureFanout(
        sourceSlot: UInt32,
        localRenderSlotMask: UInt32,
        outMda2Buffer: inout [UInt8]
    ) throws -> Int {
        try outMda2Buffer.withUnsafeMutableBufferPointer { buf in
            try pumpLocalCaptureFanout(
                sourceSlot: sourceSlot,
                localRenderSlotMask: localRenderSlotMask,
                outMda2Buffer: buf
            )
        }
    }

    /// 批量泵线程服务（非 RT）：排空 `sourceSlot` 采集环、同步喂入 `localRenderSlot` 延迟环，
    /// 并按 `out_packet_lens[0..<packetCount]` 精准切分返回所有 `PCM16LE` 与变长 `Opus` `MDA2` 数据报。
    public func pumpLocalCapturePackets(
        sourceSlot: UInt32,
        localRenderSlot: UInt32 = RustAudioSyncRuntime.disabledLocalRenderSlot,
        maxBytes: Int = 16_384,
        maxPackets: Int = 32
    ) throws -> [Data] {
        guard maxBytes >= 0, maxPackets >= 0 else {
            throw RustAudioSyncError.invalidArgument("maxBytes and maxPackets must be non-negative")
        }
        return try withLiveHandle { h in
            var outBuf = [UInt8](repeating: 0, count: maxBytes)
            var packetLens = [UInt16](repeating: 0, count: maxPackets)
            var packetCount: Int = 0
            var totalBytes: Int = 0
            let status: Int32 = outBuf.withUnsafeMutableBufferPointer { bufPtr in
                packetLens.withUnsafeMutableBufferPointer { lensPtr in
                    md_audio_pump_local_capture_packets(
                        h,
                        sourceSlot,
                        localRenderSlot,
                        maxBytes == 0 ? nil : bufPtr.baseAddress,
                        maxBytes,
                        maxPackets == 0 ? nil : lensPtr.baseAddress,
                        maxPackets,
                        &packetCount,
                        &totalBytes
                    )
                }
            }
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(
                    operation: "md_audio_pump_local_capture_packets",
                    status: status
                )
            }
            guard packetCount > 0 else {
                return []
            }
            let safeCount = min(packetCount, maxPackets)
            let safeTotal = min(totalBytes, maxBytes)
            var packets: [Data] = []
            packets.reserveCapacity(safeCount)
            var offset = 0
            try outBuf.withUnsafeBufferPointer { bufPtr in
                guard let base = bufPtr.baseAddress else { return }
                for i in 0..<safeCount {
                    let pktLen = Int(packetLens[i])
                    guard pktLen > 0, offset + pktLen <= safeTotal else {
                        throw RustAudioSyncError.ffiError(
                            operation: "md_audio_pump_local_capture_packets(invalid_packet_len)",
                            status: Int32(MD_ERR_PROTO.rawValue)
                        )
                    }
                    packets.append(Data(bytes: base.advanced(by: offset), count: pktLen))
                    offset += pktLen
                }
            }
            return packets
        }
    }

    /// 启用或禁用自适应 5 ms CELT Opus 弱网回退，并同步更新快照中的 `CAP_AUDIO_CODEC_OPUS` (Bit 8)。
    public func setOpusFallbackEnabled(_ enabled: Bool) throws {
        try withLiveHandle { h in
            let status = md_audio_set_opus_fallback_enabled(h, enabled ? 1 : 0)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(
                    operation: "md_audio_set_opus_fallback_enabled",
                    status: status
                )
            }
        }
    }

    /// 上报对端音频网络遥测（丢包率千分比与抖动微秒），返回当前生效的 codecId（`0=PCM16LE`, `1=Opus`）。
    @discardableResult
    public func reportPeerNetFeedback(
        sourceSlot: UInt32,
        peerCapOpus: Bool,
        lossPermille: UInt32,
        jitterUs: UInt32,
        nowMonoUs: Int64
    ) throws -> UInt8 {
        try withLiveHandle { h in
            var activeCodec: UInt8 = 0
            let status = md_audio_report_peer_net_feedback(
                h,
                sourceSlot,
                peerCapOpus ? 1 : 0,
                lossPermille,
                jitterUs,
                nowMonoUs,
                &activeCodec
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(
                    operation: "md_audio_report_peer_net_feedback",
                    status: status
                )
            }
            return activeCodec
        }
    }

    /// 网络接收线程服务（非 RT）：将已鉴权/解密的 `MDA2` 或 legacy `MDA1` 数据报喂入目标渲染槽远端无锁环。
    public func ingestRemotePacket(
        renderSlot: UInt32,
        bytes: Data,
        nowMonoUs: Int64? = nil
    ) throws {
        guard !bytes.isEmpty else {
            throw RustAudioSyncError.invalidArgument("empty remote packet")
        }
        let monoUs = nowMonoUs ?? Self.currentMonoMicros()
        try bytes.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.bindMemory(to: UInt8.self).baseAddress else {
                throw RustAudioSyncError.invalidArgument("nil remote packet pointer")
            }
            try withLiveHandle { h in
                let status = md_audio_ingest_remote_packet(
                    h,
                    renderSlot,
                    base,
                    rawBuf.count,
                    monoUs
                )
                guard status == Int32(MD_OK.rawValue) else {
                    throw RustAudioSyncError.ffiError(operation: "md_audio_ingest_remote_packet", status: status)
                }
            }
        }
    }

    public func ingestRemotePacket(
        renderSlot: UInt32,
        bytes: UnsafeBufferPointer<UInt8>,
        nowMonoUs: Int64? = nil
    ) throws {
        guard let base = bytes.baseAddress, bytes.count > 0 else {
            throw RustAudioSyncError.invalidArgument("empty remote packet buffer")
        }
        let monoUs = nowMonoUs ?? Self.currentMonoMicros()
        try withLiveHandle { h in
            let status = md_audio_ingest_remote_packet(
                h,
                renderSlot,
                base,
                bytes.count,
                monoUs
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_ingest_remote_packet", status: status)
            }
        }
    }

    // MARK: Route Gain & Sync Group Control

    /// 设置级联增益 `EffectiveGain(H -> O) = !muted(H) * !muted(O) * Vol(H) * Vol(O)` 与硬件音量控制标志。
    public func setRouteGain(
        sourceHostShortId: UInt32,
        endpointSlot: UInt32,
        hostVolPct: UInt8,
        hostMuted: Bool,
        outVolPct: UInt8,
        outMuted: Bool,
        hwVolControlled: Bool
    ) throws {
        try withLiveHandle { h in
            let status = md_audio_set_route_gain(
                h,
                sourceHostShortId,
                endpointSlot,
                min(100, hostVolPct),
                hostMuted ? 1 : 0,
                min(100, outVolPct),
                outMuted ? 1 : 0,
                hwVolControlled ? 1 : 0
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_set_route_gain", status: status)
            }
        }
    }

    /// 配置多端同步组（活跃输出数、最大远端预算 µs、是否含 Wi-Fi 链路）。
    public func setSyncGroup(
        activeOutputCount: UInt32,
        maxRemoteBudgetUs: UInt32,
        isWifi: Bool
    ) throws {
        try withLiveHandle { h in
            let status = md_audio_set_sync_group(
                h,
                activeOutputCount,
                maxRemoteBudgetUs,
                isWifi ? 1 : 0
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_set_sync_group", status: status)
            }
        }
    }

    // MARK: Manual Acoustic Offset & 20 ms Log-Chirp Calibration

    /// 设置用户手动声学延迟微调（毫秒，自动限幅至 ±250 ms）。
    public func setUserAcousticOffsetMs(endpointSlot: UInt32, offsetMs: Double) throws {
        let clampedMs = max(-250.0, min(250.0, offsetMs.isFinite ? offsetMs : 0.0))
        let offsetUs = Int32((clampedMs * 1_000.0).rounded())
        try setUserAcousticOffsetUs(endpointSlot: endpointSlot, offsetUs: offsetUs)
    }

    /// 设置用户手动声学延迟微调（微秒，自动限幅至 ±250,000 µs）。
    public func setUserAcousticOffsetUs(endpointSlot: UInt32, offsetUs: Int32) throws {
        let clamped = max(-250_000, min(250_000, offsetUs))
        try withLiveHandle { h in
            let status = md_audio_set_endpoint_user_offset_us(h, endpointSlot, clamped)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_set_endpoint_user_offset_us", status: status)
            }
        }
    }

    /// 在指定输出端点上启动一次 20 ms Log-Chirp 声学延迟自动标定。
    public func startChirpCalibration(renderSlot: UInt32) throws {
        try withLiveHandle { h in
            let status = md_audio_start_chirp_calibration(h, renderSlot)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_start_chirp_calibration", status: status)
            }
        }
    }

    /// 喂入单声道麦克风 Float32 样本用于正在进行的 Log-Chirp 标定。
    public func feedCalibrationCapture(samples: [Float], captureMonoUs: Int64) throws {
        try samples.withUnsafeBufferPointer { buf in
            try feedCalibrationCapture(
                samples: buf.baseAddress,
                frameCount: buf.count,
                captureMonoUs: captureMonoUs
            )
        }
    }

    public func feedCalibrationCapture(
        samples: UnsafePointer<Float>?,
        frameCount: Int,
        captureMonoUs: Int64
    ) throws {
        guard frameCount >= 0 else {
            throw RustAudioSyncError.invalidArgument("negative frameCount")
        }
        try withLiveHandle { h in
            let status = md_audio_feed_calibration_capture(
                h,
                samples,
                UInt32(frameCount),
                captureMonoUs
            )
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_audio_feed_calibration_capture", status: status)
            }
        }
    }

    /// 轮询 Log-Chirp 标定结果（进行中 / 成功含 `delayUs` 与 `snrDb` / 失败）。
    public func pollCalibrationResult() -> RustCalibrationPollResult {
        lock.lock()
        guard let h = handle, !isShutDown else {
            lock.unlock()
            return .failed
        }
        var delayUs: Int32 = 0
        var snrDb: Float = 0.0
        let rc = md_audio_poll_calibration_result(h, &delayUs, &snrDb)
        lock.unlock()

        if rc > 0 {
            return .completed(delayUs: delayUs, snrDb: snrDb)
        } else if rc == 0 {
            return .inProgress
        } else {
            return .failed
        }
    }

    // MARK: M2 Unified Clock & Legacy Crypto Bridges

    /// 喂入一组完整的 4 时间戳时钟探测样本（`t1..t4`，单位微秒）。
    public func feedClockProbe(
        t1: Int64,
        t2: Int64,
        t3: Int64,
        t4: Int64,
        nowMonoUs: Int64? = nil
    ) throws {
        let nowUs = nowMonoUs ?? Self.currentMonoMicros()
        try withLiveHandle { h in
            let status = md_clock_feed_probe(h, t1, t2, t3, t4, nowUs)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_clock_feed_probe", status: status)
            }
        }
    }

    /// 读取当前 M2 统一时间与不确定度上界（微秒）。
    public func nowUnifiedUs() throws -> (unifiedUs: Int64, uncertaintyUs: UInt32) {
        try withLiveHandle { h in
            var unified: Int64 = 0
            var uncertainty: UInt32 = 0
            let status = md_clock_now_unified_us(h, &unified, &uncertainty)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_clock_now_unified_us", status: status)
            }
            return (unified, uncertainty)
        }
    }

    /// 编码 37 字节 `MDC1` 时钟探针数据报（`t2 == 0 && t3 == 0` 为 `PING`，否则为 `PONG`）。
    public func encodeMdc1Probe(
        dstShortId: UInt32,
        t1: Int64,
        t2: Int64 = 0,
        t3: Int64 = 0,
        hmacKey: Data
    ) throws -> Data {
        try withLiveHandle { h in
            var out = [UInt8](repeating: 0, count: Self.mdc1ProbeByteLength)
            let status: Int32 = hmacKey.withUnsafeBytes { keyRaw in
                let keyPtr = keyRaw.bindMemory(to: UInt8.self).baseAddress
                return out.withUnsafeMutableBufferPointer { outBuf in
                    md_clock_encode_mdc1_probe(
                        h,
                        dstShortId,
                        t1,
                        t2,
                        t3,
                        keyPtr,
                        keyRaw.count,
                        outBuf.baseAddress
                    )
                }
            }
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_clock_encode_mdc1_probe", status: status)
            }
            return Data(out)
        }
    }

    /// 调用 Rust 计算 legacy `MDA1` 64 位大端 HMAC-SHA256 截断认证标签（与 Swift `AudioMediaWireCodec.computeAuthTag64` 逐字节一致）。
    public static func computeLegacyMda1Tag64(
        key: Data,
        headerPrefix24: Data,
        payload: Data
    ) throws -> UInt64 {
        guard headerPrefix24.count == 24 else {
            throw RustAudioSyncError.invalidArgument("headerPrefix24 must be exactly 24 bytes, got \(headerPrefix24.count)")
        }
        var tagBytes = [UInt8](repeating: 0, count: 8)
        let status: Int32 = key.withUnsafeBytes { keyRaw in
            headerPrefix24.withUnsafeBytes { hdrRaw in
                payload.withUnsafeBytes { payRaw in
                    tagBytes.withUnsafeMutableBufferPointer { tagBuf in
                        md_crypto_compute_mda1_tag64(
                            keyRaw.bindMemory(to: UInt8.self).baseAddress,
                            keyRaw.count,
                            hdrRaw.bindMemory(to: UInt8.self).baseAddress,
                            payRaw.bindMemory(to: UInt8.self).baseAddress,
                            payRaw.count,
                            tagBuf.baseAddress
                        )
                    }
                }
            }
        }
        guard status == Int32(MD_OK.rawValue) else {
            throw RustAudioSyncError.ffiError(operation: "md_crypto_compute_mda1_tag64", status: status)
        }
        var tag64: UInt64 = 0
        for b in tagBytes {
            tag64 = (tag64 << 8) | UInt64(b)
        }
        return tag64
    }

    /// 读取不可变 POD 快照（供遥测/诊断检查）。
    public func readSnapshotPod() throws -> MdCoreSnapshotPod {
        try withLiveHandle { h in
            var pod = MdCoreSnapshotPod()
            let status = md_core_read_snapshot_pod(h, &pod)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_core_read_snapshot_pod", status: status)
            }
            return pod
        }
    }

    /// 读取 UTF-8 JSON 快照（`sinceGen != 0 && sinceGen == currentGen` 时返回 `nil`）。
    public func readSnapshotJson(sinceGen: UInt64 = 0) throws -> String? {
        try withLiveHandle { h in
            var slice = MdByteSlice(ptr: nil, len: 0, cap: 0)
            let status = md_core_read_snapshot_json(h, sinceGen, &slice)
            guard status == Int32(MD_OK.rawValue) else {
                throw RustAudioSyncError.ffiError(operation: "md_core_read_snapshot_json", status: status)
            }
            defer { md_core_free_slice(slice) }
            guard let ptr = slice.ptr, slice.len > 0 else {
                return nil
            }
            let bytes = UnsafeBufferPointer(start: ptr, count: slice.len)
            return String(decoding: bytes, as: UTF8.self)
        }
    }

    /// 按 40B 头 + PCM16LE 载荷长度切分 `pumpLocalCapture` 连续输出的多个 `MDA2` 数据报。
    /// 当 `codecId == 1`（变长 Opus 5ms CELT）时，将 `base[offset..<limit]` 作为单帧数据报提取并结束循环，兼容既有单包模式。
    public static func splitMda2Datagrams(from buffer: UnsafeBufferPointer<UInt8>, length: Int) -> [Data] {
        guard let base = buffer.baseAddress, length > 0 else { return [] }
        let limit = min(length, buffer.count)
        var packets: [Data] = []
        var offset = 0
        // MDA2 header is 40 bytes: magic(4) ver_flags_codec(1) stream_kind(1) frame_samples_be16(2) ...
        while offset + 40 <= limit {
            guard base[offset] == 0x4D,
                  base[offset + 1] == 0x44,
                  base[offset + 2] == 0x41,
                  base[offset + 3] == 0x32 else {
                break
            }
            let vfc = base[offset + 4]
            let codecId = vfc & 0x03
            if codecId == 1 {
                packets.append(Data(bytes: base.advanced(by: offset), count: limit - offset))
                break
            }
            let isDtx = ((vfc >> 5) & 0x01) != 0
            let channels = Int((vfc >> 2) & 0x03)
            let frameSamples = (Int(base[offset + 6]) << 8) | Int(base[offset + 7])
            let payloadLen = isDtx ? 0 : (frameSamples * max(1, channels) * 2)
            let packetLen = 40 + payloadLen
            guard offset + packetLen <= limit else { break }
            packets.append(Data(bytes: base.advanced(by: offset), count: packetLen))
            offset += packetLen
        }
        return packets
    }

    /// 便捷主机单调微秒时钟（与 RT 热路径和 Rust `OsMonotonicClock` 同源）。
    public static func currentMonoMicros() -> Int64 {
        let tb = cachedTimebase
        return rustRtNowMonotonicMicros(numer: tb.numer, denom: tb.denom)
    }

    private static let cachedTimebase: (numer: UInt32, denom: UInt32) = rustRtQueryMachTimebase()
}
