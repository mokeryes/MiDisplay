#include "pch.h"
#include "UIP3ControlCenterWindow.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include "LiquidGlass.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace
{
    constexpr double kControlCenterDefaultWidthDip = 1040.0;
    constexpr double kControlCenterDefaultHeightDip = 760.0;
    constexpr double kControlCenterTitleBarDip = 32.0;
    constexpr double kControlCenterSidebarWidthDip = 224.0;

    void AddCol(Grid const& grid, GridUnitType unit, double value)
    {
        ColumnDefinition def;
        def.Width(GridLength{ value, unit });
        grid.ColumnDefinitions().Append(def);
    }

    void AddRow(Grid const& grid, GridUnitType unit, double value)
    {
        RowDefinition def;
        def.Height(GridLength{ value, unit });
        grid.RowDefinitions().Append(def);
    }

    int64_t SteadyNowMs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    wchar_t const* GlyphForPage(UITransition::Page page) noexcept
    {
        switch (page)
        {
        case UITransition::Page::Home:        return L"\uE80F";
        case UITransition::Page::Display:     return L"\uE7F4";
        case UITransition::Page::Layout:      return L"\uE7FB";
        case UITransition::Page::Peer:        return L"\uE703";
        case UITransition::Page::Kvm:         return L"\uE8AB";
        case UITransition::Page::Clip:        return L"\uE77F";
        case UITransition::Page::Files:       return L"\uE8B7";
        case UITransition::Page::Audio:       return L"\uE767";
        case UITransition::Page::IO:          return L"\uE720";
        case UITransition::Page::Theme:       return L"\uE790";
        case UITransition::Page::Startup:     return L"\uE7E8";
        case UITransition::Page::Keys:        return L"\uE765";
        case UITransition::Page::Permissions: return L"\uE72E";
        case UITransition::Page::Updates:     return L"\uE895";
        case UITransition::Page::Logs:        return L"\uE9D9";
        }
        return L"\uE713";
    }

    std::wstring AppearanceLabel(UITheme::AppearanceMode mode)
    {
        switch (mode)
        {
        case UITheme::AppearanceMode::System: return L"跟随系统";
        case UITheme::AppearanceMode::Light:  return L"浅色";
        case UITheme::AppearanceMode::Dark:   return L"深色";
        }
        return L"跟随系统";
    }

    std::wstring ResolvedModeLabel(UITheme::ResolvedMode mode)
    {
        return (mode == UITheme::ResolvedMode::Dark) ? L"深色" : L"浅色";
    }
}

UIP3ControlCenterWindow::UIP3ControlCenterWindow(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    UIP3Shell::ControlCenterNavState& navState,
    UIP3Shell::BrightnessFlowController& brightnessFlow,
    Callbacks callbacks)
    : m_state(state)
    , m_themeRuntime(themeRuntime)
    , m_navState(navState)
    , m_brightnessFlow(brightnessFlow)
    , m_callbacks(std::move(callbacks))
{
    m_window = Window();
    m_window.ExtendsContentIntoTitleBar(true);
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    Ui::ApplyAppWindowIcon(m_hwnd);
    m_window.Title(L"MiDisplay — 控制中心");
    m_appWindow = m_window.AppWindow();
    m_appWindow.Title(L"MiDisplay — 控制中心");

    if (auto presenter = m_appWindow.Presenter().try_as<OverlappedPresenter>())
    {
        presenter.IsResizable(true);
        presenter.IsMaximizable(true);
        presenter.IsMinimizable(true);
    }

    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    // Close hides the single reused Control Center window without quitting the app.
    m_closingToken = m_appWindow.Closing([this, alive = m_alive](auto const&, AppWindowClosingEventArgs const& args) {
        if (!alive || !*alive) return;
        args.Cancel(true);
        Hide();
    });

    BuildUi();
    ApplyThemeVisuals();

    m_actualThemeChangedToken = m_root.ActualThemeChanged([this, alive = m_alive](auto const&, auto const&) {
        if (!alive || !*alive) return;
        if (m_themeRuntime.RefreshEnvironment())
        {
            m_themeRuntime.NotifyThemeObservers();
        }
    });

    m_loadedToken = m_root.Loaded([this, alive = m_alive](auto const&, auto const&) {
        if (!alive || !*alive) return;
        ConfigureWindowSize(!m_hasCenteredOnce);
    });
}

UIP3ControlCenterWindow::~UIP3ControlCenterWindow()
{
    if (m_alive) *m_alive = false;
    try
    {
        // Pages release pointer captures / event tokens / hotkey suspensions / update downloads before teardown.
        m_homeCanvas.reset();
        m_logsPage.reset();
        m_updatesPage.reset();
        m_permissionsPage.reset();
        m_keysPage.reset();
        m_startupPage.reset();
        m_ioPage.reset();
        m_audioPage.reset();
        m_filesPage.reset();
        m_clipPage.reset();
        m_kvmPage.reset();
        m_peerPage.reset();
        m_layoutPage.reset();
        m_displayPage.reset();
    }
    catch (...) {}
    try
    {
        if (m_root && m_previewKeyDownToken.value)
        {
            m_root.PreviewKeyDown(m_previewKeyDownToken);
            m_previewKeyDownToken = {};
        }
        if (m_root && m_loadedToken.value)
        {
            m_root.Loaded(m_loadedToken);
            m_loadedToken = {};
        }
        if (m_root && m_actualThemeChangedToken.value)
        {
            m_root.ActualThemeChanged(m_actualThemeChangedToken);
            m_actualThemeChangedToken = {};
        }
        if (m_appWindow && m_closingToken.value)
        {
            m_appWindow.Closing(m_closingToken);
            m_closingToken = {};
        }
    }
    catch (...) {}

    try
    {
        if (m_window)
        {
            m_window.Close();
            m_window = nullptr;
        }
    }
    catch (...) {}
    m_appWindow = nullptr;
    m_root = nullptr;
    m_hwnd = nullptr;
}

void UIP3ControlCenterWindow::BuildUi()
{
    auto const& snap = m_themeRuntime.Snapshot();
    auto const palette = m_themeRuntime.Palette();

    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    AddRow(m_root, GridUnitType::Pixel, kControlCenterTitleBarDip);
    AddRow(m_root, GridUnitType::Auto, 0.0);
    AddRow(m_root, GridUnitType::Star, 1.0);

    // Level 0: Air backdrop
    m_airBackdrop = LiquidGlass::CreateAirBackdrop(palette, false);
    Grid::SetRow(m_airBackdrop, 0);
    Grid::SetRowSpan(m_airBackdrop, 3);
    m_root.Children().Append(m_airBackdrop);

    // Row 0: Draggable immersive titlebar region
    m_dragRegion = Grid();
    m_dragRegion.Height(kControlCenterTitleBarDip);
    m_dragRegion.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_dragRegion.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
    m_dragRegion.Padding(UIThemeWin::ToThickness(16.0, 0.0, 140.0, 0.0));

    m_windowTitleText = TextBlock();
    m_windowTitleText.Text(L"MiDisplay 控制中心");
    m_windowTitleText.VerticalAlignment(VerticalAlignment::Center);
    m_dragRegion.Children().Append(m_windowTitleText);

    Grid::SetRow(m_dragRegion, 0);
    m_root.Children().Append(m_dragRegion);

    // Row 1: Shell-05 Navigation Toolbar (Back / Forward / Return-to-Source / Refresh)
    StackPanel toolbarOuter;
    toolbarOuter.Orientation(Orientation::Vertical);
    Grid::SetRow(toolbarOuter, 1);

    Grid toolbarRow;
    toolbarRow.Padding(UIThemeWin::ToThickness(16.0, 6.0, 16.0, 10.0));
    AddCol(toolbarRow, GridUnitType::Auto, 0.0);
    AddCol(toolbarRow, GridUnitType::Star, 1.0);
    AddCol(toolbarRow, GridUnitType::Auto, 0.0);
    toolbarRow.ColumnSpacing(8.0);

    StackPanel navButtons;
    navButtons.Orientation(Orientation::Horizontal);
    navButtons.Spacing(6.0);
    Grid::SetColumn(navButtons, 0);

    UIBase::Base02ButtonOptions backOpts{};
    backOpts.label = L"后退";
    backOpts.leadingGlyph = L"\uE72B";
    backOpts.variant = UIBase::Base02Variant::Outlined;
    backOpts.iconOnly = true;
    backOpts.tooltip = backOpts.label;
    backOpts.accessibleName = L"后退";
    backOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Back });
        }
    };
    m_backBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(backOpts)));
    navButtons.Children().Append(m_backBtn->Root());

    UIBase::Base02ButtonOptions fwdOpts{};
    fwdOpts.label = L"前进";
    fwdOpts.leadingGlyph = L"\uE72A";
    fwdOpts.variant = UIBase::Base02Variant::Outlined;
    fwdOpts.iconOnly = true;
    fwdOpts.tooltip = fwdOpts.label;
    fwdOpts.accessibleName = L"前进";
    fwdOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Forward });
        }
    };
    m_forwardBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(fwdOpts)));
    navButtons.Children().Append(m_forwardBtn->Root());

    UIBase::Base02ButtonOptions retOpts{};
    retOpts.label = L"返回来源";
    retOpts.leadingGlyph = L"\uE72B";
    retOpts.variant = UIBase::Base02Variant::Standard;
    retOpts.minHeight = 30.0;
    retOpts.accessibleName = L"返回来源页面";
    retOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        bool const fromQuick = m_navState.Source().has_value()
            && m_navState.Source()->originTag == L"quick-panel";
        auto const next = m_navState.ReturnToSource(m_summary);
        if (fromQuick)
        {
            Hide();
            if (m_callbacks.returnToQuickPanel)
            {
                m_callbacks.returnToQuickPanel();
            }
            return;
        }
        if (next.has_value() && m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Open, *next });
        }
    };
    m_returnSourceBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(retOpts)));
    m_returnSourceBtn->Root().Visibility(Visibility::Collapsed);
    navButtons.Children().Append(m_returnSourceBtn->Root());
    toolbarRow.Children().Append(navButtons);

    m_pageTitle = TextBlock();
    m_pageTitle.VerticalAlignment(VerticalAlignment::Center);
    m_pageTitle.Margin(UIThemeWin::ToThickness(8.0, 0.0, 0.0, 0.0));
    m_pageTitle.TextTrimming(TextTrimming::CharacterEllipsis);
    Grid::SetColumn(m_pageTitle, 1);
    toolbarRow.Children().Append(m_pageTitle);

    UIBase::Base02ButtonOptions refOpts{};
    refOpts.label = L"刷新状态";
    refOpts.leadingGlyph = L"\uE72C";
    refOpts.variant = UIBase::Base02Variant::Outlined;
    refOpts.iconOnly = true;
    refOpts.tooltip = refOpts.label;
    refOpts.accessibleName = L"刷新状态";
    refOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Refresh });
        }
    };
    m_refreshBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(refOpts)));
    Grid::SetColumn(m_refreshBtn->Root(), 2);
    toolbarRow.Children().Append(m_refreshBtn->Root());

    toolbarOuter.Children().Append(toolbarRow);

    m_toolbarDivider = Border();
    m_toolbarDivider.Height(1.0);
    m_toolbarDivider.HorizontalAlignment(HorizontalAlignment::Stretch);
    toolbarOuter.Children().Append(m_toolbarDivider);
    m_root.Children().Append(toolbarOuter);

    // Row 2: Shell-05 Split Body (Left 7-Group/15-Target Sidebar | Right Page Host)
    Grid bodySplit;
    AddCol(bodySplit, GridUnitType::Pixel, kControlCenterSidebarWidthDip);
    AddCol(bodySplit, GridUnitType::Pixel, 1.0);
    AddCol(bodySplit, GridUnitType::Star, 1.0);
    Grid::SetRow(bodySplit, 2);

    ScrollViewer sidebarScroll;
    sidebarScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    sidebarScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    Grid::SetColumn(sidebarScroll, 0);

    m_sidebarStack = StackPanel();
    m_sidebarStack.Orientation(Orientation::Vertical);
    m_sidebarStack.Spacing(8.0);
    m_sidebarStack.Padding(UIThemeWin::ToThickness(12.0, 12.0, 12.0, 16.0));
    sidebarScroll.Content(m_sidebarStack);
    bodySplit.Children().Append(sidebarScroll);

    m_sidebarDivider = Border();
    m_sidebarDivider.Width(1.0);
    m_sidebarDivider.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetColumn(m_sidebarDivider, 1);
    bodySplit.Children().Append(m_sidebarDivider);

    m_contentScroll = ScrollViewer();
    auto const& contentScroll = m_contentScroll;
    contentScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    contentScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    Grid::SetColumn(contentScroll, 2);

    StackPanel contentOuter;
    contentOuter.Orientation(Orientation::Vertical);
    contentOuter.Spacing(14.0);
    contentOuter.Padding(UIThemeWin::ToThickness(20.0, 16.0, 20.0, 24.0));

    m_missingTargetNoticeHost = Border();
    m_missingTargetNoticeHost.Visibility(Visibility::Collapsed);
    contentOuter.Children().Append(m_missingTargetNoticeHost);

    m_homePageHost = StackPanel();
    m_homePageHost.Orientation(Orientation::Vertical);
    m_homePageHost.Spacing(14.0);
    contentOuter.Children().Append(m_homePageHost);

    m_displayPageHost = StackPanel();
    m_displayPageHost.Orientation(Orientation::Vertical);
    m_displayPageHost.Spacing(14.0);
    m_displayPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4DisplayPage::Callbacks pageCbs{};
        pageCbs.dispatchUI = m_callbacks.dispatchUI;
        pageCbs.previewBrightness = m_callbacks.previewBrightness;
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.notifyDeviceChanged = m_callbacks.notifyDeviceChanged;
        pageCbs.switchDdcInputByTarget = m_callbacks.switchDdcInputByTarget;
        pageCbs.openLayoutPage = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { UITransition::Page::Layout } });
            }
        };
        pageCbs.refreshToolbar = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            UpdateToolbarAndNotices();
        };
        m_displayPage = std::make_unique<UIP4DisplayPage>(
            m_state, m_themeRuntime, m_navState, m_brightnessFlow, std::move(pageCbs));
        m_displayPageHost.Children().Append(m_displayPage->Root());
    }
    contentOuter.Children().Append(m_displayPageHost);

    m_layoutPageHost = StackPanel();
    m_layoutPageHost.Orientation(Orientation::Vertical);
    m_layoutPageHost.Spacing(14.0);
    m_layoutPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4LayoutPage::Callbacks pageCbs{};
        pageCbs.dispatchUI = m_callbacks.dispatchUI;
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.applyLayout = m_callbacks.applyLayout;
        pageCbs.refreshToolbar = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            UpdateToolbarAndNotices();
        };
        m_layoutPage = std::make_unique<UIP4LayoutPage>(m_state, m_themeRuntime, m_navState, std::move(pageCbs));
        m_layoutPageHost.Children().Append(m_layoutPage->Root());
    }
    contentOuter.Children().Append(m_layoutPageHost);

    // P4b M3: Peer & Connection page
    m_peerPageHost = StackPanel();
    m_peerPageHost.Orientation(Orientation::Vertical);
    m_peerPageHost.Spacing(14.0);
    m_peerPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4PeerPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.connectPeerIp = m_callbacks.connectPeerIp;
        pageCbs.openLayoutFromPeer = m_callbacks.openLayoutFromPeer;
        pageCbs.getPendingTrustReceivedAtMs = m_callbacks.getPendingTrustReceivedAtMs;
        m_peerPage = std::make_unique<UIP4PeerPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_peerPageHost.Children().Append(m_peerPage->Root());
    }
    contentOuter.Children().Append(m_peerPageHost);

    // P4b M4: KVM page
    m_kvmPageHost = StackPanel();
    m_kvmPageHost.Orientation(Orientation::Vertical);
    m_kvmPageHost.Spacing(14.0);
    m_kvmPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4KvmPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.getKvmEmergencyReclaimed = m_callbacks.getKvmEmergencyReclaimed;
        m_kvmPage = std::make_unique<UIP4KvmPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_kvmPageHost.Children().Append(m_kvmPage->Root());
    }
    contentOuter.Children().Append(m_kvmPageHost);

    // P4b M5: Clipboard Sharing page
    m_clipPageHost = StackPanel();
    m_clipPageHost.Orientation(Orientation::Vertical);
    m_clipPageHost.Spacing(14.0);
    m_clipPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4ClipboardPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        m_clipPage = std::make_unique<UIP4ClipboardPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_clipPageHost.Children().Append(m_clipPage->Root());
    }
    contentOuter.Children().Append(m_clipPageHost);

    // P4b M5: File Transfer page
    m_filesPageHost = StackPanel();
    m_filesPageHost.Orientation(Orientation::Vertical);
    m_filesPageHost.Spacing(14.0);
    m_filesPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4FilesPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        pageCbs.ownerHwndProvider = [this, alive = m_alive]() -> HWND {
            if (!alive || !*alive) return nullptr;
            return m_hwnd;
        };
        pageCbs.transferBridge = m_callbacks.transferBridge;
        m_filesPage = std::make_unique<UIP4FilesPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_filesPageHost.Children().Append(m_filesPage->Root());
    }
    contentOuter.Children().Append(m_filesPageHost);

    // P4c M6: Audio Route & Audio IO pages (Batch 6)
    m_audioPageHost = StackPanel();
    m_audioPageHost.Orientation(Orientation::Vertical);
    m_audioPageHost.Spacing(14.0);
    m_audioPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4AudioRoutePage::Callbacks pageCbs{};
        pageCbs.sendAudioCommand = m_callbacks.sendAudioCommand;
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        m_audioPage = std::make_unique<UIP4AudioRoutePage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_audioPageHost.Children().Append(m_audioPage->Root());
    }
    contentOuter.Children().Append(m_audioPageHost);

    m_ioPageHost = StackPanel();
    m_ioPageHost.Orientation(Orientation::Vertical);
    m_ioPageHost.Spacing(14.0);
    m_ioPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4AudioIOPage::Callbacks pageCbs{};
        pageCbs.sendAudioCommand = m_callbacks.sendAudioCommand;
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.setCaptureVolumeKeys = m_callbacks.setCaptureVolumeKeys;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        m_ioPage = std::make_unique<UIP4AudioIOPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_ioPageHost.Children().Append(m_ioPage->Root());
    }
    contentOuter.Children().Append(m_ioPageHost);

    m_themePageHost = StackPanel();
    m_themePageHost.Orientation(Orientation::Vertical);
    m_themePageHost.Spacing(14.0);
    m_themePageHost.Visibility(Visibility::Collapsed);
    contentOuter.Children().Append(m_themePageHost);

    // P4c M7: Startup, Keys, Permissions, Updates, Logs pages (Batch 7)
    m_startupPageHost = StackPanel();
    m_startupPageHost.Orientation(Orientation::Vertical);
    m_startupPageHost.Spacing(14.0);
    m_startupPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4StartupPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        m_startupPage = std::make_unique<UIP4StartupPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_startupPageHost.Children().Append(m_startupPage->Root());
    }
    contentOuter.Children().Append(m_startupPageHost);

    m_keysPageHost = StackPanel();
    m_keysPageHost.Orientation(Orientation::Vertical);
    m_keysPageHost.Spacing(14.0);
    m_keysPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4KeysPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.syncCommand = m_callbacks.syncCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        pageCbs.ownerHwndProvider = [this, alive = m_alive]() -> HWND {
            if (!alive || !*alive) return nullptr;
            return m_hwnd;
        };
        m_keysPage = std::make_unique<UIP4KeysPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_keysPageHost.Children().Append(m_keysPage->Root());
    }
    contentOuter.Children().Append(m_keysPageHost);

    m_permissionsPageHost = StackPanel();
    m_permissionsPageHost.Orientation(Orientation::Vertical);
    m_permissionsPageHost.Spacing(14.0);
    m_permissionsPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4PermissionsPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        m_permissionsPage = std::make_unique<UIP4PermissionsPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_permissionsPageHost.Children().Append(m_permissionsPage->Root());
    }
    contentOuter.Children().Append(m_permissionsPageHost);

    m_updatesPageHost = StackPanel();
    m_updatesPageHost.Orientation(Orientation::Vertical);
    m_updatesPageHost.Spacing(14.0);
    m_updatesPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4UpdatesPage::Callbacks pageCbs{};
        pageCbs.onExitForUpgrade = m_callbacks.onExitForUpgrade;
        m_updatesPage = std::make_unique<UIP4UpdatesPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_updatesPageHost.Children().Append(m_updatesPage->Root());
    }
    contentOuter.Children().Append(m_updatesPageHost);

    m_logsPageHost = StackPanel();
    m_logsPageHost.Orientation(Orientation::Vertical);
    m_logsPageHost.Spacing(14.0);
    m_logsPageHost.Visibility(Visibility::Collapsed);
    {
        UIP4LogsPage::Callbacks pageCbs{};
        pageCbs.postCommand = m_callbacks.postCommand;
        pageCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { target } });
            }
        };
        pageCbs.ownerHwndProvider = [this, alive = m_alive]() -> HWND {
            if (!alive || !*alive) return nullptr;
            return m_hwnd;
        };
        m_logsPage = std::make_unique<UIP4LogsPage>(m_state, m_themeRuntime, std::move(pageCbs));
        m_logsPageHost.Children().Append(m_logsPage->Root());
    }
    contentOuter.Children().Append(m_logsPageHost);

    contentScroll.Content(contentOuter);
    bodySplit.Children().Append(contentScroll);
    m_root.Children().Append(bodySplit);

    // INTERACTION.md §3.2 + COMPONENTS.md §4.3 Esc priority:
    //   1. 800ms triple independent Esc (auto-repeat ignored) -> Emergency Reclaim (NEVER swallowed!)
    //   2. Hotkey recorder active -> single non-repeat Esc cancels recording & retains old value
    //      (NEVER hides window, preserves 800ms 3xEsc window for subsequent presses!)
    //   3. Focused TextBox / PasswordBox -> let input control handle single Esc (NEVER hides window!)
    //   4. Calibration active -> exit calibration keeping committed layout
    //   5. Active in-app transient (drag / confirmation / learning) -> cancel transient
    //   6. Otherwise -> Hide Control Center ONLY when KVM crossing is NOT active (never interrupt 3xEsc!)
    m_previewKeyDownToken = m_root.PreviewKeyDown([this, alive = m_alive](auto const&, KeyRoutedEventArgs const& args) {
        if (!alive || !*alive) return;
        bool const isAutoRepeat = args.KeyStatus().WasKeyDown;

        if (args.Key() != winrt::Windows::System::VirtualKey::Escape)
        {
            if (m_keysPage && m_keysPage->IsRecording())
            {
                uint32_t vk = static_cast<uint32_t>(args.Key());
                if (vk == 0u || vk == 0xE5u || vk == VK_MENU)
                {
                    uint32_t const orig = static_cast<uint32_t>(args.OriginalKey());
                    if (orig != 0u) vk = orig;
                }
                uint32_t const softMods = UIBase::Detail::ReadModifierMask();
                if (m_keysPage->HandlePreviewKeyDown(static_cast<uint16_t>(vk), softMods, isAutoRepeat))
                {
                    args.Handled(true);
                }
            }
            return;
        }

        if (m_emergencyReclaimGuard.RecordEscapeKeyDown(SteadyNowMs(), isAutoRepeat))
        {
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::ReclaimKvmCursor, 0);
            }
            if (m_kvmPage) m_kvmPage->MarkEmergencyReclaimed();
            if (m_keysPage) m_keysPage->CancelRecordingIfActive();
            args.Handled(true);
            return;
        }

        if (m_kvmPage && m_kvmPage->IsRecordingHotkey())
        {
            if (!isAutoRepeat)
            {
                m_kvmPage->CancelRecording();
            }
            args.Handled(true);
            return;
        }

        if (m_keysPage && m_keysPage->IsRecording())
        {
            (void)m_keysPage->HandlePreviewKeyDown(Hotkeys::kVkEscape, 0u, isAutoRepeat);
            args.Handled(true);
            return;
        }

        if (m_root && m_root.XamlRoot())
        {
            auto const focused = FocusManager::GetFocusedElement(m_root.XamlRoot());
            if (focused && (focused.try_as<TextBox>() || focused.try_as<PasswordBox>()))
            {
                return;
            }
        }

        bool const kvmCrossingLive = m_state.peerControlConnected && m_state.kvmEnabled && m_state.kvmCrossingActive;

        UIP3Shell::EscContext ctx{};
        ctx.calibrationActive = m_state.screenCalibrationActive;
        ctx.inAppTransientActive = m_brightnessFlow.IsDragging() || HasActiveInteraction();
        ctx.hasOpenThemePreview = m_themeRuntime.HasActivePreview();
        ctx.hasPendingThemeSwitch = m_themeRuntime.HasPendingThemeSwitch();
        ctx.controlCenterOpen = IsVisible();
        ctx.platform = UIP3Shell::EscPlatform::Windows;

        auto const action = UIP3Shell::EscPriorityResolver::Resolve(ctx);
        switch (action)
        {
        case UIP3Shell::EscAction::ExitCalibrationKeepCommitted:
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::SetScreenCalibration, 0);
            }
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::CancelInAppTransientOperation:
            CancelActiveInteractions();
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::CloseThemePreview:
            m_themeRuntime.ClosePreview();
            SwitchVisiblePage(m_navState.CurrentRoute().page, true);
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::CancelPendingThemeSwitch:
            if (m_callbacks.requestThemeCancelPending)
            {
                m_callbacks.requestThemeCancelPending();
            }
            m_themeRuntime.PrepareOptimisticCancel();
            SwitchVisiblePage(m_navState.CurrentRoute().page, true);
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::HideControlCenter:
            if (!kvmCrossingLive)
            {
                Hide();
            }
            args.Handled(true);
            break;
        default:
            break;
        }
    });

    m_window.Content(m_root);
    m_window.SetTitleBar(m_dragRegion);
}

void UIP3ControlCenterWindow::ApplyTitleBarTheme()
{
    if (!m_appWindow || !AppWindowTitleBar::IsCustomizationSupported()) return;
    auto const palette = m_themeRuntime.Palette();
    auto titleBar = m_appWindow.TitleBar();
    titleBar.ExtendsContentIntoTitleBar(true);
    titleBar.ButtonBackgroundColor(Ui::Rgba(0, 0, 0, 0));
    titleBar.ButtonInactiveBackgroundColor(Ui::Rgba(0, 0, 0, 0));
    titleBar.ButtonForegroundColor(palette.Ink);
    titleBar.ButtonInactiveForegroundColor(palette.Titanium);
    titleBar.ButtonHoverBackgroundColor(Ui::WithAlpha(palette.Ink, palette.IsDark ? 0.10 : 0.06));
    titleBar.ButtonHoverForegroundColor(palette.Ink);
    titleBar.ButtonPressedBackgroundColor(Ui::WithAlpha(palette.Ink, palette.IsDark ? 0.16 : 0.11));
    titleBar.ButtonPressedForegroundColor(palette.Ink);
}

void UIP3ControlCenterWindow::ApplyThemeVisuals()
{
    auto const& snap = m_themeRuntime.Snapshot();
    auto const palette = m_themeRuntime.Palette();
    double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
        ? snap.environment.fontScale
        : 1.0;

    if (m_hwnd)
    {
        BOOL dwmDark = (snap.effectiveMode == UITheme::ResolvedMode::Dark) ? TRUE : FALSE;
        DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dwmDark, sizeof(dwmDark));
    }
    if (m_root)
    {
        ElementTheme desiredTheme = ElementTheme::Default;
        switch (m_themeRuntime.ActiveAppearance())
        {
        case UITheme::AppearanceMode::Light: desiredTheme = ElementTheme::Light; break;
        case UITheme::AppearanceMode::Dark:  desiredTheme = ElementTheme::Dark; break;
        case UITheme::AppearanceMode::System:
        default:                             desiredTheme = ElementTheme::Default; break;
        }
        if (m_root.RequestedTheme() != desiredTheme)
        {
            m_root.RequestedTheme(desiredTheme);
        }
    }

    ApplyTitleBarTheme();
    if (m_airBackdrop)
    {
        LiquidGlass::ApplyAirBackdrop(m_airBackdrop, palette, false);
        UIThemeWin::ApplyWindowMaterial(m_window, m_airBackdrop, snap);
    }
    if (m_windowTitleText)
    {
        UIThemeWin::ApplyFontSpec(m_windowTitleText, snap.tokens.typeCaption, scale);
        m_windowTitleText.FontWeight(UIThemeWin::ToFontWeight(600));
        m_windowTitleText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    }
    if (m_toolbarDivider)
    {
        m_toolbarDivider.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
    }
    if (m_sidebarDivider)
    {
        m_sidebarDivider.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
    }

    if (m_backBtn) m_backBtn->ApplySnapshot(snap);
    if (m_forwardBtn) m_forwardBtn->ApplySnapshot(snap);
    if (m_returnSourceBtn) m_returnSourceBtn->ApplySnapshot(snap);
    if (m_refreshBtn) m_refreshBtn->ApplySnapshot(snap);
    if (m_displayPage) m_displayPage->ApplyThemeVisuals();
    if (m_layoutPage) m_layoutPage->ApplyThemeVisuals();
    if (m_peerPage) m_peerPage->ApplyThemeVisuals();
    if (m_kvmPage) m_kvmPage->ApplyThemeVisuals();
    if (m_clipPage) m_clipPage->ApplyThemeVisuals();
    if (m_filesPage) m_filesPage->ApplyThemeVisuals();
    if (m_audioPage) m_audioPage->ApplyThemeVisuals();
    if (m_ioPage) m_ioPage->ApplyThemeVisuals();
    if (m_startupPage) m_startupPage->ApplyThemeVisuals();
    if (m_keysPage) m_keysPage->ApplyThemeVisuals();
    if (m_permissionsPage) m_permissionsPage->ApplyThemeVisuals();
    if (m_updatesPage) m_updatesPage->ApplyThemeVisuals();
    if (m_logsPage) m_logsPage->ApplyThemeVisuals();
    if (m_homeCanvas) m_homeCanvas->ApplyThemeVisuals();

    m_lastThemeSequence = snap.sequence;
}

void UIP3ControlCenterWindow::RebuildSidebar(bool force)
{
    if (!m_sidebarStack) return;
    auto const& snap = m_themeRuntime.Snapshot();
    auto const activePage = m_navState.CurrentRoute().page;
    std::wstring const sig = std::to_wstring(static_cast<int>(activePage))
        + L"|" + std::to_wstring(snap.sequence);
    if (!force && sig == m_lastSidebarSig) return;
    m_lastSidebarSig = sig;

    m_sidebarStack.Children().Clear();
    m_sidebarButtons.clear();
    double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
        ? snap.environment.fontScale
        : 1.0;

    // All 7 groups, all 15 directly addressable targets from kControlCenterCatalog
    for (auto group : UIP3Shell::kAllNavGroups)
    {
        StackPanel groupBox;
        groupBox.Orientation(Orientation::Vertical);
        groupBox.Spacing(2.0);

        TextBlock groupHdr;
        groupHdr.Text(winrt::hstring(UIP3Shell::NavGroupTitle(group)));
        groupHdr.Margin(UIThemeWin::ToThickness(6.0, 2.0, 6.0, 2.0));
        UIThemeWin::ApplyFontSpec(groupHdr, snap.tokens.typeCaption, scale);
        groupHdr.FontWeight(UIThemeWin::ToFontWeight(600));
        groupHdr.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        auto const pages = UIP3Shell::PagesInGroup(group);
        if (pages.size() > 1) groupBox.Children().Append(groupHdr);

        for (auto const& item : pages)
        {
            bool const isSelected = (item.page == activePage);
            if (isSelected)
            {
                m_pageTitle.Text(winrt::hstring(item.title));
                UIThemeWin::ApplyFontSpec(m_pageTitle, snap.tokens.typeTitle, scale);
                m_pageTitle.FontSize(21.0 * scale);
                m_pageTitle.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            }
            bool const migrated = m_callbacks.isPageMigrated
                ? m_callbacks.isPageMigrated(item.page)
                : false;

            UIBase::Base02ButtonOptions btnOpts{};
            btnOpts.label = migrated
                ? std::wstring(item.title)
                : (std::wstring(item.title) + L" \u00B7 \u7ECF\u5178"); // · 经典
            btnOpts.leadingGlyph = GlyphForPage(item.page);
            btnOpts.variant = isSelected
                ? UIBase::Base02Variant::Prominent
                : UIBase::Base02Variant::Standard;
            btnOpts.selected = isSelected;
            btnOpts.navigationRow = true;
            btnOpts.minHeight = 32.0;
            btnOpts.accessibleName = std::wstring(item.title);
            auto const targetPage = item.page;
            btnOpts.onClick = [this, alive = m_alive, targetPage, migrated] {
                if (!alive || !*alive) return;
                if (migrated)
                {
                    m_navState.SelectSidebarPage(targetPage, m_summary);
                }
                if (m_callbacks.dispatchUI)
                {
                    m_callbacks.dispatchUI({ UITransition::Kind::Open, { targetPage } });
                }
            };
            m_sidebarButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(btnOpts)));
            groupBox.Children().Append(m_sidebarButtons.back().Root());
        }

        m_sidebarStack.Children().Append(groupBox);
    }
}

void UIP3ControlCenterWindow::RefreshToolbar()
{
    UpdateToolbarAndNotices();
}

void UIP3ControlCenterWindow::UpdateToolbarAndNotices()
{
    if (m_backBtn)
    {
        m_backBtn->SetEnabled(m_callbacks.canGoBack ? m_callbacks.canGoBack() : false);
    }
    if (m_forwardBtn)
    {
        m_forwardBtn->SetEnabled(m_callbacks.canGoForward ? m_callbacks.canGoForward() : false);
    }
    if (m_returnSourceBtn)
    {
        m_returnSourceBtn->Root().Visibility(
            m_navState.CanReturnToSource() ? Visibility::Visible : Visibility::Collapsed);
    }

    if (!m_missingTargetNoticeHost) return;
    auto const& snap = m_themeRuntime.Snapshot();
    std::wstring const noticeText = m_navState.MissingTargetNotice();
    std::wstring const sig = noticeText + L"|" + std::to_wstring(snap.sequence);
    if (sig == m_lastMissingNoticeSig) return;
    m_lastMissingNoticeSig = sig;

    if (noticeText.empty())
    {
        m_missingTargetNotice.reset();
        m_missingTargetNoticeHost.Child(nullptr);
        m_missingTargetNoticeHost.Visibility(Visibility::Collapsed);
        return;
    }

    UIBase::Base10NoticeOptions opts{};
    opts.kind = UIBase::Base10NoticeKind::Offline;
    opts.title = L"已降级到列表视图";
    opts.reason = noticeText;
    opts.actionLabel = L"知道了";
    opts.onAction = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        m_navState.ClearMissingTargetNotice();
        UpdateToolbarAndNotices();
        auto const page = m_navState.CurrentRoute().page;
        if (page == UITransition::Page::Display || page == UITransition::Page::Layout)
        {
            SwitchVisiblePage(page, true);
        }
    };
    m_missingTargetNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
    m_missingTargetNoticeHost.Child(m_missingTargetNotice->Root());
    m_missingTargetNoticeHost.Visibility(Visibility::Visible);
}

void UIP3ControlCenterWindow::SwitchVisiblePage(UITransition::Page page, bool forceRebuild, bool dragInterrupted)
{
    // Leaving a page cancels ONLY that page's own transient drafts (never the Quick Panel's shared flow while
    // the Control Center merely receives snapshots).
    if (page != m_lastVisiblePage)
    {
        if (m_lastVisiblePage == UITransition::Page::Display && m_displayPage)
        {
            m_displayPage->CancelTransientInteractions();
        }
        else if (m_lastVisiblePage == UITransition::Page::Layout && m_layoutPage)
        {
            m_layoutPage->CancelTransientInteractions();
        }
        else if (m_lastVisiblePage == UITransition::Page::Peer && m_peerPage)
        {
            m_peerPage->CancelActiveConfirmation();
        }
        else if (m_lastVisiblePage == UITransition::Page::Kvm && m_kvmPage)
        {
            m_kvmPage->CancelRecording();
        }
        else if (m_lastVisiblePage == UITransition::Page::Audio && m_audioPage)
        {
            m_audioPage->CancelActiveInteractions();
        }
        else if (m_lastVisiblePage == UITransition::Page::IO && m_ioPage)
        {
            m_ioPage->CancelActiveInteractions();
        }
        else if (m_lastVisiblePage == UITransition::Page::Keys && m_keysPage)
        {
            m_keysPage->CancelRecordingIfActive();
        }
        else if (m_lastVisiblePage == UITransition::Page::Logs && m_logsPage)
        {
            m_logsPage->CancelActiveInteractions();
        }
        else if (m_lastVisiblePage == UITransition::Page::Home && m_homeCanvas)
        {
            m_homeCanvas->CancelInteraction();
        }
        // Same-page refreshes and theme changes preserve the reading position.
        if (m_contentScroll)
        {
            auto const top = winrt::box_value(0.0).as<winrt::Windows::Foundation::IReference<double>>();
            m_contentScroll.ChangeView(nullptr, top, nullptr, true);
        }
        m_lastVisiblePage = page;
    }

    if (m_homePageHost)
    {
        m_homePageHost.Visibility(page == UITransition::Page::Home ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_displayPageHost)
    {
        m_displayPageHost.Visibility(page == UITransition::Page::Display ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_layoutPageHost)
    {
        m_layoutPageHost.Visibility(page == UITransition::Page::Layout ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_peerPageHost)
    {
        m_peerPageHost.Visibility(page == UITransition::Page::Peer ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_kvmPageHost)
    {
        m_kvmPageHost.Visibility(page == UITransition::Page::Kvm ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_clipPageHost)
    {
        m_clipPageHost.Visibility(page == UITransition::Page::Clip ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_filesPageHost)
    {
        m_filesPageHost.Visibility(page == UITransition::Page::Files ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_audioPageHost)
    {
        m_audioPageHost.Visibility(page == UITransition::Page::Audio ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_ioPageHost)
    {
        m_ioPageHost.Visibility(page == UITransition::Page::IO ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_themePageHost)
    {
        m_themePageHost.Visibility(page == UITransition::Page::Theme ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_startupPageHost)
    {
        m_startupPageHost.Visibility(page == UITransition::Page::Startup ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_keysPageHost)
    {
        m_keysPageHost.Visibility(page == UITransition::Page::Keys ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_permissionsPageHost)
    {
        m_permissionsPageHost.Visibility(page == UITransition::Page::Permissions ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_updatesPageHost)
    {
        m_updatesPageHost.Visibility(page == UITransition::Page::Updates ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_logsPageHost)
    {
        m_logsPageHost.Visibility(page == UITransition::Page::Logs ? Visibility::Visible : Visibility::Collapsed);
    }

    if (page == UITransition::Page::Home)
    {
        std::wstring const sig = BuildHomeSignature() + L"|" + std::to_wstring(m_themeRuntime.Snapshot().sequence);
        if (forceRebuild || sig != m_lastHomeSig)
        {
            m_lastHomeSig = sig;
            RebuildHomePage();
        }
        if (m_homeCanvas)
        {
            m_homeCanvas->SyncFromSnapshot();
        }
    }
    else if (page == UITransition::Page::Display)
    {
        if (m_displayPage)
        {
            m_displayPage->Present(m_summary, m_revision, forceRebuild, dragInterrupted);
        }
    }
    else if (page == UITransition::Page::Layout)
    {
        if (m_layoutPage)
        {
            m_layoutPage->Present(m_summary, m_revision, forceRebuild);
        }
    }
    else if (page == UITransition::Page::Peer)
    {
        if (m_peerPage)
        {
            m_peerPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Kvm)
    {
        if (m_kvmPage)
        {
            m_kvmPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Clip)
    {
        if (m_clipPage)
        {
            m_clipPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Files)
    {
        if (m_filesPage)
        {
            m_filesPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Audio)
    {
        if (m_audioPage)
        {
            m_audioPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::IO)
    {
        if (m_ioPage)
        {
            m_ioPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Theme)
    {
        std::wstring const sig = BuildThemeSignature() + L"|" + std::to_wstring(m_themeRuntime.Snapshot().sequence);
        if (forceRebuild || sig != m_lastThemePageSig)
        {
            m_lastThemePageSig = sig;
            RebuildThemePage();
        }
    }
    else if (page == UITransition::Page::Startup)
    {
        if (m_startupPage)
        {
            m_startupPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Keys)
    {
        if (m_keysPage)
        {
            m_keysPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Permissions)
    {
        if (m_permissionsPage)
        {
            m_permissionsPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Updates)
    {
        if (m_updatesPage)
        {
            m_updatesPage->Present(forceRebuild);
        }
    }
    else if (page == UITransition::Page::Logs)
    {
        if (m_logsPage)
        {
            m_logsPage->Present(forceRebuild);
        }
    }
}

void UIP3ControlCenterWindow::RebuildHomePage()
{
    // Shell-06 Desktop Overview: STRICTLY READ-ONLY!
    // ZERO sliders, ZERO write buttons, ZERO toggles. Clicking items emits navigation intents ONLY.
    if (!m_homePageHost) return;
    auto const& snap = m_themeRuntime.Snapshot();
    int activeTransfers = 0;
    int pausedTransfers = 0;
    int const txCount = (std::max)(0, (std::min)(m_state.transferCount, TrayProtocol::MaxTransferSlots));
    for (int i = 0; i < txCount; ++i)
    {
        if (m_state.transfers[i].phase == 1) ++activeTransfers;
        else if (m_state.transfers[i].phase == 5) ++pausedTransfers;
    }
    auto const proj = UIP3Shell::DesktopOverviewProjection::FromSummary(
        m_summary, activeTransfers, pausedTransfers);

    // Detach the persistent read-only canvas from the previous slot BEFORE the old subtree is dropped
    // (a XAML element can only have one parent; the slot is recreated on every rebuild).
    if (m_homeCanvasSlot)
    {
        m_homeCanvasSlot.Child(nullptr);
        m_homeCanvasSlot = nullptr;
    }
    m_homePageHost.Children().Clear();
    m_homeGroups.clear();
    m_homeRows.clear();
    m_homeReadouts.clear();
    m_homeNotices.clear();
    m_homeProgress.clear();
    m_homeButtons.clear();

    // 1. Local Displays read-only summary
    StackPanel displaysList;
    displaysList.Orientation(Orientation::Vertical);
    displaysList.Spacing(8.0);

    if (proj.screens.empty())
    {
        UIBase::Base10NoticeOptions emptyOpts{};
        emptyOpts.kind = UIBase::Base10NoticeKind::Empty;
        emptyOpts.title = L"未检测到显示器";
        emptyOpts.reason = L"点击进入显示器控制页进行检查或刷新。";
        emptyOpts.actionLabel = L"前往显示器控制";
        emptyOpts.onAction = [this, alive = m_alive, proj] {
            if (!alive || !*alive) return;
            auto const intent = proj.OpenDisplayIntent({});
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
            }
        };
        m_homeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(emptyOpts)));
        displaysList.Children().Append(m_homeNotices.back().Root());
    }
    else
    {
        for (size_t i = 0; i < proj.screens.size(); ++i)
        {
            auto const& card = proj.screens[i];
            std::wstring valStr = L"\u2014";
            std::wstring unitStr;
            UIBase::Base09Credibility cred = UIBase::Base09Credibility::Normal;
            UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;
            std::wstring statusSummary;

            if (!card.online)
            {
                valStr = L"离线";
                statusSummary = L"点击查看显示器状态";
            }
            else if (card.sleeping)
            {
                valStr = L"已熄屏";
                tone = UITheme::SemanticTone::Warning;
                statusSummary = L"软熄屏中，点击查看详情";
            }
            else if (card.brightness.has_value())
            {
                valStr = std::to_wstring(*card.brightness);
                unitStr = L"%";
                tone = UITheme::SemanticTone::Positive;
                statusSummary = card.isSelected ? L"当前焦点屏幕 \u00B7 点击进入亮度控制" : L"在线 \u00B7 点击进入亮度控制";
            }
            else
            {
                cred = UIBase::Base09Credibility::Unknown;
                statusSummary = L"在线 \u00B7 亮度读数未知";
            }

            UIBase::Base09ReadoutOptions readoutOpts{};
            readoutOpts.label = card.isSelected ? L"当前选中" : L"亮度";
            readoutOpts.value = valStr;
            readoutOpts.unit = unitStr;
            readoutOpts.credibility = cred;
            readoutOpts.tone = tone;
            m_homeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(readoutOpts)));

            UIBase::Base03RowOptions rowOpts{};
            rowOpts.title = card.name.empty() ? L"显示器" : card.name;
            rowOpts.summary = statusSummary;
            rowOpts.iconGlyph = L"\uE7F4";
            rowOpts.mode = UIBase::Base03Mode::Navigable;
            rowOpts.showChevron = true;
            rowOpts.showSeparator = (i + 1 < proj.screens.size());
            rowOpts.trailingControl = m_homeReadouts.back().Root();
            std::wstring const targetId = card.id;
            rowOpts.onActivate = [this, alive = m_alive, proj, targetId] {
                if (!alive || !*alive) return;
                auto const intent = proj.OpenDisplayIntent(targetId);
                if (m_callbacks.dispatchUI)
                {
                    m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
                }
            };
            m_homeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
            displaysList.Children().Append(m_homeRows.back().Root());
        }
    }

    UIBase::Base01GroupOptions dispGrpOpts{};
    dispGrpOpts.title = L"显示器";
    m_homeGroups.push_back(UIBase::CreateBase01Group(snap, displaysList, std::move(dispGrpOpts)));
    auto const displayCard = m_homeGroups.back().Root();

    // 1b. Layout-01 read-only proportional physical-mm canvas (Shell-06 overview: ZERO drag / nudge / commit)
    if (!m_homeCanvas)
    {
        UIP4LayoutCanvasView::Callbacks canvasCbs{};
        canvasCbs.onActivateReadOnly = [this, alive = m_alive](std::wstring const&) {
            if (!alive || !*alive) return;
            if (m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({ UITransition::Kind::Open, { UITransition::Page::Layout } });
            }
        };
        m_homeCanvas = std::make_unique<UIP4LayoutCanvasView>(
            m_state, m_themeRuntime, /*readOnly=*/true, 180.0, std::move(canvasCbs));
    }
    m_homeCanvasSlot = Border();
    m_homeCanvasSlot.Child(m_homeCanvas->Root());
    UIBase::Base01GroupOptions canvasGrpOpts{};
    canvasGrpOpts.title = L"屏幕排列";
    canvasGrpOpts.accessibleName = L"屏幕排列只读概览";
    m_homeGroups.push_back(UIBase::CreateBase01Group(snap, m_homeCanvasSlot, std::move(canvasGrpOpts)));
    // Keep the overview anchored on the physical arrangement. With no topology,
    // lead with the actionable display list rather than an empty canvas.
    auto const layoutCard = m_homeGroups.back().Root();
    bool const hasLayout = m_state.unifiedDisplayCount > 0;
    m_homePageHost.Children().Append(hasLayout ? layoutCard : displayCard);
    m_homePageHost.Children().Append(hasLayout ? displayCard : layoutCard);

    // 2. Peer & Transfers read-only summary (static Base-09 + flat Base-11)
    StackPanel synergyList;
    synergyList.Orientation(Orientation::Vertical);
    synergyList.Spacing(8.0);

    std::wstring peerHost = UITransition::Text(m_state.peerHostName);
    UIBase::Base09ReadoutOptions peerReadoutOpts{};
    peerReadoutOpts.label = L"协同状态";
    peerReadoutOpts.value = proj.peerConnected ? L"已连接" : L"单机模式";
    peerReadoutOpts.tone = proj.peerConnected ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral;
    m_homeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(peerReadoutOpts)));

    UIBase::Base03RowOptions peerRowOpts{};
    peerRowOpts.title = proj.peerConnected && !peerHost.empty() ? peerHost : L"多机协同主机";
    peerRowOpts.summary = proj.peerConnected ? L"点击进入设备与连接管理" : L"未连接协同主机，点击配置配对";
    peerRowOpts.iconGlyph = L"\uE703";
    peerRowOpts.mode = UIBase::Base03Mode::Navigable;
    peerRowOpts.showChevron = true;
    peerRowOpts.showSeparator = true;
    peerRowOpts.trailingControl = m_homeReadouts.back().Root();
    peerRowOpts.onActivate = [this, alive = m_alive, proj] {
        if (!alive || !*alive) return;
        auto const intent = proj.OpenHostIntent();
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
        }
    };
    m_homeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(peerRowOpts)));
    synergyList.Children().Append(m_homeRows.back().Root());

    // Flat Base-11 progress indicator if transfer active/paused
    int const tCount = (std::max)(0, (std::min)(m_state.transferCount, TrayProtocol::MaxTransferSlots));
    bool showedActiveTransfer = false;
    for (int i = 0; i < tCount; ++i)
    {
        auto const& slot = m_state.transfers[i];
        if (slot.phase != 1 && slot.phase != 5) continue;
        UIBase::Base11ProgressOptions progOpts{};
        progOpts.label = UITransition::Text(slot.headline);
        if (progOpts.label.empty()) progOpts.label = L"跨机文件传输";
        progOpts.stage = (slot.phase == 5)
            ? UIBase::Base11Stage::Paused
            : (slot.totalBytes > 0 ? UIBase::Base11Stage::Determinate : UIBase::Base11Stage::Indeterminate);
        if (slot.totalBytes > 0)
        {
            progOpts.completed = static_cast<double>(slot.bytesDone);
            progOpts.total = static_cast<double>(slot.totalBytes);
        }
        progOpts.detail = std::to_wstring(slot.filesDone) + L" / " + std::to_wstring(slot.totalFiles) + L" 个文件";
        m_homeProgress.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(progOpts)));
        synergyList.Children().Append(m_homeProgress.back().Root());
        showedActiveTransfer = true;
        break;
    }

    UIBase::Base09ReadoutOptions txReadoutOpts{};
    txReadoutOpts.label = L"活跃任务";
    txReadoutOpts.value = std::to_wstring(proj.activeTransferCount);
    txReadoutOpts.unit = L"项";
    txReadoutOpts.tone = (proj.activeTransferCount > 0)
        ? UITheme::SemanticTone::Positive
        : (proj.pausedTransferCount > 0 ? UITheme::SemanticTone::Warning : UITheme::SemanticTone::Neutral);
    m_homeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(txReadoutOpts)));

    UIBase::Base03RowOptions txRowOpts{};
    txRowOpts.title = L"跨机文件传输";
    txRowOpts.summary = showedActiveTransfer ? L"传输进行中，点击查看详情" : L"当前无进行中的文件传输";
    txRowOpts.iconGlyph = L"\uE8B7";
    txRowOpts.mode = UIBase::Base03Mode::Navigable;
    txRowOpts.showChevron = true;
    txRowOpts.showSeparator = true;
    txRowOpts.trailingControl = m_homeReadouts.back().Root();
    txRowOpts.onActivate = [this, alive = m_alive, proj] {
        if (!alive || !*alive) return;
        auto const intent = proj.OpenTransferIntent();
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
        }
    };
    m_homeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(txRowOpts)));
    synergyList.Children().Append(m_homeRows.back().Root());

    UIBase::Base03RowOptions seamRowOpts{};
    seamRowOpts.title = L"多屏排列与跨屏接缝";
    seamRowOpts.summary = L"调整屏幕位置与跨屏接缝";
    seamRowOpts.iconGlyph = L"\uE7FB";
    seamRowOpts.mode = UIBase::Base03Mode::Navigable;
    seamRowOpts.showChevron = true;
    seamRowOpts.onActivate = [this, alive = m_alive, proj] {
        if (!alive || !*alive) return;
        auto const intent = proj.OpenSeamIntent();
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
        }
    };
    m_homeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(seamRowOpts)));
    synergyList.Children().Append(m_homeRows.back().Root());

    // L09: explicit Peer / Synergy -> Layout bridge preserving Return-to-Source.
    UIBase::Base02ButtonOptions layoutJumpOpts{};
    layoutJumpOpts.label = L"打开排列与校准";
    layoutJumpOpts.leadingGlyph = L"\uE7FB";
    layoutJumpOpts.variant = UIBase::Base02Variant::Outlined;
    layoutJumpOpts.minHeight = 32.0;
    layoutJumpOpts.accessibleName = L"从多机协同打开排列与校准";
    layoutJumpOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.openLayoutFromPeer)
        {
            m_callbacks.openLayoutFromPeer();
        }
    };
    m_homeButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(layoutJumpOpts)));
    synergyList.Children().Append(m_homeButtons.back().Root());

    UIBase::Base01GroupOptions synGrpOpts{};
    synGrpOpts.title = L"多机协同与接缝";
    m_homeGroups.push_back(UIBase::CreateBase01Group(snap, synergyList, std::move(synGrpOpts)));
    m_homePageHost.Children().Append(m_homeGroups.back().Root());

    // 3. Audio read-only summary
    UIBase::Base09ReadoutOptions audReadoutOpts{};
    audReadoutOpts.label = L"输出设备";
    audReadoutOpts.value = std::to_wstring(proj.audioOutputCount);
    audReadoutOpts.unit = L"台";
    audReadoutOpts.tone = (proj.audioOutputCount > 0)
        ? UITheme::SemanticTone::Positive
        : UITheme::SemanticTone::Neutral;
    m_homeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(audReadoutOpts)));

    std::wstring defaultAudio = UITransition::Text(m_state.audioOutputName);
    UIBase::Base03RowOptions audRowOpts{};
    audRowOpts.title = defaultAudio.empty() ? L"音频路由与输出" : defaultAudio;
    audRowOpts.summary = L"管理输出设备与音频路由";
    audRowOpts.iconGlyph = L"\uE767";
    audRowOpts.mode = UIBase::Base03Mode::Navigable;
    audRowOpts.showChevron = true;
    audRowOpts.trailingControl = m_homeReadouts.back().Root();
    audRowOpts.onActivate = [this, alive = m_alive, proj] {
        if (!alive || !*alive) return;
        auto const intent = proj.OpenAudioIntent();
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Open, intent.route });
        }
    };
    m_homeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(audRowOpts)));

    UIBase::Base01GroupOptions audGrpOpts{};
    audGrpOpts.title = L"音频输出概览";
    m_homeGroups.push_back(UIBase::CreateBase01Group(snap, m_homeRows.back().Root(), std::move(audGrpOpts)));
    m_homePageHost.Children().Append(m_homeGroups.back().Root());
}

winrt::Microsoft::UI::Xaml::Controls::Border UIP3ControlCenterWindow::BuildThemeSwatchPreview(
    UITheme::ThemeSnapshot const& cardSnap)
{
    bool const isHybrid = UIThemeWin::IsHybridNeumorphism(cardSnap);
    auto const& t = cardSnap.tokens;

    // Lightweight native schematic preview (pure resolved tokens; zero desktop screenshots or private fields).
    Border frame;
    frame.Width(116.0);
    frame.Height(66.0);
    frame.CornerRadius(UIThemeWin::ToCornerRadius(10.0));
    frame.Padding(UIThemeWin::ToThickness(8.0));
    frame.Background(UIThemeWin::ToBrush(t.Color("color.canvas").WithAlpha(0xFF)));
    frame.BorderBrush(UIThemeWin::ToBrush(t.Color("color.line")));
    frame.BorderThickness(UIThemeWin::ToThickness(1.0));
    frame.IsHitTestVisible(false);

    StackPanel inner;
    inner.Orientation(Orientation::Vertical);
    inner.Spacing(6.0);

    // Mini surface card with pill + dot
    Border miniCard;
    miniCard.CornerRadius(UIThemeWin::ToCornerRadius(6.0));
    miniCard.Padding(UIThemeWin::ToThickness(6.0, 5.0, 6.0, 5.0));
    miniCard.Background(UIThemeWin::ToBrush(
        isHybrid ? t.Color("color.surface").WithAlpha(0xFF) : t.Color("color.surface")));
    miniCard.BorderBrush(UIThemeWin::ToBrush(isHybrid ? t.Color("color.rim") : t.Color("color.line")));
    miniCard.BorderThickness(UIThemeWin::ToThickness(1.0));

    Grid topRow;
    AddCol(topRow, GridUnitType::Star, 1.0);
    AddCol(topRow, GridUnitType::Auto, 0.0);

    Border titleBar;
    titleBar.Height(5.0);
    titleBar.Width(42.0);
    titleBar.CornerRadius(UIThemeWin::ToCornerRadius(2.5));
    titleBar.HorizontalAlignment(HorizontalAlignment::Left);
    titleBar.VerticalAlignment(VerticalAlignment::Center);
    titleBar.Background(UIThemeWin::ToBrush(t.Color("color.ink")));
    Grid::SetColumn(titleBar, 0);
    topRow.Children().Append(titleBar);

    Border pillBtn;
    pillBtn.Width(20.0);
    pillBtn.Height(10.0);
    pillBtn.CornerRadius(UIThemeWin::ToCornerRadius(5.0));
    pillBtn.Background(UIThemeWin::ToBrush(t.Color("color.selected")));
    Grid::SetColumn(pillBtn, 1);
    topRow.Children().Append(pillBtn);

    miniCard.Child(topRow);
    inner.Children().Append(miniCard);

    // Mini strictly flat progress bar (Base-11 flat rule across both themes)
    Grid track;
    track.Height(6.0);
    Border trackBg;
    trackBg.Height(6.0);
    trackBg.CornerRadius(UIThemeWin::ToCornerRadius(3.0));
    trackBg.Background(UIThemeWin::ToBrush(t.Color("color.tile")));
    track.Children().Append(trackBg);

    Border trackFill;
    trackFill.Height(6.0);
    trackFill.Width(58.0);
    trackFill.HorizontalAlignment(HorizontalAlignment::Left);
    trackFill.CornerRadius(UIThemeWin::ToCornerRadius(3.0));
    trackFill.Background(UIThemeWin::ToBrush(t.Color("color.ink")));
    track.Children().Append(trackFill);
    inner.Children().Append(track);

    frame.Child(inner);
    return frame;
}

void UIP3ControlCenterWindow::RebuildThemePage()
{
    // Shell-07 Live Appearance & Theme Center (P5):
    // 1. Top: Module visibility preferences (E07, shared with Shell-04).
    // 2. Appearance Mode Selector (Base-05: system / light / dark, independent of themeId).
    // 3. Theme Catalog Cards (Liquid Glass & Hybrid Neumorphism) with native swatch schematics,
    //    one-click apply (no extra confirmation, no-op if active), and isolated Preview button.
    // 4. Isolated Preview Panel using runtime.PreviewSnapshot() with local fixed sample controls.
    // 5. Safe-point waiting banner + error/retry banner + Restore Default (preserves E07 & a11y).
    if (!m_themePageHost) return;
    auto const& snap = m_themeRuntime.Snapshot();
    double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
        ? snap.environment.fontScale
        : 1.0;

    UIP3Shell::ModuleVisibilityPrefs prefs{};
    prefs.showPictureControls = m_state.showPictureControls;
    prefs.showDisplayCard = m_state.showDisplayCard;
    prefs.showAudioMixer = m_state.showAudioMixerInPanel;
    auto const state = m_themeRuntime.BuildThemeCenterState(prefs);

    m_themePageHost.Children().Clear();
    m_themeGroups.clear();
    m_themeRows.clear();
    m_themeToggles.clear();
    m_themeReadouts.clear();
    m_themeNotices.clear();
    m_themeButtons.clear();
    m_themeOptionGroups.clear();
    m_themePreviewSliders.clear();
    m_themePreviewProgress.clear();

    // 1. Top Group: Module Visibility (E07 — strictly preserved by Restore Default)
    StackPanel visList;
    visList.Orientation(Orientation::Vertical);
    visList.Spacing(4.0);

    auto addVisRow = [&](
        wchar_t const* title,
        wchar_t const* summary,
        wchar_t const* glyph,
        bool checked,
        bool sep,
        TrayProtocol::Command cmd)
    {
        m_themeToggles.emplace_back(snap, checked, false);
        auto& toggle = m_themeToggles.back();
        toggle.SetAccessibleName(title);
        toggle.OnRequestedValue([this, alive = m_alive, cmd](bool desired) {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(cmd, desired ? 1 : 0);
            }
        });

        UIBase::Base03RowOptions rowOpts{};
        rowOpts.title = title;
        rowOpts.summary = summary;
        rowOpts.iconGlyph = glyph;
        rowOpts.mode = UIBase::Base03Mode::ReadOnly;
        rowOpts.showSeparator = sep;
        rowOpts.trailingControl = toggle.Root();
        m_themeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
        visList.Children().Append(m_themeRows.back().Root());
    };

    addVisRow(
        L"显示画面与控光",
        L"在屏幕页调节画面模式与局部控光",
        L"\uE790",
        state.moduleVisibility.showPictureControls,
        true,
        TrayProtocol::Command::SetShowPictureControls);
    addVisRow(
        L"显示物理屏幕卡片",
        L"在屏幕页查看显示器状态",
        L"\uE7F4",
        state.moduleVisibility.showDisplayCard,
        true,
        TrayProtocol::Command::SetShowDisplayCard);
    addVisRow(
        L"显示音频混音卡",
        L"在音频页调节各设备的音量",
        L"\uE767",
        state.moduleVisibility.showAudioMixer,
        false,
        TrayProtocol::Command::SetShowAudioMixer);

    UIBase::Base01GroupOptions visGrpOpts{};
    visGrpOpts.title = L"快捷面板";
    visGrpOpts.subtitle = L"隐藏项目后，后台服务继续运行";
    m_themeGroups.push_back(UIBase::CreateBase01Group(snap, visList, std::move(visGrpOpts)));
    auto const visibilityGroup = m_themeGroups.back().Root();

    // 2. Appearance & Theme Live Center
    StackPanel themeBody;
    themeBody.Orientation(Orientation::Vertical);
    themeBody.Spacing(14.0);

    // 2a. Startup fallback notice (crash loop / corrupted / future version)
    if (!state.startupFallbackNotice.empty())
    {
        UIBase::Base10NoticeOptions fbOpts{};
        fbOpts.kind = UIBase::Base10NoticeKind::Recoverable;
        fbOpts.title = L"启动主题恢复提示";
        fbOpts.reason = state.startupFallbackNotice;
        m_themeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(fbOpts)));
        themeBody.Children().Append(m_themeNotices.back().Root());
    }

    // 2b. Safe-point waiting banner ("当前操作结束后应用" + 取消待应用)
    if (state.isWaitingSafePoint || !state.deferredMessage.empty())
    {
        UIBase::Base10NoticeOptions waitOpts{};
        waitOpts.kind = UIBase::Base10NoticeKind::Recoverable;
        waitOpts.title = state.deferredMessage.empty()
            ? std::wstring(UIP3Shell::kDeferredApplyMessage)
            : state.deferredMessage;
        waitOpts.reason = L"当前存在正在进行的拖动、快捷键录制、确认操作或实屏校准，完成后将自动提交主题切换。";
        waitOpts.actionLabel = L"取消待应用";
        waitOpts.onAction = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.requestThemeCancelPending)
            {
                m_callbacks.requestThemeCancelPending();
            }
            m_themeRuntime.PrepareOptimisticCancel();
            SwitchVisiblePage(UITransition::Page::Theme, true);
        };
        m_themeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(waitOpts)));
        themeBody.Children().Append(m_themeNotices.back().Root());
    }

    // 2c. Failure / Unsaved banner with Retry button
    if (!state.lastError.empty())
    {
        UIBase::Base10NoticeOptions errOpts{};
        errOpts.kind = UIBase::Base10NoticeKind::Offline;
        errOpts.title = L"主题切换未完成";
        errOpts.reason = state.lastError;
        if (!state.retryThemeId.empty() && state.liveSwitchingEnabled)
        {
            std::string const retryUtf8 = Util::WideToUtf8(state.retryThemeId);
            UITheme::AppearanceMode const retryApp = state.activeAppearance;
            errOpts.actionLabel = L"重试";
            errOpts.onAction = [this, alive = m_alive, retryUtf8, retryApp] {
                if (!alive || !*alive) return;
                std::wstring const retryW = Util::Utf8ToWide(retryUtf8);
                if (!m_themeRuntime.PrepareOptimisticRequest(retryW, retryApp)) return;
                bool const sent = m_callbacks.requestThemeApply
                    && m_callbacks.requestThemeApply(retryUtf8, retryApp);
                if (!sent)
                {
                    m_themeRuntime.FailOptimisticRequest(retryW, L"主题切换请求未送达托盘，请重试");
                }
                SwitchVisiblePage(UITransition::Page::Theme, true);
            };
        }
        m_themeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(errOpts)));
        themeBody.Children().Append(m_themeNotices.back().Root());
    }

    // 2d. Base-05 Appearance Mode Selector (Follow System / Light / Dark — independent of themeId)
    {
        StackPanel appRow;
        appRow.Orientation(Orientation::Vertical);
        appRow.Spacing(6.0);

        TextBlock appCaption;
        std::wstring caption = L"外观 · " + AppearanceLabel(state.activeAppearance);
        if (state.activeAppearance == UITheme::AppearanceMode::System)
            caption += L"（当前为" + ResolvedModeLabel(snap.effectiveMode) + L"）";
        appCaption.Text(winrt::hstring(caption));
        UIThemeWin::ApplyFontSpec(appCaption, snap.tokens.typeCaption, scale);
        appCaption.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        appRow.Children().Append(appCaption);

        UITheme::AppearanceMode const displayedApp = state.pendingAppearance.value_or(state.activeAppearance);
        std::string const activeAppKey(UITheme::ToString(displayedApp));
        std::string const activeThemeUtf8 = Util::WideToUtf8(state.activeThemeId);

        UIBase::Base05OptionGroupOptions optOpts{};
        optOpts.items = {
            { "system", L"跟随系统", state.liveSwitchingEnabled, L"外观模式：跟随系统" },
            { "light",  L"浅色",     state.liveSwitchingEnabled, L"外观模式：浅色" },
            { "dark",   L"深色",     state.liveSwitchingEnabled, L"外观模式：深色" }
        };
        optOpts.selectedIds = { activeAppKey };
        optOpts.selectionMode = UIBase::Base05SelectionMode::Single;
        optOpts.accessibleName = L"外观模式选择";
        optOpts.equalWidths = true;
        optOpts.onSelectionRequested = [this, alive = m_alive, activeThemeUtf8, live = state.liveSwitchingEnabled](
            std::string const& chosenId, bool desiredSelected)
        {
            if (!alive || !*alive || !live || !desiredSelected) return;
            auto const modeOpt = UITheme::AppearanceModeFromString(chosenId);
            if (!modeOpt.has_value()) return;
            std::wstring const activeThemeW = Util::Utf8ToWide(activeThemeUtf8);
            if (!m_themeRuntime.PrepareOptimisticRequest(activeThemeW, *modeOpt))
            {
                return; // Identical active appearance -> no-op
            }
            bool const sent = m_callbacks.requestThemeApply
                && m_callbacks.requestThemeApply(activeThemeUtf8, *modeOpt);
            if (!sent)
            {
                m_themeRuntime.FailOptimisticRequest(activeThemeW, L"主题切换请求未送达托盘，请重试");
            }
            SwitchVisiblePage(UITransition::Page::Theme, true);
        };
        m_themeOptionGroups.push_back(UIBase::CreateBase05OptionGroup(snap, std::move(optOpts)));
        appRow.Children().Append(m_themeOptionGroups.back().Root());
        themeBody.Children().Append(appRow);
    }

    // 2e. Theme Catalog Cards (Liquid Glass & Hybrid Neumorphism)
    Grid catalogStack;
    catalogStack.ColumnSpacing(12);
    catalogStack.RowSpacing(12);
    // Reflow at large text sizes and narrow widths without rebuilding the controls.
    auto arrangeCards = [scale](Grid const& grid, double width) {
        uint32_t const cols = width >= 620.0 * scale ? 2u : 1u;
        if (grid.ColumnDefinitions().Size() == cols) return;
        grid.ColumnDefinitions().Clear();
        grid.RowDefinitions().Clear();
        for (uint32_t i = 0; i < cols; ++i) AddCol(grid, GridUnitType::Star, 1);
        for (uint32_t i = 0; i < grid.Children().Size(); ++i)
        {
            if (i % cols == 0) AddRow(grid, GridUnitType::Auto, 0);
            auto card = grid.Children().GetAt(i).as<FrameworkElement>();
            Grid::SetRow(card, i / cols);
            Grid::SetColumn(card, i % cols);
        }
    };

    for (size_t i = 0; i < state.availableThemeIds.size(); ++i)
    {
        std::wstring const tidW(state.availableThemeIds[i]);
        std::string const tidUtf8 = Util::WideToUtf8(tidW);
        auto const status = state.StatusForTheme(tidW);
        bool const isApplied = (status == UIP3Shell::ThemeItemStatus::Applied);
        bool const isBusy = (status == UIP3Shell::ThemeItemStatus::Preparing
            || status == UIP3Shell::ThemeItemStatus::WaitingSafePoint);

        std::wstring const title = (tidW == UIP3Shell::kThemeLiquidGlass)
            ? L"Liquid Glass"
            : L"混合新拟态";
        std::wstring const desc = (tidW == UIP3Shell::kThemeLiquidGlass)
            ? L"半透明材质"
            : L"哑光表面 · 立体按键";

        std::wstring badgeValue = L"可用";
        UITheme::SemanticTone badgeTone = UITheme::SemanticTone::Neutral;
        switch (status)
        {
        case UIP3Shell::ThemeItemStatus::Applied:
            badgeValue = L"当前生效";
            badgeTone = UITheme::SemanticTone::Positive;
            break;
        case UIP3Shell::ThemeItemStatus::Preparing:
            badgeValue = L"准备中";
            badgeTone = UITheme::SemanticTone::Warning;
            break;
        case UIP3Shell::ThemeItemStatus::WaitingSafePoint:
            badgeValue = L"当前操作结束后应用";
            badgeTone = UITheme::SemanticTone::Warning;
            break;
        case UIP3Shell::ThemeItemStatus::Failed:
            badgeValue = L"上次失败";
            badgeTone = UITheme::SemanticTone::Error;
            break;
        case UIP3Shell::ThemeItemStatus::Unavailable:
            badgeValue = L"不可用";
            badgeTone = UITheme::SemanticTone::Neutral;
            break;
        case UIP3Shell::ThemeItemStatus::Available:
        default:
            break;
        }

        Border cardBorder;
        cardBorder.CornerRadius(UIThemeWin::ToCornerRadius(snap.tokens.radiusCard));
        cardBorder.Padding(UIThemeWin::ToThickness(14.0));
        cardBorder.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.surface")));
        cardBorder.BorderBrush(UIThemeWin::ToBrush(
            isApplied ? snap.tokens.Color("color.focus") : snap.tokens.Color("color.line")));
        cardBorder.BorderThickness(UIThemeWin::ToThickness(isApplied ? 1.5 : 1.0));

        StackPanel cardGrid;
        cardGrid.Spacing(10);
        Grid cardHeader;
        AddCol(cardHeader, GridUnitType::Auto, 0);
        AddCol(cardHeader, GridUnitType::Star, 1);
        cardHeader.ColumnSpacing(10);

        // Native resolved swatch schematic (zero desktop screenshots)
        auto const cardSnap = m_themeRuntime.ResolveCatalogPreviewSnapshot(tidUtf8, snap.effectiveMode);
        Border swatch = BuildThemeSwatchPreview(cardSnap);
        Grid::SetColumn(swatch, 0);
        cardHeader.Children().Append(swatch);

        // Middle metadata + status badge
        StackPanel infoCol;
        infoCol.Orientation(Orientation::Vertical);
        infoCol.Spacing(4.0);
        infoCol.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(infoCol, 1);

        TextBlock titleText;
        titleText.Text(winrt::hstring(title));
        titleText.TextWrapping(TextWrapping::Wrap);
        UIThemeWin::ApplyFontSpec(titleText, snap.tokens.typeSection, scale);
        titleText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
        infoCol.Children().Append(titleText);

        TextBlock descText;
        descText.Text(winrt::hstring(desc));
        descText.TextWrapping(TextWrapping::Wrap);
        UIThemeWin::ApplyFontSpec(descText, snap.tokens.typeCaption, scale);
        descText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        infoCol.Children().Append(descText);

        UIBase::Base09ReadoutOptions tagOpts{};
        if (!isApplied && status != UIP3Shell::ThemeItemStatus::Available)
        {
            tagOpts.label = L"状态";
            tagOpts.value = badgeValue;
            tagOpts.tone = badgeTone;
            m_themeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(tagOpts)));
            infoCol.Children().Append(m_themeReadouts.back().Root());
        }
        cardHeader.Children().Append(infoCol);

        // Keep the visible buttons and thumbnail on the same apply path.
        StackPanel btnCol;
        btnCol.Orientation(Orientation::Horizontal);
        btnCol.Spacing(8.0);

        if (isApplied)
        {
            cardGrid.Children().Append(cardHeader);
            FontIcon check;
            check.Glyph(L"\uE73E");
            check.FontSize(13.0);
            check.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            check.VerticalAlignment(VerticalAlignment::Center);
            Automation::AutomationProperties::SetAccessibilityView(
                check, Automation::Peers::AccessibilityView::Raw);
            btnCol.Children().Append(check);

            TextBlock current;
            current.Text(winrt::hstring(badgeValue));
            UIThemeWin::ApplyFontSpec(current, snap.tokens.typeCaption, scale);
            current.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            current.VerticalAlignment(VerticalAlignment::Center);
            Automation::AutomationProperties::SetName(current, winrt::hstring(title + L"，" + badgeValue));
            btnCol.Children().Append(current);
        }
        else
        {
            UIBase::Base02ButtonOptions applyOpts{};
            applyOpts.label = isBusy ? L"切换中" : L"应用主题";
            applyOpts.variant = UIBase::Base02Variant::Prominent;
            applyOpts.enabled = state.liveSwitchingEnabled && !isBusy
                && status != UIP3Shell::ThemeItemStatus::Unavailable;
            applyOpts.busy = isBusy;
            applyOpts.minHeight = 32.0;
            applyOpts.accessibleName = L"应用主题：" + title;
            UITheme::AppearanceMode const targetApp = state.activeAppearance;
            applyOpts.onClick = [this, alive = m_alive, tidUtf8, tidW, targetApp] {
                if (!alive || !*alive) return;
                if (!m_themeRuntime.PrepareOptimisticRequest(tidW, targetApp)) return;
                bool const sent = m_callbacks.requestThemeApply
                    && m_callbacks.requestThemeApply(tidUtf8, targetApp);
                if (!sent)
                {
                    m_themeRuntime.FailOptimisticRequest(tidW, L"主题切换请求未送达托盘，请重试");
                }
                SwitchVisiblePage(UITransition::Page::Theme, true);
            };
            if (applyOpts.enabled)
            {
                auto pick = UIBase::Detail::ActionTarget(cardHeader);
                pick.UseSystemFocusVisuals(true);
                Automation::AutomationProperties::SetName(pick, winrt::hstring(applyOpts.accessibleName));
                pick.Click([apply = applyOpts.onClick](auto const&, auto const&) { apply(); });
                cardGrid.Children().Append(pick);
            }
            else cardGrid.Children().Append(cardHeader);
            m_themeButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(applyOpts)));
            btnCol.Children().Append(m_themeButtons.back().Root());
        }

        UIBase::Base02ButtonOptions prevOpts{};
        prevOpts.label = L"预览";
        prevOpts.variant = UIBase::Base02Variant::Outlined;
        prevOpts.minHeight = 30.0;
        prevOpts.accessibleName = L"隔离预览主题：" + title;
        UITheme::ResolvedMode const initialPreviewMode = snap.effectiveMode;
        prevOpts.onClick = [this, alive = m_alive, tidUtf8, initialPreviewMode] {
            if (!alive || !*alive) return;
            if (m_themeRuntime.OpenPreview(tidUtf8, initialPreviewMode))
            {
                SwitchVisiblePage(UITransition::Page::Theme, true);
            }
        };
        m_themeButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(prevOpts)));
        btnCol.Children().Append(m_themeButtons.back().Root());

        cardGrid.Children().Append(btnCol);
        cardBorder.Child(cardGrid);
        catalogStack.Children().Append(cardBorder);
    }
    arrangeCards(catalogStack, m_themePageHost.ActualWidth());
    catalogStack.SizeChanged([arrangeCards](auto const& sender, SizeChangedEventArgs const& args) {
        arrangeCards(sender.template as<Grid>(), args.NewSize().Width);
    });
    themeBody.Children().Append(catalogStack);

    // 2f. Isolated Preview Panel (renders strictly with runtime.PreviewSnapshot(); zero writes/IPC)
    if (m_themeRuntime.HasActivePreview())
    {
        if (auto const pvSnapOpt = m_themeRuntime.PreviewSnapshot(); pvSnapOpt.has_value())
        {
            UITheme::ThemeSnapshot const& pvSnap = *pvSnapOpt;
            double const pvScale = (std::isfinite(pvSnap.environment.fontScale) && pvSnap.environment.fontScale > 0.0)
                ? pvSnap.environment.fontScale
                : 1.0;

            Border previewShell;
            previewShell.CornerRadius(UIThemeWin::ToCornerRadius(pvSnap.tokens.radiusCard));
            previewShell.Padding(UIThemeWin::ToThickness(16.0));
            previewShell.Background(UIThemeWin::ToBrush(pvSnap.tokens.Color("color.canvas").WithAlpha(0xFF)));
            previewShell.BorderBrush(UIThemeWin::ToBrush(pvSnap.tokens.Color("color.focus")));
            previewShell.BorderThickness(UIThemeWin::ToThickness(1.5));

            StackPanel pvStack;
            pvStack.Orientation(Orientation::Vertical);
            pvStack.Spacing(12.0);

            // Preview header + Light/Dark isolated preview toggle
            Grid pvHeader;
            AddCol(pvHeader, GridUnitType::Star, 1.0);
            AddCol(pvHeader, GridUnitType::Auto, 0.0);

            StackPanel pvTitleCol;
            pvTitleCol.Orientation(Orientation::Vertical);
            pvTitleCol.Spacing(2.0);
            TextBlock pvTitle;
            pvTitle.Text(winrt::hstring(L"主题预览 · " + state.previewState.displayName + L" (" + state.previewState.version + L")"));
            UIThemeWin::ApplyFontSpec(pvTitle, pvSnap.tokens.typeSection, pvScale);
            pvTitle.Foreground(UIThemeWin::ToBrush(pvSnap.tokens.Color("color.ink")));
            pvTitleCol.Children().Append(pvTitle);

            TextBlock pvSub;
            pvSub.Text(L"预览使用示例数据，不会更改设备或偏好设置。");
            pvSub.TextWrapping(TextWrapping::Wrap);
            UIThemeWin::ApplyFontSpec(pvSub, pvSnap.tokens.typeCaption, pvScale);
            pvSub.Foreground(UIThemeWin::ToBrush(pvSnap.tokens.Color("color.secondary")));
            pvTitleCol.Children().Append(pvSub);
            Grid::SetColumn(pvTitleCol, 0);
            pvHeader.Children().Append(pvTitleCol);

            UIBase::Base05OptionGroupOptions pvModeOpts{};
            pvModeOpts.items = {
                { "light", L"浅色", true, L"预览浅色模式" },
                { "dark",  L"深色", true, L"预览深色模式" }
            };
            pvModeOpts.selectedIds = { pvSnap.effectiveMode == UITheme::ResolvedMode::Dark ? "dark" : "light" };
            pvModeOpts.selectionMode = UIBase::Base05SelectionMode::Single;
            pvModeOpts.accessibleName = L"隔离预览外观切换";
            pvModeOpts.onSelectionRequested = [this, alive = m_alive](std::string const& chosen, bool selected) {
                if (!alive || !*alive || !selected) return;
                auto const mode = (chosen == "dark") ? UITheme::ResolvedMode::Dark : UITheme::ResolvedMode::Light;
                if (m_themeRuntime.SetPreviewMode(mode))
                {
                    SwitchVisiblePage(UITransition::Page::Theme, true);
                }
            };
            m_themeOptionGroups.push_back(UIBase::CreateBase05OptionGroup(pvSnap, std::move(pvModeOpts)));
            Grid::SetColumn(m_themeOptionGroups.back().Root(), 1);
            pvHeader.Children().Append(m_themeOptionGroups.back().Root());
            pvStack.Children().Append(pvHeader);

            // Fixed local sample controls card rendered with pvSnap
            StackPanel sampleCardBody;
            sampleCardBody.Orientation(Orientation::Vertical);
            sampleCardBody.Spacing(10.0);

            // Sample button + sample toggle row
            StackPanel sampleControlsRow;
            sampleControlsRow.Orientation(Orientation::Horizontal);
            sampleControlsRow.Spacing(12.0);

            UIBase::Base02ButtonOptions sampleBtnOpts{};
            sampleBtnOpts.label = m_previewSampleStatusText;
            sampleBtnOpts.variant = UIBase::Base02Variant::Prominent;
            sampleBtnOpts.minHeight = 32.0;
            sampleBtnOpts.accessibleName = L"主题预览示例按钮";
            sampleBtnOpts.onClick = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                m_previewSampleStatusText = (m_previewSampleStatusText == L"示例按钮待点击")
                    ? L"示例按钮已响应"
                    : L"示例按钮待点击";
                SwitchVisiblePage(UITransition::Page::Theme, true);
            };
            m_themeButtons.push_back(UIBase::CreateBase02ActionButton(pvSnap, std::move(sampleBtnOpts)));
            sampleControlsRow.Children().Append(m_themeButtons.back().Root());

            m_themeToggles.emplace_back(pvSnap, m_previewSampleToggleVal, false);
            auto& sampleToggle = m_themeToggles.back();
            sampleToggle.SetAccessibleName(L"主题预览示例开关");
            sampleToggle.OnRequestedValue([this, alive = m_alive](bool desired) {
                if (!alive || !*alive) return;
                m_previewSampleToggleVal = desired;
                SwitchVisiblePage(UITransition::Page::Theme, true);
            });
            sampleControlsRow.Children().Append(sampleToggle.Root());
            sampleCardBody.Children().Append(sampleControlsRow);

            // Sample slider (local state only, zero hardware writes)
            m_themePreviewSliders.emplace_back(pvSnap, 0.0, 100.0, 1.0, L"%", false);
            auto& sampleSlider = m_themePreviewSliders.back();
            sampleSlider.SetAccessibleName(L"主题预览示例滑杆");
            sampleSlider.SyncValue(m_previewSampleSliderVal, true, false, false);
            UIBase::Base06Callbacks sliderCbs{};
            sliderCbs.onPreview = [this, alive = m_alive](double v) {
                if (!alive || !*alive) return;
                m_previewSampleSliderVal = v;
            };
            sliderCbs.onCommit = [this, alive = m_alive](double v, UIBase::Base06CommitReason) {
                if (!alive || !*alive) return;
                m_previewSampleSliderVal = v;
            };
            sampleSlider.SetCallbacks(std::move(sliderCbs));
            sampleCardBody.Children().Append(sampleSlider.Root());

            // Sample strictly flat Base-11 progress indicator
            UIBase::Base11ProgressOptions sampleProgOpts{};
            sampleProgOpts.label = L"文件传输";
            sampleProgOpts.stage = UIBase::Base11Stage::Determinate;
            sampleProgOpts.completed = m_previewSampleSliderVal;
            sampleProgOpts.total = 100.0;
            sampleProgOpts.unit = L"%";
            m_themePreviewProgress.push_back(UIBase::CreateBase11ProgressIndicator(pvSnap, std::move(sampleProgOpts)));
            sampleCardBody.Children().Append(m_themePreviewProgress.back().Root());

            UIBase::Base01GroupOptions sampleGrpOpts{};
            sampleGrpOpts.title = L"交互预览";
            m_themeGroups.push_back(UIBase::CreateBase01Group(pvSnap, sampleCardBody, std::move(sampleGrpOpts)));
            pvStack.Children().Append(m_themeGroups.back().Root());

            // Preview footer actions: Apply This Theme (keeps user's AppearanceMode) + Close (zero writes)
            StackPanel pvActions;
            pvActions.Orientation(Orientation::Horizontal);
            pvActions.Spacing(8.0);

            std::string const pvThemeUtf8 = Util::WideToUtf8(state.previewState.themeId);
            std::wstring const pvThemeW = state.previewState.themeId;
            UITheme::AppearanceMode const preservedApp = state.activeAppearance;

            UIBase::Base02ButtonOptions pvApplyOpts{};
            pvApplyOpts.label = L"应用此主题";
            pvApplyOpts.variant = UIBase::Base02Variant::Prominent;
            pvApplyOpts.enabled = state.liveSwitchingEnabled;
            pvApplyOpts.minHeight = 32.0;
            pvApplyOpts.accessibleName = L"应用当前预览主题";
            pvApplyOpts.onClick = [this, alive = m_alive, pvThemeUtf8, pvThemeW, preservedApp] {
                if (!alive || !*alive) return;
                m_themeRuntime.ClosePreview();
                if (m_themeRuntime.PrepareOptimisticRequest(pvThemeW, preservedApp))
                {
                    bool const sent = m_callbacks.requestThemeApply
                        && m_callbacks.requestThemeApply(pvThemeUtf8, preservedApp);
                    if (!sent)
                    {
                        m_themeRuntime.FailOptimisticRequest(pvThemeW, L"主题切换请求未送达托盘，请重试");
                    }
                }
                SwitchVisiblePage(UITransition::Page::Theme, true);
            };
            m_themeButtons.push_back(UIBase::CreateBase02ActionButton(pvSnap, std::move(pvApplyOpts)));
            pvActions.Children().Append(m_themeButtons.back().Root());

            UIBase::Base02ButtonOptions pvCloseOpts{};
            pvCloseOpts.label = L"关闭";
            pvCloseOpts.variant = UIBase::Base02Variant::Outlined;
            pvCloseOpts.minHeight = 32.0;
            pvCloseOpts.accessibleName = L"关闭隔离预览";
            pvCloseOpts.onClick = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                m_themeRuntime.ClosePreview();
                SwitchVisiblePage(UITransition::Page::Theme, true);
            };
            m_themeButtons.push_back(UIBase::CreateBase02ActionButton(pvSnap, std::move(pvCloseOpts)));
            pvActions.Children().Append(m_themeButtons.back().Root());

            pvStack.Children().Append(pvActions);
            previewShell.Child(pvStack);
            themeBody.Children().InsertAt(0, previewShell);
        }
    }

    // 2g. Restore Default action row (only resets liquid-glass + system; keeps E07 & a11y)
    {
        StackPanel footerRow;
        footerRow.Orientation(Orientation::Horizontal);
        footerRow.Spacing(10.0);

        UIBase::Base02ButtonOptions resetOpts{};
        resetOpts.label = L"恢复默认";
        resetOpts.leadingGlyph = L"\uE777";
        resetOpts.variant = UIBase::Base02Variant::Outlined;
        resetOpts.enabled = state.liveSwitchingEnabled && state.canRestoreDefault;
        resetOpts.minHeight = 32.0;
        resetOpts.accessibleName = L"恢复默认主题与外观";
        resetOpts.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (!m_themeRuntime.PrepareOptimisticRestoreDefault())
            {
                return; // Already liquid-glass + system with no fallback notice -> no-op
            }
            bool const sent = m_callbacks.requestThemeRestoreDefault
                && m_callbacks.requestThemeRestoreDefault();
            if (!sent)
            {
                m_themeRuntime.FailOptimisticRequest(UIP3Shell::kThemeLiquidGlass, L"主题切换请求未送达托盘，请重试");
            }
            SwitchVisiblePage(UITransition::Page::Theme, true);
        };
        m_themeButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(resetOpts)));
        footerRow.Children().Append(m_themeButtons.back().Root());
        themeBody.Children().Append(footerRow);
    }

    if (!state.liveSwitchingEnabled)
    {
        UIBase::Base10NoticeOptions lockOpts{};
        lockOpts.kind = UIBase::Base10NoticeKind::Restricted;
        lockOpts.title = state.isPreviewInjected
            ? L"当前为只读预览"
            : L"正在同步主题设置";
        lockOpts.reason = state.isPreviewInjected
            ? L"本次启动指定了预览外观。移除启动时的主题或明暗模式覆盖设置并重启后，即可保存更改。"
            : L"暂时无法应用主题，请稍后重试。你仍可预览主题。";
        m_themeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(lockOpts)));
        themeBody.Children().Append(m_themeNotices.back().Root());
    }

    UIBase::Base01GroupOptions themeGrpOpts{};
    themeGrpOpts.title = L"界面主题";
    m_themeGroups.push_back(UIBase::CreateBase01Group(snap, themeBody, std::move(themeGrpOpts)));
    m_themePageHost.Children().Append(m_themeGroups.back().Root());
    m_themePageHost.Children().Append(visibilityGroup);
}

void UIP3ControlCenterWindow::AnnounceThemeIfUpdated()
{
    uint64_t const seq = m_themeRuntime.AnnouncementSequence();
    if (seq <= m_lastAnnouncedThemeSeq) return;
    std::wstring const& text = m_themeRuntime.AnnouncementText();
    if (text.empty()) return;
    m_lastAnnouncedThemeSeq = seq;
    try
    {
        if (m_root && m_root.XamlRoot())
        {
            using namespace winrt::Microsoft::UI::Xaml::Automation::Peers;
            auto peer = FrameworkElementAutomationPeer::FromElement(m_root);
            if (!peer)
            {
                peer = FrameworkElementAutomationPeer::CreatePeerForElement(m_root);
            }
            if (peer)
            {
                peer.RaiseNotificationEvent(
                    AutomationNotificationKind::ActionCompleted,
                    AutomationNotificationProcessing::MostRecent,
                    winrt::hstring(text),
                    L"MiDisplayThemeApplied");
            }
        }
    }
    catch (...) {}
}

void UIP3ControlCenterWindow::RefreshThemeFromRuntime()
{
    ApplyThemeVisuals();
    RebuildSidebar(true);
    UpdateToolbarAndNotices();
    SwitchVisiblePage(m_navState.CurrentRoute().page, true);
    AnnounceThemeIfUpdated();
}

void UIP3ControlCenterWindow::CancelActiveInteractions()
{
    // Cancel = zero hardware commands: pages abort drags / safe-port-learning / canvas drafts / recording / confirms.
    if (m_displayPage) m_displayPage->CancelTransientInteractions();
    if (m_layoutPage) m_layoutPage->CancelTransientInteractions();
    if (m_peerPage) m_peerPage->CancelActiveConfirmation();
    if (m_kvmPage) m_kvmPage->CancelRecording();
    if (m_audioPage) m_audioPage->CancelActiveInteractions();
    if (m_ioPage) m_ioPage->CancelActiveInteractions();
    if (m_keysPage) m_keysPage->CancelRecordingIfActive();
    if (m_logsPage) m_logsPage->CancelActiveInteractions();
    if (m_homeCanvas) m_homeCanvas->CancelInteraction();
    if (m_brightnessFlow.IsDragging())
    {
        m_brightnessFlow.CancelDrag(UIP3Shell::DragEndReason::Cancelled);
        m_themeRuntime.EndInteraction();
    }
}

bool UIP3ControlCenterWindow::HasActiveInteraction() const
{
    return (m_displayPage && m_displayPage->HasActiveInteraction())
        || (m_layoutPage && m_layoutPage->HasActiveInteraction())
        || (m_peerPage && m_peerPage->HasActiveConfirmation())
        || (m_kvmPage && m_kvmPage->IsRecordingHotkey())
        || (m_audioPage && m_audioPage->HasActiveInteraction())
        || (m_ioPage && m_ioPage->HasActiveInteraction())
        || (m_keysPage && m_keysPage->IsRecording())
        || (m_logsPage && m_logsPage->HasActiveInteraction())
        || (m_homeCanvas && m_homeCanvas->IsInteracting());
}

void UIP3ControlCenterWindow::PresentRoute(
    UITransition::Route const& route,
    UITransition::Summary const& summary,
    uint64_t revision,
    bool stealFocus)
{
    m_summary = summary;
    m_revision = revision;

    bool const themeChanged = m_themeRuntime.RefreshEnvironment()
        || (m_themeRuntime.Snapshot().sequence != m_lastThemeSequence);
    if (themeChanged)
    {
        ApplyThemeVisuals();
    }

    RebuildSidebar(true);
    UpdateToolbarAndNotices();
    SwitchVisiblePage(route.page, true);
    if (stealFocus)
    {
        Show();
    }
}

void UIP3ControlCenterWindow::ApplyState(
    UITransition::Summary const& summary,
    uint64_t revision,
    bool dragInterrupted)
{
    m_summary = summary;
    m_revision = revision;

    m_navState.ReconcileSummary(m_summary);

    bool const themeChanged = m_themeRuntime.RefreshEnvironment()
        || (m_themeRuntime.Snapshot().sequence != m_lastThemeSequence);
    if (themeChanged)
    {
        ApplyThemeVisuals();
    }

    RebuildSidebar(themeChanged);
    UpdateToolbarAndNotices();
    SwitchVisiblePage(m_navState.CurrentRoute().page, themeChanged || dragInterrupted, dragInterrupted);
}

void UIP3ControlCenterWindow::ConfigureWindowSize(bool center)
{
    if (!m_appWindow || !m_hwnd) return;
    double scale = static_cast<double>(GetDpiForWindow(m_hwnd)) / 96.0;
    if (scale <= 0.0) scale = 1.0;

    double wDip = kControlCenterDefaultWidthDip;
    double hDip = kControlCenterDefaultHeightDip;

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (GetMonitorInfoW(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
    {
        double const maxW = static_cast<double>(monitor.rcWork.right - monitor.rcWork.left) / scale - 32.0;
        double const maxH = static_cast<double>(monitor.rcWork.bottom - monitor.rcWork.top) / scale - 32.0;
        if (maxW > 0.0) wDip = (std::min)(wDip, maxW);
        if (maxH > 0.0) hDip = (std::min)(hDip, maxH);
    }

    m_appWindow.ResizeClient({
        static_cast<int>(std::ceil(wDip * scale)),
        static_cast<int>(std::ceil(hDip * scale))
    });

    if (center)
    {
        CenterOnScreen();
        m_hasCenteredOnce = true;
    }
}

void UIP3ControlCenterWindow::CenterOnScreen()
{
    if (!m_appWindow || !m_hwnd) return;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
    {
        return;
    }
    auto const size = m_appWindow.Size();
    int const workW = monitor.rcWork.right - monitor.rcWork.left;
    int const workH = monitor.rcWork.bottom - monitor.rcWork.top;
    int const x = monitor.rcWork.left + (std::max)(0, (workW - size.Width) / 2);
    int const y = monitor.rcWork.top + (std::max)(0, (workH - size.Height) / 2);
    m_appWindow.Move({ x, y });
}

void UIP3ControlCenterWindow::Show()
{
    if (!m_appWindow || !m_window) return;
    if (!m_hasCenteredOnce)
    {
        ConfigureWindowSize(true);
    }
    if (!m_appWindow.IsVisible())
    {
        m_appWindow.Show();
    }
    m_window.Activate();
    SetForegroundWindow(m_hwnd);
}

void UIP3ControlCenterWindow::Hide()
{
    if (!m_appWindow) return;
    CancelActiveInteractions();
    m_navState.Close();
    if (m_appWindow.IsVisible())
    {
        m_appWindow.Hide();
    }
}

bool UIP3ControlCenterWindow::IsVisible() const
{
    return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
}

std::wstring UIP3ControlCenterWindow::BuildHomeSignature() const
{
    std::wstring sig = m_summary.selected
        + L"|" + std::to_wstring(m_state.peerControlConnected ? 1 : 0)
        + L"|" + UITransition::Text(m_state.peerHostName)
        + L"|" + std::to_wstring(m_state.transferCount)
        + L"|" + std::to_wstring(m_state.transferPercent)
        + L"|" + std::to_wstring(m_state.audioOutputCount)
        + L"|" + UITransition::Text(m_state.audioOutputName);
    for (auto const& s : m_summary.screens)
    {
        sig += L"#" + s.id + L":" + s.name + L":" + (s.online ? L"1" : L"0")
            + L":" + (s.sleeping ? L"1" : L"0")
            + L":" + (s.brightness.has_value() ? std::to_wstring(*s.brightness) : L"u");
    }
    return sig;
}

std::wstring UIP3ControlCenterWindow::BuildThemeSignature() const
{
    UIP3Shell::ModuleVisibilityPrefs prefs{};
    prefs.showPictureControls = m_state.showPictureControls;
    prefs.showDisplayCard = m_state.showDisplayCard;
    prefs.showAudioMixer = m_state.showAudioMixerInPanel;
    auto const st = m_themeRuntime.BuildThemeCenterState(prefs);
    return std::to_wstring(m_state.showPictureControls ? 1 : 0)
        + L"|" + std::to_wstring(m_state.showDisplayCard ? 1 : 0)
        + L"|" + std::to_wstring(m_state.showAudioMixerInPanel ? 1 : 0)
        + L"|" + st.activeThemeId
        + L"|" + std::to_wstring(static_cast<int>(st.activeAppearance))
        + L"|" + (st.liveSwitchingEnabled ? L"1" : L"0")
        + L"|" + st.pendingThemeId
        + L"|" + (st.isPreparing ? L"1" : L"0")
        + L"|" + (st.isWaitingSafePoint ? L"1" : L"0")
        + L"|" + st.lastError
        + L"|" + st.startupFallbackNotice
        + L"|" + (st.canRestoreDefault ? L"1" : L"0")
        + L"|" + (st.previewState.isOpen ? L"1" : L"0")
        + L"|" + st.previewState.themeId
        + L"|" + std::to_wstring(static_cast<int>(st.previewState.mode));
}
