import AudioToolbox
import CoreAudio
import Darwin
import Foundation

/// 系统默认音频输出设备的传输通道分类。
/// 仅显示器传输通道（HDMI / DisplayPort / Thunderbolt）属于外接显示器音频，
/// 其余（蓝牙/耳机/USB 声卡/内置扬声器/虚拟设备/未知）均视为非显示器音频。
public enum AudioOutputTransportCategory: String, Codable, Equatable, Sendable {
    case hdmi
    case displayPort
    case thunderbolt
    case bluetooth
    case usb
    case builtIn
    case virtual
    case unknown

    public var isExternalDisplayAudio: Bool {
        switch self {
        case .hdmi, .displayPort, .thunderbolt:
            return true
        case .bluetooth, .usb, .builtIn, .virtual, .unknown:
            return false
        }
    }
}

/// 当前系统默认音频输出设备的只读快照信息。
public struct AudioOutputDeviceInfo: Equatable, Sendable {
    public let deviceId: UInt32
    public let name: String
    public let transport: AudioOutputTransportCategory

    public init(deviceId: UInt32, name: String, transport: AudioOutputTransportCategory) {
        self.deviceId = deviceId
        self.name = name
        self.transport = transport
    }

    public var isExternalDisplayAudio: Bool {
        transport.isExternalDisplayAudio
    }
}

/// 外接显示器音量键路由策略模式。
public enum AudioVolumeRoutingMode: String, Codable, Equatable, Sendable {
    /// 默认策略：仅当系统默认音频输出为外接显示器音频（HDMI/DP/Thunderbolt）时接管音量键。
    case followActiveOutputDevice
    /// 强制策略：忽略当前默认音频输出设备，只要光标在外接屏且支持音量控制即接管。
    case alwaysControlCursorMonitor
}

/// 纯函数智能音频路由策略与 CoreAudio 传输类型映射（零硬件依赖，便于单测）。
public struct AudioRoutingPolicy {
    public static func shouldCaptureExternalMonitorVolume(
        mode: AudioVolumeRoutingMode,
        activeOutput: AudioOutputDeviceInfo?,
        cursorOnExternalMonitor: Bool,
        monitorSupportsVolume: Bool
    ) -> Bool {
        guard cursorOnExternalMonitor, monitorSupportsVolume else {
            return false
        }

        switch mode {
        case .alwaysControlCursorMonitor:
            return true
        case .followActiveOutputDevice:
            return activeOutput?.transport.isExternalDisplayAudio ?? false
        }
    }

    public static func classifyTransportType(_ rawTransport: UInt32) -> AudioOutputTransportCategory {
        switch rawTransport {
        case kAudioDeviceTransportTypeHDMI:
            return .hdmi
        case kAudioDeviceTransportTypeDisplayPort:
            return .displayPort
        case kAudioDeviceTransportTypeThunderbolt:
            return .thunderbolt
        case kAudioDeviceTransportTypeBluetooth,
             kAudioDeviceTransportTypeBluetoothLE:
            return .bluetooth
        case kAudioDeviceTransportTypeUSB:
            return .usb
        case kAudioDeviceTransportTypeBuiltIn:
            return .builtIn
        case kAudioDeviceTransportTypeVirtual,
             kAudioDeviceTransportTypeAggregate:
            return .virtual
        default:
            return .unknown
        }
    }
}

// MARK: - Full Audio Endpoint Snapshot & Precise Headphone Classifier (§4.4)

/// 全量本地 CoreAudio 音频端点快照（输入/输出、传输方式、数据源、硬件音量与虚拟设备标识）。
public struct LocalAudioEndpointSnapshot: Equatable, Sendable {
    public let deviceId: AudioDeviceID
    public let deviceUid: String
    public let name: String
    public let isInput: Bool
    public let isOutput: Bool
    public let transport: AudioOutputTransportCategory
    public let dataSourceCode: UInt32?
    public let inputChannelCount: Int
    public let outputChannelCount: Int
    public let channelCount: Int
    public let nominalSampleRate: Double
    public let supportsHardwareVolume: Bool
    public let volumePercent: Int
    public let isMuted: Bool
    public let isVirtualLoopback: Bool
    public let isPrivateAggregate: Bool
    public let supportsHardwareInputVolume: Bool
    public let supportsHardwareInputMute: Bool
    public let inputVolumePercent: Int
    public let isInputMuted: Bool

    public init(
        deviceId: AudioDeviceID,
        deviceUid: String,
        name: String,
        isInput: Bool,
        isOutput: Bool,
        transport: AudioOutputTransportCategory,
        dataSourceCode: UInt32? = nil,
        inputChannelCount: Int? = nil,
        outputChannelCount: Int? = nil,
        channelCount: Int = 2,
        nominalSampleRate: Double = 48_000.0,
        supportsHardwareVolume: Bool = false,
        volumePercent: Int = 100,
        isMuted: Bool = false,
        isVirtualLoopback: Bool? = nil,
        isPrivateAggregate: Bool? = nil,
        supportsHardwareInputVolume: Bool = false,
        supportsHardwareInputMute: Bool = false,
        inputVolumePercent: Int = 100,
        isInputMuted: Bool = false
    ) {
        self.deviceId = deviceId
        self.deviceUid = deviceUid
        self.name = name
        self.isInput = isInput
        self.isOutput = isOutput
        self.transport = transport
        self.dataSourceCode = dataSourceCode
        self.inputChannelCount = inputChannelCount ?? (isInput ? max(1, channelCount) : 0)
        self.outputChannelCount = outputChannelCount ?? (isOutput ? max(1, channelCount) : 0)
        self.channelCount = channelCount
        self.nominalSampleRate = nominalSampleRate
        self.supportsHardwareVolume = supportsHardwareVolume
        self.volumePercent = max(0, min(100, volumePercent))
        self.isMuted = isMuted
        self.isVirtualLoopback = isVirtualLoopback
            ?? AudioEndpointClassifier.isVirtualLoopbackDevice(name: name, deviceUid: deviceUid, transport: transport)
        self.isPrivateAggregate = isPrivateAggregate
            ?? AudioEndpointClassifier.isPrivateAggregateDevice(name: name, deviceUid: deviceUid)
        self.supportsHardwareInputVolume = supportsHardwareInputVolume
        self.supportsHardwareInputMute = supportsHardwareInputMute
        self.inputVolumePercent = max(0, min(100, inputVolumePercent))
        self.isInputMuted = isInputMuted
    }

    public var isFilteredFromStandardCatalog: Bool {
        isVirtualLoopback || isPrivateAggregate
    }

    public var inputKind: AudioEndpointKind? {
        guard isInput, !isFilteredFromStandardCatalog else { return nil }
        return AudioEndpointClassifier.classifyEndpointKind(
            name: name,
            transport: transport,
            isInput: true,
            dataSourceCode: dataSourceCode
        )
    }

    public var outputKind: AudioEndpointKind? {
        guard isOutput, !isFilteredFromStandardCatalog else { return nil }
        return AudioEndpointClassifier.classifyEndpointKind(
            name: name,
            transport: transport,
            isInput: false,
            dataSourceCode: dataSourceCode
        )
    }

    public var isPersonalHeadphoneOutput: Bool {
        outputKind?.isPersonalHeadphoneOutput ?? false
    }

    public var recommendedOutputGainMode: OutputGainControlMode {
        if supportsHardwareVolume {
            return .osEndpointHardware
        }
        return .pureSoftwareDigital
    }

    public func toEndpointDescriptors(
        hostId: String,
        hostShortName: String,
        linkedDisplayKey: String? = nil,
        physicalDisplayKey: String? = nil
    ) -> (mic: AudioEndpointDescriptor?, output: AudioEndpointDescriptor?) {
        guard !isFilteredFromStandardCatalog else { return (nil, nil) }

        let micDesc: AudioEndpointDescriptor? = inputKind.map { kind in
            AudioEndpointDescriptor(
                hostId: hostId,
                hostShortName: hostShortName,
                platformUid: deviceUid,
                displayName: name,
                isInput: true,
                kind: kind,
                gainMode: .pureSoftwareDigital,
                linkedDisplayKey: nil,
                physicalDisplayKey: nil,
                isOnline: true,
                isSuspendedByDisconnect: false
            )
        }

        let outDesc: AudioEndpointDescriptor? = outputKind.map { kind in
            AudioEndpointDescriptor(
                hostId: hostId,
                hostShortName: hostShortName,
                platformUid: deviceUid,
                displayName: name,
                isInput: false,
                kind: kind,
                gainMode: recommendedOutputGainMode,
                linkedDisplayKey: kind == .displaySpeaker ? linkedDisplayKey : nil,
                physicalDisplayKey: kind == .displaySpeaker ? physicalDisplayKey : nil,
                isOnline: true,
                isSuspendedByDisconnect: false
            )
        }

        return (micDesc, outDesc)
    }
}

/// 精确耳机/扬声器/麦克风分类器与虚拟环回设备识别器（§4.4，纯函数零硬件依赖）。
public enum AudioEndpointClassifier {
    /// CoreAudio 3.5mm 有线耳机孔数据源 FourCC `'hdpn'` (`0x6864706E`)。
    public static let headphoneDataSourceCode: UInt32 = 0x6864_706E

    private static let bluetoothHeadphoneKeywords: [String] = [
        "airpods",
        "headphones",
        "headphone",
        "headset",
        "buds",
        "beats",
        "wh-",
        "wf-",
        "earpods",
    ]

    private static let usbHeadphoneKeywords: [String] = [
        "headset",
        "headphone",
    ]

    private static let virtualLoopbackKeywords: [String] = [
        "blackhole",
        "vb-cable",
        "vbcable",
        "vb-audio",
        "cable input",
        "cable output",
        "existentialaudio",
        "soundflower",
        "midisplay virtual",
        "midisplay virtual mic",
    ]

    private static let privateAggregateKeywords: [String] = [
        "com.midisplay.tap.aggregate",
        "midisplay system audio tap",
        "midisplay tap aggregate",
    ]

    /// 按 §4.4 规则精确分类音频端点类型。
    public static func classifyEndpointKind(
        name: String,
        transport: AudioOutputTransportCategory,
        isInput: Bool,
        dataSourceCode: UInt32? = nil
    ) -> AudioEndpointKind {
        let lower = name.lowercased()

        // 1. 蓝牙耳机/耳麦（AirPods / Headphones / Headset / Buds / Beats / WH- / WF- / EarPods）
        if transport == .bluetooth,
           bluetoothHeadphoneKeywords.contains(where: { lower.contains($0) }) {
            return isInput ? .headsetMic : .headphones
        }

        // 2. 内置声卡 3.5mm 耳机孔（dataSource == 'hdpn' / 0x6864706E）
        if transport == .builtIn, dataSourceCode == headphoneDataSourceCode {
            return isInput ? .headsetMic : .headphones
        }

        // 3. USB 头戴式耳机/耳麦
        if transport == .usb,
           usbHeadphoneKeywords.contains(where: { lower.contains($0) }) {
            return isInput ? .headsetMic : .headphones
        }

        // 4. HDMI / DisplayPort / Thunderbolt 显示器扬声器
        if !isInput, transport.isExternalDisplayAudio {
            return .displaySpeaker
        }

        // 5. 内置声卡扬声器 / 内置麦克风
        if transport == .builtIn {
            return isInput ? .builtInMic : .builtInSpeaker
        }

        // 6. 其余 USB / 外置声卡 / 蓝牙音箱 / 未知外置设备
        return isInput ? .externalMic : .externalSpeaker
    }

    /// 识别 BlackHole / VB-Cable 等虚拟环回桥接设备（供虚拟麦桥接器与 macOS 13 降级采集使用，不污染普通发声/麦克风清单）。
    public static func isVirtualLoopbackDevice(
        name: String,
        deviceUid: String,
        transport: AudioOutputTransportCategory
    ) -> Bool {
        let combined = "\(name.lowercased()) \(deviceUid.lowercased())"
        if virtualLoopbackKeywords.contains(where: { combined.contains($0) }) {
            return true
        }
        return transport == .virtual && combined.contains("loopback")
    }

    /// 识别 MiDisplay 自身创建的私有 ProcessTap 聚合设备。
    public static func isPrivateAggregateDevice(name: String, deviceUid: String) -> Bool {
        let combined = "\(name.lowercased()) \(deviceUid.lowercased())"
        return privateAggregateKeywords.contains(where: { combined.contains($0) })
    }
}

// MARK: - 250ms Self-Write Echo Suppression Guard (§3.3)

/// 主动写硬件音量/静音后的回声抑制令牌。
/// 默认窗口 `250ms / 2%`；蓝牙设备自动放宽至 `650ms / 8%` 并支持解静音过渡期 `250ms` 旧音量容错，
/// 消除蓝牙 A2DP/AVRCP 异步量化回弹引发的静音自锁与回声震荡。
public final class SelfWriteEchoGuard: @unchecked Sendable {
    public static let defaultWindowMs: Int64 = 250
    public static let defaultTolerancePercent: Int = 2
    public static let bluetoothWindowMs: Int64 = 650
    public static let bluetoothTolerancePercent: Int = 8
    public static let unmuteTransitionWindowMs: Int64 = 250

    private struct Token {
        let targetVolumePercent: Int?
        let targetMuted: Bool?
        let tolerancePercent: Int
        let expireAtMs: Int64
        let priorVolumePercent: Int?
        let priorVolumeExpireAtMs: Int64
    }

    public let windowMs: Int64
    public let tolerancePercent: Int

    private let lock = NSLock()
    private var tokensByDeviceUid: [String: Token] = [:]

    public init(
        windowMs: Int64 = SelfWriteEchoGuard.defaultWindowMs,
        tolerancePercent: Int = SelfWriteEchoGuard.defaultTolerancePercent
    ) {
        self.windowMs = max(1, windowMs)
        self.tolerancePercent = max(0, tolerancePercent)
    }

    public static func currentMonotonicMs() -> Int64 {
        Int64(DispatchTime.now().uptimeNanoseconds / 1_000_000)
    }

    public func recordSelfWrite(
        deviceUid: String,
        targetVolumePercent: Int?,
        targetMuted: Bool? = nil,
        windowMs: Int64? = nil,
        tolerancePercent: Int? = nil,
        priorVolumePercent: Int? = nil,
        nowMs: Int64? = nil
    ) {
        let now = nowMs ?? Self.currentMonotonicMs()
        let clampedVol = targetVolumePercent.map { max(0, min(100, $0)) }
        let clampedPrior = priorVolumePercent.map { max(0, min(100, $0)) }
        lock.lock()
        let existing = tokensByDeviceUid[deviceUid]
        let unexpired = existing.flatMap { now <= $0.expireAtMs ? $0 : nil }
        let muteReversed = (targetMuted != nil && unexpired?.targetMuted != nil && targetMuted != unexpired?.targetMuted)
        let effWin = max(1, windowMs ?? self.windowMs)
        let effTol = max(0, tolerancePercent ?? unexpired?.tolerancePercent ?? self.tolerancePercent)
        let mergedVol = clampedVol ?? (muteReversed ? nil : unexpired?.targetVolumePercent)
        let mergedMute = targetMuted ?? unexpired?.targetMuted
        let expireAt = max(unexpired?.expireAtMs ?? Int64.min, now &+ effWin)

        let resolvedPriorVol: Int?
        let resolvedPriorExpireAt: Int64
        if let clampedPrior {
            resolvedPriorVol = clampedPrior
            resolvedPriorExpireAt = now &+ Self.unmuteTransitionWindowMs
        } else if !muteReversed,
                  let unexpired,
                  let oldPrior = unexpired.priorVolumePercent,
                  now <= unexpired.priorVolumeExpireAtMs {
            resolvedPriorVol = oldPrior
            resolvedPriorExpireAt = unexpired.priorVolumeExpireAtMs
        } else {
            resolvedPriorVol = nil
            resolvedPriorExpireAt = Int64.min
        }

        tokensByDeviceUid[deviceUid] = Token(
            targetVolumePercent: mergedVol,
            targetMuted: mergedMute,
            tolerancePercent: effTol,
            expireAtMs: expireAt,
            priorVolumePercent: resolvedPriorVol,
            priorVolumeExpireAtMs: resolvedPriorExpireAt
        )
        lock.unlock()
    }

    /// 返回 `true` 表示当前硬件通知属于自身回显应被抑制；返回 `false` 表示应作为外部物理操作上报。
    public func shouldSuppressNotification(
        deviceUid: String,
        observedVolumePercent: Int,
        observedMuted: Bool? = nil,
        nowMs: Int64? = nil
    ) -> Bool {
        let now = nowMs ?? Self.currentMonotonicMs()
        lock.lock()
        defer { lock.unlock() }

        pruneExpiredLocked(nowMs: now)
        guard let token = tokensByDeviceUid[deviceUid], now <= token.expireAtMs else {
            return false
        }

        if let expectedMute = token.targetMuted, let observedMuted, expectedMute != observedMuted {
            return false
        }
        if token.targetMuted == nil, observedMuted == true {
            return false
        }

        let clampedObserved = max(0, min(100, observedVolumePercent))
        if let expectedVol = token.targetVolumePercent {
            if abs(clampedObserved - expectedVol) <= token.tolerancePercent {
                return true
            }
            if let priorVol = token.priorVolumePercent,
               now <= token.priorVolumeExpireAtMs,
               abs(clampedObserved - priorVol) <= token.tolerancePercent {
                return true
            }
            return false
        }

        return token.targetMuted != nil
    }

    public func clear(deviceUid: String? = nil) {
        lock.lock()
        if let uid = deviceUid {
            tokensByDeviceUid.removeValue(forKey: uid)
        } else {
            tokensByDeviceUid.removeAll()
        }
        lock.unlock()
    }

    private func pruneExpiredLocked(nowMs: Int64) {
        tokensByDeviceUid = tokensByDeviceUid.filter { nowMs <= $0.value.expireAtMs }
    }
}

// MARK: - Injectable Protocols & CoreAudio Readers

/// 可注入的默认音频输出读取协议，便于单元测试替换 CoreAudio 硬件调用。
public protocol SystemAudioOutputReading: Sendable {
    func readDefaultOutputDevice() -> AudioOutputDeviceInfo?
}

/// 可注入的全量端点目录与硬件音量读写协议，便于无硬件单元测试。
public protocol SystemAudioCatalogReading: Sendable {
    func readAllEndpoints() -> [LocalAudioEndpointSnapshot]
    func readDefaultOutputDeviceUid() -> String?
    func readDefaultInputDeviceUid() -> String?
    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool)
    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool
    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool
    func readInputEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool)
    func writeHardwareInputVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool
    func writeHardwareInputMute(deviceId: AudioDeviceID, muted: Bool) -> Bool
    func writeDefaultInputDevice(deviceId: AudioDeviceID) -> Bool
}

public extension SystemAudioCatalogReading {
    func readDefaultInputDeviceUid() -> String? {
        nil
    }

    func readInputEndpointVolumeAndMute(
        deviceId: AudioDeviceID
    ) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool) {
        (100, false, false, false)
    }

    func writeHardwareInputVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        false
    }

    func writeHardwareInputMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        false
    }

    func writeDefaultInputDevice(deviceId: AudioDeviceID) -> Bool {
        false
    }
}

/// 基于 CoreAudio 的默认音频输出读取器。
public struct CoreAudioOutputDeviceReader: SystemAudioOutputReading {
    public init() {}

    public func readDefaultOutputDevice() -> AudioOutputDeviceInfo? {
        var deviceId = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var defaultOutputAddress = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        let status = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &defaultOutputAddress,
            0,
            nil,
            &size,
            &deviceId
        )
        guard status == noErr, deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return nil
        }

        let transport = Self.readTransportCategory(for: deviceId)
        let name = Self.readDeviceName(for: deviceId)
        return AudioOutputDeviceInfo(deviceId: deviceId, name: name, transport: transport)
    }

    static func readTransportCategory(for deviceId: AudioDeviceID) -> AudioOutputTransportCategory {
        var rawTransport: UInt32 = kAudioDeviceTransportTypeUnknown
        var size = UInt32(MemoryLayout<UInt32>.size)
        var transportAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyTransportType,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        let status = AudioObjectGetPropertyData(
            deviceId,
            &transportAddress,
            0,
            nil,
            &size,
            &rawTransport
        )
        guard status == noErr else {
            return .unknown
        }
        return AudioRoutingPolicy.classifyTransportType(rawTransport)
    }

    static func readDeviceName(for deviceId: AudioDeviceID) -> String {
        readCFStringProperty(deviceId: deviceId, selector: kAudioObjectPropertyName) ?? ""
    }

    static func readDeviceUid(for deviceId: AudioDeviceID) -> String {
        readCFStringProperty(deviceId: deviceId, selector: kAudioDevicePropertyDeviceUID) ?? "device-\(deviceId)"
    }

    private static func readCFStringProperty(
        deviceId: AudioDeviceID,
        selector: AudioObjectPropertySelector
    ) -> String? {
        var valueRef: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: selector,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        let status = AudioObjectGetPropertyData(
            deviceId,
            &address,
            0,
            nil,
            &size,
            &valueRef
        )
        guard status == noErr, let cfStr = valueRef?.takeRetainedValue() else {
            return nil
        }
        return cfStr as String
    }
}

/// 基于 CoreAudio 的全量设备枚举与硬件音量/静音读写控制器。
public struct CoreAudioEndpointCatalogReader: SystemAudioCatalogReading {
    public init() {}

    public func readAllEndpoints() -> [LocalAudioEndpointSnapshot] {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            0,
            nil,
            &dataSize
        ) == noErr, dataSize > 0 else {
            return []
        }

        let count = Int(dataSize) / MemoryLayout<AudioDeviceID>.size
        var deviceIds = Array(repeating: AudioDeviceID(kAudioObjectUnknown), count: count)
        guard AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            0,
            nil,
            &dataSize,
            &deviceIds
        ) == noErr else {
            return []
        }

        var results: [LocalAudioEndpointSnapshot] = []
        results.reserveCapacity(deviceIds.count)

        for deviceId in deviceIds where deviceId != AudioDeviceID(kAudioObjectUnknown) {
            let inputChannels = Self.readChannelCount(deviceId: deviceId, scope: kAudioObjectPropertyScopeInput)
            let outputChannels = Self.readChannelCount(deviceId: deviceId, scope: kAudioObjectPropertyScopeOutput)
            let isInput = inputChannels > 0
            let isOutput = outputChannels > 0
            guard isInput || isOutput else { continue }

            let name = CoreAudioOutputDeviceReader.readDeviceName(for: deviceId)
            let uid = CoreAudioOutputDeviceReader.readDeviceUid(for: deviceId)
            let transport = CoreAudioOutputDeviceReader.readTransportCategory(for: deviceId)
            let dataSource = Self.readDataSourceCode(
                deviceId: deviceId,
                scope: isOutput ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput
            )
            let sampleRate = Self.readNominalSampleRate(deviceId: deviceId)
            let (vol, muted, supportsHwVol) = isOutput
                ? readEndpointVolumeAndMute(deviceId: deviceId)
                : (100, false, false)
            let (inVol, inMuted, supportsHwInVol, supportsHwInMute) = isInput
                ? readInputEndpointVolumeAndMute(deviceId: deviceId)
                : (100, false, false, false)

            results.append(LocalAudioEndpointSnapshot(
                deviceId: deviceId,
                deviceUid: uid,
                name: name,
                isInput: isInput,
                isOutput: isOutput,
                transport: transport,
                dataSourceCode: dataSource,
                inputChannelCount: inputChannels,
                outputChannelCount: outputChannels,
                channelCount: isOutput ? outputChannels : inputChannels,
                nominalSampleRate: sampleRate,
                supportsHardwareVolume: supportsHwVol,
                volumePercent: vol,
                isMuted: muted,
                supportsHardwareInputVolume: supportsHwInVol,
                supportsHardwareInputMute: supportsHwInMute,
                inputVolumePercent: inVol,
                isInputMuted: inMuted
            ))
        }

        return results
    }

    public func readDefaultOutputDeviceUid() -> String? {
        var deviceId = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let status = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            0,
            nil,
            &size,
            &deviceId
        )
        guard status == noErr, deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return nil
        }
        return CoreAudioOutputDeviceReader.readDeviceUid(for: deviceId)
    }

    public func readDefaultInputDeviceUid() -> String? {
        var deviceId = AudioDeviceID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultInputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let status = AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            0,
            nil,
            &size,
            &deviceId
        )
        guard status == noErr, deviceId != AudioDeviceID(kAudioObjectUnknown) else {
            return nil
        }
        return CoreAudioOutputDeviceReader.readDeviceUid(for: deviceId)
    }

    public func readEndpointVolumeAndMute(
        deviceId: AudioDeviceID
    ) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        let muted = Self.readHardwareMute(deviceId: deviceId) ?? false
        if let scalar = Self.readVirtualMainVolume(deviceId: deviceId) {
            let pct = Int((max(0.0, min(1.0, scalar)) * 100.0).rounded())
            let writable = Self.isVirtualMainVolumeSettable(deviceId: deviceId)
                || Self.isScalarVolumeSettable(deviceId: deviceId)
            return (pct, muted, writable)
        }
        if let scalar = Self.readScalarVolume(deviceId: deviceId) {
            let pct = Int((max(0.0, min(1.0, scalar)) * 100.0).rounded())
            let writable = Self.isScalarVolumeSettable(deviceId: deviceId)
            return (pct, muted, writable)
        }
        return (100, muted, false)
    }

    public func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        var scalar = Float32(max(0, min(100, volumePercent))) / 100.0
        let size = UInt32(MemoryLayout<Float32>.size)

        var virtualAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &virtualAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &virtualAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &virtualAddr, 0, nil, size, &scalar) == noErr {
                    return true
                }
            }
        }

        // Fallback: kAudioDevicePropertyVolumeScalar on main element or L/R channels (1, 2)
        var mainAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &mainAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &mainAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &mainAddr, 0, nil, size, &scalar) == noErr {
                    return true
                }
            }
        }

        var wroteAnyChannel = false
        for channel: UInt32 in [1, 2] {
            var chAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyVolumeScalar,
                mScope: kAudioDevicePropertyScopeOutput,
                mElement: channel
            )
            if AudioObjectHasProperty(deviceId, &chAddr) {
                var settable: DarwinBoolean = false
                if AudioObjectIsPropertySettable(deviceId, &chAddr, &settable) == noErr, settable.boolValue {
                    if AudioObjectSetPropertyData(deviceId, &chAddr, 0, nil, size, &scalar) == noErr {
                        wroteAnyChannel = true
                    }
                }
            }
        }
        return wroteAnyChannel
    }

    public func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        var value: UInt32 = muted ? 1 : 0
        let size = UInt32(MemoryLayout<UInt32>.size)

        var mainAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &mainAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &mainAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &mainAddr, 0, nil, size, &value) == noErr {
                    return true
                }
            }
        }

        var wroteAny = false
        for channel: UInt32 in [1, 2] {
            var chAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: kAudioDevicePropertyScopeOutput,
                mElement: channel
            )
            if AudioObjectHasProperty(deviceId, &chAddr) {
                var settable: DarwinBoolean = false
                if AudioObjectIsPropertySettable(deviceId, &chAddr, &settable) == noErr, settable.boolValue {
                    if AudioObjectSetPropertyData(deviceId, &chAddr, 0, nil, size, &value) == noErr {
                        wroteAny = true
                    }
                }
            }
        }
        return wroteAny
    }

    public func readInputEndpointVolumeAndMute(
        deviceId: AudioDeviceID
    ) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool) {
        let scope = kAudioDevicePropertyScopeInput
        let muted = Self.readHardwareMute(deviceId: deviceId, scope: scope) ?? false
        let supportsMute = Self.isHardwareMuteSettable(deviceId: deviceId, scope: scope)
        if let scalar = Self.readVirtualMainVolume(deviceId: deviceId, scope: scope) {
            let pct = Int((max(0.0, min(1.0, scalar)) * 100.0).rounded())
            let writable = Self.isVirtualMainVolumeSettable(deviceId: deviceId, scope: scope)
                || Self.isScalarVolumeSettable(deviceId: deviceId, scope: scope)
            return (pct, muted, writable, supportsMute)
        }
        if let scalar = Self.readScalarVolume(deviceId: deviceId, scope: scope) {
            let pct = Int((max(0.0, min(1.0, scalar)) * 100.0).rounded())
            let writable = Self.isScalarVolumeSettable(deviceId: deviceId, scope: scope)
            return (pct, muted, writable, supportsMute)
        }
        return (100, muted, false, supportsMute)
    }

    public func writeHardwareInputVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        var scalar = Float32(max(0, min(100, volumePercent))) / 100.0
        let size = UInt32(MemoryLayout<Float32>.size)
        let scope = kAudioDevicePropertyScopeInput

        var virtualAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &virtualAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &virtualAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &virtualAddr, 0, nil, size, &scalar) == noErr {
                    return true
                }
            }
        }

        var mainAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &mainAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &mainAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &mainAddr, 0, nil, size, &scalar) == noErr {
                    return true
                }
            }
        }

        let chCount = max(1, Self.readChannelCount(deviceId: deviceId, scope: kAudioObjectPropertyScopeInput))
        let maxCh = UInt32(max(2, chCount))
        var wroteAnyChannel = false
        for channel: UInt32 in 1...maxCh {
            var chAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyVolumeScalar,
                mScope: scope,
                mElement: channel
            )
            if AudioObjectHasProperty(deviceId, &chAddr) {
                var settable: DarwinBoolean = false
                if AudioObjectIsPropertySettable(deviceId, &chAddr, &settable) == noErr, settable.boolValue {
                    if AudioObjectSetPropertyData(deviceId, &chAddr, 0, nil, size, &scalar) == noErr {
                        wroteAnyChannel = true
                    }
                }
            }
        }
        return wroteAnyChannel
    }

    public func writeHardwareInputMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        var value: UInt32 = muted ? 1 : 0
        let size = UInt32(MemoryLayout<UInt32>.size)
        let scope = kAudioDevicePropertyScopeInput

        var mainAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        if AudioObjectHasProperty(deviceId, &mainAddr) {
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &mainAddr, &settable) == noErr, settable.boolValue {
                if AudioObjectSetPropertyData(deviceId, &mainAddr, 0, nil, size, &value) == noErr {
                    return true
                }
            }
        }

        var wroteAny = false
        for channel: UInt32 in [1, 2] {
            var chAddr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: scope,
                mElement: channel
            )
            if AudioObjectHasProperty(deviceId, &chAddr) {
                var settable: DarwinBoolean = false
                if AudioObjectIsPropertySettable(deviceId, &chAddr, &settable) == noErr, settable.boolValue {
                    if AudioObjectSetPropertyData(deviceId, &chAddr, 0, nil, size, &value) == noErr {
                        wroteAny = true
                    }
                }
            }
        }
        return wroteAny
    }

    public func writeDefaultInputDevice(deviceId: AudioDeviceID) -> Bool {
        guard deviceId != AudioDeviceID(kAudioObjectUnknown) else { return false }
        var targetId = deviceId
        let size = UInt32(MemoryLayout<AudioDeviceID>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultInputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        return AudioObjectSetPropertyData(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            0,
            nil,
            size,
            &targetId
        ) == noErr
    }

    // MARK: CoreAudio Property Helpers

    static func readChannelCount(deviceId: AudioDeviceID, scope: AudioObjectPropertyScope) -> Int {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamConfiguration,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        var dataSize: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceId, &address, 0, nil, &dataSize) == noErr,
              dataSize > 0 else {
            return 0
        }

        let rawPtr = UnsafeMutableRawPointer.allocate(
            byteCount: Int(dataSize),
            alignment: MemoryLayout<AudioBufferList>.alignment
        )
        defer { rawPtr.deallocate() }

        guard AudioObjectGetPropertyData(deviceId, &address, 0, nil, &dataSize, rawPtr) == noErr else {
            return 0
        }

        let ablPtr = rawPtr.assumingMemoryBound(to: AudioBufferList.self)
        let buffers = UnsafeMutableAudioBufferListPointer(ablPtr)
        var totalChannels = 0
        for buf in buffers {
            totalChannels += Int(buf.mNumberChannels)
        }
        return totalChannels
    }

    static func readDataSourceCode(deviceId: AudioDeviceID, scope: AudioObjectPropertyScope) -> UInt32? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDataSource,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return nil }
        var sourceCode: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &sourceCode) == noErr else {
            return nil
        }
        return sourceCode
    }

    static func readNominalSampleRate(deviceId: AudioDeviceID) -> Double {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var rate: Float64 = 48_000.0
        var size = UInt32(MemoryLayout<Float64>.size)
        guard AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &rate) == noErr,
              rate > 0 else {
            return 48_000.0
        }
        return Double(rate)
    }

    private static func readVirtualMainVolume(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope = kAudioDevicePropertyScopeOutput
    ) -> Float32? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return nil }
        var scalar: Float32 = 1.0
        var size = UInt32(MemoryLayout<Float32>.size)
        guard AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &scalar) == noErr else {
            return nil
        }
        return scalar
    }

    private static func isVirtualMainVolumeSettable(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope = kAudioDevicePropertyScopeOutput
    ) -> Bool {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            mScope: scope,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectHasProperty(deviceId, &address) else { return false }
        var settable: DarwinBoolean = false
        return AudioObjectIsPropertySettable(deviceId, &address, &settable) == noErr && settable.boolValue
    }

    private static func readScalarVolume(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope = kAudioDevicePropertyScopeOutput
    ) -> Float32? {
        for element: UInt32 in [kAudioObjectPropertyElementMain, 1, 2] {
            var address = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyVolumeScalar,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &address) else { continue }
            var scalar: Float32 = 1.0
            var size = UInt32(MemoryLayout<Float32>.size)
            if AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &scalar) == noErr {
                return scalar
            }
        }
        return nil
    }

    private static func isScalarVolumeSettable(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope = kAudioDevicePropertyScopeOutput
    ) -> Bool {
        for element: UInt32 in [kAudioObjectPropertyElementMain, 1, 2] {
            var address = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyVolumeScalar,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &address) else { continue }
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &address, &settable) == noErr && settable.boolValue {
                return true
            }
        }
        return false
    }

    private static func readHardwareMute(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope = kAudioDevicePropertyScopeOutput
    ) -> Bool? {
        for element: UInt32 in [kAudioObjectPropertyElementMain, 1, 2] {
            var address = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &address) else { continue }
            var value: UInt32 = 0
            var size = UInt32(MemoryLayout<UInt32>.size)
            if AudioObjectGetPropertyData(deviceId, &address, 0, nil, &size, &value) == noErr {
                return value != 0
            }
        }
        return nil
    }

    private static func isHardwareMuteSettable(
        deviceId: AudioDeviceID,
        scope: AudioObjectPropertyScope
    ) -> Bool {
        for element: UInt32 in [kAudioObjectPropertyElementMain, 1, 2] {
            var address = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyMute,
                mScope: scope,
                mElement: element
            )
            guard AudioObjectHasProperty(deviceId, &address) else { continue }
            var settable: DarwinBoolean = false
            if AudioObjectIsPropertySettable(deviceId, &address, &settable) == noErr && settable.boolValue {
                return true
            }
        }
        return false
    }
}

// MARK: - SystemAudioOutputMonitor (Backward-Compatible + Full Catalog & Bidirectional HW Sync)

/// 监听 macOS 默认音频输出切换、全量设备热插拔、硬件音量双向同步与耳机断连防社死保护。
public final class SystemAudioOutputMonitor: @unchecked Sendable {
    private struct DeviceListenerRegistration {
        let deviceId: AudioDeviceID
        let deviceUid: String
        let hasOutput: Bool
        let hasInput: Bool
        let addresses: [AudioObjectPropertyAddress]
        let block: AudioObjectPropertyListenerBlock
    }

    private let reader: SystemAudioOutputReading
    private let catalogReader: SystemAudioCatalogReading
    private let attachCoreAudioCatalogListeners: Bool
    private let queue: DispatchQueue
    private let lock = NSLock()

    public let echoGuard: SelfWriteEchoGuard
    public let inputEchoGuard: SelfWriteEchoGuard

    private var _currentOutput: AudioOutputDeviceInfo?
    private var _defaultOutputDeviceUid: String?
    private var _onChange: ((AudioOutputDeviceInfo?) -> Void)?

    private var _allEndpoints: [LocalAudioEndpointSnapshot] = []
    private var simulatedMutedInputUids: Set<String> = []
    private var _onCatalogChange: (([LocalAudioEndpointSnapshot]) -> Void)?
    private var _onExternalHardwareVolumeChange: ((String, Int, Bool) -> Void)?
    private var _onExternalHardwareInputVolumeChange: ((String, Int, Bool) -> Void)?
    private var _onPersonalHeadphoneDisconnected: ((LocalAudioEndpointSnapshot) -> Void)?

    private var defaultOutputListenerBlock: AudioObjectPropertyListenerBlock?
    private var devicesListListenerBlock: AudioObjectPropertyListenerBlock?
    private var devicePropertyListeners: [AudioDeviceID: DeviceListenerRegistration] = [:]
    private var isStarted: Bool = false

    public var currentOutput: AudioOutputDeviceInfo? {
        lock.lock()
        defer { lock.unlock() }
        return _currentOutput
    }

    /// 零 HAL 调用读取已缓存的当前系统默认输出设备 UID（由后台队列刷新），避免 `@MainActor` 同步查询 CoreAudio。
    public var cachedDefaultOutputDeviceUid: String? {
        lock.lock()
        defer { lock.unlock() }
        if let uid = _defaultOutputDeviceUid {
            return uid
        }
        if let cur = _currentOutput {
            return _allEndpoints.first(where: { $0.deviceId == cur.deviceId && $0.isOutput })?.deviceUid
        }
        return nil
    }

    /// 零 HAL 调用读取已缓存的全量端点快照（含虚拟环回设备，已排除私有聚合设备）。
    public var cachedAllEndpoints: [LocalAudioEndpointSnapshot] {
        lock.lock()
        defer { lock.unlock() }
        return _allEndpoints
    }

    /// 异步在后台监视队列刷新默认输出与全量设备目录（不阻塞调用线程）。
    public func refreshCatalogAsync(notifyIfChanged: Bool = true, completion: (([LocalAudioEndpointSnapshot], String?) -> Void)? = nil) {
        queue.async { [weak self] in
            guard let self else { return }
            _ = self.refresh(notifyIfChanged: notifyIfChanged)
            _ = self.refreshCatalog(notifyIfChanged: notifyIfChanged)
            if let completion {
                let all = self.cachedAllEndpoints
                let defUid = self.cachedDefaultOutputDeviceUid
                completion(all, defUid)
            }
        }
    }

    public var onChange: ((AudioOutputDeviceInfo?) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onChange
        }
        set {
            lock.lock()
            _onChange = newValue
            lock.unlock()
        }
    }

    /// 过滤掉虚拟环回设备与自身私有聚合设备后的常规发声/麦克风端点列表。
    public var endpoints: [LocalAudioEndpointSnapshot] {
        lock.lock()
        defer { lock.unlock() }
        return _allEndpoints.filter { !$0.isFilteredFromStandardCatalog }
    }

    /// 探测到的虚拟环回设备（BlackHole / VB-Cable 等），供虚拟麦桥接与 macOS 13 降级采集使用。
    public var virtualLoopbackEndpoints: [LocalAudioEndpointSnapshot] {
        lock.lock()
        defer { lock.unlock() }
        return _allEndpoints.filter { $0.isVirtualLoopback && !$0.isPrivateAggregate }
    }

    public var onCatalogChange: (([LocalAudioEndpointSnapshot]) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onCatalogChange
        }
        set {
            lock.lock()
            _onCatalogChange = newValue
            lock.unlock()
        }
    }

    /// 收到非自身回显的外部硬件音量/静音操作（如 AirPods 耳机柄、USB 旋钮、系统音量条）时触发。
    public var onExternalHardwareVolumeChange: ((_ deviceUid: String, _ volumePercent: Int, _ isMuted: Bool) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onExternalHardwareVolumeChange
        }
        set {
            lock.lock()
            _onExternalHardwareVolumeChange = newValue
            lock.unlock()
        }
    }

    /// 收到非自身回显的外部硬件输入音量/静音操作（如系统设置麦克风输入滑块、USB 麦克风静音键）时触发。
    public var onExternalHardwareInputVolumeChange: ((_ deviceUid: String, _ volumePercent: Int, _ isMuted: Bool) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onExternalHardwareInputVolumeChange
        }
        set {
            lock.lock()
            _onExternalHardwareInputVolumeChange = newValue
            lock.unlock()
        }
    }

    /// 检测到个人耳机设备（AirPods/蓝牙耳机/3.5mm `'hdpn'`/USB 耳机）断连或拔出时立即回调触发防社死保护。
    public var onPersonalHeadphoneDisconnected: ((LocalAudioEndpointSnapshot) -> Void)? {
        get {
            lock.lock()
            defer { lock.unlock() }
            return _onPersonalHeadphoneDisconnected
        }
        set {
            lock.lock()
            _onPersonalHeadphoneDisconnected = newValue
            lock.unlock()
        }
    }

    public static func classifyEndpointKind(
        name: String,
        transport: AudioOutputTransportCategory,
        isInput: Bool,
        dataSourceCode: UInt32? = nil
    ) -> AudioEndpointKind {
        AudioEndpointClassifier.classifyEndpointKind(
            name: name,
            transport: transport,
            isInput: isInput,
            dataSourceCode: dataSourceCode
        )
    }

    public init(
        reader: SystemAudioOutputReading = CoreAudioOutputDeviceReader(),
        queue: DispatchQueue = DispatchQueue(label: "com.midisplay.audio-output-monitor", qos: .utility)
    ) {
        self.reader = reader
        self.catalogReader = CoreAudioEndpointCatalogReader()
        self.attachCoreAudioCatalogListeners = (reader is CoreAudioOutputDeviceReader)
        self.echoGuard = SelfWriteEchoGuard()
        self.inputEchoGuard = SelfWriteEchoGuard()
        self.queue = queue
        if self.attachCoreAudioCatalogListeners {
            // 生产环境禁止在 init() 同步访问 CoreAudio HAL；初始目录与默认设备由 start() 在 queue.async 异步加载。
            self._currentOutput = nil
            self._allEndpoints = []
            self._defaultOutputDeviceUid = nil
        } else {
            self._currentOutput = reader.readDefaultOutputDevice()
        }
    }

    public init(
        reader: SystemAudioOutputReading,
        catalogReader: SystemAudioCatalogReading,
        echoGuard: SelfWriteEchoGuard = SelfWriteEchoGuard(),
        inputEchoGuard: SelfWriteEchoGuard = SelfWriteEchoGuard(),
        attachCoreAudioCatalogListeners: Bool = false,
        queue: DispatchQueue = DispatchQueue(label: "com.midisplay.audio-output-monitor", qos: .utility)
    ) {
        self.reader = reader
        self.catalogReader = catalogReader
        self.echoGuard = echoGuard
        self.inputEchoGuard = inputEchoGuard
        self.attachCoreAudioCatalogListeners = attachCoreAudioCatalogListeners
        self.queue = queue
        if attachCoreAudioCatalogListeners {
            self._currentOutput = nil
            self._allEndpoints = []
            self._defaultOutputDeviceUid = nil
        } else {
            self._currentOutput = reader.readDefaultOutputDevice()
            let eps = catalogReader.readAllEndpoints().filter { !$0.isPrivateAggregate }
            self._allEndpoints = eps
            if let curId = self._currentOutput?.deviceId,
               let matchedUid = eps.first(where: { $0.deviceId == curId && $0.isOutput })?.deviceUid {
                self._defaultOutputDeviceUid = matchedUid
            } else if !(catalogReader is CoreAudioEndpointCatalogReader) {
                self._defaultOutputDeviceUid = catalogReader.readDefaultOutputDeviceUid()
            }
        }
    }

    deinit {
        stop()
    }

    @discardableResult
    public func refresh(notifyIfChanged: Bool = false) -> AudioOutputDeviceInfo? {
        let latest = reader.readDefaultOutputDevice()
        let latestUid: String?
        if attachCoreAudioCatalogListeners {
            latestUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid()
        } else {
            latestUid = nil
        }
        let callback: ((AudioOutputDeviceInfo?) -> Void)?
        let didChange: Bool

        lock.lock()
        didChange = (_currentOutput != latest)
        _currentOutput = latest
        if let latestUid {
            _defaultOutputDeviceUid = latestUid
        } else if let curId = latest?.deviceId {
            _defaultOutputDeviceUid = _allEndpoints.first(where: { $0.deviceId == curId && $0.isOutput })?.deviceUid
        } else {
            _defaultOutputDeviceUid = nil
        }
        callback = notifyIfChanged && didChange ? _onChange : nil
        lock.unlock()

        callback?(latest)
        return latest
    }

    /// 刷新全量设备目录，检测耳机断连/3.5mm 拔出事件并按需同步更新逐设备 CoreAudio 监听。
    @discardableResult
    public func refreshCatalog(notifyIfChanged: Bool = true) -> [LocalAudioEndpointSnapshot] {
        let latestRaw = catalogReader.readAllEndpoints().filter { !$0.isPrivateAggregate }
        let latestDefaultUid: String?
        if attachCoreAudioCatalogListeners {
            latestDefaultUid = CoreAudioEndpointCatalogReader().readDefaultOutputDeviceUid()
        } else if !(catalogReader is CoreAudioEndpointCatalogReader) {
            latestDefaultUid = catalogReader.readDefaultOutputDeviceUid()
        } else {
            latestDefaultUid = nil
        }

        let previousRaw: [LocalAudioEndpointSnapshot]
        let catalogCallback: (([LocalAudioEndpointSnapshot]) -> Void)?
        let disconnectCallback: ((LocalAudioEndpointSnapshot) -> Void)?
        let shouldSyncListeners: Bool

        lock.lock()
        previousRaw = _allEndpoints
        let prevDefaultUid = _defaultOutputDeviceUid
        _allEndpoints = latestRaw
        if let latestDefaultUid {
            _defaultOutputDeviceUid = latestDefaultUid
        } else if let curId = _currentOutput?.deviceId {
            _defaultOutputDeviceUid = latestRaw.first(where: { $0.deviceId == curId && $0.isOutput })?.deviceUid
        }
        let didChange = (previousRaw != latestRaw) || (prevDefaultUid != _defaultOutputDeviceUid)
        catalogCallback = (notifyIfChanged && didChange) ? _onCatalogChange : nil
        disconnectCallback = notifyIfChanged ? _onPersonalHeadphoneDisconnected : nil
        shouldSyncListeners = isStarted && attachCoreAudioCatalogListeners
        lock.unlock()

        if shouldSyncListeners {
            reconcilePerDeviceListeners(for: latestRaw)
        }

        // 检测个人耳机离线或 3.5mm 耳机孔拔出（原为 isPersonalHeadphoneOutput，现消失或 dataSource 切离 'hdpn'）
        if let disconnectCallback {
            let latestByUid = Dictionary(uniqueKeysWithValues: latestRaw.map { ($0.deviceUid, $0) })
            for prev in previousRaw where prev.isPersonalHeadphoneOutput {
                if let current = latestByUid[prev.deviceUid] {
                    if !current.isPersonalHeadphoneOutput {
                        disconnectCallback(prev)
                    }
                } else {
                    disconnectCallback(prev)
                }
            }
        }

        let standardCatalog = latestRaw.filter { !$0.isFilteredFromStandardCatalog }
        catalogCallback?(standardCatalog)
        return standardCatalog
    }

    private func echoGuardParams(for snapshot: LocalAudioEndpointSnapshot) -> (windowMs: Int64, tolerancePercent: Int) {
        if snapshot.transport == .bluetooth {
            return (SelfWriteEchoGuard.bluetoothWindowMs, SelfWriteEchoGuard.bluetoothTolerancePercent)
        }
        return (echoGuard.windowMs, echoGuard.tolerancePercent)
    }

    /// 主动写入指定输出设备的硬件音量，并预先注册适配设备类型的 `SelfWriteEchoGuard` 回声抑制令牌（蓝牙 650ms / 8%，有线 250ms / 2%）。
    @discardableResult
    public func setHardwareVolume(
        deviceUid: String,
        volumePercent: Int,
        nowMs: Int64? = nil
    ) -> Bool {
        let clamped = max(0, min(100, volumePercent))
        guard let endpoint = endpointSnapshot(forUid: deviceUid), endpoint.isOutput else {
            return false
        }
        let (winMs, tolPct) = echoGuardParams(for: endpoint)
        echoGuard.recordSelfWrite(
            deviceUid: deviceUid,
            targetVolumePercent: clamped,
            windowMs: winMs,
            tolerancePercent: tolPct,
            nowMs: nowMs
        )
        return catalogReader.writeHardwareVolume(deviceId: endpoint.deviceId, volumePercent: clamped)
    }

    /// 主动写入指定输出设备的硬件静音位，并预先注册适配设备类型的 `SelfWriteEchoGuard` 回声抑制令牌（蓝牙 650ms / 8%，有线 250ms / 2%）。
    @discardableResult
    public func setHardwareMute(
        deviceUid: String,
        muted: Bool,
        nowMs: Int64? = nil
    ) -> Bool {
        guard let endpoint = endpointSnapshot(forUid: deviceUid), endpoint.isOutput else {
            return false
        }
        let (winMs, tolPct) = echoGuardParams(for: endpoint)
        echoGuard.recordSelfWrite(
            deviceUid: deviceUid,
            targetVolumePercent: nil,
            targetMuted: muted,
            windowMs: winMs,
            tolerancePercent: tolPct,
            nowMs: nowMs
        )
        return catalogReader.writeHardwareMute(deviceId: endpoint.deviceId, muted: muted)
    }

    /// 原子化写入指定输出设备的硬件静音状态与音量：
    /// - 解静音路径严格先写 `Mute=false` 再写 `Volume=target`，并在写入前后刷新含过渡期旧音量容错的回声令牌；
    /// - 静音路径仅写 `Mute=true` 并刷新令牌；
    /// - 蓝牙设备自动采用 650ms / 8% 宽容度，消除 A2DP/AVRCP 异步回弹造成的静音自锁与震荡风暴。
    @discardableResult
    public func setHardwareVolumeAndMute(
        deviceUid: String,
        volumePercent: Int,
        muted: Bool,
        nowMs: Int64? = nil
    ) -> Bool {
        guard let snapshot = endpointSnapshot(forUid: deviceUid), snapshot.isOutput else {
            return false
        }
        let clamped = max(0, min(100, volumePercent))
        let (winMs, tolPct) = echoGuardParams(for: snapshot)
        let priorVol: Int? = (!muted && snapshot.volumePercent != clamped) ? snapshot.volumePercent : nil

        echoGuard.recordSelfWrite(
            deviceUid: deviceUid,
            targetVolumePercent: muted ? nil : clamped,
            targetMuted: muted,
            windowMs: winMs,
            tolerancePercent: tolPct,
            priorVolumePercent: priorVol,
            nowMs: nowMs
        )

        if !muted {
            let muteOk = catalogReader.writeHardwareMute(deviceId: snapshot.deviceId, muted: false)
            let volOk = catalogReader.writeHardwareVolume(deviceId: snapshot.deviceId, volumePercent: clamped)
            echoGuard.recordSelfWrite(
                deviceUid: deviceUid,
                targetVolumePercent: clamped,
                targetMuted: false,
                windowMs: winMs,
                tolerancePercent: tolPct,
                priorVolumePercent: priorVol,
                nowMs: nowMs
            )
            if muteOk || volOk {
                updateCachedOutputVolumeAndMute(
                    deviceUid: deviceUid,
                    volumePercent: volOk ? clamped : nil,
                    isMuted: muteOk ? false : nil
                )
            }
            return muteOk || volOk
        } else {
            let muteOk = catalogReader.writeHardwareMute(deviceId: snapshot.deviceId, muted: true)
            echoGuard.recordSelfWrite(
                deviceUid: deviceUid,
                targetVolumePercent: nil,
                targetMuted: true,
                windowMs: winMs,
                tolerancePercent: tolPct,
                nowMs: nowMs
            )
            if muteOk {
                updateCachedOutputVolumeAndMute(
                    deviceUid: deviceUid,
                    volumePercent: nil,
                    isMuted: true
                )
            }
            return muteOk
        }
    }

    /// 从底层 CoreAudio HAL 实时复核指定输出设备的当前音量与静音态（供后台控制队列 100ms 蓝牙瞬态防抖复查，不阻塞主线程）。
    public func readCurrentHardwareOutputVolumeAndMute(
        deviceUid: String
    ) -> (volumePercent: Int, isMuted: Bool)? {
        guard let snapshot = endpointSnapshot(forUid: deviceUid), snapshot.isOutput else {
            return nil
        }
        let (vol, muted, _) = catalogReader.readEndpointVolumeAndMute(deviceId: snapshot.deviceId)
        let clampedVol = max(0, min(100, vol))
        updateCachedOutputVolumeAndMute(
            deviceUid: deviceUid,
            volumePercent: clampedVol,
            isMuted: muted
        )
        return (volumePercent: clampedVol, isMuted: muted)
    }

    private func updateCachedOutputVolumeAndMute(
        deviceUid: String,
        volumePercent: Int?,
        isMuted: Bool?
    ) {
        lock.lock()
        if let idx = _allEndpoints.firstIndex(where: { $0.deviceUid == deviceUid }) {
            let old = _allEndpoints[idx]
            _allEndpoints[idx] = LocalAudioEndpointSnapshot(
                deviceId: old.deviceId,
                deviceUid: old.deviceUid,
                name: old.name,
                isInput: old.isInput,
                isOutput: old.isOutput,
                transport: old.transport,
                dataSourceCode: old.dataSourceCode,
                inputChannelCount: old.inputChannelCount,
                outputChannelCount: old.outputChannelCount,
                channelCount: old.channelCount,
                nominalSampleRate: old.nominalSampleRate,
                supportsHardwareVolume: old.supportsHardwareVolume,
                volumePercent: volumePercent ?? old.volumePercent,
                isMuted: isMuted ?? old.isMuted,
                isVirtualLoopback: old.isVirtualLoopback,
                isPrivateAggregate: old.isPrivateAggregate,
                supportsHardwareInputVolume: old.supportsHardwareInputVolume,
                supportsHardwareInputMute: old.supportsHardwareInputMute,
                inputVolumePercent: old.inputVolumePercent,
                isInputMuted: old.isInputMuted
            )
        }
        lock.unlock()
    }

    private func updateCachedInputVolumeAndMute(
        deviceUid: String,
        inputVolumePercent: Int?,
        isInputMuted: Bool?
    ) {
        lock.lock()
        if let idx = _allEndpoints.firstIndex(where: { $0.deviceUid == deviceUid && $0.isInput }) {
            let old = _allEndpoints[idx]
            _allEndpoints[idx] = LocalAudioEndpointSnapshot(
                deviceId: old.deviceId,
                deviceUid: old.deviceUid,
                name: old.name,
                isInput: old.isInput,
                isOutput: old.isOutput,
                transport: old.transport,
                dataSourceCode: old.dataSourceCode,
                inputChannelCount: old.inputChannelCount,
                outputChannelCount: old.outputChannelCount,
                channelCount: old.channelCount,
                nominalSampleRate: old.nominalSampleRate,
                supportsHardwareVolume: old.supportsHardwareVolume,
                volumePercent: old.volumePercent,
                isMuted: old.isMuted,
                isVirtualLoopback: old.isVirtualLoopback,
                isPrivateAggregate: old.isPrivateAggregate,
                supportsHardwareInputVolume: old.supportsHardwareInputVolume,
                supportsHardwareInputMute: old.supportsHardwareInputMute,
                inputVolumePercent: inputVolumePercent ?? old.inputVolumePercent,
                isInputMuted: isInputMuted ?? old.isInputMuted
            )
        }
        lock.unlock()
    }

    private func inputEchoGuardParams(for snapshot: LocalAudioEndpointSnapshot) -> (windowMs: Int64, tolerancePercent: Int) {
        if snapshot.transport == .bluetooth {
            return (SelfWriteEchoGuard.bluetoothWindowMs, SelfWriteEchoGuard.bluetoothTolerancePercent)
        }
        return (inputEchoGuard.windowMs, inputEchoGuard.tolerancePercent)
    }

    /// 主动写入指定输入设备的硬件音量，并预先注册独立 `inputEchoGuard` 回声抑制令牌（蓝牙 650ms / 8%，有线 250ms / 2%）。
    @discardableResult
    public func setHardwareInputVolume(
        deviceUid: String,
        volumePercent: Int,
        nowMs: Int64? = nil
    ) -> Bool {
        let clamped = max(0, min(100, volumePercent))
        let endpoint: LocalAudioEndpointSnapshot
        if let cached = endpointSnapshot(forUid: deviceUid), cached.isInput {
            endpoint = cached
        } else if let live = catalogReader.readAllEndpoints().first(where: { $0.deviceUid == deviceUid && $0.isInput }) {
            endpoint = live
        } else {
            return false
        }
        if clamped > 0 {
            lock.lock()
            simulatedMutedInputUids.remove(deviceUid)
            lock.unlock()
        }
        let (winMs, tolPct) = inputEchoGuardParams(for: endpoint)
        inputEchoGuard.recordSelfWrite(
            deviceUid: deviceUid,
            targetVolumePercent: clamped,
            targetMuted: nil,
            windowMs: winMs,
            tolerancePercent: tolPct,
            nowMs: nowMs
        )
        let ok = catalogReader.writeHardwareInputVolume(deviceId: endpoint.deviceId, volumePercent: clamped)
        if ok {
            updateCachedInputVolumeAndMute(deviceUid: deviceUid, inputVolumePercent: clamped, isInputMuted: nil)
        }
        return ok
    }

    /// 主动写入指定输入设备的硬件静音位；若设备（如 Apple Silicon 内置麦）不支持可写 `kAudioDevicePropertyMute`，
    /// 自动降级为静音时写 `VolumeScalar=0`、解静音时恢复 `restoreVolumePercent` 并在 `inputEchoGuard` 登记抑制令牌。
    /// 当缓存未命中（热重连瞬态）时自动回退查询实时目录；当 `muted == false` 且缓存显示不支持硬件静音时亦会实时探测一次 HAL，
    /// 确保 AirPods HFP 等仅有可写输入静音位而无输入音量属性的设备可被可靠单向解静音。
    @discardableResult
    public func setHardwareInputMute(
        deviceUid: String,
        muted: Bool,
        restoreVolumePercent: Int = 100,
        nowMs: Int64? = nil
    ) -> Bool {
        let endpoint: LocalAudioEndpointSnapshot
        if let cached = endpointSnapshot(forUid: deviceUid), cached.isInput {
            endpoint = cached
        } else if let live = catalogReader.readAllEndpoints().first(where: { $0.deviceUid == deviceUid && $0.isInput }) {
            endpoint = live
        } else {
            return false
        }
        let clampedRestore = max(0, min(100, restoreVolumePercent))
        let (winMs, tolPct) = inputEchoGuardParams(for: endpoint)

        if !muted {
            var shouldTryNativeMute = endpoint.supportsHardwareInputMute
            var liveSupportsVol = endpoint.supportsHardwareInputVolume
            if !shouldTryNativeMute {
                let liveState = catalogReader.readInputEndpointVolumeAndMute(deviceId: endpoint.deviceId)
                liveSupportsVol = liveSupportsVol || liveState.supportsHardwareVolume
                if liveState.supportsHardwareMute || liveState.isMuted {
                    shouldTryNativeMute = true
                }
            }

            var nativeUnmuteSucceeded = false
            if shouldTryNativeMute {
                inputEchoGuard.recordSelfWrite(
                    deviceUid: deviceUid,
                    targetVolumePercent: nil,
                    targetMuted: false,
                    windowMs: winMs,
                    tolerancePercent: tolPct,
                    nowMs: nowMs
                )
                if catalogReader.writeHardwareInputMute(deviceId: endpoint.deviceId, muted: false) {
                    nativeUnmuteSucceeded = true
                    updateCachedInputVolumeAndMute(
                        deviceUid: deviceUid,
                        inputVolumePercent: nil,
                        isInputMuted: false
                    )
                } else {
                    inputEchoGuard.clear(deviceUid: deviceUid)
                }
            }

            lock.lock()
            let wasSimulated = (simulatedMutedInputUids.remove(deviceUid) != nil)
            lock.unlock()

            if nativeUnmuteSucceeded {
                if wasSimulated {
                    inputEchoGuard.recordSelfWrite(
                        deviceUid: deviceUid,
                        targetVolumePercent: clampedRestore,
                        targetMuted: false,
                        windowMs: winMs,
                        tolerancePercent: tolPct,
                        nowMs: nowMs
                    )
                    if catalogReader.writeHardwareInputVolume(deviceId: endpoint.deviceId, volumePercent: clampedRestore) {
                        updateCachedInputVolumeAndMute(
                            deviceUid: deviceUid,
                            inputVolumePercent: clampedRestore,
                            isInputMuted: false
                        )
                    }
                }
                return true
            }

            guard wasSimulated || endpoint.supportsHardwareInputVolume || liveSupportsVol else {
                return false
            }
            inputEchoGuard.recordSelfWrite(
                deviceUid: deviceUid,
                targetVolumePercent: clampedRestore,
                targetMuted: false,
                windowMs: winMs,
                tolerancePercent: tolPct,
                nowMs: nowMs
            )
            let volOk = catalogReader.writeHardwareInputVolume(deviceId: endpoint.deviceId, volumePercent: clampedRestore)
            if volOk {
                updateCachedInputVolumeAndMute(
                    deviceUid: deviceUid,
                    inputVolumePercent: clampedRestore,
                    isInputMuted: false
                )
            }
            return volOk
        }

        if endpoint.supportsHardwareInputMute {
            inputEchoGuard.recordSelfWrite(
                deviceUid: deviceUid,
                targetVolumePercent: nil,
                targetMuted: true,
                windowMs: winMs,
                tolerancePercent: tolPct,
                nowMs: nowMs
            )
            if catalogReader.writeHardwareInputMute(deviceId: endpoint.deviceId, muted: true) {
                updateCachedInputVolumeAndMute(deviceUid: deviceUid, inputVolumePercent: nil, isInputMuted: true)
                return true
            }
            inputEchoGuard.clear(deviceUid: deviceUid)
        }

        lock.lock()
        simulatedMutedInputUids.insert(deviceUid)
        lock.unlock()
        // 设备无原生 Mute 属性时 CoreAudio 回告为 (vol=0, muted=false)，需按 targetMuted=false 登记防回环
        inputEchoGuard.recordSelfWrite(
            deviceUid: deviceUid,
            targetVolumePercent: 0,
            targetMuted: false,
            windowMs: winMs,
            tolerancePercent: tolPct,
            nowMs: nowMs
        )
        return catalogReader.writeHardwareInputVolume(deviceId: endpoint.deviceId, volumePercent: 0)
    }

    /// 读取当前 macOS 系统默认输入设备 UID（`kAudioHardwarePropertyDefaultInputDevice`）。
    /// 请在后台队列调用（如 `hardwareControlQueue`），避免在 `@MainActor` 同步触碰 CoreAudio HAL。
    public func readDefaultInputDeviceUid() -> String? {
        catalogReader.readDefaultInputDeviceUid()
    }

    /// 切换 macOS 系统默认输入设备（`kAudioHardwarePropertyDefaultInputDevice`，公开稳定 CoreAudio API）。
    /// 当缓存尚未初始化（如启动崩溃 WAL 恢复）或刚完成热插拔时自动回退查询实时 CoreAudio 端点目录。
    @discardableResult
    public func setDefaultInputDevice(deviceUid: String) -> Bool {
        if let endpoint = endpointSnapshot(forUid: deviceUid), endpoint.isInput {
            return catalogReader.writeDefaultInputDevice(deviceId: endpoint.deviceId)
        }
        let liveEndpoints = catalogReader.readAllEndpoints()
        guard let live = liveEndpoints.first(where: { $0.deviceUid == deviceUid && $0.isInput }) else {
            return false
        }
        return catalogReader.writeDefaultInputDevice(deviceId: live.deviceId)
    }

    /// 读取当前在线的非虚拟物理输入设备 UID 列表（供默认输入设备还原兜底使用，请在后台队列调用）。
    public func readOnlineNonVirtualInputDeviceUids() -> [String] {
        let cached = cachedAllEndpoints
        let source = cached.isEmpty ? catalogReader.readAllEndpoints() : cached
        return source
            .filter { $0.isInput && !$0.isVirtualLoopback && !$0.isPrivateAggregate }
            .map(\.deviceUid)
    }

    /// 处理单台输入设备上报的硬件输入音量/静音变更；受独立 `inputEchoGuard` 与模拟静音保护。
    @discardableResult
    public func handleObservedHardwareInputVolumeChange(
        deviceUid: String,
        observedVolumePercent: Int,
        observedMuted: Bool,
        nowMs: Int64? = nil
    ) -> Bool {
        let clampedVol = max(0, min(100, observedVolumePercent))
        if inputEchoGuard.shouldSuppressNotification(
            deviceUid: deviceUid,
            observedVolumePercent: clampedVol,
            observedMuted: observedMuted,
            nowMs: nowMs
        ) {
            return false
        }

        let callback: ((String, Int, Bool) -> Void)?
        lock.lock()
        if simulatedMutedInputUids.contains(deviceUid) {
            if clampedVol == 0 && !observedMuted {
                // 模拟静音（VolumeScalar=0）期间的延迟 0% 通知不得反向覆盖用户 micVolume
                lock.unlock()
                return false
            }
            simulatedMutedInputUids.remove(deviceUid)
        }
        if let idx = _allEndpoints.firstIndex(where: { $0.deviceUid == deviceUid }) {
            let old = _allEndpoints[idx]
            _allEndpoints[idx] = LocalAudioEndpointSnapshot(
                deviceId: old.deviceId,
                deviceUid: old.deviceUid,
                name: old.name,
                isInput: old.isInput,
                isOutput: old.isOutput,
                transport: old.transport,
                dataSourceCode: old.dataSourceCode,
                inputChannelCount: old.inputChannelCount,
                outputChannelCount: old.outputChannelCount,
                channelCount: old.channelCount,
                nominalSampleRate: old.nominalSampleRate,
                supportsHardwareVolume: old.supportsHardwareVolume,
                volumePercent: old.volumePercent,
                isMuted: old.isMuted,
                isVirtualLoopback: old.isVirtualLoopback,
                isPrivateAggregate: old.isPrivateAggregate,
                supportsHardwareInputVolume: old.supportsHardwareInputVolume,
                supportsHardwareInputMute: old.supportsHardwareInputMute,
                inputVolumePercent: clampedVol,
                isInputMuted: observedMuted
            )
        }
        callback = _onExternalHardwareInputVolumeChange
        lock.unlock()

        callback?(deviceUid, clampedVol, observedMuted)
        return true
    }

    /// 处理单台输出设备上报的硬件音量/静音变更；返回 `true` 表示判定为外部物理操作并已分发回调，`false` 表示自身回显已抑制。
    @discardableResult
    public func handleObservedHardwareVolumeChange(
        deviceUid: String,
        observedVolumePercent: Int,
        observedMuted: Bool,
        nowMs: Int64? = nil
    ) -> Bool {
        let clampedVol = max(0, min(100, observedVolumePercent))
        if echoGuard.shouldSuppressNotification(
            deviceUid: deviceUid,
            observedVolumePercent: clampedVol,
            observedMuted: observedMuted,
            nowMs: nowMs
        ) {
            return false
        }

        let callback: ((String, Int, Bool) -> Void)?
        lock.lock()
        if let idx = _allEndpoints.firstIndex(where: { $0.deviceUid == deviceUid }) {
            let old = _allEndpoints[idx]
            _allEndpoints[idx] = LocalAudioEndpointSnapshot(
                deviceId: old.deviceId,
                deviceUid: old.deviceUid,
                name: old.name,
                isInput: old.isInput,
                isOutput: old.isOutput,
                transport: old.transport,
                dataSourceCode: old.dataSourceCode,
                inputChannelCount: old.inputChannelCount,
                outputChannelCount: old.outputChannelCount,
                channelCount: old.channelCount,
                nominalSampleRate: old.nominalSampleRate,
                supportsHardwareVolume: old.supportsHardwareVolume,
                volumePercent: clampedVol,
                isMuted: observedMuted,
                isVirtualLoopback: old.isVirtualLoopback,
                isPrivateAggregate: old.isPrivateAggregate,
                supportsHardwareInputVolume: old.supportsHardwareInputVolume,
                supportsHardwareInputMute: old.supportsHardwareInputMute,
                inputVolumePercent: old.inputVolumePercent,
                isInputMuted: old.isInputMuted
            )
        }
        callback = _onExternalHardwareVolumeChange
        lock.unlock()

        callback?(deviceUid, clampedVol, observedMuted)
        return true
    }

    public func endpointSnapshot(forUid deviceUid: String) -> LocalAudioEndpointSnapshot? {
        lock.lock()
        defer { lock.unlock() }
        return _allEndpoints.first(where: { $0.deviceUid == deviceUid })
    }

    public func start() {
        lock.lock()
        if isStarted {
            lock.unlock()
            return
        }
        isStarted = true
        let shouldAttachCatalog = attachCoreAudioCatalogListeners
        lock.unlock()

        queue.async { [weak self] in
            guard let self else { return }
            self.lock.lock()
            let stillActive = self.isStarted
            self.lock.unlock()
            guard stillActive else { return }

            let defaultBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
                _ = self?.refresh(notifyIfChanged: true)
                if self?.attachCoreAudioCatalogListeners == true {
                    _ = self?.refreshCatalog(notifyIfChanged: true)
                }
            }
            var defaultAddr = Self.defaultOutputPropertyAddress()
            let defaultStatus = AudioObjectAddPropertyListenerBlock(
                AudioObjectID(kAudioObjectSystemObject),
                &defaultAddr,
                self.queue,
                defaultBlock
            )

            var registeredDevicesBlock: AudioObjectPropertyListenerBlock?
            if shouldAttachCatalog {
                let devicesBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
                    _ = self?.refreshCatalog(notifyIfChanged: true)
                }
                var devicesAddr = Self.devicesListPropertyAddress()
                if AudioObjectAddPropertyListenerBlock(
                    AudioObjectID(kAudioObjectSystemObject),
                    &devicesAddr,
                    self.queue,
                    devicesBlock
                ) == noErr {
                    registeredDevicesBlock = devicesBlock
                }
            }

            self.lock.lock()
            let stillStarted = self.isStarted
            if stillStarted {
                if defaultStatus == noErr {
                    self.defaultOutputListenerBlock = defaultBlock
                }
                if let registeredDevicesBlock {
                    self.devicesListListenerBlock = registeredDevicesBlock
                }
            }
            self.lock.unlock()

            if !stillStarted {
                if defaultStatus == noErr {
                    var addr = Self.defaultOutputPropertyAddress()
                    _ = AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addr, self.queue, defaultBlock)
                }
                if let registeredDevicesBlock {
                    var addr = Self.devicesListPropertyAddress()
                    _ = AudioObjectRemovePropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &addr, self.queue, registeredDevicesBlock)
                }
                return
            }

            _ = self.refresh(notifyIfChanged: true)
            if shouldAttachCatalog {
                _ = self.refreshCatalog(notifyIfChanged: true)
            }
        }
    }

    public func stop() {
        lock.lock()
        let defaultBlock = defaultOutputListenerBlock
        let devicesBlock = devicesListListenerBlock
        let perDevice = Array(devicePropertyListeners.values)
        defaultOutputListenerBlock = nil
        devicesListListenerBlock = nil
        devicePropertyListeners.removeAll()
        isStarted = false
        lock.unlock()

        guard defaultBlock != nil || devicesBlock != nil || !perDevice.isEmpty else {
            return
        }

        let targetQueue = self.queue
        let removeListeners = {
            if let defaultBlock {
                var defaultAddr = Self.defaultOutputPropertyAddress()
                _ = AudioObjectRemovePropertyListenerBlock(
                    AudioObjectID(kAudioObjectSystemObject),
                    &defaultAddr,
                    targetQueue,
                    defaultBlock
                )
            }

            if let devicesBlock {
                var devicesAddr = Self.devicesListPropertyAddress()
                _ = AudioObjectRemovePropertyListenerBlock(
                    AudioObjectID(kAudioObjectSystemObject),
                    &devicesAddr,
                    targetQueue,
                    devicesBlock
                )
            }

            for reg in perDevice {
                for addr in reg.addresses {
                    var copy = addr
                    _ = AudioObjectRemovePropertyListenerBlock(reg.deviceId, &copy, targetQueue, reg.block)
                }
            }
        }

        targetQueue.async(execute: removeListeners)
    }

    public func shouldCaptureExternalMonitorVolume(
        mode: AudioVolumeRoutingMode,
        cursorOnExternalMonitor: Bool,
        monitorSupportsVolume: Bool
    ) -> Bool {
        AudioRoutingPolicy.shouldCaptureExternalMonitorVolume(
            mode: mode,
            activeOutput: currentOutput,
            cursorOnExternalMonitor: cursorOnExternalMonitor,
            monitorSupportsVolume: monitorSupportsVolume
        )
    }

    // MARK: Private CoreAudio Listener Management

    private func reconcilePerDeviceListeners(for endpoints: [LocalAudioEndpointSnapshot]) {
        let activeDevices = endpoints.filter { ($0.isOutput || $0.isInput) && !$0.isFilteredFromStandardCatalog }
        let activeById = Dictionary(uniqueKeysWithValues: activeDevices.map { ($0.deviceId, $0) })

        var toRemove: [DeviceListenerRegistration] = []
        var toAdd: [LocalAudioEndpointSnapshot] = []

        lock.lock()
        for (devId, reg) in devicePropertyListeners {
            guard let ep = activeById[devId],
                  ep.isOutput == reg.hasOutput,
                  ep.isInput == reg.hasInput else {
                toRemove.append(reg)
                devicePropertyListeners.removeValue(forKey: devId)
                continue
            }
        }
        for ep in activeDevices where devicePropertyListeners[ep.deviceId] == nil {
            toAdd.append(ep)
        }
        lock.unlock()

        for reg in toRemove {
            for addr in reg.addresses {
                var copy = addr
                _ = AudioObjectRemovePropertyListenerBlock(reg.deviceId, &copy, queue, reg.block)
            }
        }

        for ep in toAdd {
            let devId = ep.deviceId
            let devUid = ep.deviceUid
            var candidateAddresses: [AudioObjectPropertyAddress] = []
            if ep.isOutput {
                candidateAddresses.append(contentsOf: [
                    AudioObjectPropertyAddress(
                        mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
                        mScope: kAudioDevicePropertyScopeOutput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                    AudioObjectPropertyAddress(
                        mSelector: kAudioDevicePropertyVolumeScalar,
                        mScope: kAudioDevicePropertyScopeOutput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                    AudioObjectPropertyAddress(
                        mSelector: kAudioDevicePropertyMute,
                        mScope: kAudioDevicePropertyScopeOutput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                    AudioObjectPropertyAddress(
                        mSelector: kAudioDevicePropertyDataSource,
                        mScope: kAudioDevicePropertyScopeOutput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                ])
            }
            if ep.isInput {
                candidateAddresses.append(contentsOf: [
                    AudioObjectPropertyAddress(
                        mSelector: kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
                        mScope: kAudioDevicePropertyScopeInput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                    AudioObjectPropertyAddress(
                        mSelector: kAudioDevicePropertyVolumeScalar,
                        mScope: kAudioDevicePropertyScopeInput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                    AudioObjectPropertyAddress(
                        mSelector: kAudioDevicePropertyMute,
                        mScope: kAudioDevicePropertyScopeInput,
                        mElement: kAudioObjectPropertyElementMain
                    ),
                ])
            }

            let block: AudioObjectPropertyListenerBlock = { [weak self] numAddresses, addressesPtr in
                guard let self else { return }
                var sawDataSourceChange = false
                var sawOutputVolumeOrMuteChange = false
                var sawInputVolumeOrMuteChange = false
                for i in 0..<Int(numAddresses) {
                    let addr = addressesPtr[i]
                    let sel = addr.mSelector
                    if sel == kAudioDevicePropertyDataSource {
                        sawDataSourceChange = true
                    } else if sel == kAudioHardwareServiceDeviceProperty_VirtualMainVolume
                        || sel == kAudioDevicePropertyVolumeScalar
                        || sel == kAudioDevicePropertyMute {
                        if addr.mScope == kAudioDevicePropertyScopeInput {
                            sawInputVolumeOrMuteChange = true
                        } else {
                            sawOutputVolumeOrMuteChange = true
                        }
                    }
                }
                if sawDataSourceChange {
                    _ = self.refreshCatalog(notifyIfChanged: true)
                }
                if sawOutputVolumeOrMuteChange {
                    let (vol, muted, _) = self.catalogReader.readEndpointVolumeAndMute(deviceId: devId)
                    _ = self.handleObservedHardwareVolumeChange(
                        deviceUid: devUid,
                        observedVolumePercent: vol,
                        observedMuted: muted
                    )
                }
                if sawInputVolumeOrMuteChange {
                    let (inVol, inMuted, _, _) = self.catalogReader.readInputEndpointVolumeAndMute(deviceId: devId)
                    _ = self.handleObservedHardwareInputVolumeChange(
                        deviceUid: devUid,
                        observedVolumePercent: inVol,
                        observedMuted: inMuted
                    )
                }
            }

            var registeredAddresses: [AudioObjectPropertyAddress] = []
            for addr in candidateAddresses {
                var copy = addr
                if AudioObjectHasProperty(devId, &copy),
                   AudioObjectAddPropertyListenerBlock(devId, &copy, queue, block) == noErr {
                    registeredAddresses.append(copy)
                }
            }

            if !registeredAddresses.isEmpty {
                let reg = DeviceListenerRegistration(
                    deviceId: devId,
                    deviceUid: devUid,
                    hasOutput: ep.isOutput,
                    hasInput: ep.isInput,
                    addresses: registeredAddresses,
                    block: block
                )
                lock.lock()
                if isStarted {
                    devicePropertyListeners[devId] = reg
                    lock.unlock()
                } else {
                    lock.unlock()
                    for addr in registeredAddresses {
                        var copy = addr
                        _ = AudioObjectRemovePropertyListenerBlock(devId, &copy, queue, block)
                    }
                }
            }
        }
    }

    private static func defaultOutputPropertyAddress() -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
    }

    private static func devicesListPropertyAddress() -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
    }
}

// MARK: - Strict Physical Display Audio Controller Matcher (RC-3)

public struct SmartDisplayAudioCandidate: Equatable, Sendable {
    public let id: UUID
    public let displayName: String
    public let linkedDisplayId: UInt32?
    public let linkedDisplayName: String?
    public let linkedVendorId: UInt32
    public let linkedModelId: UInt32
    public let linkedManufactureWeek: Int?
    public let linkedManufactureYear: Int?
    /// `true` = HDMI 下游链路，`false` = DisplayPort 下游链路，`nil` = 未知
    public let linkedTransportIsHdmi: Bool?
    public let isAutoSoftDisconnected: Bool
    /// 包含 Off-Host 自动软断连与用户/拓扑手动软断开两种状态。
    public let isSoftDisconnected: Bool
    public let online: Bool
    public let hasKnownVolume: Bool

    public init(
        id: UUID,
        displayName: String,
        linkedDisplayId: UInt32?,
        linkedDisplayName: String? = nil,
        linkedVendorId: UInt32 = 0,
        linkedModelId: UInt32 = 0,
        linkedManufactureWeek: Int? = nil,
        linkedManufactureYear: Int? = nil,
        linkedTransportIsHdmi: Bool? = nil,
        isAutoSoftDisconnected: Bool = false,
        isSoftDisconnected: Bool? = nil,
        online: Bool,
        hasKnownVolume: Bool = true
    ) {
        self.id = id
        self.displayName = displayName
        self.linkedDisplayId = linkedDisplayId
        self.linkedDisplayName = linkedDisplayName
        self.linkedVendorId = linkedVendorId
        self.linkedModelId = linkedModelId
        self.linkedManufactureWeek = linkedManufactureWeek
        self.linkedManufactureYear = linkedManufactureYear
        self.linkedTransportIsHdmi = linkedTransportIsHdmi
        self.isAutoSoftDisconnected = isAutoSoftDisconnected
        self.isSoftDisconnected = isSoftDisconnected ?? isAutoSoftDisconnected
        self.online = online
        self.hasKnownVolume = hasKnownVolume
    }
}

public struct SystemDisplayAudioCandidate: Equatable, Sendable {
    public let stableSettingsKey: String
    public let displayId: UInt32
    public let name: String
    public let vendorId: UInt32
    public let modelId: UInt32
    public let manufactureWeek: Int?
    public let manufactureYear: Int?
    /// `true` = HDMI 下游链路，`false` = DisplayPort 下游链路，`nil` = 未知
    public let transportIsHdmi: Bool?
    public let isActive: Bool
    public let isOnline: Bool
    public let isPhysicalExternal: Bool

    public init(
        stableSettingsKey: String,
        displayId: UInt32,
        name: String,
        vendorId: UInt32 = 0,
        modelId: UInt32 = 0,
        manufactureWeek: Int? = nil,
        manufactureYear: Int? = nil,
        transportIsHdmi: Bool? = nil,
        isActive: Bool = true,
        isOnline: Bool = true,
        isPhysicalExternal: Bool = true
    ) {
        self.stableSettingsKey = stableSettingsKey
        self.displayId = displayId
        self.name = name
        self.vendorId = vendorId
        self.modelId = modelId
        self.manufactureWeek = manufactureWeek
        self.manufactureYear = manufactureYear
        self.transportIsHdmi = transportIsHdmi
        self.isActive = isActive
        self.isOnline = isOnline
        self.isPhysicalExternal = isPhysicalExternal
    }
}

public struct ExternalDisplayAudioCandidate: Equatable, Sendable {
    public let displayKey: String
    public let displayName: String
    public let systemDisplayName: String?
    public let vendorId: UInt32
    public let modelId: UInt32
    public let manufactureWeek: Int?
    public let manufactureYear: Int?
    /// `true` = HDMI 下游链路，`false` = DisplayPort 下游链路，`nil` = 未知
    public let transportIsHdmi: Bool?
    public let isPhysicallyPresent: Bool
    public let isActive: Bool
    public let online: Bool

    public init(
        displayKey: String,
        displayName: String,
        systemDisplayName: String? = nil,
        vendorId: UInt32 = 0,
        modelId: UInt32 = 0,
        manufactureWeek: Int? = nil,
        manufactureYear: Int? = nil,
        transportIsHdmi: Bool? = nil,
        isPhysicallyPresent: Bool = true,
        isActive: Bool = true,
        online: Bool = true
    ) {
        self.displayKey = displayKey
        self.displayName = displayName
        self.systemDisplayName = systemDisplayName
        self.vendorId = vendorId
        self.modelId = modelId
        self.manufactureWeek = manufactureWeek
        self.manufactureYear = manufactureYear
        self.transportIsHdmi = transportIsHdmi
        self.isPhysicallyPresent = isPhysicallyPresent
        self.isActive = isActive
        self.online = online
    }
}

public enum DisplayAudioControllerMatcher {
    private static let redmiKeywords = ["redmi", "g pro", "27u", "xiaomi", "mi monitor", "xmi"]

    public static func edidMatchesDeviceUid(vendorId: UInt32, modelId: UInt32, deviceUid: String) -> Bool {
        guard vendorId != 0, modelId != 0 else { return false }
        let uidUpper = deviceUid.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        guard !uidUpper.isEmpty else { return false }
        let vendorHex = String(format: "%04X", vendorId & 0xFFFF)
        let modelBeHex = String(format: "%04X", modelId & 0xFFFF)
        let swappedModel = ((modelId & 0xFF) << 8) | ((modelId >> 8) & 0xFF)
        let modelLeHex = String(format: "%04X", swappedModel & 0xFFFF)
        let prefixLe = vendorHex + modelLeHex
        let prefixBe = vendorHex + modelBeHex
        return uidUpper.hasPrefix(prefixLe) || uidUpper.hasPrefix(prefixBe)
            || uidUpper.contains(prefixLe) || uidUpper.contains(prefixBe)
    }

    /// 解析 CoreAudio 外接显示器音频 UID 中的 EDID 生产周/年字段（格式 `VVVVMMMM-SSSS-SSSS-WWYY-...`，如 `1323` = 2025 年第 19 周）。
    /// 返回 `true` 匹配、`false` 明确冲突、`nil` 任一方无可用生产周/年信息。
    public static func edidDateMatchesDeviceUid(
        week: Int?,
        year: Int?,
        deviceUid: String
    ) -> Bool? {
        guard let week, let year, week > 0, week <= 54, year >= 1990, year <= 2245 else {
            return nil
        }
        let parts = deviceUid
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .uppercased()
            .split(separator: "-")
        guard parts.count >= 4, parts[3].count == 4 else { return nil }
        let token = String(parts[3])
        guard token.allSatisfy(\.isHexDigit) else { return nil }
        let expected = String(format: "%02X%02X", week & 0xFF, (year - 1990) & 0xFF)
        return token == expected
    }

    /// 比对 CoreAudio 传输类别（HDMI / DisplayPort）与显示器物理链路族。
    /// 返回 `true` 匹配、`false` 明确冲突、`nil` 无法确定。
    public static func transportMatches(
        endpointTransport: AudioOutputTransportCategory,
        linkedTransportIsHdmi: Bool?
    ) -> Bool? {
        guard let linkedTransportIsHdmi else { return nil }
        switch endpointTransport {
        case .hdmi:
            return linkedTransportIsHdmi
        case .displayPort:
            return !linkedTransportIsHdmi
        default:
            return nil
        }
    }

    private static func hasExplicitEdidDateConflict(
        endpoint: LocalAudioEndpointSnapshot,
        week: Int?,
        year: Int?
    ) -> Bool {
        edidDateMatchesDeviceUid(week: week, year: year, deviceUid: endpoint.deviceUid) == false
    }

    private static func hasExactEdidDateMatch(
        endpoint: LocalAudioEndpointSnapshot,
        week: Int?,
        year: Int?
    ) -> Bool {
        edidDateMatchesDeviceUid(week: week, year: year, deviceUid: endpoint.deviceUid) == true
    }

    private static func hasExplicitHardwareConflict(
        endpoint: LocalAudioEndpointSnapshot,
        week: Int?,
        year: Int?,
        transportIsHdmi: Bool?
    ) -> Bool {
        if hasExplicitEdidDateConflict(endpoint: endpoint, week: week, year: year) {
            return true
        }
        if transportMatches(endpointTransport: endpoint.transport, linkedTransportIsHdmi: transportIsHdmi) == false {
            return true
        }
        return false
    }

    /// 检测某端点是否与指定物理参数存在冲突无关的精确 EDID 生产周/年匹配（用于保护软断开同型号屏精确归属）。
    public static func hasConflictFreeExactEdidDateMatch(
        endpoint: LocalAudioEndpointSnapshot,
        week: Int?,
        year: Int?,
        transportIsHdmi: Bool?
    ) -> Bool {
        !hasExplicitHardwareConflict(
            endpoint: endpoint,
            week: week,
            year: year,
            transportIsHdmi: transportIsHdmi
        ) && hasExactEdidDateMatch(endpoint: endpoint, week: week, year: year)
    }

    private static func hardwareSpecificityScore(
        endpoint: LocalAudioEndpointSnapshot,
        vendorId: UInt32,
        modelId: UInt32,
        week: Int?,
        year: Int?,
        transportIsHdmi: Bool?
    ) -> Int {
        var score = 0
        if edidMatchesDeviceUid(vendorId: vendorId, modelId: modelId, deviceUid: endpoint.deviceUid) {
            score += 10
        }
        if edidDateMatchesDeviceUid(week: week, year: year, deviceUid: endpoint.deviceUid) == true {
            score += 40
        }
        if transportMatches(endpointTransport: endpoint.transport, linkedTransportIsHdmi: transportIsHdmi) == true {
            score += 20
        }
        return score
    }

    private static func namesMatch(_ audioName: String, _ candidateName: String?) -> Bool {
        guard let candidateName else { return false }
        let a = audioName.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let b = candidateName.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !a.isEmpty, !b.isEmpty else { return false }
        return a == b || a.contains(b) || b.contains(a)
    }

    /// 检测某 CoreAudio 外接显示器音频端点是否精确归属于一台已软断连（自动或手动）的智能显示器。
    /// 用于同型号多屏场景（例如 1 台 DP 竖屏已切至 Windows 软断连 + 1 台 HDMI 横屏在线）：
    /// 防止软断连屏的残留 CoreAudio 端点被张冠李戴绑定到另一台在线同型号显示器。
    public static func matchSoftDisconnectedSmartDisplay(
        for endpoint: LocalAudioEndpointSnapshot,
        candidates allCandidates: [SmartDisplayAudioCandidate],
        excluding usedIds: Set<UUID> = [],
        hasOtherUnboundActiveExternalDisplays: Bool = false
    ) -> SmartDisplayAudioCandidate? {
        let softDisconnected = allCandidates.filter {
            !usedIds.contains($0.id) && $0.linkedDisplayId != nil && $0.isSoftDisconnected
        }
        guard !softDisconnected.isEmpty else { return nil }

        // 1. 精确硬件指纹命中（EDID 厂商/型号 + 生产周/年 或 HDMI/DP 链路族一致且无冲突）
        let exactMatches = softDisconnected
            .filter { cand in
                guard edidMatchesDeviceUid(
                    vendorId: cand.linkedVendorId,
                    modelId: cand.linkedModelId,
                    deviceUid: endpoint.deviceUid
                ) else { return false }
                guard !hasExplicitHardwareConflict(
                    endpoint: endpoint,
                    week: cand.linkedManufactureWeek,
                    year: cand.linkedManufactureYear,
                    transportIsHdmi: cand.linkedTransportIsHdmi
                ) else { return false }
                let dateOk = hasExactEdidDateMatch(
                    endpoint: endpoint,
                    week: cand.linkedManufactureWeek,
                    year: cand.linkedManufactureYear
                )
                let transportOk = transportMatches(
                    endpointTransport: endpoint.transport,
                    linkedTransportIsHdmi: cand.linkedTransportIsHdmi
                ) == true
                return dateOk || transportOk
            }
            .sorted { a, b in
                hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: a.linkedVendorId,
                    modelId: a.linkedModelId,
                    week: a.linkedManufactureWeek,
                    year: a.linkedManufactureYear,
                    transportIsHdmi: a.linkedTransportIsHdmi
                ) > hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: b.linkedVendorId,
                    modelId: b.linkedModelId,
                    week: b.linkedManufactureWeek,
                    year: b.linkedManufactureYear,
                    transportIsHdmi: b.linkedTransportIsHdmi
                )
            }
        if let best = exactMatches.first {
            return best
        }

        // 2. 若所有在线活跃智能屏均与该端点存在明确硬件冲突（或已全部被占用），且不存在其他未绑定非智能活跃外接屏，
        //    且某软断连屏 EDID 命中且无冲突，也归属该软断连屏
        guard !hasOtherUnboundActiveExternalDisplays else { return nil }
        let activeUnbound = allCandidates.filter {
            !usedIds.contains($0.id) && $0.linkedDisplayId != nil && !$0.isSoftDisconnected
        }
        let hasCompatibleActive = activeUnbound.contains { cand in
            edidMatchesDeviceUid(
                vendorId: cand.linkedVendorId,
                modelId: cand.linkedModelId,
                deviceUid: endpoint.deviceUid
            ) && !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: cand.linkedManufactureWeek,
                year: cand.linkedManufactureYear,
                transportIsHdmi: cand.linkedTransportIsHdmi
            )
        }
        if !hasCompatibleActive {
            return softDisconnected.first { cand in
                edidMatchesDeviceUid(
                    vendorId: cand.linkedVendorId,
                    modelId: cand.linkedModelId,
                    deviceUid: endpoint.deviceUid
                ) && !hasExplicitHardwareConflict(
                    endpoint: endpoint,
                    week: cand.linkedManufactureWeek,
                    year: cand.linkedManufactureYear,
                    transportIsHdmi: cand.linkedTransportIsHdmi
                )
            }
        }
        return nil
    }

    private static func matchSmartDisplayPool(
        for endpoint: LocalAudioEndpointSnapshot,
        pool candidates: [SmartDisplayAudioCandidate]
    ) -> SmartDisplayAudioCandidate? {
        guard !candidates.isEmpty else { return nil }

        // 1. EDID vendor/model (+ exact EDID date / HDMI-vs-DP transport disambiguation) or linked system display name
        let edidOrSysNameMatches = candidates
            .filter { cand in
                edidMatchesDeviceUid(vendorId: cand.linkedVendorId, modelId: cand.linkedModelId, deviceUid: endpoint.deviceUid)
                    || namesMatch(endpoint.name, cand.linkedDisplayName)
            }
            .sorted { a, b in
                let sa = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: a.linkedVendorId,
                    modelId: a.linkedModelId,
                    week: a.linkedManufactureWeek,
                    year: a.linkedManufactureYear,
                    transportIsHdmi: a.linkedTransportIsHdmi
                )
                let sb = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: b.linkedVendorId,
                    modelId: b.linkedModelId,
                    week: b.linkedManufactureWeek,
                    year: b.linkedManufactureYear,
                    transportIsHdmi: b.linkedTransportIsHdmi
                )
                if sa != sb { return sa > sb }
                if a.online != b.online { return a.online }
                return false
            }
        if let best = edidOrSysNameMatches.first {
            return best
        }

        // 2. Profile displayName exact/contains match (prefer online)
        let profileNameMatches = candidates.filter { namesMatch(endpoint.name, $0.displayName) }
        if let best = profileNameMatches.first(where: \.online) ?? profileNameMatches.first {
            return best
        }

        // 3. Redmi/Xiaomi keyword match (prefer online)
        let lower = endpoint.name.lowercased()
        if redmiKeywords.contains(where: { lower.contains($0) }) {
            return candidates.first(where: \.online) ?? candidates.first
        }

        // 4. Unique physically attached smart monitor fallback for external display audio endpoints
        if candidates.count == 1 && (endpoint.outputKind == .displaySpeaker || endpoint.transport.isExternalDisplayAudio) {
            return candidates[0]
        }

        return nil
    }

    public static func matchSmartDisplay(
        for endpoint: LocalAudioEndpointSnapshot,
        candidates allCandidates: [SmartDisplayAudioCandidate],
        excluding usedIds: Set<UUID> = [],
        allowTransportConflictFallback: Bool = false
    ) -> SmartDisplayAudioCandidate? {
        let activeSmart = allCandidates.filter {
            !usedIds.contains($0.id)
                && $0.linkedDisplayId != nil
                && !$0.isSoftDisconnected
        }
        guard !activeSmart.isEmpty else { return nil }

        // Strict conflict-free active smart display match first
        let strictCandidates = activeSmart.filter {
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: $0.linkedManufactureWeek,
                year: $0.linkedManufactureYear,
                transportIsHdmi: $0.linkedTransportIsHdmi
            )
        }
        if let best = matchSmartDisplayPool(for: endpoint, pool: strictCandidates) {
            let bestHasExactDate = hasExactEdidDateMatch(
                endpoint: endpoint,
                week: best.linkedManufactureWeek,
                year: best.linkedManufactureYear
            )
            // 仅当存在无冲突且精确命中 EDID 生产日期的软断连智能屏、而活跃智能屏未命中生产日期时才让路返回 nil；
            // 双同接口（如双 USB-C/DP）同批次或无日期 UID 时，无冲突活跃智能屏严格优先，避免退化丢失 BLE/ADB 控音。
            let hasSoftConflictFreeExactDateMatch = allCandidates.contains { cand in
                !usedIds.contains(cand.id)
                    && cand.linkedDisplayId != nil
                    && cand.isSoftDisconnected
                    && hasConflictFreeExactEdidDateMatch(
                        endpoint: endpoint,
                        week: cand.linkedManufactureWeek,
                        year: cand.linkedManufactureYear,
                        transportIsHdmi: cand.linkedTransportIsHdmi
                    )
            }
            if hasSoftConflictFreeExactDateMatch && !bestHasExactDate {
                return nil
            }
            return best
        }

        // Optional safe transport-conflict-relaxed fallback (e.g., USB-C/HDMI dock misreporting DP)
        guard allowTransportConflictFallback else { return nil }

        // 放宽传输冲突回退时，仍绝不抢占精确命中 EDID 生产日期的软断连智能屏
        let hasSoftExactDateMatch = allCandidates.contains { cand in
            !usedIds.contains(cand.id)
                && cand.linkedDisplayId != nil
                && cand.isSoftDisconnected
                && hasExactEdidDateMatch(
                    endpoint: endpoint,
                    week: cand.linkedManufactureWeek,
                    year: cand.linkedManufactureYear
                )
        }
        if hasSoftExactDateMatch {
            return nil
        }

        let relaxedCandidates = activeSmart.filter {
            !hasExplicitEdidDateConflict(
                endpoint: endpoint,
                week: $0.linkedManufactureWeek,
                year: $0.linkedManufactureYear
            )
        }
        if let best = matchSmartDisplayPool(for: endpoint, pool: relaxedCandidates) {
            return best
        }

        return nil
    }

    public static func matchExternalDisplay(
        for endpoint: LocalAudioEndpointSnapshot,
        candidates allCandidates: [ExternalDisplayAudioCandidate],
        excluding usedKeys: Set<String> = [],
        allowTransportConflictFallback: Bool = true
    ) -> ExternalDisplayAudioCandidate? {
        let eligible = allCandidates.filter {
            $0.isPhysicallyPresent && !usedKeys.contains($0.displayKey)
        }
        guard !eligible.isEmpty else { return nil }

        let activePool = eligible.filter(\.isActive)
        let inactivePool = eligible.filter { !$0.isActive }
        let isExternalDisplayEndpoint = (endpoint.outputKind == .displaySpeaker || endpoint.transport.isExternalDisplayAudio)

        func sortExternal(_ pool: [ExternalDisplayAudioCandidate]) -> [ExternalDisplayAudioCandidate] {
            pool.sorted { a, b in
                let sa = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: a.vendorId,
                    modelId: a.modelId,
                    week: a.manufactureWeek,
                    year: a.manufactureYear,
                    transportIsHdmi: a.transportIsHdmi
                )
                let sb = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: b.vendorId,
                    modelId: b.modelId,
                    week: b.manufactureWeek,
                    year: b.manufactureYear,
                    transportIsHdmi: b.transportIsHdmi
                )
                if sa != sb { return sa > sb }
                if a.online != b.online { return a.online }
                return a.displayKey < b.displayKey
            }
        }

        func matchWithinPool(_ pool: [ExternalDisplayAudioCandidate]) -> ExternalDisplayAudioCandidate? {
            guard !pool.isEmpty else { return nil }
            let edidOrSysMatches = sortExternal(pool.filter { cand in
                edidMatchesDeviceUid(vendorId: cand.vendorId, modelId: cand.modelId, deviceUid: endpoint.deviceUid)
                    || namesMatch(endpoint.name, cand.systemDisplayName)
            })
            if let best = edidOrSysMatches.first {
                return best
            }
            let nameMatches = pool.filter { namesMatch(endpoint.name, $0.displayName) }
            if let best = nameMatches.first(where: \.online) ?? nameMatches.first {
                return best
            }
            if pool.count == 1 && isExternalDisplayEndpoint {
                return pool[0]
            }
            return nil
        }

        // Step 1: Conflict-free active external displays (highest priority)
        let activeNoConflict = activePool.filter {
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: $0.manufactureWeek,
                year: $0.manufactureYear,
                transportIsHdmi: $0.transportIsHdmi
            )
        }
        if let best = matchWithinPool(activeNoConflict) {
            return best
        }

        // Step 2: Exact EDID manufacture date match on conflict-free soft-disconnected/inactive display
        let inactiveExactDate = inactivePool.filter { cand in
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: cand.manufactureWeek,
                year: cand.manufactureYear,
                transportIsHdmi: cand.transportIsHdmi
            ) && hasExactEdidDateMatch(
                endpoint: endpoint,
                week: cand.manufactureWeek,
                year: cand.manufactureYear
            )
        }
        if let best = sortExternal(inactiveExactDate).first {
            return best
        }

        // Step 3: Safe transport-conflict fallback for active pool (handles HDMI/DP adapter misreporting)
        if allowTransportConflictFallback && !activePool.isEmpty {
            let activeNoDateConflict = activePool.filter {
                !hasExplicitEdidDateConflict(
                    endpoint: endpoint,
                    week: $0.manufactureWeek,
                    year: $0.manufactureYear
                )
            }
            if let best = matchWithinPool(activeNoDateConflict) {
                return best
            }
            let hasInactiveExactDate = inactivePool.contains {
                hasExactEdidDateMatch(
                    endpoint: endpoint,
                    week: $0.manufactureWeek,
                    year: $0.manufactureYear
                )
            }
            if activePool.count == 1 && !hasInactiveExactDate && isExternalDisplayEndpoint {
                return activePool[0]
            }
        }

        // Step 4: Remaining conflict-free inactive displays fallback
        let inactiveNoConflict = inactivePool.filter {
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: $0.manufactureWeek,
                year: $0.manufactureYear,
                transportIsHdmi: $0.transportIsHdmi
            )
        }
        return matchWithinPool(inactiveNoConflict)
    }

    /// 匹配本机缓存的全部外接物理显示器（包含 `isActive == false / isOnline == false` 的未配对或非智能软断开屏）：
    /// 严格遵循「活跃外接物理屏优先 + 精确 EDID 日期保护软断开屏 + 活跃池传输冲突安全降级回退」。
    public static func matchSystemDisplay(
        for endpoint: LocalAudioEndpointSnapshot,
        candidates allCandidates: [SystemDisplayAudioCandidate],
        excluding usedKeys: Set<String> = [],
        allowTransportConflictFallback: Bool = true
    ) -> SystemDisplayAudioCandidate? {
        let eligible = allCandidates.filter { cand in
            cand.isPhysicalExternal
                && !cand.stableSettingsKey.isEmpty
                && !usedKeys.contains(cand.stableSettingsKey)
        }
        guard !eligible.isEmpty else { return nil }

        let activePool = eligible.filter(\.isActive)
        let inactivePool = eligible.filter { !$0.isActive }
        let isExternalDisplayEndpoint = (endpoint.outputKind == .displaySpeaker || endpoint.transport.isExternalDisplayAudio)

        func matchesEdidOrName(_ cand: SystemDisplayAudioCandidate) -> Bool {
            edidMatchesDeviceUid(
                vendorId: cand.vendorId,
                modelId: cand.modelId,
                deviceUid: endpoint.deviceUid
            ) || namesMatch(endpoint.name, cand.name)
        }

        func sortSystem(_ pool: [SystemDisplayAudioCandidate]) -> [SystemDisplayAudioCandidate] {
            pool.sorted { a, b in
                let sa = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: a.vendorId,
                    modelId: a.modelId,
                    week: a.manufactureWeek,
                    year: a.manufactureYear,
                    transportIsHdmi: a.transportIsHdmi
                )
                let sb = hardwareSpecificityScore(
                    endpoint: endpoint,
                    vendorId: b.vendorId,
                    modelId: b.modelId,
                    week: b.manufactureWeek,
                    year: b.manufactureYear,
                    transportIsHdmi: b.transportIsHdmi
                )
                if sa != sb { return sa > sb }
                if a.isOnline != b.isOnline { return a.isOnline }
                return a.stableSettingsKey < b.stableSettingsKey
            }
        }

        // Step 1: Conflict-free active external displays (highest priority)
        let activeNoConflict = activePool.filter {
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: $0.manufactureWeek,
                year: $0.manufactureYear,
                transportIsHdmi: $0.transportIsHdmi
            )
        }
        if let best = sortSystem(activeNoConflict.filter(matchesEdidOrName)).first {
            return best
        }
        if activeNoConflict.count == 1 && isExternalDisplayEndpoint {
            return activeNoConflict[0]
        }

        // Step 2: Exact EDID manufacture date match on conflict-free soft-disconnected/inactive display
        let inactiveExactDate = inactivePool.filter { cand in
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: cand.manufactureWeek,
                year: cand.manufactureYear,
                transportIsHdmi: cand.transportIsHdmi
            ) && hasExactEdidDateMatch(
                endpoint: endpoint,
                week: cand.manufactureWeek,
                year: cand.manufactureYear
            )
        }
        if let best = sortSystem(inactiveExactDate).first {
            return best
        }

        // Step 3: Safe transport-conflict fallback for active pool (handles HDMI/DP adapter misreporting)
        if allowTransportConflictFallback && !activePool.isEmpty {
            // Step 3a: Relax HDMI/DP transport conflict only; still respect explicit EDID date conflict
            let activeNoDateConflict = activePool.filter {
                !hasExplicitEdidDateConflict(
                    endpoint: endpoint,
                    week: $0.manufactureWeek,
                    year: $0.manufactureYear
                )
            }
            if let best = sortSystem(activeNoDateConflict.filter(matchesEdidOrName)).first {
                return best
            }
            if activeNoDateConflict.count == 1 && isExternalDisplayEndpoint {
                return activeNoDateConflict[0]
            }
            // Step 3b: Unique unbound active external physical display fallback when no inactive exact date match exists
            let hasInactiveExactDate = inactivePool.contains {
                hasExactEdidDateMatch(
                    endpoint: endpoint,
                    week: $0.manufactureWeek,
                    year: $0.manufactureYear
                )
            }
            if activePool.count == 1 && !hasInactiveExactDate && isExternalDisplayEndpoint {
                return activePool[0]
            }
        }

        // Step 4: Remaining conflict-free inactive displays fallback
        let inactiveNoConflict = inactivePool.filter {
            !hasExplicitHardwareConflict(
                endpoint: endpoint,
                week: $0.manufactureWeek,
                year: $0.manufactureYear,
                transportIsHdmi: $0.transportIsHdmi
            )
        }
        if let best = sortSystem(inactiveNoConflict.filter(matchesEdidOrName)).first {
            return best
        }
        if inactiveNoConflict.count == 1 && isExternalDisplayEndpoint {
            return inactiveNoConflict[0]
        }

        return nil
    }

    static func matchSystemDisplay(
        for endpoint: LocalAudioEndpointSnapshot,
        systemDisplays: [SystemDisplayInfo],
        excluding usedKeys: Set<String> = [],
        allowTransportConflictFallback: Bool = true
    ) -> SystemDisplayInfo? {
        let candidates: [SystemDisplayAudioCandidate] = systemDisplays.map { disp in
            SystemDisplayAudioCandidate(
                stableSettingsKey: disp.stableSettingsKey,
                displayId: disp.id,
                name: disp.name,
                vendorId: disp.vendorId,
                modelId: disp.modelId,
                manufactureWeek: disp.manufactureWeek,
                manufactureYear: disp.manufactureYear,
                transportIsHdmi: disp.transportFamily.map { $0 == .hdmi },
                isActive: disp.isActive,
                isOnline: disp.isOnline,
                isPhysicalExternal: disp.isPhysicalExternal
            )
        }
        guard let matched = matchSystemDisplay(
            for: endpoint,
            candidates: candidates,
            excluding: usedKeys,
            allowTransportConflictFallback: allowTransportConflictFallback
        ) else {
            return nil
        }
        return systemDisplays.first(where: { $0.stableSettingsKey == matched.stableSettingsKey })
    }
}
