import Carbon.HIToolbox
import CoreGraphics
import Foundation

// MARK: - USB HID Usage Page 0x07 <-> macOS CGKeyCode 双向映射表（严格对齐 Soft KVM Wire Contract v1 Section 3）

enum HidKeyMap {
    /// USB HID Usage ID (Page 0x07) 常用常量
    enum Usage {
        static let returnKey: UInt16 = 0x28
        static let escape: UInt16 = 0x29
        static let backspace: UInt16 = 0x2A
        static let tab: UInt16 = 0x2B
        static let space: UInt16 = 0x2C
        static let capsLock: UInt16 = 0x39

        static let printScreen: UInt16 = 0x46
        static let scrollLock: UInt16 = 0x47
        static let pause: UInt16 = 0x48

        static let leftControl: UInt16 = 0xE0
        static let leftShift: UInt16 = 0xE1
        static let leftAlt: UInt16 = 0xE2
        static let leftGui: UInt16 = 0xE3
        static let rightControl: UInt16 = 0xE4
        static let rightShift: UInt16 = 0xE5
        static let rightAlt: UInt16 = 0xE6
        static let rightGui: UInt16 = 0xE7
    }

    // macOS IOKit 设备相关左右修饰键位掩码（用于精确区分左右 Shift/Ctrl/Opt/Cmd 的按下与抬起）
    private static let nxDeviceLControlMask: UInt64 = 0x0000_0001
    private static let nxDeviceLShiftMask: UInt64 = 0x0000_0002
    private static let nxDeviceRShiftMask: UInt64 = 0x0000_0004
    private static let nxDeviceLCommandMask: UInt64 = 0x0000_0008
    private static let nxDeviceRCommandMask: UInt64 = 0x0000_0010
    private static let nxDeviceLOptionMask: UInt64 = 0x0000_0020
    private static let nxDeviceROptionMask: UInt64 = 0x0000_0040
    private static let nxDeviceRControlMask: UInt64 = 0x0000_2000

    /// 需要由 `synthesizeEventFlags` 覆盖的所有修饰键与设备左右键标志位掩码（保留 `CGEvent` 自身内部非修饰标志位如 `0x20000000` / `0x100`）
    static let allModifierAndDeviceFlagsMask: UInt64 =
        CGEventFlags.maskAlphaShift.rawValue
        | CGEventFlags.maskShift.rawValue
        | CGEventFlags.maskControl.rawValue
        | CGEventFlags.maskAlternate.rawValue
        | CGEventFlags.maskCommand.rawValue
        | CGEventFlags.maskNumericPad.rawValue
        | CGEventFlags.maskSecondaryFn.rawValue
        | nxDeviceLControlMask
        | nxDeviceRControlMask
        | nxDeviceLShiftMask
        | nxDeviceRShiftMask
        | nxDeviceLOptionMask
        | nxDeviceROptionMask
        | nxDeviceLCommandMask
        | nxDeviceRCommandMask

    /// 不可打印的控制/导航/功能键码集合（禁止对其调用 `keyboardSetUnicodeString`，避免破坏 `Shift+Arrow`/`Shift+Tab`/`Option+Backspace` 等行为）
    private static let nonPrintableKeyCodes: Set<CGKeyCode> = [
        CGKeyCode(kVK_Return),
        CGKeyCode(kVK_Tab),
        CGKeyCode(kVK_Delete),
        CGKeyCode(kVK_Escape),
        CGKeyCode(kVK_ForwardDelete),
        CGKeyCode(kVK_Help),
        CGKeyCode(kVK_Home),
        CGKeyCode(kVK_End),
        CGKeyCode(kVK_PageUp),
        CGKeyCode(kVK_PageDown),
        CGKeyCode(kVK_LeftArrow),
        CGKeyCode(kVK_RightArrow),
        CGKeyCode(kVK_DownArrow),
        CGKeyCode(kVK_UpArrow),
        CGKeyCode(kVK_ANSI_KeypadClear),
        CGKeyCode(kVK_ANSI_KeypadEnter),
        CGKeyCode(kVK_F1), CGKeyCode(kVK_F2), CGKeyCode(kVK_F3), CGKeyCode(kVK_F4),
        CGKeyCode(kVK_F5), CGKeyCode(kVK_F6), CGKeyCode(kVK_F7), CGKeyCode(kVK_F8),
        CGKeyCode(kVK_F9), CGKeyCode(kVK_F10), CGKeyCode(kVK_F11), CGKeyCode(kVK_F12),
        CGKeyCode(kVK_F13), CGKeyCode(kVK_F14), CGKeyCode(kVK_F15), CGKeyCode(kVK_F16),
        CGKeyCode(kVK_F17), CGKeyCode(kVK_F18), CGKeyCode(kVK_F19), CGKeyCode(kVK_F20),
        CGKeyCode(kVK_JIS_Kana),
        CGKeyCode(kVK_JIS_Eisu),
        contextMenuKeyCode,
    ]

    /// macOS 非官方但标准的 ContextMenu / Application 键码
    static let contextMenuKeyCode: CGKeyCode = 0x6E

    /// 主双向 1:1 映射条目（覆盖字母、数字、标点、F1..F20、导航键、方向键、完整小键盘、国际键及 8 个左右修饰键）
    static let primaryPairs: [(cgKeyCode: CGKeyCode, hidUsage: UInt16)] = [
        // 0x04..0x1D: A..Z
        (CGKeyCode(kVK_ANSI_A), 0x04),
        (CGKeyCode(kVK_ANSI_B), 0x05),
        (CGKeyCode(kVK_ANSI_C), 0x06),
        (CGKeyCode(kVK_ANSI_D), 0x07),
        (CGKeyCode(kVK_ANSI_E), 0x08),
        (CGKeyCode(kVK_ANSI_F), 0x09),
        (CGKeyCode(kVK_ANSI_G), 0x0A),
        (CGKeyCode(kVK_ANSI_H), 0x0B),
        (CGKeyCode(kVK_ANSI_I), 0x0C),
        (CGKeyCode(kVK_ANSI_J), 0x0D),
        (CGKeyCode(kVK_ANSI_K), 0x0E),
        (CGKeyCode(kVK_ANSI_L), 0x0F),
        (CGKeyCode(kVK_ANSI_M), 0x10),
        (CGKeyCode(kVK_ANSI_N), 0x11),
        (CGKeyCode(kVK_ANSI_O), 0x12),
        (CGKeyCode(kVK_ANSI_P), 0x13),
        (CGKeyCode(kVK_ANSI_Q), 0x14),
        (CGKeyCode(kVK_ANSI_R), 0x15),
        (CGKeyCode(kVK_ANSI_S), 0x16),
        (CGKeyCode(kVK_ANSI_T), 0x17),
        (CGKeyCode(kVK_ANSI_U), 0x18),
        (CGKeyCode(kVK_ANSI_V), 0x19),
        (CGKeyCode(kVK_ANSI_W), 0x1A),
        (CGKeyCode(kVK_ANSI_X), 0x1B),
        (CGKeyCode(kVK_ANSI_Y), 0x1C),
        (CGKeyCode(kVK_ANSI_Z), 0x1D),

        // 0x1E..0x27: 1..9, 0
        (CGKeyCode(kVK_ANSI_1), 0x1E),
        (CGKeyCode(kVK_ANSI_2), 0x1F),
        (CGKeyCode(kVK_ANSI_3), 0x20),
        (CGKeyCode(kVK_ANSI_4), 0x21),
        (CGKeyCode(kVK_ANSI_5), 0x22),
        (CGKeyCode(kVK_ANSI_6), 0x23),
        (CGKeyCode(kVK_ANSI_7), 0x24),
        (CGKeyCode(kVK_ANSI_8), 0x25),
        (CGKeyCode(kVK_ANSI_9), 0x26),
        (CGKeyCode(kVK_ANSI_0), 0x27),

        // 0x28..0x2C: Control & Whitespace
        (CGKeyCode(kVK_Return), 0x28),
        (CGKeyCode(kVK_Escape), 0x29),
        (CGKeyCode(kVK_Delete), 0x2A),
        (CGKeyCode(kVK_Tab), 0x2B),
        (CGKeyCode(kVK_Space), 0x2C),

        // 0x2D..0x38: Punctuation
        (CGKeyCode(kVK_ANSI_Minus), 0x2D),
        (CGKeyCode(kVK_ANSI_Equal), 0x2E),
        (CGKeyCode(kVK_ANSI_LeftBracket), 0x2F),
        (CGKeyCode(kVK_ANSI_RightBracket), 0x30),
        (CGKeyCode(kVK_ANSI_Backslash), 0x31),
        (CGKeyCode(kVK_ANSI_Semicolon), 0x33),
        (CGKeyCode(kVK_ANSI_Quote), 0x34),
        (CGKeyCode(kVK_ANSI_Grave), 0x35),
        (CGKeyCode(kVK_ANSI_Comma), 0x36),
        (CGKeyCode(kVK_ANSI_Period), 0x37),
        (CGKeyCode(kVK_ANSI_Slash), 0x38),

        // 0x39: CapsLock
        (CGKeyCode(kVK_CapsLock), 0x39),

        // 0x3A..0x45: F1..F12
        (CGKeyCode(kVK_F1), 0x3A),
        (CGKeyCode(kVK_F2), 0x3B),
        (CGKeyCode(kVK_F3), 0x3C),
        (CGKeyCode(kVK_F4), 0x3D),
        (CGKeyCode(kVK_F5), 0x3E),
        (CGKeyCode(kVK_F6), 0x3F),
        (CGKeyCode(kVK_F7), 0x40),
        (CGKeyCode(kVK_F8), 0x41),
        (CGKeyCode(kVK_F9), 0x42),
        (CGKeyCode(kVK_F10), 0x43),
        (CGKeyCode(kVK_F11), 0x44),
        (CGKeyCode(kVK_F12), 0x45),

        // 0x49..0x4E: Navigation Cluster
        (CGKeyCode(kVK_Help), 0x49),
        (CGKeyCode(kVK_Home), 0x4A),
        (CGKeyCode(kVK_PageUp), 0x4B),
        (CGKeyCode(kVK_ForwardDelete), 0x4C),
        (CGKeyCode(kVK_End), 0x4D),
        (CGKeyCode(kVK_PageDown), 0x4E),

        // 0x4F..0x52: Arrows
        (CGKeyCode(kVK_RightArrow), 0x4F),
        (CGKeyCode(kVK_LeftArrow), 0x50),
        (CGKeyCode(kVK_DownArrow), 0x51),
        (CGKeyCode(kVK_UpArrow), 0x52),

        // 0x53..0x63, 0x67: Keypad
        (CGKeyCode(kVK_ANSI_KeypadClear), 0x53),
        (CGKeyCode(kVK_ANSI_KeypadDivide), 0x54),
        (CGKeyCode(kVK_ANSI_KeypadMultiply), 0x55),
        (CGKeyCode(kVK_ANSI_KeypadMinus), 0x56),
        (CGKeyCode(kVK_ANSI_KeypadPlus), 0x57),
        (CGKeyCode(kVK_ANSI_KeypadEnter), 0x58),
        (CGKeyCode(kVK_ANSI_Keypad1), 0x59),
        (CGKeyCode(kVK_ANSI_Keypad2), 0x5A),
        (CGKeyCode(kVK_ANSI_Keypad3), 0x5B),
        (CGKeyCode(kVK_ANSI_Keypad4), 0x5C),
        (CGKeyCode(kVK_ANSI_Keypad5), 0x5D),
        (CGKeyCode(kVK_ANSI_Keypad6), 0x5E),
        (CGKeyCode(kVK_ANSI_Keypad7), 0x5F),
        (CGKeyCode(kVK_ANSI_Keypad8), 0x60),
        (CGKeyCode(kVK_ANSI_Keypad9), 0x61),
        (CGKeyCode(kVK_ANSI_Keypad0), 0x62),
        (CGKeyCode(kVK_ANSI_KeypadDecimal), 0x63),
        (CGKeyCode(kVK_ANSI_KeypadEquals), 0x67),

        // 0x64..0x65, 0x85, 0x87, 0x89, 0x90, 0x91: International & Application
        (CGKeyCode(kVK_ISO_Section), 0x64),
        (contextMenuKeyCode, 0x65),
        (CGKeyCode(kVK_JIS_KeypadComma), 0x85),
        (CGKeyCode(kVK_JIS_Underscore), 0x87),
        (CGKeyCode(kVK_JIS_Yen), 0x89),
        (CGKeyCode(kVK_JIS_Kana), 0x90),
        (CGKeyCode(kVK_JIS_Eisu), 0x91),

        // 0x68..0x6F: F13..F20
        (CGKeyCode(kVK_F13), 0x68),
        (CGKeyCode(kVK_F14), 0x69),
        (CGKeyCode(kVK_F15), 0x6A),
        (CGKeyCode(kVK_F16), 0x6B),
        (CGKeyCode(kVK_F17), 0x6C),
        (CGKeyCode(kVK_F18), 0x6D),
        (CGKeyCode(kVK_F19), 0x6E),
        (CGKeyCode(kVK_F20), 0x6F),

        // 0xE0..0xE7: Left & Right Modifiers
        (CGKeyCode(kVK_Control), 0xE0),
        (CGKeyCode(kVK_Shift), 0xE1),
        (CGKeyCode(kVK_Option), 0xE2),
        (CGKeyCode(kVK_Command), 0xE3),
        (CGKeyCode(kVK_RightControl), 0xE4),
        (CGKeyCode(kVK_RightShift), 0xE5),
        (CGKeyCode(kVK_RightOption), 0xE6),
        (CGKeyCode(kVK_RightCommand), 0xE7),
    ]

    /// 额外单向 HID -> CGKeyCode 别名（如 Windows 的 PrintScreen/ScrollLock/Pause -> macOS F13/F14/F15）
    private static let hidAliasesToCGKeyCode: [UInt16: CGKeyCode] = [
        0x32: CGKeyCode(kVK_ANSI_Backslash), // Non-US # and ~
        0x46: CGKeyCode(kVK_F13),            // PrintScreen
        0x47: CGKeyCode(kVK_F14),            // ScrollLock
        0x48: CGKeyCode(kVK_F15),            // Pause
    ]

    private static let cgToHidTable: [CGKeyCode: UInt16] = {
        var map: [CGKeyCode: UInt16] = [:]
        map.reserveCapacity(primaryPairs.count)
        for pair in primaryPairs {
            map[pair.cgKeyCode] = pair.hidUsage
        }
        return map
    }()

    private static let hidToCgTable: [UInt16: CGKeyCode] = {
        var map: [UInt16: CGKeyCode] = [:]
        map.reserveCapacity(primaryPairs.count + hidAliasesToCGKeyCode.count)
        for pair in primaryPairs {
            map[pair.hidUsage] = pair.cgKeyCode
        }
        for (hid, cg) in hidAliasesToCGKeyCode where map[hid] == nil {
            map[hid] = cg
        }
        return map
    }()

    private static let keypadAndArrowKeyCodes: Set<CGKeyCode> = [
        CGKeyCode(kVK_ANSI_KeypadClear),
        CGKeyCode(kVK_ANSI_KeypadDivide),
        CGKeyCode(kVK_ANSI_KeypadMultiply),
        CGKeyCode(kVK_ANSI_KeypadMinus),
        CGKeyCode(kVK_ANSI_KeypadPlus),
        CGKeyCode(kVK_ANSI_KeypadEnter),
        CGKeyCode(kVK_ANSI_Keypad0),
        CGKeyCode(kVK_ANSI_Keypad1),
        CGKeyCode(kVK_ANSI_Keypad2),
        CGKeyCode(kVK_ANSI_Keypad3),
        CGKeyCode(kVK_ANSI_Keypad4),
        CGKeyCode(kVK_ANSI_Keypad5),
        CGKeyCode(kVK_ANSI_Keypad6),
        CGKeyCode(kVK_ANSI_Keypad7),
        CGKeyCode(kVK_ANSI_Keypad8),
        CGKeyCode(kVK_ANSI_Keypad9),
        CGKeyCode(kVK_ANSI_KeypadDecimal),
        CGKeyCode(kVK_ANSI_KeypadEquals),
        CGKeyCode(kVK_RightArrow),
        CGKeyCode(kVK_LeftArrow),
        CGKeyCode(kVK_DownArrow),
        CGKeyCode(kVK_UpArrow),
    ]

    private static let secondaryFnKeyCodes: Set<CGKeyCode> = [
        CGKeyCode(kVK_F1), CGKeyCode(kVK_F2), CGKeyCode(kVK_F3), CGKeyCode(kVK_F4),
        CGKeyCode(kVK_F5), CGKeyCode(kVK_F6), CGKeyCode(kVK_F7), CGKeyCode(kVK_F8),
        CGKeyCode(kVK_F9), CGKeyCode(kVK_F10), CGKeyCode(kVK_F11), CGKeyCode(kVK_F12),
        CGKeyCode(kVK_F13), CGKeyCode(kVK_F14), CGKeyCode(kVK_F15), CGKeyCode(kVK_F16),
        CGKeyCode(kVK_F17), CGKeyCode(kVK_F18), CGKeyCode(kVK_F19), CGKeyCode(kVK_F20),
        CGKeyCode(kVK_Help), CGKeyCode(kVK_Home), CGKeyCode(kVK_PageUp),
        CGKeyCode(kVK_ForwardDelete), CGKeyCode(kVK_End), CGKeyCode(kVK_PageDown),
        CGKeyCode(kVK_RightArrow), CGKeyCode(kVK_LeftArrow),
        CGKeyCode(kVK_DownArrow), CGKeyCode(kVK_UpArrow),
    ]

    // MARK: - 双向查表与 Command <-> Control 互换

    static func hidUsage(for cgKeyCode: CGKeyCode) -> UInt16? {
        cgToHidTable[cgKeyCode]
    }

    static func cgKeyCode(for hidUsage: UInt16) -> CGKeyCode? {
        hidToCgTable[hidUsage]
    }

    /// 固定跨平台物理修饰键位对称映射（Mac ⇄ Windows）：
    /// - Mac `Option (⌥, 0xE2/0xE6)` ↔ Windows `Win (0xE3/0xE7)`
    /// - Mac `Command (⌘, 0xE3/0xE7)` ↔ Windows `Alt (0xE2/0xE6)`
    /// - `Control (0xE0/0xE4)` 与 `Shift (0xE1/0xE5)` 保持原键不变。
    static func applyCrossOsModifierMap(_ hidUsage: UInt16) -> UInt16 {
        switch hidUsage {
        case Usage.leftAlt: return Usage.leftGui
        case Usage.leftGui: return Usage.leftAlt
        case Usage.rightAlt: return Usage.rightGui
        case Usage.rightGui: return Usage.rightAlt
        default: return hidUsage
        }
    }

    /// 按双端 OS 同构/异构关系决定修饰键直通或跨系统互换：
    /// - 当 `peerOs` 非空且经 `PeerWireConstants.normalizeOsTag` 归一化后与 `localOs` 相同（如 `Mac ↔ Mac` 或 `Windows ↔ Windows`），
    ///   原样直通 `hidUsage`（零键位互换，避免 `⌘+C` 误变 `⌥+C`）；
    /// - 当异构（`Mac ↔ Windows`）或 `peerOs == nil`（兼容未携带拓扑的旧握手默认异构回退）时，调用 `applyCrossOsModifierMap`。
    static func applyPeerModifierMap(_ hidUsage: UInt16, localOs: String, peerOs: String?) -> UInt16 {
        if let normalizedLocal = PeerWireConstants.normalizeOsTag(localOs),
           let normalizedPeer = PeerWireConstants.normalizeOsTag(peerOs),
           normalizedLocal == normalizedPeer {
            return hidUsage
        }
        return applyCrossOsModifierMap(hidUsage)
    }

    /// 兼容旧调用签名：统一执行 `Option ↔ Win`、`Cmd ↔ Alt` 映射
    static func applySwapCmdCtrl(_ hidUsage: UInt16, swap: Bool) -> UInt16 {
        guard swap else { return hidUsage }
        return applyCrossOsModifierMap(hidUsage)
    }

    static func isModifier(_ hidUsage: UInt16) -> Bool {
        hidUsage >= Usage.leftControl && hidUsage <= Usage.rightGui
    }

    static func isModifierKeyCode(_ cgKeyCode: CGKeyCode) -> Bool {
        guard let usage = hidUsage(for: cgKeyCode) else { return false }
        return isModifier(usage) || usage == Usage.capsLock
    }

    /// 从当前按住的 USB HID 修饰键集合合成 macOS `CGEventFlags`（同时写入设备相关左右键掩码）。
    static func synthesizeEventFlags(
        heldHidModifiers: Set<UInt16>,
        capsLockOn: Bool = false,
        forKeyCode keyCode: CGKeyCode? = nil
    ) -> CGEventFlags {
        var raw: UInt64 = 0

        if heldHidModifiers.contains(Usage.leftControl) {
            raw |= CGEventFlags.maskControl.rawValue | nxDeviceLControlMask
        }
        if heldHidModifiers.contains(Usage.rightControl) {
            raw |= CGEventFlags.maskControl.rawValue | nxDeviceRControlMask
        }
        if heldHidModifiers.contains(Usage.leftShift) {
            raw |= CGEventFlags.maskShift.rawValue | nxDeviceLShiftMask
        }
        if heldHidModifiers.contains(Usage.rightShift) {
            raw |= CGEventFlags.maskShift.rawValue | nxDeviceRShiftMask
        }
        if heldHidModifiers.contains(Usage.leftAlt) {
            raw |= CGEventFlags.maskAlternate.rawValue | nxDeviceLOptionMask
        }
        if heldHidModifiers.contains(Usage.rightAlt) {
            raw |= CGEventFlags.maskAlternate.rawValue | nxDeviceROptionMask
        }
        if heldHidModifiers.contains(Usage.leftGui) {
            raw |= CGEventFlags.maskCommand.rawValue | nxDeviceLCommandMask
        }
        if heldHidModifiers.contains(Usage.rightGui) {
            raw |= CGEventFlags.maskCommand.rawValue | nxDeviceRCommandMask
        }
        if capsLockOn {
            raw |= CGEventFlags.maskAlphaShift.rawValue
        }
        if let keyCode {
            if keypadAndArrowKeyCodes.contains(keyCode) {
                raw |= CGEventFlags.maskNumericPad.rawValue
            }
            if secondaryFnKeyCodes.contains(keyCode) {
                raw |= CGEventFlags.maskSecondaryFn.rawValue
            }
        }
        return CGEventFlags(rawValue: raw)
    }

    /// 在保留 `CGEvent` 自身非修饰内部标志位（如 `0x20000000` / `0x100`）的前提下写入合成修饰键标志位。
    static func applyingSynthesizedFlags(
        to existingFlags: CGEventFlags,
        heldHidModifiers: Set<UInt16>,
        capsLockOn: Bool = false,
        forKeyCode keyCode: CGKeyCode? = nil
    ) -> CGEventFlags {
        let synthesized = synthesizeEventFlags(
            heldHidModifiers: heldHidModifiers,
            capsLockOn: capsLockOn,
            forKeyCode: keyCode
        )
        let nonModBits = existingFlags.rawValue & ~allModifierAndDeviceFlagsMask
        return CGEventFlags(rawValue: nonModBits | synthesized.rawValue)
    }

    /// 根据 `.hidSystemState` 硬件修饰标志清洗本地残留修饰标志与按键集合（防止系统窗口/焦点切换吞掉 `flagsChanged` 导致光环常亮）。
    static func reconcileModifierFlags(
        currentFlags: CGEventFlags,
        hardwareFlags: CGEventFlags,
        heldKeyCodes: inout Set<UInt16>
    ) -> CGEventFlags {
        var raw = currentFlags.rawValue
        let groups: [(CGEventFlags, UInt64, Int, Int)] = [
            (.maskControl, nxDeviceLControlMask | nxDeviceRControlMask, kVK_Control, kVK_RightControl),
            (.maskAlternate, nxDeviceLOptionMask | nxDeviceROptionMask, kVK_Option, kVK_RightOption),
            (.maskShift, nxDeviceLShiftMask | nxDeviceRShiftMask, kVK_Shift, kVK_RightShift),
            (.maskCommand, nxDeviceLCommandMask | nxDeviceRCommandMask, kVK_Command, kVK_RightCommand),
        ]
        for (genericMask, devicePairMask, leftCode, rightCode) in groups {
            if !hardwareFlags.contains(genericMask) {
                raw &= ~(genericMask.rawValue | devicePairMask)
                heldKeyCodes.remove(UInt16(leftCode))
                heldKeyCodes.remove(UInt16(rightCode))
            } else {
                raw |= genericMask.rawValue
                if (hardwareFlags.rawValue & devicePairMask) != 0 {
                    raw = (raw & ~devicePairMask) | (hardwareFlags.rawValue & devicePairMask)
                }
            }
        }
        return CGEventFlags(rawValue: raw)
    }

    /// 当 `Shift` / `CapsLock` / `Option` 处于激活状态且未按住 `Command` / `Control` 时，
    /// 使用当前系统键盘布局的 `UCKeyTranslate` (`kUCKeyTranslateNoDeadKeysBit`) 将 `(keyCode, modifiers)` 翻译为精确可打印 Unicode 字符，
    /// 供注入 `CGEvent` 调用 `keyboardSetUnicodeString`（修复 `Shift+A -> "A"`、`Shift+1 -> "!"` 等符号注入）。
    static func translatePrintableUnicode(
        for keyCode: CGKeyCode,
        heldHidModifiers: Set<UInt16>,
        capsLockOn: Bool
    ) -> [UniChar]? {
        guard !isModifierKeyCode(keyCode), !nonPrintableKeyCodes.contains(keyCode) else {
            return nil
        }
        let hasCommand = heldHidModifiers.contains(Usage.leftGui) || heldHidModifiers.contains(Usage.rightGui)
        let hasControl = heldHidModifiers.contains(Usage.leftControl) || heldHidModifiers.contains(Usage.rightControl)
        guard !hasCommand, !hasControl else {
            return nil
        }

        let hasShift = heldHidModifiers.contains(Usage.leftShift) || heldHidModifiers.contains(Usage.rightShift)
        let hasOption = heldHidModifiers.contains(Usage.leftAlt) || heldHidModifiers.contains(Usage.rightAlt)
        guard hasShift || capsLockOn || hasOption else {
            return nil
        }

        guard let layoutData = currentUnicodeKeyboardLayoutData() else {
            return nil
        }
        guard let bytes = CFDataGetBytePtr(layoutData) else {
            return nil
        }
        let layoutPtr = UnsafeRawPointer(bytes).assumingMemoryBound(to: UCKeyboardLayout.self)

        var carbonModifiers: Int = 0
        if hasShift { carbonModifiers |= shiftKey }
        if capsLockOn { carbonModifiers |= alphaLock }
        if hasOption { carbonModifiers |= optionKey }
        let modifierKeyState = UInt32((carbonModifiers >> 8) & 0xFF)

        var deadKeyState: UInt32 = 0
        var chars = [UniChar](repeating: 0, count: 4)
        var actualLength: Int = 0
        let status = UCKeyTranslate(
            layoutPtr,
            keyCode,
            UInt16(kUCKeyActionDown),
            modifierKeyState,
            UInt32(LMGetKbdType()),
            OptionBits(kUCKeyTranslateNoDeadKeysBit),
            &deadKeyState,
            chars.count,
            &actualLength,
            &chars
        )
        guard status == noErr, actualLength > 0 else {
            return nil
        }

        let result = Array(chars.prefix(actualLength))
        guard result.allSatisfy({ $0 >= 0x20 && $0 != 0x7F && !($0 >= 0xF700 && $0 <= 0xF8FF) }) else {
            return nil
        }
        return result
    }

    private static func currentUnicodeKeyboardLayoutData() -> CFData? {
        if let unmanagedSource = TISCopyCurrentKeyboardLayoutInputSource() {
            let source = unmanagedSource.takeRetainedValue()
            if let rawPtr = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) {
                return Unmanaged<CFData>.fromOpaque(rawPtr).takeUnretainedValue()
            }
        }
        if let fallbackUnmanaged = TISCopyCurrentASCIICapableKeyboardLayoutInputSource() {
            let source = fallbackUnmanaged.takeRetainedValue()
            if let rawPtr = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) {
                return Unmanaged<CFData>.fromOpaque(rawPtr).takeUnretainedValue()
            }
        }
        return nil
    }

    /// 针对 `CGEventType.flagsChanged` 事件，根据键码与标志位判断该物理修饰键当前是按下 (`true`) 还是抬起 (`false`)。
    static func modifierIsPressed(for keyCode: CGKeyCode, flags: CGEventFlags) -> Bool? {
        let raw = flags.rawValue
        switch Int(keyCode) {
        case kVK_Control:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceLControlMask, pairBits: nxDeviceLControlMask | nxDeviceRControlMask, generic: .maskControl)
        case kVK_RightControl:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceRControlMask, pairBits: nxDeviceLControlMask | nxDeviceRControlMask, generic: .maskControl)
        case kVK_Shift:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceLShiftMask, pairBits: nxDeviceLShiftMask | nxDeviceRShiftMask, generic: .maskShift)
        case kVK_RightShift:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceRShiftMask, pairBits: nxDeviceLShiftMask | nxDeviceRShiftMask, generic: .maskShift)
        case kVK_Option:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceLOptionMask, pairBits: nxDeviceLOptionMask | nxDeviceROptionMask, generic: .maskAlternate)
        case kVK_RightOption:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceROptionMask, pairBits: nxDeviceLOptionMask | nxDeviceROptionMask, generic: .maskAlternate)
        case kVK_Command:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceLCommandMask, pairBits: nxDeviceLCommandMask | nxDeviceRCommandMask, generic: .maskCommand)
        case kVK_RightCommand:
            return deviceSpecificOrGeneric(raw: raw, deviceBit: nxDeviceRCommandMask, pairBits: nxDeviceLCommandMask | nxDeviceRCommandMask, generic: .maskCommand)
        case kVK_CapsLock:
            return flags.contains(.maskAlphaShift)
        default:
            return nil
        }
    }

    private static func deviceSpecificOrGeneric(
        raw: UInt64,
        deviceBit: UInt64,
        pairBits: UInt64,
        generic: CGEventFlags
    ) -> Bool {
        if (raw & pairBits) != 0 {
            return (raw & deviceBit) != 0
        }
        return (raw & generic.rawValue) != 0
    }
}
