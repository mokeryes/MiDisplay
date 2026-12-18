#pragma once

// MiDisplay Wave 4 Soft KVM — 双向 USB HID Usage Page 0x07 <-> Win32 Hardware ScanCode/VK 映射表。
// 100% 便携式 C++20，零 Win32 依赖，可在 macOS (clang++ -std=c++20) 与 Windows (MSVC v143) 直接编译和单测。
// 严格对齐 soft_kvm_wire_contract_v1.md Section 3（覆盖 ~115 标准键 + 8 个左右修饰键 0xE0..0xE7 + swapCmdCtrl）。

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace SoftKvm
{
    struct Win32KeySpec
    {
        uint16_t scanCode{ 0 };
        bool extended{ false };
        uint16_t vk{ 0 };

        constexpr bool operator==(Win32KeySpec const&) const noexcept = default;
    };

    struct HidKeyEntry
    {
        uint16_t hidUsage{ 0 };
        uint16_t scanCode{ 0 };
        bool extended{ false };
        uint16_t vk{ 0 };
        char const* name{ "" };
    };

    namespace HidUsage
    {
        inline constexpr uint16_t kKeyA = 0x0004;
        inline constexpr uint16_t kKeyZ = 0x001D;
        inline constexpr uint16_t kReturn = 0x0028;
        inline constexpr uint16_t kEscape = 0x0029;
        inline constexpr uint16_t kBackspace = 0x002A;
        inline constexpr uint16_t kTab = 0x002B;
        inline constexpr uint16_t kSpace = 0x002C;
        inline constexpr uint16_t kCapsLock = 0x0039;
        inline constexpr uint16_t kPrintScreen = 0x0046;
        inline constexpr uint16_t kScrollLock = 0x0047;
        inline constexpr uint16_t kPause = 0x0048;
        inline constexpr uint16_t kNumLock = 0x0053;

        inline constexpr uint16_t kLeftControl = 0x00E0;
        inline constexpr uint16_t kLeftShift = 0x00E1;
        inline constexpr uint16_t kLeftAlt = 0x00E2;
        inline constexpr uint16_t kLeftGui = 0x00E3;
        inline constexpr uint16_t kRightControl = 0x00E4;
        inline constexpr uint16_t kRightShift = 0x00E5;
        inline constexpr uint16_t kRightAlt = 0x00E6;
        inline constexpr uint16_t kRightGui = 0x00E7;
    } // namespace HidUsage

    // 标准 Set-1 硬件扫描码 + Extended 标志 + Win32 VK <-> USB HID Page 0x07 全量映射表（116 键）
    inline constexpr std::array<HidKeyEntry, 116> kHidKeyTable = {{
        // Letters A..Z (0x04..0x1D)
        { 0x0004, 0x1E, false, 0x41, "A" },
        { 0x0005, 0x30, false, 0x42, "B" },
        { 0x0006, 0x2E, false, 0x43, "C" },
        { 0x0007, 0x20, false, 0x44, "D" },
        { 0x0008, 0x12, false, 0x45, "E" },
        { 0x0009, 0x21, false, 0x46, "F" },
        { 0x000A, 0x22, false, 0x47, "G" },
        { 0x000B, 0x23, false, 0x48, "H" },
        { 0x000C, 0x17, false, 0x49, "I" },
        { 0x000D, 0x24, false, 0x4A, "J" },
        { 0x000E, 0x25, false, 0x4B, "K" },
        { 0x000F, 0x26, false, 0x4C, "L" },
        { 0x0010, 0x32, false, 0x4D, "M" },
        { 0x0011, 0x31, false, 0x4E, "N" },
        { 0x0012, 0x18, false, 0x4F, "O" },
        { 0x0013, 0x19, false, 0x50, "P" },
        { 0x0014, 0x10, false, 0x51, "Q" },
        { 0x0015, 0x13, false, 0x52, "R" },
        { 0x0016, 0x1F, false, 0x53, "S" },
        { 0x0017, 0x14, false, 0x54, "T" },
        { 0x0018, 0x16, false, 0x55, "U" },
        { 0x0019, 0x2F, false, 0x56, "V" },
        { 0x001A, 0x11, false, 0x57, "W" },
        { 0x001B, 0x2D, false, 0x58, "X" },
        { 0x001C, 0x15, false, 0x59, "Y" },
        { 0x001D, 0x2C, false, 0x5A, "Z" },

        // Top-row Digits 1..9, 0 (0x1E..0x27)
        { 0x001E, 0x02, false, 0x31, "1" },
        { 0x001F, 0x03, false, 0x32, "2" },
        { 0x0020, 0x04, false, 0x33, "3" },
        { 0x0021, 0x05, false, 0x34, "4" },
        { 0x0022, 0x06, false, 0x35, "5" },
        { 0x0023, 0x07, false, 0x36, "6" },
        { 0x0024, 0x08, false, 0x37, "7" },
        { 0x0025, 0x09, false, 0x38, "8" },
        { 0x0026, 0x0A, false, 0x39, "9" },
        { 0x0027, 0x0B, false, 0x30, "0" },

        // Core Editing & Whitespace (0x28..0x2C)
        { 0x0028, 0x1C, false, 0x0D, "Return" },
        { 0x0029, 0x01, false, 0x1B, "Escape" },
        { 0x002A, 0x0E, false, 0x08, "Backspace" },
        { 0x002B, 0x0F, false, 0x09, "Tab" },
        { 0x002C, 0x39, false, 0x20, "Space" },

        // Punctuation (0x2D..0x38, excluding 0x32 Non-US #)
        { 0x002D, 0x0C, false, 0xBD, "Minus" },
        { 0x002E, 0x0D, false, 0xBB, "Equal" },
        { 0x002F, 0x1A, false, 0xDB, "LeftBracket" },
        { 0x0030, 0x1B, false, 0xDD, "RightBracket" },
        { 0x0031, 0x2B, false, 0xDC, "Backslash" },
        { 0x0033, 0x27, false, 0xBA, "Semicolon" },
        { 0x0034, 0x28, false, 0xDE, "Quote" },
        { 0x0035, 0x29, false, 0xC0, "Grave" },
        { 0x0036, 0x33, false, 0xBC, "Comma" },
        { 0x0037, 0x34, false, 0xBE, "Period" },
        { 0x0038, 0x35, false, 0xBF, "Slash" },

        // CapsLock (0x39)
        { 0x0039, 0x3A, false, 0x14, "CapsLock" },

        // Function Keys F1..F12 (0x3A..0x45)
        { 0x003A, 0x3B, false, 0x70, "F1" },
        { 0x003B, 0x3C, false, 0x71, "F2" },
        { 0x003C, 0x3D, false, 0x72, "F3" },
        { 0x003D, 0x3E, false, 0x73, "F4" },
        { 0x003E, 0x3F, false, 0x74, "F5" },
        { 0x003F, 0x40, false, 0x75, "F6" },
        { 0x0040, 0x41, false, 0x76, "F7" },
        { 0x0041, 0x42, false, 0x77, "F8" },
        { 0x0042, 0x43, false, 0x78, "F9" },
        { 0x0043, 0x44, false, 0x79, "F10" },
        { 0x0044, 0x57, false, 0x7A, "F11" },
        { 0x0045, 0x58, false, 0x7B, "F12" },

        // PrintScreen / ScrollLock / Pause (0x46..0x48)
        { 0x0046, 0x37, true,  0x2C, "PrintScreen" },
        { 0x0047, 0x46, false, 0x91, "ScrollLock" },
        { 0x0048, 0x45, false, 0x13, "Pause" },

        // Extended Navigation Cluster (0x49..0x52) — extended = true!
        { 0x0049, 0x52, true,  0x2D, "Insert" },
        { 0x004A, 0x47, true,  0x24, "Home" },
        { 0x004B, 0x49, true,  0x21, "PageUp" },
        { 0x004C, 0x53, true,  0x2E, "DeleteForward" },
        { 0x004D, 0x4F, true,  0x23, "End" },
        { 0x004E, 0x51, true,  0x22, "PageDown" },
        { 0x004F, 0x4D, true,  0x27, "RightArrow" },
        { 0x0050, 0x4B, true,  0x25, "LeftArrow" },
        { 0x0051, 0x50, true,  0x28, "DownArrow" },
        { 0x0052, 0x48, true,  0x26, "UpArrow" },

        // Keypad (0x53..0x63, 0x67)
        { 0x0053, 0x45, true,  0x90, "NumLock" },
        { 0x0054, 0x35, true,  0x6F, "KeypadDivide" },
        { 0x0055, 0x37, false, 0x6A, "KeypadMultiply" },
        { 0x0056, 0x4A, false, 0x6D, "KeypadSubtract" },
        { 0x0057, 0x4E, false, 0x6B, "KeypadAdd" },
        { 0x0058, 0x1C, true,  0x0D, "KeypadEnter" },
        { 0x0059, 0x4F, false, 0x61, "Keypad1" },
        { 0x005A, 0x50, false, 0x62, "Keypad2" },
        { 0x005B, 0x51, false, 0x63, "Keypad3" },
        { 0x005C, 0x4B, false, 0x64, "Keypad4" },
        { 0x005D, 0x4C, false, 0x65, "Keypad5" },
        { 0x005E, 0x4D, false, 0x66, "Keypad6" },
        { 0x005F, 0x47, false, 0x67, "Keypad7" },
        { 0x0060, 0x48, false, 0x68, "Keypad8" },
        { 0x0061, 0x49, false, 0x69, "Keypad9" },
        { 0x0062, 0x52, false, 0x60, "Keypad0" },
        { 0x0063, 0x53, false, 0x6E, "KeypadDecimal" },

        // Non-US Backslash / Application / Keypad Equal / F13..F20 / Intl
        { 0x0064, 0x56, false, 0xE2, "NonUsBackslash" },
        { 0x0065, 0x5D, true,  0x5D, "Application" },
        { 0x0067, 0x59, false, 0x92, "KeypadEqual" },
        { 0x0068, 0x64, false, 0x7C, "F13" },
        { 0x0069, 0x65, false, 0x7D, "F14" },
        { 0x006A, 0x66, false, 0x7E, "F15" },
        { 0x006B, 0x67, false, 0x7F, "F16" },
        { 0x006C, 0x68, false, 0x80, "F17" },
        { 0x006D, 0x69, false, 0x81, "F18" },
        { 0x006E, 0x6A, false, 0x82, "F19" },
        { 0x006F, 0x6B, false, 0x83, "F20" },
        { 0x0087, 0x73, false, 0xC1, "IntlRo" },
        { 0x0089, 0x7D, false, 0xFF, "IntlYen" },

        // Left / Right Modifiers (0xE0..0xE7)
        { 0x00E0, 0x1D, false, 0xA2, "LeftControl" },
        { 0x00E1, 0x2A, false, 0xA0, "LeftShift" },
        { 0x00E2, 0x38, false, 0xA4, "LeftAlt" },
        { 0x00E3, 0x5B, true,  0x5B, "LeftWin" },
        { 0x00E4, 0x1D, true,  0xA3, "RightControl" },
        { 0x00E5, 0x36, false, 0xA1, "RightShift" },
        { 0x00E6, 0x38, true,  0xA5, "RightAlt" },
        { 0x00E7, 0x5C, true,  0x5C, "RightWin" },
    }};

    inline constexpr bool IsModifierHid(uint16_t hidUsage) noexcept
    {
        return hidUsage >= HidUsage::kLeftControl && hidUsage <= HidUsage::kRightGui;
    }

    // 固定跨平台物理修饰键位对称映射（Mac ⇄ Windows）：
    // - Mac Option (0xE2/0xE6) ↔ Windows Win (0xE3/0xE7)
    // - Mac Command (0xE3/0xE7) ↔ Windows Alt (0xE2/0xE6)
    // - Ctrl (0xE0/0xE4) 与 Shift (0xE1/0xE5) 保持原键不变
    inline constexpr uint16_t ApplyCrossOsModifierMap(uint16_t hidUsage) noexcept
    {
        switch (hidUsage)
        {
        case HidUsage::kLeftAlt:  return HidUsage::kLeftGui;
        case HidUsage::kLeftGui:  return HidUsage::kLeftAlt;
        case HidUsage::kRightAlt: return HidUsage::kRightGui;
        case HidUsage::kRightGui: return HidUsage::kRightAlt;
        default:                  return hidUsage;
        }
    }

    namespace Detail
    {
        inline constexpr char ToLowerAscii(char c) noexcept
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        }

        inline constexpr bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
        {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) return false;
            }
            return true;
        }

        inline constexpr std::string_view NormalizeOsCanonical(std::string_view raw) noexcept
        {
            if (EqualsIgnoreCaseAscii(raw, "windows")
                || EqualsIgnoreCaseAscii(raw, "win")
                || EqualsIgnoreCaseAscii(raw, "win32"))
            {
                return "windows";
            }
            if (EqualsIgnoreCaseAscii(raw, "macos")
                || EqualsIgnoreCaseAscii(raw, "mac")
                || EqualsIgnoreCaseAscii(raw, "darwin"))
            {
                return "macos";
            }
            return {};
        }
    } // namespace Detail

    // 判定本机与对端是否需要执行跨 OS 修饰键互换：
    // 同构配对（Win <-> Win 或 Mac <-> Mac）返回 false（修饰键原样透传）；异构或对端 OS 未知时返回 true。
    inline constexpr bool ShouldSwapPeerModifiers(
        std::string_view localOs,
        std::string_view peerOs) noexcept
    {
        std::string_view const normLocal = Detail::NormalizeOsCanonical(localOs);
        std::string_view const normPeer = Detail::NormalizeOsCanonical(peerOs);
        if (!normLocal.empty() && !normPeer.empty() && normLocal == normPeer)
        {
            return false;
        }
        return true;
    }

    // 同构配对修饰键直通映射：
    // - 当 peerOs 非空且与 localOs 同为 "windows"（或同为 "macos"）时原样返回 hidUsage；
    // - 异构配对或 peerOs 未知时调用 ApplyCrossOsModifierMap(hidUsage)。
    inline constexpr uint16_t ApplyPeerModifierMap(
        uint16_t hidUsage,
        std::string_view localOs,
        std::string_view peerOs) noexcept
    {
        if (!ShouldSwapPeerModifiers(localOs, peerOs))
        {
            return hidUsage;
        }
        return ApplyCrossOsModifierMap(hidUsage);
    }

    // 兼容旧调用签名：统一执行 Option ↔ Win、Cmd ↔ Alt 映射
    inline constexpr uint16_t ApplySwapCmdCtrl(uint16_t hidUsage, bool swapCmdCtrl) noexcept
    {
        if (!swapCmdCtrl)
        {
            return hidUsage;
        }
        return ApplyCrossOsModifierMap(hidUsage);
    }

    // USB HID Page 0x07 Usage ID -> Win32 硬件扫描码 + Extended + VK
    inline constexpr std::optional<Win32KeySpec> HidToWin32(uint16_t hidUsage) noexcept
    {
        for (auto const& entry : kHidKeyTable)
        {
            if (entry.hidUsage == hidUsage)
            {
                return Win32KeySpec{ entry.scanCode, entry.extended, entry.vk };
            }
        }
        return std::nullopt;
    }

    // Win32 低级钩子 (scanCode, extended, vk) -> USB HID Page 0x07 Usage ID
    inline constexpr std::optional<uint16_t> Win32ToHid(
        uint16_t scanCode,
        bool extended,
        uint16_t vk = 0) noexcept
    {
        // 1. 先处理 Win32 钩子中存在历史特殊标志的按键，避免二义性：
        //    - Pause (VK_PAUSE=0x13) vs NumLock (VK_NUMLOCK=0x90) 共用 0x45 扫描码
        //    - RightShift (VK_RSHIFT=0xA1 / scan=0x36) 在部分驱动上可能带 LLKHF_EXTENDED
        //    - PrintScreen (VK_SNAPSHOT=0x2C) vs Keypad* (0x37)
        if (vk == 0x13u) return HidUsage::kPause;
        if (vk == 0x90u) return HidUsage::kNumLock;
        if (vk == 0xA1u || scanCode == 0x36u) return HidUsage::kRightShift;
        if (vk == 0xA0u) return HidUsage::kLeftShift;
        if (vk == 0xA2u) return HidUsage::kLeftControl;
        if (vk == 0xA3u) return HidUsage::kRightControl;
        if (vk == 0xA4u) return HidUsage::kLeftAlt;
        if (vk == 0xA5u) return HidUsage::kRightAlt;
        if (vk == 0x5Bu) return HidUsage::kLeftGui;
        if (vk == 0x5Cu) return HidUsage::kRightGui;
        if (vk == 0x2Cu) return HidUsage::kPrintScreen;

        // 2. 精确按 (scanCode, extended) 匹配硬件扫描码表
        if (scanCode != 0)
        {
            for (auto const& entry : kHidKeyTable)
            {
                if (entry.scanCode == scanCode && entry.extended == extended)
                {
                    return entry.hidUsage;
                }
            }
        }

        // 3. 当远端/虚拟键盘未填充 scanCode 时按 VK 回退匹配（优先匹配 extended 标志，再退回首个匹配）
        if (vk != 0)
        {
            if (vk == 0x0Du && extended) return static_cast<uint16_t>(0x0058u); // KeypadEnter
            for (auto const& entry : kHidKeyTable)
            {
                if (entry.vk == vk && entry.extended == extended)
                {
                    return entry.hidUsage;
                }
            }
            for (auto const& entry : kHidKeyTable)
            {
                if (entry.vk == vk)
                {
                    return entry.hidUsage;
                }
            }
        }

        return std::nullopt;
    }

    inline constexpr std::string_view HidUsageName(uint16_t hidUsage) noexcept
    {
        for (auto const& entry : kHidKeyTable)
        {
            if (entry.hidUsage == hidUsage)
            {
                return entry.name;
            }
        }
        return "";
    }
} // namespace SoftKvm
