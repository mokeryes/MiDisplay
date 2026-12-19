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

// P3 Shell-02 / Shell-03 / Display-01 / Display-02 / Base-06 / E06 / E09 / E10
// Borderless 376 DIP WinUI 3 Quick Panel behind UITransition::Policy.
class UIP3QuickPanel
{
public:
    struct Callbacks
    {
        std::function<void(UITransition::Action)> dispatchUI;
        std::function<void(std::wstring const& id, int value)> previewBrightness;
        std::function<void(TrayProtocol::Command, int)> postCommand;
        std::function<void()> openControlCenter;
        std::function<void(UITransition::Route const& route, bool fromQuickPanel)> openControlCenterRoute;
        std::function<void()> requestExit;
        std::function<bool(RECT&)> trayRectProvider;
    };

    UIP3QuickPanel(
        TrayProtocol::Snapshot const& state,
        UIP3ThemeRuntime& themeRuntime,
        UIP3Shell::QuickPanelSession& session,
        UIP3Shell::BrightnessFlowController& brightnessFlow,
        Callbacks callbacks);
    ~UIP3QuickPanel();

    UIP3QuickPanel(UIP3QuickPanel const&) = delete;
    UIP3QuickPanel& operator=(UIP3QuickPanel const&) = delete;

    void ApplyState(UITransition::Summary const& summary, uint64_t revision, bool dragInterrupted = false);
    void ShowPanel();
    void HidePanel();
    void TogglePanel();
    bool IsVisible() const;

private:
    void SetupWindow();
    void BuildUi();
    void ApplyThemeVisuals();
    void SyncTabSelectionVisual();
    void RebuildActiveTabContent(bool force = false);
    void BuildScreenTab();
    void BuildSynergyTab();
    void BuildAudioTab();
    void SyncBrightnessSliderFromFlow(bool forceResetDrag = false);
    void RefreshHotplugOrStateNotice();
    void UpdateHeaderAndFooter();
    void CancelActiveBrightnessDrag();

    void ResizeToFitContent();
    void CapturePanelAnchor();
    void PositionPanel();
    void ApplyRoundedRegion(int width, int height, double scale);
    double ScaleFactor() const;
    double MaxPanelHeightDip() const;

    std::wstring ActiveScreenDisplayName() const;
    std::wstring BuildScreenSelectorSignature() const;
    std::wstring BuildTabContentSignature() const;
    UIP3Shell::OfflineReason DetectOfflineReason() const noexcept;
    bool HasAnySoftDisconnectedDisplay() const noexcept;
    int TotalActiveDisplayCount() const noexcept;

    static LRESULT CALLBACK FrameSubclassProc(
        HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR subclassId, DWORD_PTR refData);

    TrayProtocol::Snapshot const& m_state;
    UIP3ThemeRuntime& m_themeRuntime;
    UIP3Shell::QuickPanelSession& m_session;
    UIP3Shell::BrightnessFlowController& m_brightnessFlow;
    Callbacks m_callbacks;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    UITransition::Summary m_summary{};
    uint64_t m_revision{ 0 };
    std::wstring m_hotplugNoticeText;

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    winrt::event_token m_closingToken{};
    winrt::event_token m_activatedToken{};
    winrt::event_token m_previewKeyDownToken{};
    HWND m_hwnd{ nullptr };
    bool m_dwmCorners{ false };
    std::optional<PanelPlacement::Anchor> m_panelAnchor;
    bool m_resizing{ false };
    double m_panelWidthDip{ 376.0 };
    std::chrono::steady_clock::time_point m_lastHidden{};

    // Root chrome layout: Header + 3-Tab bar | ScrollViewer body | Pinned Footer
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_chromeGrid{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_headerStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_scrollViewer{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_bodyStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_footerBorder{ nullptr };

    // Header widgets
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_eyebrowText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_titleText{ nullptr };
    std::unique_ptr<UIBase::Base02Button> m_refreshBtn;
    std::unique_ptr<UIBase::Base02Button> m_controlCenterBtn;
    std::unique_ptr<UIBase::Base05OptionGroup> m_tabBar;

    // Screen tab persistent controls (kept alive across snapshot updates so slider drag never breaks!)
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_screenTabHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_selectorHost{ nullptr };
    std::unique_ptr<UIBase::Base05OptionGroup> m_screenSelector;
    std::unique_ptr<UIBase::Base02Button> m_detailBtn;
    std::unique_ptr<UIBase::Base01Group> m_brightnessGroup;
    UIBase::Base06RangeSliderControl m_brightnessSlider;
    winrt::Microsoft::UI::Xaml::Controls::Border m_brightnessNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> m_brightnessNotice;
    winrt::Microsoft::UI::Xaml::Controls::Border m_guidanceHost{ nullptr };
    std::vector<UIBase::Base10InlineNotice> m_guidanceNotices;
    std::vector<UIBase::Base02Button> m_guidanceButtons;
    std::wstring m_lastScreenSelectorSig;
    std::wstring m_lastNoticeSig;
    std::wstring m_lastGuidanceSig;

    // Synergy & Audio read-only summary hosts + owned widget handles (keeps weak_ptr handlers alive)
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_synergyTabHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_audioTabHost{ nullptr };
    std::vector<UIBase::Base01Group> m_summaryGroups;
    std::vector<UIBase::Base02Button> m_summaryButtons;
    std::vector<UIBase::Base09StatusReadout> m_summaryReadouts;
    std::vector<UIBase::Base11ProgressIndicator> m_summaryProgress;
    std::wstring m_lastSummarySig;

    // Footer widgets (always visible outside ScrollViewer per E09/E10)
    winrt::Microsoft::UI::Xaml::Controls::Border m_footerDivider{ nullptr };
    std::unique_ptr<UIBase::Base02Button> m_calibrationBtn;
    std::unique_ptr<UIBase::Base02Button> m_quitBtn;

    uint64_t m_lastThemeSequence{ 0 };
};
