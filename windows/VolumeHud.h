#pragma once

#include <windows.h>

#include <string>

#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "UiTheme.h"

// 延迟创建，不激活、鼠标穿透的多模态 Liquid Glass 悬浮胶囊 HUD 与物理屏幕识别浮标。
// 统一承载：音量 / 亮度 / 3 秒熄屏倒计时 / 全局切源提示 / 物理屏幕识别卡片。
class VolumeHud
{
public:
    VolumeHud();
    ~VolumeHud();

    // 向后兼容旧版签名（App.cpp 零改动可编译）
    void Show(int volume, int maximum, bool muted, wchar_t const* monitorName = nullptr);

    // 多模态 HUD 接口（targetMonitorRect 非空有效时定位到该物理屏幕，否则回退鼠标所在屏幕）
    void ShowVolume(int volume, int maximum, bool muted, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowBrightness(int brightness, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowHoldToScreenOff(int remainingSeconds, double progress, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowInputSwitch(wchar_t const* headline, wchar_t const* subtitle = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowDisplayIdentify(int screenIndex, wchar_t const* title, wchar_t const* subtitle,
        wchar_t const* badgeText, bool isPortrait, RECT const* targetMonitorRect = nullptr);

    void HideImmediately();
    bool IsVisible() const { return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE; }

private:
    enum class Mode
    {
        Volume,
        Brightness,
        HoldToScreenOff,
        InputSwitch,
        DisplayIdentify
    };

    static LRESULT CALLBACK FrameProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

    void BuildCapsuleUi();
    void BuildIdentifyUi();
    void ApplyTheme();
    void UpdateProgressBar();
    void RebuildIdentifyGraphics();
    void PresentWindow(double dipWidth, double dipHeight, bool centerOnMonitor,
        RECT const* targetMonitorRect, bool autoHide, int autoHideMs);

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_surface{ nullptr };

    // 胶囊模式（296×72 DIP）：音量 / 亮度 / 熄屏倒计时 / 切源反馈
    winrt::Microsoft::UI::Xaml::Controls::Border m_capsuleBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_iconWell{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_icon{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_monitorGlyph{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_headline{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_progressTrack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_progressBg{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_progressFill{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_switchSubtitle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_metricPanel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_value{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_unit{ nullptr };

    // 屏幕识别浮标模式（360×118 DIP，居中弹出 1.5s）
    winrt::Microsoft::UI::Xaml::Controls::Border m_identifyBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_identifyWell{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_identifyIndexText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_identifyBigIconHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_identifyMiniIconHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_identifyTitle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_identifySubtitle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_identifyBadgeHost{ nullptr };

    winrt::Microsoft::UI::Composition::SystemBackdrops::DesktopAcrylicController m_backdrop{ nullptr };
    winrt::Microsoft::UI::Composition::SystemBackdrops::SystemBackdropConfiguration m_backdropConfig{ nullptr };
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_hideTimer{ nullptr };

    winrt::event_token m_themeToken{};
    winrt::event_token m_progressSizeToken{};
    winrt::event_token m_hideTimerToken{};

    HWND m_hwnd{ nullptr };
    bool m_preview{ false };

    UiPalette m_palette{};
    Mode m_mode{ Mode::Volume };
    bool m_muted{ false };
    double m_progress{ 0.0 };
    int m_identifyScreenIndex{ 0 };
    bool m_identifyIsPortrait{ false };
    std::wstring m_identifyBadgeText{};
};
