#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include "LiquidGlass.h"
#include "PanelPlacement.h"
#include "TrayProtocol.h"
#include "UiTheme.h"

// 右键托盘图标唤出的 Liquid Glass 模块定制浮层（宽 268 DIP，1:1 对齐 macOS ContextPopoverContent）。
class ContextMenuWindow
{
public:
    using SendCommand = std::function<void(TrayProtocol::Command, int)>;

    ContextMenuWindow(TrayProtocol::Snapshot const& state, SendCommand send);
    ~ContextMenuWindow();

    ContextMenuWindow(ContextMenuWindow const&) = delete;
    ContextMenuWindow& operator=(ContextMenuWindow const&) = delete;

    void ApplyState();
    void ToggleMenu();
    void ShowMenu();
    void HideMenu();
    bool IsVisible() const;

    void SetTrayRectProvider(std::function<bool(RECT&)> provider) { m_trayRectProvider = std::move(provider); }

    std::function<void()> OnOpenSettings;
    std::function<void()> OnExit;

private:
    void SetupWindow();
    void BuildUi();
    void ApplyPalette();
    void UpdateRowVisuals();
    void UpdateActionCapsulesVisual();
    void UpdateQuitButtonVisual();
    void UpdateEnabledCountText(bool pictureOn, bool displayOn);

    void ResizeToFitContent();
    void CaptureAnchor();
    void PositionMenu();
    void ApplyRoundedRegion(int width, int height, double scale);
    double ScaleFactor() const;

    static LRESULT CALLBACK FrameSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR subclassId, DWORD_PTR refData);

    TrayProtocol::Snapshot const& m_state;
    SendCommand m_send;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    HWND m_hwnd{ nullptr };
    bool m_dwmCorners{ false };
    std::optional<PanelPlacement::Anchor> m_anchor;
    bool m_resizing{ false };
    bool m_dark{ false };
    UiPalette m_palette{};

    // 根画布与主布局
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_contentStack{ nullptr };

    // 1. 顶部行
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_headerTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_enabledCountText{ nullptr };

    // 2. 模块开关 AirCard
    winrt::Microsoft::UI::Xaml::Controls::Border m_moduleCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureRow{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureIconHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_pictureRowTitle{ nullptr };
    LiquidGlass::InkToggle m_pictureToggle;
    bool m_pictureRowHovered{ false };

    winrt::Microsoft::UI::Xaml::Controls::Border m_rowDivider{ nullptr };

    winrt::Microsoft::UI::Xaml::Controls::Border m_displayRow{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_displayIconHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_displayRowTitle{ nullptr };
    LiquidGlass::InkToggle m_displayToggle;
    bool m_displayRowHovered{ false };

    // 3. 快捷双玻璃胶囊按钮（刷新 / 设置）
    winrt::Microsoft::UI::Xaml::Controls::Border m_refreshCapsule{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_refreshIcon{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_refreshLabel{ nullptr };
    bool m_refreshHovered{ false };
    bool m_refreshPressed{ false };

    winrt::Microsoft::UI::Xaml::Controls::Border m_settingsCapsule{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_settingsIcon{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_settingsLabel{ nullptr };
    bool m_settingsHovered{ false };
    bool m_settingsPressed{ false };

    // 4. 底部居中退出按钮
    winrt::Microsoft::UI::Xaml::Controls::Border m_quitButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_quitIcon{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_quitText{ nullptr };
    bool m_quitHovered{ false };
    bool m_quitPressed{ false };

    std::function<bool(RECT&)> m_trayRectProvider;
    double m_menuWidthDip{ 268.0 };
    std::chrono::steady_clock::time_point m_lastHidden{};
};
