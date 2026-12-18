import Carbon.HIToolbox
import Foundation

// MARK: - 全局热键 Carbon 注册冲突状态与错误映射（纯模型，供 GlobalHotkeyManager 与单元测试共用）

/// 单个信号源全局快捷键在 Carbon `RegisterEventHotKey` 中的实时注册状态。
enum InputHotkeyRegistrationStatus: Equatable, Sendable {
    case unregistered
    case registered(HotkeyBinding)
    case conflict(binding: HotkeyBinding, osStatus: OSStatus, reason: String)
    case failed(binding: HotkeyBinding, osStatus: OSStatus, reason: String)

    var isConflict: Bool {
        if case .conflict = self { return true }
        return false
    }

    var hasError: Bool {
        switch self {
        case .conflict, .failed:
            return true
        case .unregistered, .registered:
            return false
        }
    }

    var errorReason: String? {
        switch self {
        case .conflict(_, _, let reason), .failed(_, _, let reason):
            return reason
        case .unregistered, .registered:
            return nil
        }
    }

    var osStatus: OSStatus? {
        switch self {
        case .unregistered:
            return nil
        case .registered:
            return noErr
        case .conflict(_, let code, _), .failed(_, let code, _):
            return code
        }
    }

    var binding: HotkeyBinding? {
        switch self {
        case .unregistered:
            return nil
        case .registered(let binding),
             .conflict(let binding, _, _),
             .failed(let binding, _, _):
            return binding
        }
    }
}

/// Carbon `RegisterEventHotKey` 返回码（含 `-9878` `eventHotKeyExistsErr`）到中文冲突状态的纯函数映射。
enum InputHotkeyRegistrationMapper {
    /// Carbon `eventHotKeyExistsErr`（快捷键已被系统或其他应用占用）
    static let eventHotKeyExistsStatus: OSStatus = OSStatus(eventHotKeyExistsErr) // -9878

    static func map(binding: HotkeyBinding, osStatus: OSStatus) -> InputHotkeyRegistrationStatus {
        if osStatus == noErr {
            return .registered(binding)
        }
        if osStatus == eventHotKeyExistsStatus {
            return .conflict(
                binding: binding,
                osStatus: osStatus,
                reason: "快捷键 \(binding.displayString) 与其他应用或系统快捷键冲突（错误码 \(osStatus)），请改绑其他组合键"
            )
        }
        return .failed(
            binding: binding,
            osStatus: osStatus,
            reason: "快捷键 \(binding.displayString) 注册失败（系统错误码 \(osStatus)），请更换其他组合键"
        )
    }
}

/// 跨信号源追踪所有热键注册冲突状态的纯值类型容器（便于单测与 UI 状态发布）。
struct InputHotkeyConflictTracker: Equatable, Sendable {
    private(set) var statuses: [InputSource: InputHotkeyRegistrationStatus] = [:]

    mutating func reset() {
        statuses.removeAll()
    }

    @discardableResult
    mutating func record(
        source: InputSource,
        binding: HotkeyBinding,
        osStatus: OSStatus
    ) -> InputHotkeyRegistrationStatus {
        let mapped = InputHotkeyRegistrationMapper.map(binding: binding, osStatus: osStatus)
        statuses[source] = mapped
        return mapped
    }

    mutating func remove(source: InputSource) {
        statuses.removeValue(forKey: source)
    }

    var conflicts: [InputSource: InputHotkeyRegistrationStatus] {
        statuses.filter { $0.value.hasError }
    }

    var hasAnyConflict: Bool {
        statuses.values.contains(where: \.hasError)
    }

    func status(for source: InputSource) -> InputHotkeyRegistrationStatus {
        statuses[source] ?? .unregistered
    }

    func conflictMessage(for source: InputSource) -> String? {
        statuses[source]?.errorReason
    }
}
