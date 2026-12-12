#pragma once

// 跨平台纯 C++20 亮度加速步进映射与 3 秒长按 0% 软熄屏状态机。
// 1:1 移植自 macos/Sources/Core/BrightnessScreenOffStateMachine.swift，零 Win32 依赖。

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>

namespace Brightness
{
    inline constexpr int kDefaultHoldDurationMs = 3000;
    inline constexpr int kWakeBacklightLevel = 10;

    // 将音量连按加速器步进（1 / 2 / 5）映射为亮度百分比步进（5 / 8 / 12）
    inline constexpr int TierStep(int rawVolumeStep) noexcept
    {
        if (rawVolumeStep <= 0) return 0;
        if (rawVolumeStep <= 1) return 5;
        if (rawVolumeStep <= 2) return 8;
        return 12;
    }

    enum class ScreenOffActionKind
    {
        None,
        SetBacklight,
        StartHoldCountdown,
        UpdateHoldCountdown,
        CancelHoldCountdown,
        EnterScreenOff,
    };

    struct ScreenOffAction
    {
        ScreenOffActionKind kind{ ScreenOffActionKind::None };
        int backlight{ 0 };
        bool showHud{ false };
        bool restoreHudAtOne{ false };
        bool hideCountdownHud{ false };
        int durationMs{ 0 };
        int remainingSeconds{ 0 };
        double progress{ 0.0 };

        static constexpr ScreenOffAction None() noexcept
        {
            return {};
        }

        static constexpr ScreenOffAction SetBacklight(int level, bool showHud = true) noexcept
        {
            ScreenOffAction action;
            action.kind = ScreenOffActionKind::SetBacklight;
            action.backlight = level;
            action.showHud = showHud;
            return action;
        }

        static constexpr ScreenOffAction StartHoldCountdown(int durationMs) noexcept
        {
            ScreenOffAction action;
            action.kind = ScreenOffActionKind::StartHoldCountdown;
            action.durationMs = durationMs;
            action.remainingSeconds = (durationMs + 999) / 1000;
            action.progress = 1.0;
            return action;
        }

        static constexpr ScreenOffAction UpdateHoldCountdown(int remainingSeconds, double progress) noexcept
        {
            ScreenOffAction action;
            action.kind = ScreenOffActionKind::UpdateHoldCountdown;
            action.remainingSeconds = remainingSeconds;
            action.progress = progress;
            return action;
        }

        static constexpr ScreenOffAction CancelHoldCountdown(bool restoreHudAtOne) noexcept
        {
            ScreenOffAction action;
            action.kind = ScreenOffActionKind::CancelHoldCountdown;
            action.restoreHudAtOne = restoreHudAtOne;
            action.hideCountdownHud = true;
            return action;
        }

        static constexpr ScreenOffAction EnterScreenOff() noexcept
        {
            ScreenOffAction action;
            action.kind = ScreenOffActionKind::EnterScreenOff;
            action.backlight = 0;
            action.showHud = false;
            action.hideCountdownHud = true;
            action.remainingSeconds = 0;
            action.progress = 0.0;
            return action;
        }

        bool operator==(ScreenOffAction const&) const = default;
    };

    // 键盘亮度键 3 秒长按 0% 软熄屏与一键唤醒至 10% 纯逻辑状态机：
    // - 正常态（亮度 > 1%）按下/长按亮度减：最低严格卡在 1%（clampedAtMinimum = true），
    //   同一次按住过程中绝不滑进倒计时或掉到 0%；
    // - 必须松手一次解除保护后，在亮度 == 1% 且未熄屏时再次按下亮度减，进入 3.0s 熄屏倒计时；
    // - 倒计时期间的 repeat 仅维持按住态，不重置计时；
    // - 未满 3.0s 松手取消倒计时并保持 1%；满 3.0s 触发软熄屏（写背光 0 + 隐藏倒计时 HUD）；
    // - 熄屏态（isScreenOff == true 或亮度 == 0）下单按亮度加或亮度减任一键，立即唤醒至 10%
    //   并屏蔽松手前残余 repeat；外部拖动背光（> 0）、切画面模式或切信号源时同步清除熄屏态。
    class BrightnessScreenOffStateMachine
    {
    public:
        using NextStepFn = std::function<std::optional<int>(int direction, bool isRepeat)>;

        explicit BrightnessScreenOffStateMachine(int holdDurationMs = kDefaultHoldDurationMs) noexcept
            : m_holdDurationMs(std::max(1, holdDurationMs))
        {
        }

        bool IsHoldingForScreenOff() const noexcept
        {
            return m_downSession == DownSession::HoldingForScreenOff;
        }

        bool IsScreenOff() const noexcept
        {
            return m_isScreenOff;
        }

        bool ClampedAtMinimum() const noexcept
        {
            return m_clampedAtMinimum;
        }

        int HoldDurationMs() const noexcept
        {
            return m_holdDurationMs;
        }

        int HoldElapsedMs() const noexcept
        {
            return m_holdElapsedMs;
        }

        void Reset() noexcept
        {
            m_downSession = DownSession::Idle;
            m_upSession = UpSession::Idle;
            m_isScreenOff = false;
            m_clampedAtMinimum = false;
            m_holdElapsedMs = 0;
        }

        ScreenOffAction HandleDownPressed(
            bool isRepeat,
            int currentBacklight,
            NextStepFn const& nextStep = DefaultStep)
        {
            int clamped = ClampBacklight(currentBacklight);
            bool effectiveOff = m_isScreenOff || clamped == 0;

            if (!isRepeat)
            {
                if (effectiveOff)
                {
                    m_isScreenOff = false;
                    m_clampedAtMinimum = false;
                    m_holdElapsedMs = 0;
                    m_downSession = DownSession::IgnoreUntilRelease;
                    return ScreenOffAction::SetBacklight(kWakeBacklightLevel, true);
                }

                if (clamped == 1)
                {
                    m_clampedAtMinimum = false;
                    m_holdElapsedMs = 0;
                    m_downSession = DownSession::HoldingForScreenOff;
                    return ScreenOffAction::StartHoldCountdown(m_holdDurationMs);
                }

                m_downSession = DownSession::DimmingClampedAtOne;
                auto step = nextStep ? nextStep(-1, false) : std::optional<int>(5);
                if (!step || *step <= 0) return ScreenOffAction::None();

                int target = std::max(1, clamped - *step);
                if (target == 1) m_clampedAtMinimum = true;
                return ScreenOffAction::SetBacklight(target, true);
            }

            switch (m_downSession)
            {
            case DownSession::IgnoreUntilRelease:
            case DownSession::HoldingForScreenOff:
                return ScreenOffAction::None();

            case DownSession::DimmingClampedAtOne:
            {
                if (clamped < 1) return ScreenOffAction::None();
                auto step = nextStep ? nextStep(-1, true) : std::optional<int>(5);
                if (!step || *step <= 0) return ScreenOffAction::None();
                int target = std::max(1, clamped - *step);
                if (target == 1) m_clampedAtMinimum = true;
                return ScreenOffAction::SetBacklight(target, true);
            }

            case DownSession::Idle:
            {
                // 按住中途切屏导致未先收到 isRepeat == false：绝不误触发倒计时或从 0 唤醒
                if (effectiveOff || clamped <= 1) return ScreenOffAction::None();
                m_downSession = DownSession::DimmingClampedAtOne;
                auto step = nextStep ? nextStep(-1, true) : std::optional<int>(5);
                if (!step || *step <= 0) return ScreenOffAction::None();
                int target = std::max(1, clamped - *step);
                if (target == 1) m_clampedAtMinimum = true;
                return ScreenOffAction::SetBacklight(target, true);
            }
            }
            return ScreenOffAction::None();
        }

        ScreenOffAction HandleDownReleased() noexcept
        {
            bool wasHolding = (m_downSession == DownSession::HoldingForScreenOff);
            m_downSession = DownSession::Idle;
            m_clampedAtMinimum = false;
            m_holdElapsedMs = 0;
            return wasHolding
                ? ScreenOffAction::CancelHoldCountdown(true)
                : ScreenOffAction::None();
        }

        // 与简报命名保持一致的便捷别名
        ScreenOffAction HandleKeyUp() noexcept
        {
            return HandleDownReleased();
        }

        ScreenOffAction HandleUpPressed(
            bool isRepeat,
            int currentBacklight,
            NextStepFn const& nextStep = DefaultStep)
        {
            int clamped = ClampBacklight(currentBacklight);
            bool effectiveOff = m_isScreenOff || clamped == 0;

            bool cancelledHold = (m_downSession == DownSession::HoldingForScreenOff);
            if (cancelledHold)
            {
                m_downSession = DownSession::IgnoreUntilRelease;
                m_holdElapsedMs = 0;
            }

            if (!isRepeat)
            {
                if (effectiveOff)
                {
                    m_isScreenOff = false;
                    m_clampedAtMinimum = false;
                    m_upSession = UpSession::IgnoreUntilRelease;
                    return ScreenOffAction::SetBacklight(kWakeBacklightLevel, true);
                }

                m_upSession = UpSession::Idle;
                auto step = nextStep ? nextStep(1, false) : std::optional<int>(5);
                if (!step || *step <= 0)
                {
                    return cancelledHold ? ScreenOffAction::CancelHoldCountdown(true) : ScreenOffAction::None();
                }
                int target = std::min(100, std::max(1, clamped + *step));
                return ScreenOffAction::SetBacklight(target, true);
            }

            switch (m_upSession)
            {
            case UpSession::IgnoreUntilRelease:
                return cancelledHold ? ScreenOffAction::CancelHoldCountdown(true) : ScreenOffAction::None();

            case UpSession::Idle:
            {
                if (effectiveOff || clamped < 1) return ScreenOffAction::None();
                auto step = nextStep ? nextStep(1, true) : std::optional<int>(5);
                if (!step || *step <= 0)
                {
                    return cancelledHold ? ScreenOffAction::CancelHoldCountdown(true) : ScreenOffAction::None();
                }
                int target = std::min(100, std::max(1, clamped + *step));
                return ScreenOffAction::SetBacklight(target, true);
            }
            }
            return ScreenOffAction::None();
        }

        ScreenOffAction HandleUpReleased() noexcept
        {
            m_upSession = UpSession::Idle;
            return ScreenOffAction::None();
        }

        // 倒计时推进（elapsedMs 为自进入倒计时起累计按住毫秒数）
        // 未满 holdDurationMs 返回 UpdateHoldCountdown（剩余秒数 3..1 与进度 1.0 -> 0.0）；
        // 满 holdDurationMs 返回 EnterScreenOff（写背光 0 + 隐藏倒计时 HUD）。
        ScreenOffAction Tick(int elapsedMs) noexcept
        {
            if (m_downSession != DownSession::HoldingForScreenOff)
            {
                return ScreenOffAction::None();
            }

            int clampedElapsed = std::max(0, elapsedMs);
            if (clampedElapsed >= m_holdDurationMs)
            {
                m_holdElapsedMs = m_holdDurationMs;
                m_downSession = DownSession::IgnoreUntilRelease;
                m_isScreenOff = true;
                return ScreenOffAction::EnterScreenOff();
            }

            m_holdElapsedMs = clampedElapsed;
            int remainingMs = m_holdDurationMs - clampedElapsed;
            int remainingSeconds = (remainingMs + 999) / 1000;
            double progress = static_cast<double>(remainingMs) / static_cast<double>(m_holdDurationMs);
            return ScreenOffAction::UpdateHoldCountdown(remainingSeconds, progress);
        }

        ScreenOffAction HandleHoldTimerCompleted(int currentBacklight = 1) noexcept
        {
            if (m_downSession != DownSession::HoldingForScreenOff || ClampBacklight(currentBacklight) != 1)
            {
                return ScreenOffAction::None();
            }
            return Tick(m_holdDurationMs);
        }

        // 外部手动拖动背光滑块或设备上报背光变化
        ScreenOffAction HandleExternalBacklightChanged(int newBacklight) noexcept
        {
            int clamped = ClampBacklight(newBacklight);
            m_isScreenOff = (clamped == 0);
            if (m_downSession == DownSession::HoldingForScreenOff)
            {
                m_downSession = DownSession::IgnoreUntilRelease;
                m_holdElapsedMs = 0;
                return ScreenOffAction::CancelHoldCountdown(false);
            }
            return ScreenOffAction::None();
        }

        // 外部切换画面模式或切换信号源时，显示器必然点亮，同步清除软熄屏标记
        ScreenOffAction HandleExternalPictureModeChanged() noexcept
        {
            return ClearScreenOffExternally();
        }

        ScreenOffAction HandleExternalInputSourceChanged() noexcept
        {
            return ClearScreenOffExternally();
        }

    private:
        enum class DownSession
        {
            Idle,
            DimmingClampedAtOne,
            HoldingForScreenOff,
            IgnoreUntilRelease,
        };

        enum class UpSession
        {
            Idle,
            IgnoreUntilRelease,
        };

        static constexpr int ClampBacklight(int value) noexcept
        {
            return std::min(std::max(value, 0), 100);
        }

        static std::optional<int> DefaultStep(int, bool) noexcept
        {
            return 5;
        }

        ScreenOffAction ClearScreenOffExternally() noexcept
        {
            m_isScreenOff = false;
            if (m_downSession == DownSession::HoldingForScreenOff)
            {
                m_downSession = DownSession::IgnoreUntilRelease;
                m_holdElapsedMs = 0;
                return ScreenOffAction::CancelHoldCountdown(false);
            }
            return ScreenOffAction::None();
        }

        int m_holdDurationMs{ kDefaultHoldDurationMs };
        DownSession m_downSession{ DownSession::Idle };
        UpSession m_upSession{ UpSession::Idle };
        bool m_isScreenOff{ false };
        bool m_clampedAtMinimum{ false };
        int m_holdElapsedMs{ 0 };
    };
} // namespace Brightness
