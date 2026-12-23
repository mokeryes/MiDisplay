#pragma once

#include "AudioOutputMonitor.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

// 便携虚拟键码常量（与 Win32 VK_VOLUME_* 数值一致，严禁引入 <windows.h>）
inline constexpr uint32_t kVkVolumeMute = 0xADu;
inline constexpr uint32_t kVkVolumeDown = 0xAEu;
inline constexpr uint32_t kVkVolumeUp   = 0xAFu;

enum class VolumeKey { Up, Down, Mute };
struct VolumeKeyAction
{
    VolumeKey key;
    bool repeat{ false };
};
struct VolumeKeyDecision
{
    bool consume{ false };
    std::optional<VolumeKeyAction> action;
};

// 同一次按住期间固定路由，配对吞掉 key-up，避免修饰键/在线状态改变时
// 一次按键同时影响显示器和系统。离线后停止产生动作，下次按键交还系统。
class VolumeKeyPolicy
{
public:
    VolumeKeyDecision Decide(VolumeKey key, bool down, bool modified, bool capture)
    {
        auto& held = m_held[static_cast<std::size_t>(key)];
        if (!down)
        {
            bool consumed = held == Held::Captured;
            held = Held::None;
            return { consumed, std::nullopt };
        }
        bool repeat = held != Held::None;
        if (!repeat) held = capture && !modified ? Held::Captured : Held::Passed;
        if (held != Held::Captured) return {};
        if (!capture || (key == VolumeKey::Mute && repeat)) return { true, std::nullopt };
        return { true, VolumeKeyAction{ key, repeat } };
    }

    VolumeKeyDecision DecideWithAudioRouting(
        VolumeKey key,
        bool down,
        bool modified,
        bool captureEnabled,
        AudioVolumeRoutingMode routingMode,
        const AudioOutputEndpointInfo& activeOutput,
        bool cursorOnExternalMonitor,
        bool monitorSupportsVolume)
    {
        const bool effectiveCapture = captureEnabled &&
            ShouldCaptureMonitorVolume(routingMode, activeOutput, cursorOnExternalMonitor, monitorSupportsVolume);
        return Decide(key, down, modified, effectiveCapture);
    }
private:
    enum class Held { None, Passed, Captured };
    std::array<Held, 3> m_held{};
};

// 与 macOS 相同：慢按 1，连按 2/5，长按按 90ms 节拍加速，反向重置。
class VolumeStepAccelerator
{
public:
    std::optional<int> Next(int direction, bool repeat, double now)
    {
        if (repeat)
        {
            if (now - m_lastRepeat < 0.09) return std::nullopt;
            m_lastRepeat = now;
        }
        else m_lastRepeat = 0;
        double dt = now - m_lastTime;
        m_streak = direction != m_direction || dt > (repeat ? 0.85 : 0.38) ? 1 : m_streak + 1;
        m_direction = direction;
        m_lastTime = now;
        if (repeat) return m_streak >= 4 ? 5 : 2;
        if (m_streak <= 1) return 1;
        return m_streak >= 5 || (dt <= 0.16 && m_streak >= 3) ? 5 : 2;
    }
    void Reset() { *this = {}; }
private:
    double m_lastTime{ 0 };
    double m_lastRepeat{ 0 };
    int m_direction{ 0 };
    int m_streak{ 0 };
};

// Soft KVM 跨屏（PooledRemoteFocus）与双盘合并窗口期间的音量键防黑洞纯状态跟踪器（零 <windows.h> 依赖）：
// - 精确匹配 VK_VOLUME_MUTE (0xAD) / VK_VOLUME_DOWN (0xAE) / VK_VOLUME_UP (0xAF)
// - 仅在 captureEnabled && modMask == 0 时拦截并触发 VolumeKeyAction
// - 抑制 Mute 长按 repeat 连发；放行 Up/Down 长按 repeat
// - 追踪已吞下的 KeyDown，跨回本地焦点后对配对孤儿 KeyUp 静默消费，防泄漏给系统 OSD
class RemoteVolumeKeyTracker
{
public:
    static constexpr std::optional<VolumeKey> VkToVolumeKey(uint32_t vk) noexcept
    {
        switch (vk)
        {
        case kVkVolumeUp:   return VolumeKey::Up;
        case kVkVolumeDown: return VolumeKey::Down;
        case kVkVolumeMute: return VolumeKey::Mute;
        default:            return std::nullopt;
        }
    }

    static constexpr uint32_t VolumeKeyToVk(VolumeKey key) noexcept
    {
        switch (key)
        {
        case VolumeKey::Up:   return kVkVolumeUp;
        case VolumeKey::Down: return kVkVolumeDown;
        case VolumeKey::Mute: return kVkVolumeMute;
        }
        return 0u;
    }

    VolumeKeyDecision DecideInRemoteFocus(
        uint32_t vk,
        bool isDown,
        uint32_t modMask,
        bool captureEnabled) noexcept
    {
        auto const keyOpt = VkToVolumeKey(vk);
        if (!keyOpt.has_value())
        {
            return { false, std::nullopt };
        }
        std::size_t const idx = static_cast<std::size_t>(*keyOpt);
        if (!isDown)
        {
            if (m_swallowedDown[idx])
            {
                m_swallowedDown[idx] = false;
                return { true, std::nullopt };
            }
            return { false, std::nullopt };
        }
        if (captureEnabled && modMask == 0u)
        {
            bool const isRepeat = m_swallowedDown[idx];
            m_swallowedDown[idx] = true;
            if (*keyOpt == VolumeKey::Mute && isRepeat)
            {
                return { true, std::nullopt };
            }
            return { true, VolumeKeyAction{ *keyOpt, isRepeat } };
        }
        return { false, std::nullopt };
    }

    bool ConsumeOrphanKeyUp(uint32_t vk, bool isDown) noexcept
    {
        if (isDown)
        {
            return false;
        }
        auto const keyOpt = VkToVolumeKey(vk);
        if (!keyOpt.has_value())
        {
            return false;
        }
        std::size_t const idx = static_cast<std::size_t>(*keyOpt);
        if (m_swallowedDown[idx])
        {
            m_swallowedDown[idx] = false;
            return true;
        }
        return false;
    }

    void Reset() noexcept
    {
        m_swallowedDown.fill(false);
    }

    bool IsSwallowedDown(VolumeKey key) const noexcept
    {
        return m_swallowedDown[static_cast<std::size_t>(key)];
    }

    bool AnySwallowedDown() const noexcept
    {
        return m_swallowedDown[0] || m_swallowedDown[1] || m_swallowedDown[2];
    }

private:
    std::array<bool, 3> m_swallowedDown{};
};
