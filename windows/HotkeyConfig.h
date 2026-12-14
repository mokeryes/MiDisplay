#pragma once

// 跨平台纯 C++20 全局快捷键模型、校验、冲突自动消解与 JSON 编解码。
// 零 Win32 头文件依赖，可在 macOS (clang++) 与 Windows (MSVC) 上直接编译与单测。

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "BleProtocol.h"

namespace Hotkeys
{
    // 与 Win32 RegisterHotKey MOD_* 常量严格一致
    inline constexpr uint32_t kModAlt = 0x0001u;
    inline constexpr uint32_t kModControl = 0x0002u;
    inline constexpr uint32_t kModShift = 0x0004u;
    inline constexpr uint32_t kModWin = 0x0008u;
    inline constexpr uint32_t kModNoRepeat = 0x4000u;

    inline constexpr uint32_t kAllowedModifiersMask = kModAlt | kModControl | kModShift | kModWin;
    // 必须至少包含 Ctrl / Alt / Win 之一，禁止裸键或单 Shift 劫持日常输入
    inline constexpr uint32_t kRequiredPrimaryModifiersMask = kModControl | kModAlt | kModWin;

    // 常用 Win32 虚拟键码常量（非 _WIN32 环境同样可用）
    inline constexpr uint32_t kVkBack = 0x08u;
    inline constexpr uint32_t kVkTab = 0x09u;
    inline constexpr uint32_t kVkReturn = 0x0Du;
    inline constexpr uint32_t kVkShift = 0x10u;
    inline constexpr uint32_t kVkControl = 0x11u;
    inline constexpr uint32_t kVkMenu = 0x12u;
    inline constexpr uint32_t kVkPause = 0x13u;
    inline constexpr uint32_t kVkCapital = 0x14u;
    inline constexpr uint32_t kVkEscape = 0x1Bu;
    inline constexpr uint32_t kVkSpace = 0x20u;
    inline constexpr uint32_t kVkPrior = 0x21u;
    inline constexpr uint32_t kVkNext = 0x22u;
    inline constexpr uint32_t kVkEnd = 0x23u;
    inline constexpr uint32_t kVkHome = 0x24u;
    inline constexpr uint32_t kVkLeft = 0x25u;
    inline constexpr uint32_t kVkUp = 0x26u;
    inline constexpr uint32_t kVkRight = 0x27u;
    inline constexpr uint32_t kVkDown = 0x28u;
    inline constexpr uint32_t kVkSnapshot = 0x2Cu;
    inline constexpr uint32_t kVkInsert = 0x2Du;
    inline constexpr uint32_t kVkDelete = 0x2Eu;
    inline constexpr uint32_t kVkLWin = 0x5Bu;
    inline constexpr uint32_t kVkRWin = 0x5Cu;
    inline constexpr uint32_t kVkApps = 0x5Du;
    inline constexpr uint32_t kVkNumpad0 = 0x60u;
    inline constexpr uint32_t kVkNumpad9 = 0x69u;
    inline constexpr uint32_t kVkMultiply = 0x6Au;
    inline constexpr uint32_t kVkAdd = 0x6Bu;
    inline constexpr uint32_t kVkSubtract = 0x6Du;
    inline constexpr uint32_t kVkDecimal = 0x6Eu;
    inline constexpr uint32_t kVkDivide = 0x6Fu;
    inline constexpr uint32_t kVkF1 = 0x70u;
    inline constexpr uint32_t kVkF24 = 0x87u;
    inline constexpr uint32_t kVkNumLock = 0x90u;
    inline constexpr uint32_t kVkScroll = 0x91u;
    inline constexpr uint32_t kVkLShift = 0xA0u;
    inline constexpr uint32_t kVkRShift = 0xA1u;
    inline constexpr uint32_t kVkLControl = 0xA2u;
    inline constexpr uint32_t kVkRControl = 0xA3u;
    inline constexpr uint32_t kVkLMenu = 0xA4u;
    inline constexpr uint32_t kVkRMenu = 0xA5u;
    inline constexpr uint32_t kVkOem1 = 0xBAu;      // ;:
    inline constexpr uint32_t kVkOemPlus = 0xBBu;   // =+
    inline constexpr uint32_t kVkOemComma = 0xBCu;  // ,<
    inline constexpr uint32_t kVkOemMinus = 0xBDu;  // -_
    inline constexpr uint32_t kVkOemPeriod = 0xBEu; // .>
    inline constexpr uint32_t kVkOem2 = 0xBFu;      // /?
    inline constexpr uint32_t kVkOem3 = 0xC0u;      // `~
    inline constexpr uint32_t kVkOem4 = 0xDBu;      // [{
    inline constexpr uint32_t kVkOem5 = 0xDCu;      // \|
    inline constexpr uint32_t kVkOem6 = 0xDDu;      // ]}
    inline constexpr uint32_t kVkOem7 = 0xDEu;      // '"

    // 6 项可录制全局动作（4 路软 KVM 切源 + 2 路亮度调节）
    enum class HotkeyAction : size_t
    {
        SwitchDp = 0,
        SwitchHdmi1 = 1,
        SwitchHdmi2 = 2,
        SwitchUsbc = 3,
        BrightnessUp = 4,
        BrightnessDown = 5,
    };

    inline constexpr size_t kHotkeyActionCount = 6;
    inline constexpr std::array<HotkeyAction, kHotkeyActionCount> kAllHotkeyActions = {
        HotkeyAction::SwitchDp,
        HotkeyAction::SwitchHdmi1,
        HotkeyAction::SwitchHdmi2,
        HotkeyAction::SwitchUsbc,
        HotkeyAction::BrightnessUp,
        HotkeyAction::BrightnessDown,
    };

    inline constexpr size_t HotkeyActionIndex(HotkeyAction action) noexcept
    {
        return static_cast<size_t>(action);
    }

    inline constexpr int HotkeyActionId(HotkeyAction action) noexcept
    {
        return static_cast<int>(HotkeyActionIndex(action)) + 1; // 1..6
    }

    inline constexpr std::optional<HotkeyAction> HotkeyActionFromId(int id) noexcept
    {
        if (id < 1 || id > static_cast<int>(kHotkeyActionCount)) return std::nullopt;
        return static_cast<HotkeyAction>(id - 1);
    }

    inline constexpr bool IsInputSwitchAction(HotkeyAction action) noexcept
    {
        return action == HotkeyAction::SwitchDp ||
               action == HotkeyAction::SwitchHdmi1 ||
               action == HotkeyAction::SwitchHdmi2 ||
               action == HotkeyAction::SwitchUsbc;
    }

    // 动作是否被当前显示器的有效输入源掩码支持（SwitchUsbc 保留以兼容旧配置反序列化，但无 USB-C 时不可用）
    inline constexpr bool IsHotkeyActionSupported(
        HotkeyAction action,
        uint8_t supportedInputsMask = BleProtocol::kDefaultSupportedInputsMask) noexcept
    {
        switch (action)
        {
        case HotkeyAction::SwitchDp: return BleProtocol::IsSourceSupportedByMask(29, supportedInputsMask);
        case HotkeyAction::SwitchHdmi1: return BleProtocol::IsSourceSupportedByMask(23, supportedInputsMask);
        case HotkeyAction::SwitchHdmi2: return BleProtocol::IsSourceSupportedByMask(24, supportedInputsMask);
        case HotkeyAction::SwitchUsbc: return BleProtocol::IsSourceSupportedByMask(30, supportedInputsMask);
        case HotkeyAction::BrightnessUp:
        case HotkeyAction::BrightnessDown:
            return true;
        }
        return false;
    }

    inline constexpr bool IsBrightnessAction(HotkeyAction action) noexcept
    {
        return action == HotkeyAction::BrightnessUp ||
               action == HotkeyAction::BrightnessDown;
    }

    // 切源热键注册时加 MOD_NOREPEAT，防止按住反复切源；亮度热键不加，保留连发加速与长按熄屏。
    inline constexpr bool ShouldUseNoRepeat(HotkeyAction action) noexcept
    {
        return IsInputSwitchAction(action);
    }

    inline constexpr std::optional<int> HotkeyActionSourceId(HotkeyAction action) noexcept
    {
        switch (action)
        {
        case HotkeyAction::SwitchDp: return 29;
        case HotkeyAction::SwitchHdmi1: return 23;
        case HotkeyAction::SwitchHdmi2: return 24;
        case HotkeyAction::SwitchUsbc: return 30;
        case HotkeyAction::BrightnessUp:
        case HotkeyAction::BrightnessDown:
            return std::nullopt;
        }
        return std::nullopt;
    }

    inline constexpr std::string_view HotkeyActionKey(HotkeyAction action) noexcept
    {
        switch (action)
        {
        case HotkeyAction::SwitchDp: return "switchDp";
        case HotkeyAction::SwitchHdmi1: return "switchHdmi1";
        case HotkeyAction::SwitchHdmi2: return "switchHdmi2";
        case HotkeyAction::SwitchUsbc: return "switchUsbc";
        case HotkeyAction::BrightnessUp: return "brightnessUp";
        case HotkeyAction::BrightnessDown: return "brightnessDown";
        }
        return "";
    }

    inline constexpr std::optional<HotkeyAction> ParseHotkeyActionKey(std::string_view key) noexcept
    {
        for (auto action : kAllHotkeyActions)
        {
            if (HotkeyActionKey(action) == key) return action;
        }
        return std::nullopt;
    }

    inline constexpr std::wstring_view HotkeyActionDisplayNameW(HotkeyAction action) noexcept
    {
        switch (action)
        {
        case HotkeyAction::SwitchDp: return L"DP";
        case HotkeyAction::SwitchHdmi1: return L"HDMI 1";
        case HotkeyAction::SwitchHdmi2: return L"HDMI 2";
        case HotkeyAction::SwitchUsbc: return L"USB-C";
        case HotkeyAction::BrightnessUp: return L"亮度加";
        case HotkeyAction::BrightnessDown: return L"亮度减";
        }
        return L"";
    }

    // 控制目标路由模式
    enum class ControlTargetMode
    {
        AllOnline,
        CursorScreen,
        SelectedMonitor,
        FixedMonitor,
    };

    inline constexpr std::string_view ControlTargetModeKey(ControlTargetMode mode) noexcept
    {
        switch (mode)
        {
        case ControlTargetMode::AllOnline: return "allOnline";
        case ControlTargetMode::CursorScreen: return "cursorScreen";
        case ControlTargetMode::SelectedMonitor: return "selectedMonitor";
        case ControlTargetMode::FixedMonitor: return "fixedMonitor";
        }
        return "allOnline";
    }

    inline constexpr std::optional<ControlTargetMode> ParseControlTargetMode(std::string_view key) noexcept
    {
        if (key == "allOnline") return ControlTargetMode::AllOnline;
        if (key == "cursorScreen") return ControlTargetMode::CursorScreen;
        if (key == "selectedMonitor") return ControlTargetMode::SelectedMonitor;
        if (key == "fixedMonitor") return ControlTargetMode::FixedMonitor;
        return std::nullopt;
    }

    struct ControlTargetConfig
    {
        ControlTargetMode mode{ ControlTargetMode::AllOnline };
        std::string fixedMonitorId;

        bool operator==(ControlTargetConfig const&) const = default;
    };

    // 单个全局快捷键绑定（Win32 VK 码 + MOD_* 修饰键掩码）
    struct HotkeyBinding
    {
        uint32_t vk{ 0 };
        uint32_t modifiers{ 0 };

        constexpr HotkeyBinding() noexcept = default;
        constexpr HotkeyBinding(uint32_t keyCode, uint32_t mods) noexcept
            : vk(keyCode), modifiers(mods & kAllowedModifiersMask)
        {
        }

        static constexpr bool IsBindableVk(uint32_t keyCode) noexcept
        {
            if (keyCode == 0 || keyCode >= 0xFFu) return false;
            // 排除输入法模式/转换伪键（0x15..0x1A, 0x1C..0x1F）以及中文输入法激活态下的 VK_PROCESSKEY(0xE5) / VK_PACKET(0xE7)
            if ((keyCode >= 0x15u && keyCode <= 0x1Au) || (keyCode >= 0x1Cu && keyCode <= 0x1Fu)) return false;
            switch (keyCode)
            {
            case 0xADu: // VK_VOLUME_MUTE（由音量键接管模块独立处理）
            case 0xAEu: // VK_VOLUME_DOWN
            case 0xAFu: // VK_VOLUME_UP
            case 0xE5u: // VK_PROCESSKEY（IME 虚拟占位码）
            case 0xE7u: // VK_PACKET
            case kVkEscape:
            case kVkShift:
            case kVkControl:
            case kVkMenu:
            case kVkCapital:
            case kVkLWin:
            case kVkRWin:
            case kVkApps:
            case kVkNumLock:
            case kVkScroll:
            case kVkLShift:
            case kVkRShift:
            case kVkLControl:
            case kVkRControl:
            case kVkLMenu:
            case kVkRMenu:
                return false;
            default:
                return true;
            }
        }

        static constexpr bool IsFunctionKeyVk(uint32_t keyCode) noexcept
        {
            return keyCode >= kVkF1 && keyCode <= kVkF24;
        }

        constexpr bool HasRequiredPrimaryModifier() const noexcept
        {
            return (modifiers & kRequiredPrimaryModifiersMask) != 0;
        }

        // F1–F24 专用功能键支持单键直绑（或仅加 Shift）；普通字符/方向/编辑键必须至少包含 Ctrl / Alt / Win 之一
        constexpr bool IsValid() const noexcept
        {
            return IsBindableVk(vk) && (HasRequiredPrimaryModifier() || IsFunctionKeyVk(vk));
        }

        static constexpr std::optional<HotkeyBinding> MakeValid(uint32_t keyCode, uint32_t mods) noexcept
        {
            HotkeyBinding candidate(keyCode, mods);
            return candidate.IsValid() ? std::optional<HotkeyBinding>(candidate) : std::nullopt;
        }

        constexpr bool operator==(HotkeyBinding const& other) const noexcept
        {
            return vk == other.vk &&
                   (modifiers & kAllowedModifiersMask) == (other.modifiers & kAllowedModifiersMask);
        }

        static inline std::wstring KeyNameW(uint32_t keyCode)
        {
            if (keyCode >= '0' && keyCode <= '9')
            {
                return std::wstring(1, static_cast<wchar_t>(keyCode));
            }
            if (keyCode >= 'A' && keyCode <= 'Z')
            {
                return std::wstring(1, static_cast<wchar_t>(keyCode));
            }
            if (keyCode >= kVkF1 && keyCode <= kVkF24)
            {
                return L"F" + std::to_wstring(keyCode - kVkF1 + 1);
            }
            if (keyCode >= kVkNumpad0 && keyCode <= kVkNumpad9)
            {
                return L"Num " + std::to_wstring(keyCode - kVkNumpad0);
            }

            switch (keyCode)
            {
            case kVkBack: return L"Backspace";
            case kVkTab: return L"Tab";
            case kVkReturn: return L"Enter";
            case kVkPause: return L"Pause";
            case kVkEscape: return L"Esc";
            case kVkSpace: return L"Space";
            case kVkPrior: return L"PageUp";
            case kVkNext: return L"PageDown";
            case kVkEnd: return L"End";
            case kVkHome: return L"Home";
            case kVkLeft: return L"Left";
            case kVkUp: return L"Up";
            case kVkRight: return L"Right";
            case kVkDown: return L"Down";
            case kVkSnapshot: return L"PrintScreen";
            case kVkInsert: return L"Insert";
            case kVkDelete: return L"Delete";
            case kVkMultiply: return L"Num *";
            case kVkAdd: return L"Num +";
            case kVkSubtract: return L"Num -";
            case kVkDecimal: return L"Num .";
            case kVkDivide: return L"Num /";
            case kVkOem1: return L";";
            case kVkOemPlus: return L"=";
            case kVkOemComma: return L",";
            case kVkOemMinus: return L"-";
            case kVkOemPeriod: return L".";
            case kVkOem2: return L"/";
            case kVkOem3: return L"`";
            case kVkOem4: return L"[";
            case kVkOem5: return L"\\";
            case kVkOem6: return L"]";
            case kVkOem7: return L"'";
            default:
                return L"Key" + std::to_wstring(keyCode);
            }
        }

        static inline std::string KeyNameUtf8(uint32_t keyCode)
        {
            auto wide = KeyNameW(keyCode);
            std::string out;
            out.reserve(wide.size());
            for (wchar_t ch : wide)
            {
                out.push_back(static_cast<char>(ch & 0x7Fu));
            }
            return out;
        }

        inline std::wstring DisplayStringW() const
        {
            std::wstring result;
            auto appendPart = [&result](std::wstring_view part) {
                if (!result.empty()) result += L" + ";
                result += part;
            };
            if ((modifiers & kModControl) != 0) appendPart(L"Ctrl");
            if ((modifiers & kModAlt) != 0) appendPart(L"Alt");
            if ((modifiers & kModShift) != 0) appendPart(L"Shift");
            if ((modifiers & kModWin) != 0) appendPart(L"Win");
            appendPart(KeyNameW(vk));
            return result;
        }

        inline std::string DisplayStringUtf8() const
        {
            auto wide = DisplayStringW();
            std::string out;
            out.reserve(wide.size());
            for (wchar_t ch : wide)
            {
                out.push_back(static_cast<char>(ch & 0x7Fu));
            }
            return out;
        }
    };

    // 完整热键与目标路由配置
    struct HotkeyConfig
    {
        std::array<std::optional<HotkeyBinding>, kHotkeyActionCount> bindings{};
        ControlTargetConfig inputSwitchTarget{ ControlTargetMode::AllOnline, {} };
        ControlTargetConfig brightnessTarget{ ControlTargetMode::CursorScreen, {} };
        ControlTargetConfig volumeTarget{ ControlTargetMode::CursorScreen, {} };

        std::optional<HotkeyBinding> Binding(HotkeyAction action) const noexcept
        {
            return bindings[HotkeyActionIndex(action)];
        }

        // 绑定或清除某动作的全局快捷键；若新组合键已绑在其余 5 个动作上，自动解除旧冲突绑定。
        bool SetBinding(HotkeyAction action, std::optional<HotkeyBinding> binding) noexcept
        {
            size_t idx = HotkeyActionIndex(action);
            if (!binding.has_value())
            {
                bindings[idx] = std::nullopt;
                return true;
            }
            HotkeyBinding normalized(binding->vk, binding->modifiers);
            if (!normalized.IsValid()) return false;

            for (size_t i = 0; i < kHotkeyActionCount; ++i)
            {
                if (i != idx && bindings[i].has_value() && *bindings[i] == normalized)
                {
                    bindings[i] = std::nullopt;
                }
            }
            bindings[idx] = normalized;
            return true;
        }

        void ClearBinding(HotkeyAction action) noexcept
        {
            bindings[HotkeyActionIndex(action)] = std::nullopt;
        }

        std::optional<HotkeyAction> FindAction(HotkeyBinding const& binding) const noexcept
        {
            HotkeyBinding normalized(binding.vk, binding.modifiers);
            for (auto action : kAllHotkeyActions)
            {
                auto const& current = bindings[HotkeyActionIndex(action)];
                if (current.has_value() && *current == normalized) return action;
            }
            return std::nullopt;
        }

        size_t BoundCount() const noexcept
        {
            size_t count = 0;
            for (auto const& b : bindings)
            {
                if (b.has_value() && b->IsValid()) ++count;
            }
            return count;
        }

        bool operator==(HotkeyConfig const&) const = default;
    };

    namespace Detail
    {
        inline std::string SerializeTargetConfig(ControlTargetConfig const& target)
        {
            std::string out = "{\"mode\":";
            out += BleProtocol::Detail::JsonEscape(ControlTargetModeKey(target.mode));
            if (!target.fixedMonitorId.empty())
            {
                out += ",\"fixedMonitorId\":";
                out += BleProtocol::Detail::JsonEscape(target.fixedMonitorId);
            }
            out.push_back('}');
            return out;
        }

        inline void ParseTargetConfig(
            BleProtocol::Detail::JsonValue const* node,
            ControlTargetMode defaultMode,
            ControlTargetConfig& out)
        {
            out.mode = defaultMode;
            out.fixedMonitorId.clear();
            if (!node || node->type != BleProtocol::Detail::JsonValue::Type::Object) return;

            if (auto const* modeNode = node->Find("mode");
                modeNode && modeNode->type == BleProtocol::Detail::JsonValue::Type::String)
            {
                if (auto parsed = ParseControlTargetMode(modeNode->strVal))
                {
                    out.mode = *parsed;
                }
            }
            if (auto const* idNode = node->Find("fixedMonitorId");
                idNode && idNode->type == BleProtocol::Detail::JsonValue::Type::String)
            {
                out.fixedMonitorId = std::string(BleProtocol::Detail::TrimAscii(idNode->strVal));
            }
        }
    } // namespace Detail

    inline std::string SerializeHotkeyConfigJson(HotkeyConfig const& config)
    {
        std::string out = "{\"version\":1,\"bindings\":{";
        bool first = true;
        for (auto action : kAllHotkeyActions)
        {
            auto binding = config.Binding(action);
            if (!binding || !binding->IsValid()) continue;
            if (!first) out.push_back(',');
            first = false;
            out += BleProtocol::Detail::JsonEscape(HotkeyActionKey(action));
            out += ":{\"vk\":";
            out += std::to_string(binding->vk);
            out += ",\"modifiers\":";
            out += std::to_string(binding->modifiers & kAllowedModifiersMask);
            out.push_back('}');
        }
        out += "},\"inputSwitchTarget\":";
        out += Detail::SerializeTargetConfig(config.inputSwitchTarget);
        out += ",\"brightnessTarget\":";
        out += Detail::SerializeTargetConfig(config.brightnessTarget);
        out += ",\"volumeTarget\":";
        out += Detail::SerializeTargetConfig(config.volumeTarget);
        out.push_back('}');
        return out;
    }

    inline std::optional<HotkeyConfig> DeserializeHotkeyConfigJson(std::string_view json)
    {
        BleProtocol::Detail::JsonReader reader(json);
        auto doc = reader.ParseDocument();
        if (!doc || doc->type != BleProtocol::Detail::JsonValue::Type::Object) return std::nullopt;

        HotkeyConfig config;

        if (auto const* bindingsNode = doc->Find("bindings");
            bindingsNode && bindingsNode->type == BleProtocol::Detail::JsonValue::Type::Object)
        {
            for (auto action : kAllHotkeyActions)
            {
                auto const* entry = bindingsNode->Find(HotkeyActionKey(action));
                if (!entry || entry->type != BleProtocol::Detail::JsonValue::Type::Object) continue;

                auto const* vkNode = entry->Find("vk");
                auto const* modNode = entry->Find("modifiers");
                if (!vkNode || vkNode->type != BleProtocol::Detail::JsonValue::Type::Int) continue;
                if (!modNode || modNode->type != BleProtocol::Detail::JsonValue::Type::Int) continue;
                if (vkNode->intVal < 0 || modNode->intVal < 0) continue;

                auto valid = HotkeyBinding::MakeValid(
                    static_cast<uint32_t>(vkNode->intVal),
                    static_cast<uint32_t>(modNode->intVal));
                if (!valid) continue;

                // 若 JSON 中手工改出重复组合键，按规范动作顺序保留首个，后续自动忽略
                if (config.FindAction(*valid).has_value()) continue;
                config.bindings[HotkeyActionIndex(action)] = *valid;
            }
        }

        Detail::ParseTargetConfig(doc->Find("inputSwitchTarget"), ControlTargetMode::AllOnline, config.inputSwitchTarget);
        Detail::ParseTargetConfig(doc->Find("brightnessTarget"), ControlTargetMode::CursorScreen, config.brightnessTarget);
        Detail::ParseTargetConfig(doc->Find("volumeTarget"), ControlTargetMode::CursorScreen, config.volumeTarget);

        return config;
    }
} // namespace Hotkeys
