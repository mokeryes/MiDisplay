#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>

#include "TrayProtocol.h"
#include "UIBaseComponents.h"
#include "UIP3ShellModel.h"
#include "UIP3ThemeRuntime.h"
#include "UITransition.h"

// P3 Shell-05 / Shell-06 / Shell-07 + P3 Display Detail (Display-01, Display-02, Base-06).
// Single reused resizable WinUI 3 Window behind UITransition::Policy.
class UIP3ControlCenterWindow
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;
        std::function<void(std::wstring const& id, int value)> previewBrightness;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void()> returnToQuickPanel;
        std::function<void()> openLegacyMonitorsPane;
        std::function<bool(UITransition::Page)> isPageMigrated;
        std::function<bool()> canGoBack;
        std::function<bool()> canGoForward;
    };

    UIP3ControlCenterWindow(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        UIP3Shell::ControlCenterNavState& navState,
        UIP3Shell::BrightnessFlowController& brightnessFlow,
        Callbacks callbacks);
    ~UIP3ControlCenterWindow();

    UIP3ControlCenterWindow(UIP3ControlCenterWindow const&) = delete;
    UIP3ControlCenterWindow& operator=(UIP3ControlCenterWindow const&) = delete;

    void PresentRoute(UITransition::Route const& route, UITransition::Summary const& summary, uint64_t revision);
    void ApplyState(UITransition::Summary const& summary, uint64_t revision, bool dragInterrupted = false);
    void RefreshToolbar();
    void Show();
    void Hide();
    bool IsVisible() const;

private:
    void BuildUi();
    void BuildDisplayPagePersistent();
    void ApplyThemeVisuals();
    void ApplyTitleBarTheme();
    void ConfigureWindowSize(bool center);
    void CenterOnScreen();

    void RebuildSidebar(bool force = false);
    void UpdateToolbarAndNotices();
    void SwitchVisiblePage(UITransition::Page page, bool forceRebuild = false);
    void RebuildHomePage();
    void UpdateDisplayPage(bool force = false);
    void RebuildThemePage();
    void SyncDisplayBrightnessSlider(bool forceResetDrag = false);
    void RefreshDisplayHotplugOrStateNotice();
    void CancelActiveBrightnessDrag();

    std::wstring ActiveScreenDisplayName() const;
    std::wstring BuildDisplaySelectorSignature() const;
    std::wstring BuildHomeSignature() const;
    std::wstring BuildThemeSignature() const;

    TrayProtocol::Snapshot const& m_state;
    UIP3ThemeRuntime& m_themeRuntime;
    UIP3Shell::ControlCenterNavState& m_navState;
    UIP3Shell::BrightnessFlowController& m_brightnessFlow;
    Callbacks m_callbacks;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    UITransition::Summary m_summary{};
    uint64_t m_revision{ 0 };
    std::wstring m_hotplugNoticeText;
    bool m_hasCenteredOnce{ false };

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    winrt::event_token m_closingToken{};
    winrt::event_token m_actualThemeChangedToken{};
    winrt::event_token m_loadedToken{};
    winrt::event_token m_previewKeyDownToken{};
    HWND m_hwnd{ nullptr };

    // Root chrome
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_dragRegion{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_windowTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_toolbarDivider{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_sidebarDivider{ nullptr };

    // Shell-05 Toolbar buttons
    std::unique_ptr<UIBase::Base02Button> m_backBtn;
    std::unique_ptr<UIBase::Base02Button> m_forwardBtn;
    std::unique_ptr<UIBase::Base02Button> m_returnSourceBtn;
    std::unique_ptr<UIBase::Base02Button> m_refreshBtn;

    // Left sidebar & right content area
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_sidebarStack{ nullptr };
    std::vector<UIBase::Base02Button> m_sidebarButtons;
    winrt::Microsoft::UI::Xaml::Controls::Border m_missingTargetNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> m_missingTargetNotice;
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_homePageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_displayPageHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_themePageHost{ nullptr };

    // Owned widget handles for dynamically rebuilt Home & Theme pages (keeps weak_ptr handlers alive)
    std::vector<UIBase::Base01Group> m_homeGroups;
    std::vector<UIBase::Base03SettingsRow> m_homeRows;
    std::vector<UIBase::Base09StatusReadout> m_homeReadouts;
    std::vector<UIBase::Base10InlineNotice> m_homeNotices;
    std::vector<UIBase::Base11ProgressIndicator> m_homeProgress;

    std::vector<UIBase::Base01Group> m_themeGroups;
    std::vector<UIBase::Base03SettingsRow> m_themeRows;
    std::vector<UIBase::Base04ToggleControl> m_themeToggles;
    std::vector<UIBase::Base09StatusReadout> m_themeReadouts;
    std::vector<UIBase::Base10InlineNotice> m_themeNotices;

    // Persistent Display-01 / Display-02 controls inside m_displayPageHost
    winrt::Microsoft::UI::Xaml::Controls::Border m_displaySelectorHost{ nullptr };
    std::unique_ptr<UIBase::Base05OptionGroup> m_displaySelector;
    std::optional<UIBase::Base10InlineNotice> m_displayEmptyNotice;
    std::unique_ptr<UIBase::Base01Group> m_displayBrightnessGroup;
    UIBase::Base06RangeSliderControl m_displayBrightnessSlider;
    winrt::Microsoft::UI::Xaml::Controls::Border m_displayNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> m_displayStateNotice;
    std::unique_ptr<UIBase::Base01Group> m_legacyFallbackGroup;
    std::unique_ptr<UIBase::Base02Button> m_legacyMonitorsBtn;

    std::wstring m_lastSidebarSig;
    std::wstring m_lastMissingNoticeSig;
    std::wstring m_lastHomeSig;
    std::wstring m_lastDisplaySelectorSig;
    std::wstring m_lastDisplayNoticeSig;
    std::wstring m_lastThemePageSig;
    uint64_t m_lastThemeSequence{ 0 };
};
