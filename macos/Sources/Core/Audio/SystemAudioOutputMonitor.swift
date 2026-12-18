import CoreAudio
import Foundation

/// 系统默认音频输出设备的传输通道分类。
/// 仅显示器传输通道（HDMI / DisplayPort / Thunderbolt）属于外接显示器音频，
/// 其余（蓝牙/耳机/USB 声卡/内置扬声器/虚拟设备/未知）均视为非显示器音频。
enum AudioOutputTransportCategory: String, Codable, Equatable, Sendable {
    case hdmi
    case displayPort
    case thunderbolt
    case bluetooth
    case usb
    case builtIn
    case virtual
    case unknown

    var isExternalDisplayAudio: Bool {
        switch self {
        case .hdmi, .displayPort, .thunderbolt:
            return true
        case .bluetooth, .usb, .builtIn, .virtual, .unknown:
            return false
        }
    }
}

/// 当前系统默认音频输出设备的只读快照信息。
struct AudioOutputDeviceInfo: Equatable, Sendable {
    let deviceId: UInt32
    let name: String
    let transport: AudioOutputTransportCategory

    var isExternalDisplayAudio: Bool {
        transport.isExternalDisplayAudio
    }
}

/// 外接显示器音量键路由策略模式。
enum AudioVolumeRoutingMode: String, Codable, Equatable, Sendable {
    /// 默认策略：仅当系统默认音频输出为外接显示器音频（HDMI/DP/Thunderbolt）时接管音量键。
    case followActiveOutputDevice
    /// 强制策略：忽略当前默认音频输出设备，只要光标在外接屏且支持音量控制即接管。
    case alwaysControlCursorMonitor
}

/// 纯函数智能音频路由策略与 CoreAudio 传输类型映射（零硬件依赖，便于单测）。
struct AudioRoutingPolicy {
    static func shouldCaptureExternalMonitorVolume(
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

    static func classifyTransportType(_ rawTransport: UInt32) -> AudioOutputTransportCategory {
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

/// 可注入的默认音频输出读取协议，便于单元测试替换 CoreAudio 硬件调用。
protocol SystemAudioOutputReading: Sendable {
    func readDefaultOutputDevice() -> AudioOutputDeviceInfo?
}

/// 基于 CoreAudio 的默认音频输出读取器。
struct CoreAudioOutputDeviceReader: SystemAudioOutputReading {
    func readDefaultOutputDevice() -> AudioOutputDeviceInfo? {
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

        let transport = readTransportCategory(for: deviceId)
        let name = readDeviceName(for: deviceId)
        return AudioOutputDeviceInfo(deviceId: deviceId, name: name, transport: transport)
    }

    private func readTransportCategory(for deviceId: AudioDeviceID) -> AudioOutputTransportCategory {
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

    private func readDeviceName(for deviceId: AudioDeviceID) -> String {
        var nameRef: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        var nameAddress = AudioObjectPropertyAddress(
            mSelector: kAudioObjectPropertyName,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )

        let status = AudioObjectGetPropertyData(
            deviceId,
            &nameAddress,
            0,
            nil,
            &size,
            &nameRef
        )
        guard status == noErr, let cfName = nameRef?.takeRetainedValue() else {
            return ""
        }
        return cfName as String
    }
}

/// 监听 macOS 默认音频输出设备切换的轻量级监视器。
final class SystemAudioOutputMonitor {
    private let reader: SystemAudioOutputReading
    private let queue: DispatchQueue
    private let lock = NSLock()

    private var _currentOutput: AudioOutputDeviceInfo?
    private var _onChange: ((AudioOutputDeviceInfo?) -> Void)?
    private var listenerBlock: AudioObjectPropertyListenerBlock?

    var currentOutput: AudioOutputDeviceInfo? {
        lock.lock()
        defer { lock.unlock() }
        return _currentOutput
    }

    var onChange: ((AudioOutputDeviceInfo?) -> Void)? {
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

    init(
        reader: SystemAudioOutputReading = CoreAudioOutputDeviceReader(),
        queue: DispatchQueue = DispatchQueue(label: "com.midisplay.audio-output-monitor", qos: .utility)
    ) {
        self.reader = reader
        self.queue = queue
        self._currentOutput = reader.readDefaultOutputDevice()
    }

    deinit {
        stop()
    }

    @discardableResult
    func refresh(notifyIfChanged: Bool = false) -> AudioOutputDeviceInfo? {
        let latest = reader.readDefaultOutputDevice()
        let callback: ((AudioOutputDeviceInfo?) -> Void)?
        let didChange: Bool

        lock.lock()
        didChange = (_currentOutput != latest)
        _currentOutput = latest
        callback = notifyIfChanged && didChange ? _onChange : nil
        lock.unlock()

        callback?(latest)
        return latest
    }

    func start() {
        lock.lock()
        if listenerBlock != nil {
            lock.unlock()
            return
        }

        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.refresh(notifyIfChanged: true)
        }
        var address = Self.defaultOutputPropertyAddress()
        let status = AudioObjectAddPropertyListenerBlock(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            queue,
            block
        )
        if status == noErr {
            listenerBlock = block
        }
        lock.unlock()

        _ = refresh(notifyIfChanged: false)
    }

    func stop() {
        lock.lock()
        guard let block = listenerBlock else {
            lock.unlock()
            return
        }
        listenerBlock = nil
        lock.unlock()

        var address = Self.defaultOutputPropertyAddress()
        _ = AudioObjectRemovePropertyListenerBlock(
            AudioObjectID(kAudioObjectSystemObject),
            &address,
            queue,
            block
        )
    }

    func shouldCaptureExternalMonitorVolume(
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

    private static func defaultOutputPropertyAddress() -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
    }
}
