import Carbon.HIToolbox
import CoreGraphics
import Foundation

// MARK: - 信号源枚举（与 SourceItem 硬件 ID 一一对应）

enum InputSource: String, CaseIterable, Codable, Equatable, Hashable, Identifiable {
    case dp
    case hdmi1
    case hdmi2
    case usbc

    var id: String { rawValue }

    var sourceId: Int {
        switch self {
        case .dp: return 29
        case .hdmi1: return 23
        case .hdmi2: return 24
        case .usbc: return 30
        }
    }

    var displayName: String {
        switch self {
        case .dp: return "DP"
        case .hdmi1: return "HDMI 1"
        case .hdmi2: return "HDMI 2"
        case .usbc: return "USB-C"
        }
    }

    var symbolName: String {
        self == .usbc ? "cable.connector" : "display"
    }

    var carbonHotKeyId: UInt32 {
        switch self {
        case .dp: return 1
        case .hdmi1: return 2
        case .hdmi2: return 3
        case .usbc: return 4
        }
    }

    /// 默认支持的物理信号源（剔除 Redmi G Pro 27U 不存在的幽灵 USB-C 30）
    static let defaultSupportedCases: [InputSource] = [.dp, .hdmi1, .hdmi2]

    /// 根据显示器上报的 `supportedSourceIds` 返回可展示/可绑定的信号源列表：
    /// - 未传或为空时默认返回 `[.dp, .hdmi1, .hdmi2]`；
    /// - 仅当 `supportedSourceIds` 显式包含 `30` 时才包含 `.usbc`。
    static func supportedCases(for supportedSourceIds: Set<Int>?) -> [InputSource] {
        guard let supportedSourceIds, !supportedSourceIds.isEmpty else {
            return defaultSupportedCases
        }
        let filtered = allCases.filter { supportedSourceIds.contains($0.sourceId) }
        return filtered.isEmpty ? defaultSupportedCases : filtered
    }

    static func from(sourceId: Int) -> InputSource? {
        allCases.first { $0.sourceId == sourceId }
    }
}

// MARK: - 全局热键绑定模型（Carbon 键码 + 修饰键掩码）

struct HotkeyBinding: Codable, Equatable, Hashable {
    static let escapeKeyCode = UInt16(kVK_Escape)
    static let controlMask = UInt32(controlKey)
    static let optionMask = UInt32(optionKey)
    static let shiftMask = UInt32(shiftKey)
    static let commandMask = UInt32(cmdKey)

    static let allowedModifiersMask: UInt32 = controlMask | optionMask | shiftMask | commandMask
    /// 必须至少包含 Control / Option / Command 之一，禁止裸键或单 Shift 劫持日常输入
    static let requiredPrimaryModifiersMask: UInt32 = controlMask | optionMask | commandMask

    let keyCode: UInt32
    let carbonModifiers: UInt32

    init(keyCode: UInt32, carbonModifiers: UInt32) {
        self.keyCode = keyCode
        self.carbonModifiers = carbonModifiers & Self.allowedModifiersMask
    }

    private enum CodingKeys: String, CodingKey {
        case keyCode
        case carbonModifiers
    }

    init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let decodedKeyCode = try container.decode(UInt32.self, forKey: .keyCode)
        let decodedMods = try container.decode(UInt32.self, forKey: .carbonModifiers)
        self.init(keyCode: decodedKeyCode, carbonModifiers: decodedMods)
    }

    static func makeValid(keyCode: UInt32, carbonModifiers: UInt32) -> HotkeyBinding? {
        let candidate = HotkeyBinding(keyCode: keyCode, carbonModifiers: carbonModifiers)
        return candidate.isValid ? candidate : nil
    }

    var hasRequiredPrimaryModifier: Bool {
        (carbonModifiers & Self.requiredPrimaryModifiersMask) != 0
    }

    var isValid: Bool {
        hasRequiredPrimaryModifier && Self.isBindableKeyCode(keyCode)
    }

    var modifierDisplayString: String {
        var result = ""
        if (carbonModifiers & Self.controlMask) != 0 { result.append("⌃") }
        if (carbonModifiers & Self.optionMask) != 0 { result.append("⌥") }
        if (carbonModifiers & Self.shiftMask) != 0 { result.append("⇧") }
        if (carbonModifiers & Self.commandMask) != 0 { result.append("⌘") }
        return result
    }

    var keyDisplayString: String {
        Self.keyName(for: keyCode)
    }

    var displayString: String {
        modifierDisplayString + keyDisplayString
    }

    static func isBindableKeyCode(_ keyCode: UInt32) -> Bool {
        guard keyCode <= 0x7F else { return false }
        switch Int(keyCode) {
        case kVK_Escape,
             kVK_Command,
             kVK_RightCommand,
             kVK_Shift,
             kVK_RightShift,
             kVK_CapsLock,
             kVK_Option,
             kVK_RightOption,
             kVK_Control,
             kVK_RightControl,
             kVK_Function:
            return false
        default:
            return true
        }
    }

    static func keyName(for keyCode: UInt32) -> String {
        switch Int(keyCode) {
        // 数字键
        case kVK_ANSI_0: return "0"
        case kVK_ANSI_1: return "1"
        case kVK_ANSI_2: return "2"
        case kVK_ANSI_3: return "3"
        case kVK_ANSI_4: return "4"
        case kVK_ANSI_5: return "5"
        case kVK_ANSI_6: return "6"
        case kVK_ANSI_7: return "7"
        case kVK_ANSI_8: return "8"
        case kVK_ANSI_9: return "9"

        // 字母键
        case kVK_ANSI_A: return "A"
        case kVK_ANSI_B: return "B"
        case kVK_ANSI_C: return "C"
        case kVK_ANSI_D: return "D"
        case kVK_ANSI_E: return "E"
        case kVK_ANSI_F: return "F"
        case kVK_ANSI_G: return "G"
        case kVK_ANSI_H: return "H"
        case kVK_ANSI_I: return "I"
        case kVK_ANSI_J: return "J"
        case kVK_ANSI_K: return "K"
        case kVK_ANSI_L: return "L"
        case kVK_ANSI_M: return "M"
        case kVK_ANSI_N: return "N"
        case kVK_ANSI_O: return "O"
        case kVK_ANSI_P: return "P"
        case kVK_ANSI_Q: return "Q"
        case kVK_ANSI_R: return "R"
        case kVK_ANSI_S: return "S"
        case kVK_ANSI_T: return "T"
        case kVK_ANSI_U: return "U"
        case kVK_ANSI_V: return "V"
        case kVK_ANSI_W: return "W"
        case kVK_ANSI_X: return "X"
        case kVK_ANSI_Y: return "Y"
        case kVK_ANSI_Z: return "Z"

        // 功能键 F1–F20
        case kVK_F1: return "F1"
        case kVK_F2: return "F2"
        case kVK_F3: return "F3"
        case kVK_F4: return "F4"
        case kVK_F5: return "F5"
        case kVK_F6: return "F6"
        case kVK_F7: return "F7"
        case kVK_F8: return "F8"
        case kVK_F9: return "F9"
        case kVK_F10: return "F10"
        case kVK_F11: return "F11"
        case kVK_F12: return "F12"
        case kVK_F13: return "F13"
        case kVK_F14: return "F14"
        case kVK_F15: return "F15"
        case kVK_F16: return "F16"
        case kVK_F17: return "F17"
        case kVK_F18: return "F18"
        case kVK_F19: return "F19"
        case kVK_F20: return "F20"

        // 方向键
        case kVK_LeftArrow: return "←"
        case kVK_RightArrow: return "→"
        case kVK_DownArrow: return "↓"
        case kVK_UpArrow: return "↑"

        // 编辑与导航键
        case kVK_Space: return "Space"
        case kVK_Return: return "↩"
        case kVK_Tab: return "⇥"
        case kVK_Delete: return "⌫"
        case kVK_ForwardDelete: return "⌦"
        case kVK_Home: return "↖"
        case kVK_End: return "↘"
        case kVK_PageUp: return "⇞"
        case kVK_PageDown: return "⇟"
        case kVK_Help: return "Help"
        case kVK_Escape: return "Esc"

        // 标点符号键
        case kVK_ANSI_Minus: return "-"
        case kVK_ANSI_Equal: return "="
        case kVK_ANSI_LeftBracket: return "["
        case kVK_ANSI_RightBracket: return "]"
        case kVK_ANSI_Backslash: return #"\"#
        case kVK_ANSI_Semicolon: return ";"
        case kVK_ANSI_Quote: return "'"
        case kVK_ANSI_Comma: return ","
        case kVK_ANSI_Period: return "."
        case kVK_ANSI_Slash: return "/"
        case kVK_ANSI_Grave: return "`"
        case kVK_ISO_Section: return "§"

        // 数字小键盘
        case kVK_ANSI_Keypad0: return "KP0"
        case kVK_ANSI_Keypad1: return "KP1"
        case kVK_ANSI_Keypad2: return "KP2"
        case kVK_ANSI_Keypad3: return "KP3"
        case kVK_ANSI_Keypad4: return "KP4"
        case kVK_ANSI_Keypad5: return "KP5"
        case kVK_ANSI_Keypad6: return "KP6"
        case kVK_ANSI_Keypad7: return "KP7"
        case kVK_ANSI_Keypad8: return "KP8"
        case kVK_ANSI_Keypad9: return "KP9"
        case kVK_ANSI_KeypadDecimal: return "KP."
        case kVK_ANSI_KeypadMultiply: return "KP*"
        case kVK_ANSI_KeypadPlus: return "KP+"
        case kVK_ANSI_KeypadClear: return "Clear"
        case kVK_ANSI_KeypadDivide: return "KP/"
        case kVK_ANSI_KeypadEnter: return "KP↩"
        case kVK_ANSI_KeypadMinus: return "KP-"
        case kVK_ANSI_KeypadEquals: return "KP="

        default:
            return "Key\(keyCode)"
        }
    }
}

// MARK: - 切源作用目标与纯路由解析器（可单元测试）

enum InputHotkeyTarget: Codable, Equatable {
    case selected
    case cursor
    case allOnline
    case monitor(UUID)
}

enum InputHotkeyResolver {
    struct MonitorCandidate: Equatable {
        let id: UUID
        let linkedDisplayId: UInt32?
        let isOnline: Bool
        var linkedDisplayUUID: String? = nil
    }

    /// 解析全局切源热键命中的在线目标显示器列表（保持配置顺序）
    static func resolveTargets(
        for target: InputHotkeyTarget,
        monitors: [MonitorCandidate],
        selectedMonitorId: UUID?,
        cursorDisplayId: CGDirectDisplayID? = nil,
        systemDisplays: [SystemDisplayInfo] = []
    ) -> [UUID] {
        guard !monitors.isEmpty else { return [] }

        func resolveSelected() -> [UUID] {
            let picked = selectedMonitorId.flatMap { sel in
                monitors.first(where: { $0.id == sel })
            } ?? monitors.first
            guard let picked, picked.isOnline else { return [] }
            return [picked.id]
        }

        switch target {
        case .allOnline:
            return monitors.filter(\.isOnline).map(\.id)

        case .selected:
            return resolveSelected()

        case .cursor:
            if let cursorDisplayId {
                let bindings = monitors.map {
                    DisplayCursorResolver.MonitorBinding(
                        monitorId: $0.id,
                        linkedDisplayId: $0.linkedDisplayId,
                        isOnline: $0.isOnline,
                        linkedDisplayUUID: $0.linkedDisplayUUID
                    )
                }
                if let matched = DisplayCursorResolver.resolveMonitor(
                    atDisplayId: cursorDisplayId,
                    displays: systemDisplays,
                    monitors: bindings
                ) {
                    return [matched]
                }
            }
            return resolveSelected()

        case .monitor(let targetId):
            if let exact = monitors.first(where: { $0.id == targetId }) {
                return exact.isOnline ? [exact.id] : []
            }
            return resolveSelected()
        }
    }

    /// 解析主面板信号源点击目标：开启「多屏同步」且已配置 >= 2 台显示器时联动所有在线显示器
    static func resolvePanelTargets(
        syncEnabled: Bool,
        monitors: [MonitorCandidate],
        initiatedMonitorId: UUID
    ) -> [UUID] {
        if syncEnabled && monitors.count >= 2 {
            return monitors.filter(\.isOnline).map(\.id)
        }
        guard let exact = monitors.first(where: { $0.id == initiatedMonitorId }),
              exact.isOnline else {
            return []
        }
        return [exact.id]
    }
}

// MARK: - UserDefaults 持久化存储

final class InputHotkeyStore {
    static let bindingsKey = "MonitorSwitch.inputHotkeys.v1"
    static let targetKey = "MonitorSwitch.inputHotkeyTarget.v1"
    static let syncPanelKey = "MonitorSwitch.syncInputSwitchInPanel"

    private let defaults: UserDefaults

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    func allBindings() -> [InputSource: HotkeyBinding] {
        guard let data = defaults.data(forKey: Self.bindingsKey),
              let rawMap = try? JSONDecoder().decode([String: HotkeyBinding].self, from: data) else {
            return [:]
        }
        var result: [InputSource: HotkeyBinding] = [:]
        var usedCombos = Set<HotkeyBinding>()
        for source in InputSource.allCases {
            if let binding = rawMap[source.rawValue],
               binding.isValid,
               !usedCombos.contains(binding) {
                result[source] = binding
                usedCombos.insert(binding)
            }
        }
        return result
    }

    func binding(for source: InputSource) -> HotkeyBinding? {
        allBindings()[source]
    }

    /// 绑定或清除某个信号源的全局热键；若新组合键此前已绑在其他信号源上，自动解除旧冲突绑定
    @discardableResult
    func setBinding(_ binding: HotkeyBinding?, for source: InputSource) -> Bool {
        var current = allBindings()
        if let binding {
            guard binding.isValid else { return false }
            for (otherSource, otherBinding) in current where otherSource != source && otherBinding == binding {
                current.removeValue(forKey: otherSource)
            }
            current[source] = binding
        } else {
            current.removeValue(forKey: source)
        }
        persistBindings(current)
        return true
    }

    var inputHotkeyTarget: InputHotkeyTarget {
        get {
            guard let data = defaults.data(forKey: Self.targetKey),
                  let decoded = try? JSONDecoder().decode(InputHotkeyTarget.self, from: data) else {
                return .allOnline
            }
            return decoded
        }
        set {
            if let data = try? JSONEncoder().encode(newValue) {
                defaults.set(data, forKey: Self.targetKey)
            }
        }
    }

    var syncInputSwitchInPanel: Bool {
        get { defaults.bool(forKey: Self.syncPanelKey) }
        set { defaults.set(newValue, forKey: Self.syncPanelKey) }
    }

    private func persistBindings(_ bindings: [InputSource: HotkeyBinding]) {
        if bindings.isEmpty {
            defaults.removeObject(forKey: Self.bindingsKey)
            return
        }
        var rawMap: [String: HotkeyBinding] = [:]
        for (source, binding) in bindings where binding.isValid {
            rawMap[source.rawValue] = binding
        }
        if let data = try? JSONEncoder().encode(rawMap) {
            defaults.set(data, forKey: Self.bindingsKey)
        }
    }
}
