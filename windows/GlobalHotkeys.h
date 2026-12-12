#pragma once

// Windows 零管理员权限全局热键管理器（RegisterHotKey + 隐藏消息窗口 + 100ms 物理按住释放轮询）。
// 非 _WIN32 平台提供干净空桩，确保可在 macOS clang++ -std=c++20 下零警告编译链接。

#include <array>
#include <cstdint>
#include <functional>

#include "HotkeyConfig.h"

#ifdef _WIN32
#include <windows.h>
#endif

struct GlobalHotkeyCallbacks
{
    std::function<void(Hotkeys::HotkeyAction)> onInputSwitch;
    std::function<void(bool isRepeat)> onBrightnessUpDown;
    std::function<void()> onBrightnessUpUp;
    std::function<void(bool isRepeat)> onBrightnessDownDown;
    std::function<void()> onBrightnessDownUp;
    // 亮度减按住期间每 100ms 回调一次累计按住毫秒数，驱动 3 秒软熄屏倒计时 HUD 与触发
    std::function<void(uint64_t elapsedMs)> onBrightnessHoldPoll;
};

class GlobalHotkeys
{
public:
    static constexpr uint32_t kHoldPollIntervalMs = 100u;

    GlobalHotkeys() = default;
    ~GlobalHotkeys();

    GlobalHotkeys(GlobalHotkeys const&) = delete;
    GlobalHotkeys& operator=(GlobalHotkeys const&) = delete;

    // 启动隐藏消息窗口并按当前配置注册热键（须在拥有消息循环的 UI 线程调用）
    bool Start(GlobalHotkeyCallbacks callbacks);
    void Stop();
    bool IsRunning() const noexcept;

    // 更新配置并立即重新注册（若处于 Suspend 状态，仅保存配置，待 Resume 时注册）
    // 返回 6 项动作各自的注册结果（未绑定或冲突失败为 false）
    std::array<bool, Hotkeys::kHotkeyActionCount> ApplyConfig(Hotkeys::HotkeyConfig const& config);
    Hotkeys::HotkeyConfig const& Config() const noexcept { return m_config; }
    std::array<bool, Hotkeys::kHotkeyActionCount> RegistrationStatus() const noexcept { return m_registered; }

    // 设置页录制快捷键期间暂停全局热键拦截，录制完成后恢复
    void Suspend();
    std::array<bool, Hotkeys::kHotkeyActionCount> Resume();
    bool IsSuspended() const noexcept { return m_suspended; }

    // 通过 Win32 GetAsyncKeyState 检测主键与所有修饰键当前是否处于物理按下态
    static bool IsBindingPhysicallyHeld(Hotkeys::HotkeyBinding const& binding) noexcept;

private:
    void UnregisterAll() noexcept;
    std::array<bool, Hotkeys::kHotkeyActionCount> RegisterAll() noexcept;
    void ResetHeldStates(bool notifyRelease);

#ifdef _WIN32
    static constexpr UINT_PTR kHoldPollTimerId = 1;
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void HandleHotKey(int id);
    void HandleHoldPollTimer();
    void EnsureHoldPollTimer() noexcept;
    void StopHoldPollTimer() noexcept;

    HWND m_hwnd{ nullptr };
    bool m_timerActive{ false };
    bool m_brightnessUpHeld{ false };
    bool m_brightnessDownHeld{ false };
    uint64_t m_brightnessDownStartTick{ 0 };
#else
    bool m_running{ false };
#endif

    GlobalHotkeyCallbacks m_callbacks{};
    Hotkeys::HotkeyConfig m_config{};
    std::array<bool, Hotkeys::kHotkeyActionCount> m_registered{};
    bool m_suspended{ false };
};
