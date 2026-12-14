#include "GlobalHotkeys.h"

#ifdef _WIN32

namespace
{
    constexpr wchar_t kWindowClassName[] = L"MiDisplayGlobalHotkeysWindow";

    bool IsVkDown(int vk) noexcept
    {
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

    bool EnsureWindowClassRegistered(HINSTANCE instance) noexcept
    {
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(instance, kWindowClassName, &existing) != FALSE)
        {
            return true;
        }
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &DefWindowProcW;
        wc.hInstance = instance;
        wc.lpszClassName = kWindowClassName;
        return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
} // namespace

GlobalHotkeys::~GlobalHotkeys()
{
    Stop();
}

bool GlobalHotkeys::Start(GlobalHotkeyCallbacks callbacks)
{
    m_callbacks = std::move(callbacks);
    if (m_hwnd != nullptr)
    {
        if (!m_suspended) RegisterAll();
        return true;
    }

    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!EnsureWindowClassRegistered(instance))
    {
        return false;
    }

    m_hwnd = CreateWindowExW(
        0,
        kWindowClassName,
        L"",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        instance,
        nullptr);
    if (m_hwnd == nullptr)
    {
        return false;
    }

    SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    SetWindowLongPtrW(m_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&GlobalHotkeys::WindowProc));

    if (!m_suspended)
    {
        RegisterAll();
    }
    return true;
}

void GlobalHotkeys::Stop()
{
    UnregisterAll();
    ResetHeldStates(false);
    if (m_hwnd != nullptr)
    {
        SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_callbacks = {};
    m_suspended = false;
}

bool GlobalHotkeys::IsRunning() const noexcept
{
    return m_hwnd != nullptr;
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::ApplyConfig(Hotkeys::HotkeyConfig const& config)
{
    ResetHeldStates(true);
    UnregisterAll();
    m_config = config;
    if (m_hwnd == nullptr || m_suspended)
    {
        return m_registered;
    }
    return RegisterAll();
}

void GlobalHotkeys::Suspend()
{
    if (m_suspended) return;
    m_suspended = true;
    ResetHeldStates(true);
    UnregisterAll();
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::Resume()
{
    if (!m_suspended) return m_registered;
    m_suspended = false;
    if (m_hwnd == nullptr) return m_registered;
    return RegisterAll();
}

bool GlobalHotkeys::IsBindingPhysicallyHeld(Hotkeys::HotkeyBinding const& binding) noexcept
{
    if (!binding.IsValid()) return false;
    if (!IsVkDown(static_cast<int>(binding.vk))) return false;
    if ((binding.modifiers & Hotkeys::kModControl) != 0 && !IsVkDown(VK_CONTROL)) return false;
    if ((binding.modifiers & Hotkeys::kModAlt) != 0 && !IsVkDown(VK_MENU)) return false;
    if ((binding.modifiers & Hotkeys::kModShift) != 0 && !IsVkDown(VK_SHIFT)) return false;
    if ((binding.modifiers & Hotkeys::kModWin) != 0 && !(IsVkDown(VK_LWIN) || IsVkDown(VK_RWIN))) return false;
    return true;
}

void GlobalHotkeys::UnregisterAll() noexcept
{
    if (m_hwnd != nullptr)
    {
        for (auto action : Hotkeys::kAllHotkeyActions)
        {
            size_t idx = Hotkeys::HotkeyActionIndex(action);
            if (m_registered[idx])
            {
                UnregisterHotKey(m_hwnd, Hotkeys::HotkeyActionId(action));
                m_registered[idx] = false;
            }
        }
    }
    else
    {
        m_registered.fill(false);
    }
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::RegisterAll() noexcept
{
    UnregisterAll();
    if (m_hwnd == nullptr || m_suspended)
    {
        return m_registered;
    }

    for (auto action : Hotkeys::kAllHotkeyActions)
    {
        auto binding = m_config.Binding(action);
        if (!binding || !binding->IsValid()) continue;

        UINT mods = static_cast<UINT>(binding->modifiers & Hotkeys::kAllowedModifiersMask);
        if (Hotkeys::ShouldUseNoRepeat(action))
        {
            mods |= MOD_NOREPEAT;
        }

        BOOL ok = RegisterHotKey(
            m_hwnd,
            Hotkeys::HotkeyActionId(action),
            mods,
            static_cast<UINT>(binding->vk));
        m_registered[Hotkeys::HotkeyActionIndex(action)] = (ok != FALSE);
    }
    return m_registered;
}

void GlobalHotkeys::ResetHeldStates(bool notifyRelease)
{
    StopHoldPollTimer();
    bool wasDownHeld = m_brightnessDownHeld;
    bool wasUpHeld = m_brightnessUpHeld;
    m_brightnessDownHeld = false;
    m_brightnessUpHeld = false;
    m_brightnessDownStartTick = 0;

    if (notifyRelease)
    {
        if (wasDownHeld && m_callbacks.onBrightnessDownUp)
        {
            try { m_callbacks.onBrightnessDownUp(); }
            catch (...) {}
        }
        if (wasUpHeld && m_callbacks.onBrightnessUpUp)
        {
            try { m_callbacks.onBrightnessUpUp(); }
            catch (...) {}
        }
    }
}

void GlobalHotkeys::EnsureHoldPollTimer() noexcept
{
    if (m_hwnd != nullptr && !m_timerActive)
    {
        if (SetTimer(m_hwnd, kHoldPollTimerId, kHoldPollIntervalMs, nullptr) != 0)
        {
            m_timerActive = true;
        }
    }
}

void GlobalHotkeys::StopHoldPollTimer() noexcept
{
    if (m_hwnd != nullptr && m_timerActive)
    {
        KillTimer(m_hwnd, kHoldPollTimerId);
    }
    m_timerActive = false;
}

LRESULT CALLBACK GlobalHotkeys::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<GlobalHotkeys*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr)
    {
        return self->HandleMessage(message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT GlobalHotkeys::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_HOTKEY)
    {
        HandleHotKey(static_cast<int>(wParam));
        return 0;
    }
    if (message == WM_TIMER && wParam == kHoldPollTimerId)
    {
        HandleHoldPollTimer();
        return 0;
    }
    return DefWindowProcW(m_hwnd, message, wParam, lParam);
}

void GlobalHotkeys::HandleHotKey(int id)
{
    if (m_suspended) return;
    auto action = Hotkeys::HotkeyActionFromId(id);
    if (!action) return;

    if (Hotkeys::IsInputSwitchAction(*action))
    {
        if (m_callbacks.onInputSwitch)
        {
            try { m_callbacks.onInputSwitch(*action); }
            catch (...) {}
        }
        return;
    }

    if (*action == Hotkeys::HotkeyAction::BrightnessUp)
    {
        uint64_t const now = GetTickCount64();
        auto kind = ClassifyBrightnessPress(m_brightnessUpHeld, now, m_brightnessUpStartTick);
        if (kind == BrightnessPressKind::QuickRetap)
        {
            // 快速双击：补发上一次的松开，再按全新一次点按处理（不误判为连发加速）
            if (m_callbacks.onBrightnessUpUp)
            {
                try { m_callbacks.onBrightnessUpUp(); }
                catch (...) {}
            }
        }
        bool isRepeat = kind == BrightnessPressKind::Repeat;
        if (!isRepeat) m_brightnessUpStartTick = now;
        m_brightnessUpHeld = true;
        EnsureHoldPollTimer();
        if (m_callbacks.onBrightnessUpDown)
        {
            try { m_callbacks.onBrightnessUpDown(isRepeat); }
            catch (...) {}
        }
        return;
    }

    if (*action == Hotkeys::HotkeyAction::BrightnessDown)
    {
        uint64_t const now = GetTickCount64();
        auto kind = ClassifyBrightnessPress(m_brightnessDownHeld, now, m_brightnessDownStartTick);
        if (kind == BrightnessPressKind::QuickRetap)
        {
            // 快速双击：补发上一次的松开（复位熄屏倒计时 / 状态机），再按全新一次点按处理
            if (m_callbacks.onBrightnessDownUp)
            {
                try { m_callbacks.onBrightnessDownUp(); }
                catch (...) {}
            }
        }
        bool isRepeat = kind == BrightnessPressKind::Repeat;
        if (!isRepeat)
        {
            m_brightnessDownHeld = true;
            m_brightnessDownStartTick = now;
        }
        EnsureHoldPollTimer();
        if (m_callbacks.onBrightnessDownDown)
        {
            try { m_callbacks.onBrightnessDownDown(isRepeat); }
            catch (...) {}
        }
    }
}

void GlobalHotkeys::HandleHoldPollTimer()
{
    if (m_brightnessDownHeld)
    {
        auto binding = m_config.Binding(Hotkeys::HotkeyAction::BrightnessDown);
        if (!binding || !IsBindingPhysicallyHeld(*binding))
        {
            m_brightnessDownHeld = false;
            m_brightnessDownStartTick = 0;
            if (m_callbacks.onBrightnessDownUp)
            {
                try { m_callbacks.onBrightnessDownUp(); }
                catch (...) {}
            }
        }
        else if (m_callbacks.onBrightnessHoldPoll)
        {
            uint64_t elapsedMs = GetTickCount64() - m_brightnessDownStartTick;
            try { m_callbacks.onBrightnessHoldPoll(elapsedMs); }
            catch (...) {}
        }
    }

    if (m_brightnessUpHeld)
    {
        auto binding = m_config.Binding(Hotkeys::HotkeyAction::BrightnessUp);
        if (!binding || !IsBindingPhysicallyHeld(*binding))
        {
            m_brightnessUpHeld = false;
            if (m_callbacks.onBrightnessUpUp)
            {
                try { m_callbacks.onBrightnessUpUp(); }
                catch (...) {}
            }
        }
    }

    if (!m_brightnessDownHeld && !m_brightnessUpHeld)
    {
        StopHoldPollTimer();
    }
}

#else

// 非 Windows 平台干净空桩：支持单测验证生命周期与 Suspend/Resume 状态切换
GlobalHotkeys::~GlobalHotkeys()
{
    Stop();
}

bool GlobalHotkeys::Start(GlobalHotkeyCallbacks callbacks)
{
    m_callbacks = std::move(callbacks);
    m_running = true;
    if (!m_suspended) RegisterAll();
    return true;
}

void GlobalHotkeys::Stop()
{
    UnregisterAll();
    ResetHeldStates(false);
    m_running = false;
    m_callbacks = {};
    m_suspended = false;
}

bool GlobalHotkeys::IsRunning() const noexcept
{
    return m_running;
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::ApplyConfig(Hotkeys::HotkeyConfig const& config)
{
    m_config = config;
    UnregisterAll();
    if (m_running && !m_suspended) return RegisterAll();
    return m_registered;
}

void GlobalHotkeys::Suspend()
{
    if (m_suspended) return;
    m_suspended = true;
    UnregisterAll();
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::Resume()
{
    if (!m_suspended) return m_registered;
    m_suspended = false;
    if (m_running) return RegisterAll();
    return m_registered;
}

bool GlobalHotkeys::IsBindingPhysicallyHeld(Hotkeys::HotkeyBinding const&) noexcept
{
    return false;
}

void GlobalHotkeys::UnregisterAll() noexcept
{
    m_registered.fill(false);
}

std::array<bool, Hotkeys::kHotkeyActionCount> GlobalHotkeys::RegisterAll() noexcept
{
    m_registered.fill(false);
    return m_registered;
}

void GlobalHotkeys::ResetHeldStates(bool)
{
}

#endif
