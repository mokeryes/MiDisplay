#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "PanelPlacement.h"
#include "TrayProtocol.h"
#include "UIBaseComponents.h"
#include "UIP3ShellModel.h"
#include "UIP3ThemeRuntime.h"
#include "UITransition.h"

// P3 Shell-04 / E02 / E07 / E10: Borderless 268 DIP tray context popover.
class UIP3ContextMenu
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void()> openControlCenter;
        std::function<void(UITransition::Route const&)> openRoute;
        std::function<void()> requestExit;
        std::function<bool(RECT&)> trayRectProvider;
        std::function<bool()> getKvmEmergencyReclaimed;
    };

    UIP3ContextMenu(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        Callbacks callbacks);
    ~UIP3ContextMenu();

    UIP3ContextMenu(UIP3ContextMenu const&) = delete;
    UIP3ContextMenu& operator=(UIP3ContextMenu const&) = delete;

    void ApplyState();
    void RefreshThemeFromRuntime();
    void ShowMenu();
    void HideMenu();
    void ToggleMenu();
    bool IsVisible() const;

private:
    void SetupWindow();
    void BuildUi();
    void RebuildSections(bool force = false);
    void ApplyThemeVisuals();
    UIP3Shell::ContextMenuContext BuildContext() const noexcept;
    void ExecuteAction(UIP3Shell::ContextMenuActionId action, std::optional<bool> toggleDesired = std::nullopt);

    void ResizeToFitContent();
    void CaptureAnchor();
    void PositionMenu();
    void ApplyRoundedRegion(int width, int height, double scale);
    double ScaleFactor() const;

    static LRESULT CALLBACK FrameSubclassProc(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR subclassId, DWORD_PTR refData);

    TrayProtocol::Snapshot const& m_state;
    UIP3ThemeRuntime& m_themeRuntime;
    Callbacks m_callbacks;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    winrt::event_token m_closingToken{};
    winrt::event_token m_activatedToken{};
    winrt::event_token m_actualThemeChangedToken{};
    winrt::event_token m_previewKeyDownToken{};
    HWND m_hwnd{ nullptr };
    bool m_dwmCorners{ false };
    std::optional<PanelPlacement::Anchor> m_anchor;
    bool m_resizing{ false };
    double m_menuWidthDip{ 268.0 };
    std::chrono::steady_clock::time_point m_lastHidden{};

    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_contentStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_headerTitle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_sectionsHost{ nullptr };

    // Owned widget handles so UIBase weak_ptr event handlers stay alive while displayed
    std::vector<UIBase::Base01Group> m_sectionGroups;
    std::vector<UIBase::Base03SettingsRow> m_sectionRows;
    std::vector<UIBase::Base04ToggleControl> m_sectionToggles;
    std::vector<UIBase::Base02Button> m_sectionButtons;

    std::wstring m_lastSectionsSig;
    uint64_t m_lastThemeSequence{ 0 };
};
