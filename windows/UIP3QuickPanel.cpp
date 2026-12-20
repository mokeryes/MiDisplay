#include "pch.h"
#include "UIP3QuickPanel.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cstdlib>
#include <limits>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "Config.h"
#include "LiquidGlass.h"
#include "Log.h"
#include "TransferCapsuleHud.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace
{
    constexpr double kQuickPanelWidthDip = 376.0;
    constexpr double kQuickPanelDefaultMaxHeightDip = 720.0;
    constexpr double kQuickPanelMarginDip = 8.0;

    bool DebugNoAutoHide()
    {
        wchar_t value[8]{};
        DWORD length = GetEnvironmentVariableW(L"MIDISPLAY_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        if (length > 0 && value[0] == L'1') return true;
        length = GetEnvironmentVariableW(L"MONITORSWITCH_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        return length > 0 && value[0] == L'1';
    }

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

    std::string QuickTabIdUtf8(UIP3Shell::QuickTab tab)
    {
        return Util::WideToUtf8(UIP3Shell::QuickTabId(tab));
    }

    UIP3Shell::QuickTab ParseQuickTabUtf8(std::string const& id) noexcept
    {
        if (id == "synergy") return UIP3Shell::QuickTab::Synergy;
        if (id == "audio")   return UIP3Shell::QuickTab::Audio;
        return UIP3Shell::QuickTab::Screen;
    }

    constexpr int kSmartSourceIds[4] = { 29, 23, 24, 30 };

    wchar_t const* SmartSourceName(int index) noexcept
    {
        switch (index)
        {
        case 0: return L"DP";
        case 1: return L"HDMI 1";
        case 2: return L"HDMI 2";
        case 3: return L"USB-C";
        }
        return L"";
    }

    std::wstring TierLabel(TrayProtocol::DisplayControlTier tier)
    {
        switch (tier)
        {
        case TrayProtocol::DisplayControlTier::Tier0BuiltinWmi:     return L"内置屏 WMI";
        case TrayProtocol::DisplayControlTier::Tier1Smart:          return L"智能显示器";
        case TrayProtocol::DisplayControlTier::Tier2Ddc:            return L"DDC/CI";
        case TrayProtocol::DisplayControlTier::Tier3SoftwareGamma:  return L"软件 Gamma";
        case TrayProtocol::DisplayControlTier::Tier4AlphaOverlay:   return L"Alpha 遮罩";
        }
        return L"DDC/CI";
    }

    std::wstring TransportLabel(TrayProtocol::TransportChannel channel)
    {
        switch (channel)
        {
        case TrayProtocol::TransportChannel::Bluetooth:     return L"蓝牙";
        case TrayProtocol::TransportChannel::Adb:           return L"无线 ADB";
        case TrayProtocol::TransportChannel::Ddc:           return L"DDC/CI";
        case TrayProtocol::TransportChannel::SoftwareGamma: return L"软件 Gamma";
        case TrayProtocol::TransportChannel::BuiltinWmi:    return L"内置 WMI";
        case TrayProtocol::TransportChannel::AlphaOverlay:  return L"Alpha 遮罩";
        case TrayProtocol::TransportChannel::None:          break;
        }
        return L"未连接";
    }

    std::wstring DescribeOfflineReason(UIP3Shell::OfflineReason reason)
    {
        switch (reason)
        {
        case UIP3Shell::OfflineReason::SoftDisconnected:
            return L"显示器处于软断开状态，可一键恢复拓扑输出。";
        case UIP3Shell::OfflineReason::BrightnessScreenOff:
            return L"显示器处于软件熄屏状态，调节亮度或唤醒后即可恢复。";
        case UIP3Shell::OfflineReason::SwitchedToPeerHost:
            return L"外接屏当前输入源位于协同主机，可通过中继切回本机。";
        case UIP3Shell::OfflineReason::PeerOccupiedAutoYield:
            return L"外接屏已自动让渡给对端主机，切回输入源后自动恢复。";
        case UIP3Shell::OfflineReason::Unknown:
            return L"外接显示器暂不可达，请检查连接或刷新状态。";
        case UIP3Shell::OfflineReason::None:
        default:
            return L"尚未检测到可用显示器，请在控制中心检查配置或刷新状态。";
        }
    }
}

UIP3QuickPanel::UIP3QuickPanel(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    UIP3Shell::QuickPanelSession& session,
    UIP3Shell::BrightnessFlowController& brightnessFlow,
    Callbacks callbacks)
    : m_state(state)
    , m_themeRuntime(themeRuntime)
    , m_session(session)
    , m_brightnessFlow(brightnessFlow)
    , m_callbacks(std::move(callbacks))
    , m_panelWidthDip(kQuickPanelWidthDip)
{
    m_window = Window();
    m_window.Title(L"MiDisplay");
    m_appWindow = m_window.AppWindow();
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    Ui::ApplyAppWindowIcon(m_hwnd);

    SetupWindow();
    BuildUi();
    ApplyThemeVisuals();
    ResizeToFitContent();
}

UIP3QuickPanel::~UIP3QuickPanel()
{
    if (m_alive) *m_alive = false;
    try
    {
        m_audioDeck.reset();
    }
    catch (...) {}
    try
    {
        if (m_root && m_previewKeyDownToken.value)
        {
            m_root.PreviewKeyDown(m_previewKeyDownToken);
            m_previewKeyDownToken = {};
        }
        if (m_root && m_actualThemeChangedToken.value)
        {
            m_root.ActualThemeChanged(m_actualThemeChangedToken);
            m_actualThemeChangedToken = {};
        }
        if (m_window && m_activatedToken.value)
        {
            m_window.Activated(m_activatedToken);
            m_activatedToken = {};
        }
        if (m_appWindow && m_closingToken.value)
        {
            m_appWindow.Closing(m_closingToken);
            m_closingToken = {};
        }
    }
    catch (...) {}

    if (m_hwnd)
    {
        RemoveWindowSubclass(m_hwnd, &UIP3QuickPanel::FrameSubclassProc, 1);
        m_hwnd = nullptr;
    }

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
}

LRESULT CALLBACK UIP3QuickPanel::FrameSubclassProc(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (message == WM_NCCALCSIZE) return 0;
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(window, &UIP3QuickPanel::FrameSubclassProc, subclassId);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

void UIP3QuickPanel::SetupWindow()
{
    if (!m_appWindow || !m_hwnd) return;

    if (auto presenter = m_appWindow.Presenter().try_as<OverlappedPresenter>())
    {
        presenter.SetBorderAndTitleBar(false, false);
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(false);
        presenter.IsAlwaysOnTop(true);
    }

    LONG_PTR exStyle = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
    if (DebugNoAutoHide())
    {
        exStyle = (exStyle | WS_EX_APPWINDOW) & ~WS_EX_TOOLWINDOW;
    }
    else
    {
        exStyle = (exStyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    }
    SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle);

    check_bool(SetWindowSubclass(m_hwnd, &UIP3QuickPanel::FrameSubclassProc, 1, 0));
    check_bool(SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED));

    DWORD corner = DWMWCP_ROUND;
    m_dwmCorners = SUCCEEDED(DwmSetWindowAttribute(
        m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner)));
    COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

    m_closingToken = m_appWindow.Closing([this, alive = m_alive](auto const&, AppWindowClosingEventArgs const& args) {
        if (!alive || !*alive) return;
        args.Cancel(true);
        HidePanel();
    });
    m_activatedToken = m_window.Activated([this, alive = m_alive](auto const&, WindowActivatedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.WindowActivationState() == WindowActivationState::Deactivated && !DebugNoAutoHide())
        {
            HidePanel();
        }
    });
}

void UIP3QuickPanel::BuildUi()
{
    auto const& snap = m_themeRuntime.Snapshot();
    auto const palette = m_themeRuntime.Palette();

    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    // Level 0: Air backdrop
    m_airBackdrop = LiquidGlass::CreateAirBackdrop(palette, false);
    m_root.Children().Append(m_airBackdrop);

    m_chromeGrid = Grid();
    m_chromeGrid.Width(m_panelWidthDip);
    AddRow(m_chromeGrid, GridUnitType::Auto, 0.0);
    AddRow(m_chromeGrid, GridUnitType::Star, 1.0);
    AddRow(m_chromeGrid, GridUnitType::Auto, 0.0);

    // =========================================================================
    // Row 0: Shell-03 Header + Fixed 3-Tab Bar
    // =========================================================================
    m_headerStack = StackPanel();
    m_headerStack.Orientation(Orientation::Vertical);
    m_headerStack.Spacing(14.0);
    m_headerStack.Padding(UIThemeWin::ToThickness(16.0, 16.0, 16.0, 12.0));
    Grid::SetRow(m_headerStack, 0);

    Grid topBar;
    AddCol(topBar, GridUnitType::Star, 1.0);
    AddCol(topBar, GridUnitType::Auto, 0.0);
    topBar.ColumnSpacing(8.0);

    m_titleText = TextBlock();
    m_titleText.Text(L"MiDisplay");
    m_titleText.VerticalAlignment(VerticalAlignment::Center);
    m_titleText.MaxLines(1);
    m_titleText.TextTrimming(TextTrimming::CharacterEllipsis);
    topBar.Children().Append(m_titleText);

    StackPanel actionRow;
    actionRow.Orientation(Orientation::Horizontal);
    actionRow.Spacing(4.0);
    actionRow.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(actionRow, 1);

    UIBase::Base02ButtonOptions refreshOpts{};
    refreshOpts.label = L"刷新";
    refreshOpts.leadingGlyph = L"\uE72C";
    refreshOpts.iconOnly = true;
    refreshOpts.minHeight = 36.0;
    refreshOpts.accessibleName = L"刷新状态";
    refreshOpts.tooltip = L"刷新设备与显示状态";
    refreshOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Refresh });
        }
    };
    m_refreshBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(refreshOpts)));
    actionRow.Children().Append(m_refreshBtn->Root());

    UIBase::Base02ButtonOptions ccOpts{};
    ccOpts.label = L"控制中心";
    ccOpts.leadingGlyph = L"\uE713";
    ccOpts.iconOnly = true;
    ccOpts.minHeight = 36.0;
    ccOpts.accessibleName = L"打开控制中心";
    ccOpts.tooltip = L"打开 MiDisplay 控制中心";
    ccOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        HidePanel();
        if (m_callbacks.openControlCenter)
        {
            m_callbacks.openControlCenter();
        }
    };
    m_controlCenterBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(ccOpts)));
    actionRow.Children().Append(m_controlCenterBtn->Root());

    topBar.Children().Append(actionRow);
    m_headerStack.Children().Append(topBar);

    // Fixed 3-Tab Bar: 屏幕 / 协同 / 音频
    UIBase::Base05OptionGroupOptions tabOpts{};
    tabOpts.selectionMode = UIBase::Base05SelectionMode::Single;
    tabOpts.accessibleName = L"快捷面板页签";
    tabOpts.equalWidths = true;
    for (auto tab : UIP3Shell::kAllQuickTabs)
    {
        UIBase::Base05OptionItem item{};
        item.id = QuickTabIdUtf8(tab);
        switch (tab)
        {
        case UIP3Shell::QuickTab::Screen: item.glyph = L"\uE7F4"; break;
        case UIP3Shell::QuickTab::Synergy: item.glyph = L"\uE8AB"; break;
        case UIP3Shell::QuickTab::Audio: item.glyph = L"\uE767"; break;
        }
        item.label = std::wstring(UIP3Shell::QuickTabTitle(tab));
        item.enabled = true;
        item.accessibleName = item.label + L"页签";
        tabOpts.items.push_back(std::move(item));
    }
    tabOpts.selectedIds = { QuickTabIdUtf8(m_session.ActiveTab()) };
    tabOpts.onSelectionRequested = [this, alive = m_alive](std::string const& id, bool desired) {
        if (!alive || !*alive) return;
        if (!desired) return;
        if (m_session.SelectTab(ParseQuickTabUtf8(id)))
        {
            if (m_scrollViewer)
            {
                auto const top = winrt::box_value(0.0).as<winrt::Windows::Foundation::IReference<double>>();
                m_scrollViewer.ChangeView(nullptr, top, nullptr, true);
            }
            SyncTabSelectionVisual();
            RebuildActiveTabContent(true);
            ResizeToFitContent();
            PositionPanel();
        }
    };
    m_tabBar = std::make_unique<UIBase::Base05OptionGroup>(
        UIBase::CreateBase05OptionGroup(snap, std::move(tabOpts)));
    m_tabBar->Root().HorizontalAlignment(HorizontalAlignment::Stretch);
    m_headerStack.Children().Append(m_tabBar->Root());

    m_chromeGrid.Children().Append(m_headerStack);

    // =========================================================================
    // Row 1: ScrollViewer body (always clamped so Footer stays visible per E09)
    // =========================================================================
    m_scrollViewer = ScrollViewer();
    m_scrollViewer.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    m_scrollViewer.HorizontalScrollMode(ScrollMode::Disabled);
    m_scrollViewer.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    m_scrollViewer.VerticalScrollMode(ScrollMode::Auto);
    Grid::SetRow(m_scrollViewer, 1);

    m_bodyStack = StackPanel();
    m_bodyStack.Orientation(Orientation::Vertical);
    m_bodyStack.Spacing(12.0);
    m_bodyStack.Padding(UIThemeWin::ToThickness(16.0, 2.0, 16.0, 12.0));

    // Pre-build persistent Screen Tab container (keeps Base-06 slider alive during drag)
    m_screenTabHost = StackPanel();
    m_screenTabHost.Orientation(Orientation::Vertical);
    m_screenTabHost.Spacing(12.0);
    BuildScreenTab();

    m_synergyTabHost = StackPanel();
    m_synergyTabHost.Orientation(Orientation::Vertical);
    m_synergyTabHost.Spacing(12.0);
    m_synergyTabHost.Visibility(Visibility::Collapsed);

    m_audioTabHost = StackPanel();
    m_audioTabHost.Orientation(Orientation::Vertical);
    m_audioTabHost.Spacing(12.0);
    m_audioTabHost.Visibility(Visibility::Collapsed);

    m_bodyStack.Children().Append(m_screenTabHost);
    m_bodyStack.Children().Append(m_synergyTabHost);
    m_bodyStack.Children().Append(m_audioTabHost);

    m_scrollViewer.Content(m_bodyStack);
    m_chromeGrid.Children().Append(m_scrollViewer);

    // =========================================================================
    // Row 2: Pinned Footer (Calibration + Quit MiDisplay, E10)
    // =========================================================================
    m_footerBorder = Border();
    m_footerBorder.Padding(UIThemeWin::ToThickness(16.0, 8.0, 16.0, 12.0));
    Grid::SetRow(m_footerBorder, 2);

    StackPanel footerOuter;
    footerOuter.Orientation(Orientation::Vertical);
    footerOuter.Spacing(8.0);

    m_footerDivider = Border();
    m_footerDivider.Height(1.0);
    m_footerDivider.HorizontalAlignment(HorizontalAlignment::Stretch);
    footerOuter.Children().Append(m_footerDivider);

    Grid footerRow;
    AddCol(footerRow, GridUnitType::Auto, 0.0);
    AddCol(footerRow, GridUnitType::Star, 1.0);
    AddCol(footerRow, GridUnitType::Auto, 0.0);
    footerRow.ColumnSpacing(8.0);

    UIBase::Base02ButtonOptions calOpts{};
    calOpts.label = L"校准屏幕";
    calOpts.leadingGlyph = L"\uE7FB";
    calOpts.variant = UIBase::Base02Variant::Outlined;
    calOpts.minHeight = 30.0;
    calOpts.accessibleName = L"开始或退出实屏校准";
    calOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (!m_callbacks.postCommand) return;
        // Re-check shared CalibrationEntryState on click (never rely solely on button enabled state).
        bool const localActive = m_state.screenCalibrationActive && m_state.screenCalibrationIsInitiator;
        bool const peerActive = m_state.screenCalibrationActive && !m_state.screenCalibrationIsInitiator;
        auto const entry = UIP4DisplayLayout::CalibrationEntryState::Resolve(
            TotalActiveDisplayCount(), localActive, peerActive);
        if (entry.canFinish())
        {
            m_callbacks.postCommand(TrayProtocol::Command::SetScreenCalibration, 0);
        }
        else if (entry.canStart())
        {
            m_callbacks.postCommand(TrayProtocol::Command::SetScreenCalibration, 1);
        }
    };
    m_calibrationBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(calOpts)));
    Grid::SetColumn(m_calibrationBtn->Root(), 0);
    footerRow.Children().Append(m_calibrationBtn->Root());

    UIBase::Base02ButtonOptions quitOpts{};
    quitOpts.label = L"退出 MiDisplay";
    quitOpts.leadingGlyph = L"\uE7E8";
    quitOpts.variant = UIBase::Base02Variant::Destructive;
    quitOpts.minHeight = 30.0;
    quitOpts.accessibleName = L"退出 MiDisplay";
    quitOpts.tooltip = L"安全恢复屏幕状态并退出 MiDisplay";
    quitOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        HidePanel();
        if (m_callbacks.requestExit)
        {
            m_callbacks.requestExit();
        }
    };
    m_quitBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(quitOpts)));
    Grid::SetColumn(m_quitBtn->Root(), 2);
    footerRow.Children().Append(m_quitBtn->Root());

    footerOuter.Children().Append(footerRow);
    m_footerBorder.Child(footerOuter);
    m_chromeGrid.Children().Append(m_footerBorder);

    m_root.Children().Append(m_chromeGrid);

    m_actualThemeChangedToken = m_root.ActualThemeChanged([this, alive = m_alive](auto const&, auto const&) {
        if (!alive || !*alive) return;
        if (m_themeRuntime.RefreshEnvironment())
        {
            m_themeRuntime.NotifyThemeObservers();
        }
    });

    // INTERACTION.md §3.2 Esc priority: Calibration -> Active Drag -> Dismiss Quick Panel (never quits app)
    m_previewKeyDownToken = m_root.PreviewKeyDown([this, alive = m_alive](auto const&, KeyRoutedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.Key() != winrt::Windows::System::VirtualKey::Escape) return;

        UIP3Shell::EscContext ctx{};
        ctx.calibrationActive = m_state.screenCalibrationActive;
        ctx.inAppTransientActive = m_brightnessFlow.IsDragging()
            || (m_audioDeck && m_audioDeck->HasActiveInteraction());
        ctx.quickPanelOrContextMenuOpen = IsVisible();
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
            CancelActiveBrightnessDrag();
            if (m_audioDeck) m_audioDeck->CancelActiveInteractions();
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::DismissQuickPanelOrContextMenu:
            HidePanel();
            args.Handled(true);
            break;
        default:
            break;
        }
    });

    m_window.Content(m_root);
}

void UIP3QuickPanel::BuildScreenTab()
{
    auto const& snap = m_themeRuntime.Snapshot();

    // 1. Display-01 selector container + Detail button row
    Grid selectorRow;
    AddCol(selectorRow, GridUnitType::Star, 1.0);
    AddCol(selectorRow, GridUnitType::Auto, 0.0);
    selectorRow.ColumnSpacing(8.0);

    m_selectorHost = Border();
    m_selectorHost.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_selectorHost, 0);
    selectorRow.Children().Append(m_selectorHost);

    UIBase::Base02ButtonOptions detailOpts{};
    detailOpts.label = L"详情";
    detailOpts.variant = UIBase::Base02Variant::Outlined;
    detailOpts.minHeight = 30.0;
    detailOpts.accessibleName = L"打开当前显示器详情";
    detailOpts.tooltip = L"在控制中心查看显示器亮度与详细控制";
    detailOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        UITransition::Route route{ UITransition::Page::Display, m_summary.selected, L"brightness" };
        HidePanel();
        if (m_callbacks.openControlCenterRoute)
        {
            m_callbacks.openControlCenterRoute(route, true);
        }
    };
    m_detailBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(detailOpts)));
    Grid::SetColumn(m_detailBtn->Root(), 1);
    selectorRow.Children().Append(m_detailBtn->Root());
    m_screenTabHost.Children().Append(selectorRow);

    // 1b. Display-01 status badge (transport / tier / online) + D21 connection / repair notice host
    {
        UIBase::Base09ReadoutOptions statusOpts{};
        statusOpts.compact = true;
        statusOpts.label = L"连接状态";
        statusOpts.value = L"—";
        statusOpts.credibility = UIBase::Base09Credibility::Unknown;
        m_statusReadout = UIBase::CreateBase09StatusReadout(snap, std::move(statusOpts));
        m_screenTabHost.Children().Append(m_statusReadout->Root());

        m_repairHost = Border();
        m_repairHost.Visibility(Visibility::Collapsed);
        m_screenTabHost.Children().Append(m_repairHost);
    }

    // 2. Display-02 Brightness card (Base-01 + Base-06 + Base-10 inline notice host)
    StackPanel brightnessBody;
    brightnessBody.Orientation(Orientation::Vertical);
    brightnessBody.Spacing(10.0);

    m_brightnessSlider = UIBase::Base06RangeSliderControl(snap, 1.0, 100.0, 1.0, L"%", false);
    m_brightnessSlider.SetWheelEnabled(true);
    m_brightnessSlider.SetAccessibleName(L"显示器，亮度");
    m_brightnessSlider.SyncUnknown(false);

    UIBase::Base06Callbacks sliderCbs{};
    sliderCbs.onBegin = [this, alive = m_alive](double /*value*/) {
        if (!alive || !*alive) return;
        std::wstring const targetId = m_summary.selected;
        if (targetId.empty()) return;
        if (m_brightnessFlow.BeginDrag(targetId, m_summary, m_revision))
        {
            m_hotplugNoticeText.clear();
            m_themeRuntime.BeginInteraction();
            if (!targetId.starts_with(L"builtin:") && m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::BeginBacklightDrag, 0);
            }
            RefreshHotplugOrStateNotice();
        }
    };
    sliderCbs.onPreview = [this, alive = m_alive](double value) {
        if (!alive || !*alive) return;
        int const intVal = static_cast<int>(std::lround(value));
        auto const cmd = m_brightnessFlow.Preview(intVal, m_summary);
        if (cmd.has_value())
        {
            if (m_callbacks.previewBrightness)
            {
                m_callbacks.previewBrightness(cmd->targetId, cmd->value);
            }
        }
        else if (!m_brightnessFlow.IsDragging())
        {
            m_themeRuntime.EndInteraction();
            if (m_brightnessFlow.LastEndReason() == UIP3Shell::DragEndReason::TargetReplaced ||
                m_brightnessFlow.LastEndReason() == UIP3Shell::DragEndReason::TargetUnavailable)
            {
                m_hotplugNoticeText = L"目标显示器在拖动期间已断开或变更，操作已安全取消。";
            }
            SyncBrightnessSliderFromFlow(true);
            RefreshHotplugOrStateNotice();
        }
    };
    sliderCbs.onCommit = [this, alive = m_alive](double value, UIBase::Base06CommitReason reason) {
        if (!alive || !*alive) return;
        int const intVal = static_cast<int>(std::lround(value));
        if (reason == UIBase::Base06CommitReason::Keyboard ||
            reason == UIBase::Base06CommitReason::Wheel)
        {
            bool const wasDragging = m_brightnessFlow.IsDragging();
            std::wstring const targetId = m_summary.selected;
            if (!wasDragging)
            {
                if (!m_brightnessFlow.BeginDrag(targetId, m_summary, m_revision))
                {
                    SyncBrightnessSliderFromFlow(true);
                    return;
                }
            }
            auto const cmd = m_brightnessFlow.Commit(
                intVal, UIP3Shell::DragEndReason::KeyboardCommitted, m_summary);
            if (wasDragging) m_themeRuntime.EndInteraction();
            if (cmd.has_value() && m_callbacks.dispatchUI)
            {
                m_callbacks.dispatchUI({
                    UITransition::Kind::Brightness,
                    { UITransition::Page::Display, cmd->targetId },
                    cmd->value
                });
            }
            SyncBrightnessSliderFromFlow(false);
            return;
        }

        m_themeRuntime.EndInteraction();
        UIP3Shell::DragEndReason const flowReason =
            (reason == UIBase::Base06CommitReason::DragEnd)
                ? UIP3Shell::DragEndReason::PointerReleased
                : (reason == UIBase::Base06CommitReason::CaptureLost
                    ? UIP3Shell::DragEndReason::CaptureLost
                    : UIP3Shell::DragEndReason::Cancelled);
        auto const cmd = m_brightnessFlow.Commit(intVal, flowReason, m_summary);
        if (cmd.has_value() && m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({
                UITransition::Kind::Brightness,
                { UITransition::Page::Display, cmd->targetId },
                cmd->value
            });
        }
        else if (m_brightnessFlow.LastEndReason() == UIP3Shell::DragEndReason::TargetReplaced ||
                 m_brightnessFlow.LastEndReason() == UIP3Shell::DragEndReason::TargetUnavailable)
        {
            m_hotplugNoticeText = L"目标显示器在拖动期间已变更，未执行误写入。";
        }
        SyncBrightnessSliderFromFlow(false);
        RefreshHotplugOrStateNotice();
    };
    sliderCbs.onCancel = [this, alive = m_alive](UIBase::Base06CommitReason reason) {
        if (!alive || !*alive) return;
        m_themeRuntime.EndInteraction();
        m_brightnessFlow.CancelDrag(
            reason == UIBase::Base06CommitReason::CaptureLost
                ? UIP3Shell::DragEndReason::CaptureLost
                : UIP3Shell::DragEndReason::Cancelled);
        SyncBrightnessSliderFromFlow(true);
    };
    m_brightnessSlider.SetCallbacks(std::move(sliderCbs));
    brightnessBody.Children().Append(m_brightnessSlider.Root());

    m_brightnessNoticeHost = Border();
    m_brightnessNoticeHost.Visibility(Visibility::Collapsed);
    brightnessBody.Children().Append(m_brightnessNoticeHost);

    UIBase::Base01GroupOptions brightGroupOpts{};
    brightGroupOpts.compact = true;
    brightGroupOpts.title = L"屏幕亮度";
    brightGroupOpts.accessibleName = L"亮度控制分组";
    m_brightnessGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, brightnessBody, std::move(brightGroupOpts)));
    m_screenTabHost.Children().Append(m_brightnessGroup->Root());

    // 2b. P4a M1 modules: Built-in card / Adjustments / Picture / Input / Recovery
    BuildM1Modules();

    // 3. E06 Guidance container (Builtin-only / All-offline recovery / No displays)
    m_guidanceHost = Border();
    m_guidanceHost.Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_guidanceHost);
}

void UIP3QuickPanel::BuildSynergyTab()
{
    namespace P4 = UIP4LinkKvmTransfer;
    namespace TP = TrayProtocol;

    auto const& snap = m_themeRuntime.Snapshot();
    m_synergyTabHost.Children().Clear();
    m_summaryGroups.clear();
    m_summaryButtons.clear();
    m_summaryRows.clear();
    m_summaryToggles.clear();
    m_summaryReadouts.clear();
    m_summaryNotices.clear();
    m_summaryProgress.clear();

    // Reconcile local reclaim hint on peer change / disconnect / session re-open
    std::wstring const liveHostId = P4::Detail::Utf8BufferToWide(m_state.peerHostId);
    if (!m_state.peerControlConnected || liveHostId != m_synergyLastPeerHostId)
    {
        m_synergyReclaimedHint = false;
        m_synergyLastPeerHostId = liveHostId;
    }
    else if (!m_synergyWasCrossing && m_state.kvmCrossingActive)
    {
        m_synergyReclaimedHint = false;
    }
    m_synergyWasCrossing = m_state.kvmCrossingActive;

    // 1. Peer-02: Inbound pending trust prompt (prompt + jump to Page::Peer ONLY, never approves here)
    //    + Current connection summary (including subtle mouse polling rate readout).
    {
        StackPanel peerBody;
        peerBody.Orientation(Orientation::Vertical);
        peerBody.Spacing(8.0);

        if (m_state.hasPendingTrust)
        {
            std::wstring reqName = UITransition::Text(m_state.pendingTrustHostName);
            if (reqName.empty()) reqName = P4::Detail::Utf8BufferToWide(m_state.pendingTrustHostId);
            UIBase::Base10NoticeOptions trustNote{};
            trustNote.kind = UIBase::Base10NoticeKind::Restricted;
            trustNote.title = L"\u5F85\u5BA1\u6279\u8FDE\u63A5\u8BF7\u6C42\uFF1A" + reqName;
            trustNote.reason = L"\u8BF7\u524D\u5F80\u63A7\u5236\u4E2D\u5FC3\u300C\u8BBE\u5907\u4E0E\u8FDE\u63A5\u300D\u9875\u663E\u5F0F\u5141\u8BB8\u6216\u62D2\u7EDD\u3002";
            trustNote.actionLabel = L"\u524D\u5F80\u5BA1\u6279";
            trustNote.onAction = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                HidePanel();
                if (m_callbacks.openControlCenterRoute)
                {
                    m_callbacks.openControlCenterRoute({ UITransition::Page::Peer }, true);
                }
            };
            m_summaryNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(trustNote)));
            peerBody.Children().Append(m_summaryNotices.back().Root());
        }

        auto const dir = P4::ProjectPeerDirectory(m_state);
        auto const* activePeer = dir.ActivePeer();
        std::wstring peerVal = L"\u5355\u673A\u6A21\u5F0F";
        std::wstring peerReason;
        UITheme::SemanticTone peerTone = UITheme::SemanticTone::Neutral;
        if (activePeer)
        {
            std::wstring const hName = activePeer->hostName.empty() ? activePeer->hostId : activePeer->hostName;
            if (activePeer->state == P4::PeerNodeState::Connected)
            {
                peerVal = hName.empty() ? L"\u5DF2\u8FDE\u63A5" : hName;
                peerTone = activePeer->isHighLatencyWarning
                    ? UITheme::SemanticTone::Warning
                    : UITheme::SemanticTone::Positive;
                peerReason = P4::Detail::FormatTransportPairLabel(
                    m_state.peerLocalTransport, m_state.peerRemoteTransport, activePeer->isLinkLocal);
                if (activePeer->rttMs.has_value())
                {
                    peerReason += L" \u00B7 RTT " + std::to_wstring(*activePeer->rttMs) + L" ms";
                }
                if (activePeer->mousePollingRateHz.has_value())
                {
                    peerReason += L" \u00B7 \u56DE\u62A5\u7387 " + std::to_wstring(*activePeer->mousePollingRateHz) + L" Hz";
                }
            }
            else if (activePeer->state == P4::PeerNodeState::Connecting || activePeer->state == P4::PeerNodeState::Reconnecting)
            {
                peerVal = L"\u8FDE\u63A5\u4E2D";
                peerReason = hName;
                peerTone = UITheme::SemanticTone::Warning;
            }
            else
            {
                peerVal = L"\u5DF2\u914D\u5BF9\u672A\u8FDE\u63A5";
                peerReason = hName;
            }
        }
        UIBase::Base09ReadoutOptions peerOpts{};
        peerOpts.compact = true;
        peerOpts.label = L"\u5F53\u524D\u534F\u540C\u8FDE\u63A5";
        peerOpts.value = peerVal;
        peerOpts.reason = peerReason;
        peerOpts.tone = peerTone;
        m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(peerOpts)));
        peerBody.Children().Append(m_summaryReadouts.back().Root());

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.compact = true;
        grpOpts.title = L"\u8BBE\u5907\u4E0E\u8FDE\u63A5";
        m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, peerBody, std::move(grpOpts)));
        m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
    }

    // 2. Peer-04: Cross-screen KVM session status & Start/Stop / Lock / Reclaim controls
    {
        bool const isReclaimed = m_callbacks.getKvmEmergencyReclaimed
            ? m_callbacks.getKvmEmergencyReclaimed()
            : m_synergyReclaimedHint;
        auto const mode = P4::ResolveKvmSessionMode(m_state, isReclaimed);
        StackPanel kvmBody;
        kvmBody.Orientation(Orientation::Vertical);
        kvmBody.Spacing(8.0);

        std::wstring kvmVal;
        UITheme::SemanticTone kvmTone = UITheme::SemanticTone::Neutral;
        switch (mode)
        {
        case P4::KvmSessionMode::NoPeer:              kvmVal = L"\u65E0\u5BF9\u7AEF\u4E3B\u673A"; break;
        case P4::KvmSessionMode::Disabled:            kvmVal = L"\u4F1A\u8BDD\u5DF2\u5173\u95ED"; break;
        case P4::KvmSessionMode::Open:                kvmVal = L"\u5DF2\u5F00\u542F\u5F00\u653E"; kvmTone = UITheme::SemanticTone::Positive; break;
        case P4::KvmSessionMode::LockedCurrentScreen: kvmVal = L"\u5DF2\u9501\u5B9A\u5F53\u524D\u5C4F"; kvmTone = UITheme::SemanticTone::Warning; break;
        case P4::KvmSessionMode::Reclaimed:           kvmVal = L"\u5DF2\u7D27\u6025\u6536\u56DE"; kvmTone = UITheme::SemanticTone::Warning; break;
        }
        UIBase::Base09ReadoutOptions kvmOpts{};
        kvmOpts.compact = true;
        kvmOpts.label = L"\u8DE8\u5C4F\u952E\u9F20";
        kvmOpts.value = kvmVal;
        kvmOpts.tone = kvmTone;
        m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(kvmOpts)));
        kvmBody.Children().Append(m_summaryReadouts.back().Root());

        bool const isActive = (mode == P4::KvmSessionMode::Open || mode == P4::KvmSessionMode::LockedCurrentScreen);
        bool const canLock = P4::CanToggleCursorLock(mode);
        bool const isLocked = (mode == P4::KvmSessionMode::LockedCurrentScreen);

        StackPanel kvmBtns;
        kvmBtns.Orientation(Orientation::Horizontal);
        kvmBtns.Spacing(6.0);

        UIBase::Base02ButtonOptions toggleBtn{};
        toggleBtn.label = (mode == P4::KvmSessionMode::Reclaimed)
            ? L"\u6062\u590D"
            : (isActive ? L"\u5173\u95ED" : L"\u5F00\u542F");
        toggleBtn.variant = isActive ? UIBase::Base02Variant::Standard : UIBase::Base02Variant::Prominent;
        toggleBtn.selected = isActive;
        toggleBtn.enabled = (mode != P4::KvmSessionMode::NoPeer);
        toggleBtn.minHeight = 30.0;
        toggleBtn.accessibleName = L"\u542F\u505C\u6216\u6062\u590D\u8DE8\u5C4F\u952E\u9F20";
        toggleBtn.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            m_synergyReclaimedHint = false;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TP::Command::ToggleKvmCrossing, 0);
        };
        m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(toggleBtn)));
        kvmBtns.Children().Append(m_summaryButtons.back().Root());

        UIBase::Base02ButtonOptions lockBtn{};
        lockBtn.label = isLocked ? L"\u89E3\u9501" : L"\u9501\u5B9A\u5F53\u524D\u5C4F";
        lockBtn.variant = UIBase::Base02Variant::Outlined;
        lockBtn.selected = isLocked;
        lockBtn.enabled = canLock;
        lockBtn.minHeight = 30.0;
        lockBtn.accessibleName = lockBtn.label;
        lockBtn.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TP::Command::ToggleSoftKvmCursorLock, 0);
        };
        m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(lockBtn)));
        kvmBtns.Children().Append(m_summaryButtons.back().Root());

        UIBase::Base02ButtonOptions reclaimBtn{};
        reclaimBtn.label = L"\u6536\u56DE";
        reclaimBtn.variant = UIBase::Base02Variant::Destructive;
        reclaimBtn.enabled = isActive;
        reclaimBtn.minHeight = 30.0;
        reclaimBtn.accessibleName = L"\u7D27\u6025\u6536\u56DE\u952E\u9F20\u63A7\u5236\u6743";
        reclaimBtn.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            m_synergyReclaimedHint = true;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TP::Command::ReclaimKvmCursor, 0);
            RebuildActiveTabContent(true);
        };
        m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(reclaimBtn)));
        kvmBtns.Children().Append(m_summaryButtons.back().Root());

        kvmBody.Children().Append(kvmBtns);

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.compact = true;
        grpOpts.title = L"\u952E\u9F20\u5171\u4EAB";
        m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, kvmBody, std::move(grpOpts)));
        m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
    }

    // 3. File-01: Single clipboard & file sharing toggle
    {
        auto const policy = P4::ProjectClipboardSharePolicy(m_state);
        m_summaryToggles.emplace_back(snap, policy.sharedEnabled, false);
        auto& toggle = m_summaryToggles.back();
        toggle.SetAccessibleName(L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6\u5171\u4EAB\u5F00\u5173");
        toggle.OnRequestedValue([this, alive = m_alive](bool desired) {
            if (!alive || !*alive) return;
            Config::SetClipboardSyncEnabled(desired);
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TP::Command::SetClipboardSyncEnabled, desired ? 1 : 0);
            }
        });

        UIBase::Base03RowOptions rowOpts{};
        rowOpts.title = L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6\u5171\u4EAB";
        rowOpts.summary = policy.scopeDescription;
        rowOpts.iconGlyph = L"\uE77F";
        rowOpts.mode = UIBase::Base03Mode::ReadOnly;
        rowOpts.trailingControl = toggle.Root();
        m_summaryRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.compact = true;
        grpOpts.title = L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6";
        m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, m_summaryRows.back().Root(), std::move(grpOpts)));
        m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
    }

    // 4. File-02: Armed remote file index strip (hidden when not armed)
    {
        auto const armed = P4::ArmedFileIndexModel::FromSnapshot(m_state);
        if (armed.isVisible)
        {
            StackPanel idxBody;
            idxBody.Orientation(Orientation::Vertical);
            idxBody.Spacing(8.0);

            std::wstring info = L"\u5171 " + std::to_wstring((std::max)(1, armed.itemCount)) + L" \u9879";
            if (armed.hasDirectories) info += L"\uFF08\u542B\u6587\u4EF6\u5939\uFF09";
            if (armed.knownBytes > 0u) info += L" \u00B7 " + TransferHud::FormatByteSizeW(armed.knownBytes);

            UIBase::Base09ReadoutOptions ro{};
            ro.compact = true;
            ro.label = L"\u5F85\u7C98\u8D34\u8FDC\u7AEF\u6587\u4EF6";
            ro.value = armed.displayName.empty() ? L"\u8FDC\u7AEF\u6587\u4EF6" : armed.displayName;
            ro.reason = info;
            ro.tone = UITheme::SemanticTone::Positive;
            m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            idxBody.Children().Append(m_summaryReadouts.back().Root());

            StackPanel btnRow;
            btnRow.Orientation(Orientation::Horizontal);
            btnRow.Spacing(6.0);

            UIBase::Base02ButtonOptions pasteBtn{};
            pasteBtn.label = L"\u7C98\u8D34\u81F3\u9ED8\u8BA4\u76EE\u5F55";
            pasteBtn.variant = UIBase::Base02Variant::Prominent;
            pasteBtn.minHeight = 30.0;
            pasteBtn.onClick = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                if (m_callbacks.postCommand) m_callbacks.postCommand(TP::Command::PasteRemoteFilesToDefault, 0);
            };
            m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(pasteBtn)));
            btnRow.Children().Append(m_summaryButtons.back().Root());

            UIBase::Base02ButtonOptions clearBtn{};
            clearBtn.label = L"\u6E05\u9664\u7D22\u5F15";
            clearBtn.variant = UIBase::Base02Variant::Outlined;
            clearBtn.minHeight = 30.0;
            clearBtn.onClick = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                if (m_callbacks.postCommand) m_callbacks.postCommand(TP::Command::DismissRemoteFileIndex, 0);
            };
            m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(clearBtn)));
            btnRow.Children().Append(m_summaryButtons.back().Root());
            idxBody.Children().Append(btnRow);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.compact = true;
            grpOpts.title = L"\u5F85\u7C98\u8D34\u6587\u4EF6\u7D22\u5F15";
            m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, idxBody, std::move(grpOpts)));
            m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
        }
    }

    // 5. File-05/06: Active parallel transfer task list (all per-task actions guarded via TransferActionGuard)
    {
        uint64_t const hostGen = m_callbacks.getTransferHostGeneration
            ? m_callbacks.getTransferHostGeneration()
            : 1u;
        auto const tasks = P4::ProjectTransferTasks(m_state, hostGen);
        auto const qSum = P4::BuildTransferQueueSummary(tasks, 3u);

        if (qSum.totalCount > 0u)
        {
            StackPanel txBody;
            txBody.Orientation(Orientation::Vertical);
            txBody.Spacing(8.0);

            std::wstring qLabel = L"\u4F20\u8F93\u4E2D";
            UITheme::SemanticTone qTone = UITheme::SemanticTone::Positive;
            if (qSum.state == P4::TransferQueueState::PausedOnly)
            {
                qLabel = L"\u5DF2\u6682\u505C";
                qTone = UITheme::SemanticTone::Warning;
            }
            else if (qSum.state == P4::TransferQueueState::Finished)
            {
                qLabel = L"\u5DF2\u7ED3\u675F";
                qTone = qSum.failedCount > 0u ? UITheme::SemanticTone::Error : UITheme::SemanticTone::Positive;
            }

            UIBase::Base09ReadoutOptions qRo{};
            qRo.compact = true;
            qRo.label = L"\u4F20\u8F93\u961F\u5217";
            qRo.value = qLabel;
            qRo.reason = L"\u5171 " + std::to_wstring(qSum.totalCount) + L" \u9879";
            qRo.tone = qTone;
            m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(qRo)));
            txBody.Children().Append(m_summaryReadouts.back().Root());

            for (auto const& task : qSum.visibleRows)
            {
                StackPanel itemBox;
                itemBox.Orientation(Orientation::Vertical);
                itemBox.Spacing(6.0);

                UIBase::Base11ProgressOptions progOpts{};
                progOpts.label = task.headline.empty() ? L"\u8DE8\u673A\u6587\u4EF6\u4F20\u8F93" : task.headline;
                switch (task.phase)
                {
                case P4::TransferPhase::Preparing: progOpts.stage = UIBase::Base11Stage::Indeterminate; break;
                case P4::TransferPhase::Running:
                    progOpts.stage = (task.totalBytes > 0u) ? UIBase::Base11Stage::Determinate : UIBase::Base11Stage::Indeterminate;
                    break;
                case P4::TransferPhase::Verifying: progOpts.stage = UIBase::Base11Stage::Verifying; break;
                case P4::TransferPhase::Paused:    progOpts.stage = UIBase::Base11Stage::Paused; break;
                case P4::TransferPhase::Completed: progOpts.stage = UIBase::Base11Stage::Completed; break;
                default:                           progOpts.stage = UIBase::Base11Stage::Failed; break;
                }
                if (task.totalBytes > 0u)
                {
                    progOpts.completed = static_cast<double>(task.bytesDone);
                    progOpts.total = static_cast<double>(task.totalBytes);
                }
                progOpts.detail = std::to_wstring(task.filesDone) + L"/" + std::to_wstring(task.totalFiles) + L" \u6587\u4EF6";
                m_summaryProgress.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(progOpts)));
                itemBox.Children().Append(m_summaryProgress.back().Root());

                StackPanel actRow;
                actRow.Orientation(Orientation::Horizontal);
                actRow.Spacing(6.0);

                uint32_t const slotId = task.slotId;
                std::wstring const peerId = task.peerHostId;
                uint64_t const gen = task.hostGeneration;

                if (task.CanPause())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u6682\u505C";
                    b.variant = UIBase::Base02Variant::Outlined;
                    b.minHeight = 26.0;
                    b.onClick = [this, alive = m_alive, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        if (m_callbacks.performTransferAction)
                        {
                            m_callbacks.performTransferAction(P4::TransferActionKind::Pause, slotId, peerId, gen);
                        }
                    };
                    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    actRow.Children().Append(m_summaryButtons.back().Root());
                }
                if (task.CanResume())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u7EE7\u7EED";
                    b.variant = UIBase::Base02Variant::Prominent;
                    b.minHeight = 26.0;
                    b.onClick = [this, alive = m_alive, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        if (m_callbacks.performTransferAction)
                        {
                            m_callbacks.performTransferAction(P4::TransferActionKind::Resume, slotId, peerId, gen);
                        }
                    };
                    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    actRow.Children().Append(m_summaryButtons.back().Root());
                }
                if (task.CanCancel())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u53D6\u6D88";
                    b.variant = UIBase::Base02Variant::Destructive;
                    b.minHeight = 26.0;
                    b.onClick = [this, alive = m_alive, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        if (m_callbacks.performTransferAction)
                        {
                            m_callbacks.performTransferAction(P4::TransferActionKind::Cancel, slotId, peerId, gen);
                        }
                    };
                    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    actRow.Children().Append(m_summaryButtons.back().Root());
                }
                if (task.CanRevealResult())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u5B9A\u4F4D";
                    b.variant = UIBase::Base02Variant::Standard;
                    b.minHeight = 26.0;
                    b.onClick = [this, alive = m_alive, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        if (m_callbacks.performTransferAction)
                        {
                            m_callbacks.performTransferAction(P4::TransferActionKind::RevealResult, slotId, peerId, gen);
                        }
                    };
                    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    actRow.Children().Append(m_summaryButtons.back().Root());
                }
                if (actRow.Children().Size() > 0)
                {
                    itemBox.Children().Append(actRow);
                }
                txBody.Children().Append(itemBox);
            }

            if (qSum.overflowCount > 0u)
            {
                UIBase::Base02ButtonOptions moreBtn{};
                moreBtn.label = L"\u67E5\u770B\u5168\u90E8 " + std::to_wstring(qSum.totalCount) + L" \u9879\u4F20\u8F93";
                moreBtn.variant = UIBase::Base02Variant::Outlined;
                moreBtn.minHeight = 28.0;
                moreBtn.onClick = [this, alive = m_alive] {
                    if (!alive || !*alive) return;
                    HidePanel();
                    if (m_callbacks.openControlCenterRoute)
                    {
                        m_callbacks.openControlCenterRoute({ UITransition::Page::Files }, true);
                    }
                };
                m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(moreBtn)));
                txBody.Children().Append(m_summaryButtons.back().Root());
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.compact = true;
            grpOpts.title = L"\u6D3B\u8DC3\u6587\u4EF6\u4F20\u8F93";
            m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, txBody, std::move(grpOpts)));
            m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
        }
    }

    // 6. Footer direct links to Page::Peer / Page::Kvm / Page::Files (+ Layout)
    {
        StackPanel linkBody;
        linkBody.Orientation(Orientation::Vertical);
        linkBody.Spacing(6.0);

        StackPanel primaryLinks;
        primaryLinks.Orientation(Orientation::Horizontal);
        primaryLinks.Spacing(6.0);

        auto addLinkBtn = [&](wchar_t const* label, UITransition::Page targetPage) {
            UIBase::Base02ButtonOptions opts{};
            opts.label = label;
            opts.variant = UIBase::Base02Variant::Outlined;
            opts.minHeight = 30.0;
            opts.accessibleName = label;
            opts.onClick = [this, alive = m_alive, targetPage] {
                if (!alive || !*alive) return;
                HidePanel();
                if (m_callbacks.openControlCenterRoute)
                {
                    m_callbacks.openControlCenterRoute({ targetPage }, true);
                }
            };
            m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(opts)));
            primaryLinks.Children().Append(m_summaryButtons.back().Root());
        };

        addLinkBtn(L"\u8BBE\u5907\u4E0E\u8FDE\u63A5", UITransition::Page::Peer);
        addLinkBtn(L"\u952E\u9F20\u5171\u4EAB", UITransition::Page::Kvm);
        addLinkBtn(L"\u6587\u4EF6\u4F20\u8F93", UITransition::Page::Files);
        linkBody.Children().Append(primaryLinks);

        UIBase::Base02ButtonOptions layoutOpts{};
        layoutOpts.label = L"\u6253\u5F00\u6392\u5217\u4E0E\u6821\u51C6";
        layoutOpts.leadingGlyph = L"\uE7FB";
        layoutOpts.variant = UIBase::Base02Variant::Standard;
        layoutOpts.minHeight = 30.0;
        layoutOpts.accessibleName = L"\u6253\u5F00\u6392\u5217\u4E0E\u6821\u51C6";
        layoutOpts.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            HidePanel();
            if (m_callbacks.openControlCenterRoute)
            {
                m_callbacks.openControlCenterRoute({ UITransition::Page::Layout }, true);
            }
        };
        m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(layoutOpts)));
        linkBody.Children().Append(m_summaryButtons.back().Root());

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.compact = true;
        grpOpts.title = L"\u63A7\u5236\u4E2D\u5FC3\u76F4\u8FBE";
        m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, linkBody, std::move(grpOpts)));
        m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
    }
}

void UIP3QuickPanel::BuildAudioTab()
{
    bool const audioEnabled = m_callbacks.isAudioBatchEnabled && m_callbacks.isAudioBatchEnabled();
    if (audioEnabled)
    {
        if (!m_audioDeck)
        {
            UIP4AudioDeckView::Callbacks dCbs{};
            dCbs.sendAudioCommand = m_callbacks.sendAudioCommand;
            dCbs.postCommand = m_callbacks.postCommand;
            dCbs.openPage = [this, alive = m_alive](UITransition::Page target) {
                if (!alive || !*alive) return;
                HidePanel();
                if (m_callbacks.openControlCenterRoute)
                {
                    m_callbacks.openControlCenterRoute({ target }, true);
                }
            };
            dCbs.onLayoutChanged = [this, alive = m_alive] {
                if (!alive || !*alive) return;
                ResizeToFitContent();
                PositionPanel();
            };
            m_audioDeck = std::make_unique<UIP4AudioDeckView>(
                m_state, m_themeRuntime, "quick-panel", /*compactMode=*/true, std::move(dCbs));
        }
        if (!m_audioDeckMounted)
        {
            m_audioTabHost.Children().Clear();
            m_audioTabHost.Children().Append(m_audioDeck->Root());
            m_audioDeckMounted = true;
        }
        m_audioDeck->Present(false);
        return;
    }

    auto const& snap = m_themeRuntime.Snapshot();
    m_audioDeckMounted = false;
    m_audioTabHost.Children().Clear();
    m_summaryGroups.clear();
    m_summaryButtons.clear();
    m_summaryRows.clear();
    m_summaryToggles.clear();
    m_summaryReadouts.clear();
    m_summaryNotices.clear();
    m_summaryProgress.clear();

    StackPanel content;
    content.Orientation(Orientation::Vertical);
    content.Spacing(10.0);

    std::wstring outName = UITransition::Text(m_state.audioOutputName);
    if (outName.empty()) outName = L"系统默认输出";

    UIBase::Base09ReadoutOptions outOpts{};
    outOpts.compact = true;
    outOpts.label = L"当前音频输出";
    outOpts.value = outName;
    outOpts.reason = L"已发现 " + std::to_wstring((std::max)(0, m_state.audioOutputCount)) + L" 个输出设备";
    outOpts.tone = (m_state.audioOutputCount > 0)
        ? UITheme::SemanticTone::Positive
        : UITheme::SemanticTone::Neutral;
    m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(outOpts)));
    content.Children().Append(m_summaryReadouts.back().Root());

    UIBase::Base09ReadoutOptions aecOpts{};
    aecOpts.compact = true;
    aecOpts.label = L"回声消除 (AEC)";
    aecOpts.value = m_state.autoSpeakerAecEnabled
        ? (m_state.aecCurrentlyActive ? L"已激活" : L"已启用（待机）")
        : L"已关闭";
    aecOpts.tone = m_state.aecCurrentlyActive
        ? UITheme::SemanticTone::Positive
        : UITheme::SemanticTone::Neutral;
    m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(aecOpts)));
    content.Children().Append(m_summaryReadouts.back().Root());

    UIBase::Base02ButtonOptions jumpOpts{};
    jumpOpts.label = L"在控制中心管理音频";
    jumpOpts.variant = UIBase::Base02Variant::Standard;
    jumpOpts.minHeight = 32.0;
    jumpOpts.accessibleName = L"打开音频设置";
    jumpOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        HidePanel();
        if (m_callbacks.openControlCenterRoute)
        {
            m_callbacks.openControlCenterRoute({ UITransition::Page::Audio }, true);
        }
    };
    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(jumpOpts)));
    content.Children().Append(m_summaryButtons.back().Root());

    UIBase::Base01GroupOptions grpOpts{};
    grpOpts.compact = true;
    grpOpts.title = L"音频协同摘要";
    grpOpts.subtitle = L"只读状态预览，路由与设备配置请在控制中心操作";
    m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, content, std::move(grpOpts)));
    m_audioTabHost.Children().Append(m_summaryGroups.back().Root());
}

void UIP3QuickPanel::ApplyThemeVisuals()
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

    if (m_airBackdrop)
    {
        LiquidGlass::ApplyAirBackdrop(m_airBackdrop, palette, false);
        UIThemeWin::ApplyWindowMaterial(m_window, m_airBackdrop, snap);
    }
    if (m_titleText)
    {
        UIThemeWin::ApplyFontSpec(m_titleText, snap.tokens.typeTitle, scale);
        m_titleText.FontSize((std::max)(18.0, 20.0 * scale));
        m_titleText.FontWeight(UIThemeWin::ToFontWeight(700));
        m_titleText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
    }
    if (m_footerDivider)
    {
        m_footerDivider.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
    }

    if (m_refreshBtn) m_refreshBtn->ApplySnapshot(snap);
    if (m_controlCenterBtn) m_controlCenterBtn->ApplySnapshot(snap);
    if (m_tabBar) m_tabBar->ApplySnapshot(snap);
    if (m_screenSelector) m_screenSelector->ApplySnapshot(snap);
    if (m_detailBtn) m_detailBtn->ApplySnapshot(snap);
    if (m_brightnessGroup) m_brightnessGroup->ApplySnapshot(snap);
    m_brightnessSlider.ApplySnapshot(snap);
    if (m_calibrationBtn) m_calibrationBtn->ApplySnapshot(snap);
    if (m_quitBtn) m_quitBtn->ApplySnapshot(snap);
    if (m_audioDeck) m_audioDeck->ApplyThemeVisuals();
    ApplyM1Theme();

    m_lastThemeSequence = snap.sequence;
}

void UIP3QuickPanel::SyncTabSelectionVisual()
{
    auto const tab = m_session.ActiveTab();
    if (m_tabBar)
    {
        m_tabBar->SetSelectedIds({ QuickTabIdUtf8(tab) });
    }
    if (m_screenTabHost)
    {
        m_screenTabHost.Visibility(tab == UIP3Shell::QuickTab::Screen ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_synergyTabHost)
    {
        m_synergyTabHost.Visibility(tab == UIP3Shell::QuickTab::Synergy ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_audioTabHost)
    {
        m_audioTabHost.Visibility(tab == UIP3Shell::QuickTab::Audio ? Visibility::Visible : Visibility::Collapsed);
    }
}

void UIP3QuickPanel::SyncBrightnessSliderFromFlow(bool forceResetDrag)
{
    auto const* selected = m_summary.Target(m_summary.selected);
    std::wstring const displayName = ActiveScreenDisplayName();
    m_brightnessSlider.SetAccessibleName(displayName + L"，亮度");

    if (!selected)
    {
        m_brightnessSlider.SetBounds(1.0, 100.0, 1.0, L"%");
        m_brightnessSlider.SyncUnsupported();
        return;
    }

    int const minVal = UITransition::MinimumBrightness(selected->id);
    m_brightnessSlider.SetBounds(static_cast<double>(minVal), 100.0, 1.0, L"%");

    // Preserve active drag without overwriting visual draft value on readback jitter.
    if (!forceResetDrag && m_brightnessFlow.IsDragging() && m_brightnessFlow.ShouldIgnoreReadback(selected->id))
    {
        return;
    }

    auto const avail = UIP3Shell::BrightnessFlowController::ResolveAvailability(selected->id, m_summary);
    switch (avail)
    {
    case UITheme::RangeAvailability::Unsupported:
        m_brightnessSlider.SyncUnsupported();
        break;
    case UITheme::RangeAvailability::Unknown:
        // NEVER render unknown std::nullopt as 0%!
        m_brightnessSlider.SyncUnknown(false);
        break;
    case UITheme::RangeAvailability::Available:
        if (selected->brightness.has_value())
        {
            if (forceResetDrag)
            {
                // Disable briefly to cleanly abort any internal BaseRangeState drag before re-enabling.
                m_brightnessSlider.SyncValue(static_cast<double>(*selected->brightness), false, false, false);
            }
            m_brightnessSlider.SyncValue(static_cast<double>(*selected->brightness), true, false, false);
        }
        else
        {
            m_brightnessSlider.SyncUnknown(false);
        }
        break;
    }
}

void UIP3QuickPanel::RefreshHotplugOrStateNotice()
{
    if (!m_brightnessNoticeHost) return;
    auto const& snap = m_themeRuntime.Snapshot();
    auto const* selected = m_summary.Target(m_summary.selected);

    std::wstring sig;
    UIBase::Base10NoticeOptions opts{};
    bool show = false;

    if (!m_hotplugNoticeText.empty())
    {
        show = true;
        opts.kind = UIBase::Base10NoticeKind::Recoverable;
        opts.title = L"亮度拖动已中断";
        opts.reason = m_hotplugNoticeText;
        sig = L"hotplug|" + m_hotplugNoticeText;
    }
    else if (selected && !selected->online)
    {
        show = true;
        opts.kind = UIBase::Base10NoticeKind::Offline;
        opts.title = L"当前显示器离线";
        opts.reason = DescribeOfflineReason(DetectOfflineReason());
        sig = L"offline|" + selected->id + L"|" + opts.reason;
    }
    else if (selected && selected->sleeping)
    {
        show = true;
        opts.kind = UIBase::Base10NoticeKind::Offline;
        opts.title = L"当前显示器已熄屏";
        opts.reason = L"屏幕处于软熄屏状态，唤醒后可继续调节亮度。";
        sig = L"sleep|" + selected->id;
    }
    else if (selected && !selected->brightness.has_value())
    {
        show = true;
        opts.kind = UIBase::Base10NoticeKind::Empty;
        opts.title = L"当前亮度读数未知";
        opts.reason = L"暂时无法读取亮度，请稍后刷新。";
        sig = L"unknown|" + selected->id;
    }

    sig += L"|" + std::to_wstring(snap.sequence);
    if (sig == m_lastNoticeSig) return;
    m_lastNoticeSig = sig;

    if (!show)
    {
        m_brightnessNotice.reset();
        m_brightnessNoticeHost.Child(nullptr);
        m_brightnessNoticeHost.Visibility(Visibility::Collapsed);
        return;
    }

    m_brightnessNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
    m_brightnessNoticeHost.Child(m_brightnessNotice->Root());
    m_brightnessNoticeHost.Visibility(Visibility::Visible);
}

void UIP3QuickPanel::RebuildActiveTabContent(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    auto const tab = m_session.ActiveTab();
    SyncTabSelectionVisual();

    if (tab == UIP3Shell::QuickTab::Screen)
    {
        // 1. Display-01 screen selector keyed strictly by screen.id (NEVER array index or name)
        std::wstring const selSig = BuildScreenSelectorSignature() + L"|" + std::to_wstring(snap.sequence);
        if (force || selSig != m_lastScreenSelectorSig)
        {
            m_lastScreenSelectorSig = selSig;
            UIBase::Base05OptionGroupOptions opts{};
            opts.selectionMode = UIBase::Base05SelectionMode::Single;
            opts.accessibleName = L"显示器选择";
            opts.equalWidths = true;
            // D02/D14: the external selector never lists the Tier 0 built-in screen (own WMI card below).
            for (auto const& s : m_summary.screens)
            {
                if (s.id.empty() || s.id.starts_with(L"builtin:")) continue;
                UIBase::Base05OptionItem item{};
                item.id = Util::WideToUtf8(s.id);
                item.label = s.name.empty() ? L"显示器" : s.name;
                item.enabled = true;
                item.accessibleName = item.label + (s.online ? L"，在线" : L"，离线");
                opts.items.push_back(std::move(item));
            }
            if (!m_summary.selected.empty() && !m_summary.selected.starts_with(L"builtin:"))
            {
                opts.selectedIds = { Util::WideToUtf8(m_summary.selected) };
            }
            opts.onSelectionRequested = [this, alive = m_alive](std::string const& utf8Id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired) return;
                std::wstring const targetId = Util::Utf8ToWide(utf8Id);
                if (targetId.empty()) return;
                m_hotplugNoticeText.clear();
                if (m_callbacks.dispatchUI)
                {
                    m_callbacks.dispatchUI({
                        UITransition::Kind::SelectScreen,
                        { UITransition::Page::Display, targetId }
                    });
                }
            };

            if (opts.items.empty())
            {
                m_screenSelector.reset();
                TextBlock emptyLbl;
                emptyLbl.Text(L"未发现外接显示器");
                UIThemeWin::ApplyFontSpec(emptyLbl, snap.tokens.typeCaption, snap.environment.fontScale);
                emptyLbl.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                m_selectorHost.Child(emptyLbl);
            }
            else
            {
                m_screenSelector = std::make_unique<UIBase::Base05OptionGroup>(
                    UIBase::CreateBase05OptionGroup(snap, std::move(opts)));
                m_selectorHost.Child(m_screenSelector->Root());
            }
        }
        else if (m_screenSelector)
        {
            if (!m_summary.selected.empty() && !m_summary.selected.starts_with(L"builtin:"))
            {
                m_screenSelector->SetSelectedIds({ Util::WideToUtf8(m_summary.selected) });
            }
            else
            {
                m_screenSelector->SetSelectedIds({});
            }
        }

        if (m_detailBtn)
        {
            m_detailBtn->SetEnabled(!m_summary.selected.empty());
        }

        SyncBrightnessSliderFromFlow(false);
        RefreshHotplugOrStateNotice();
        SyncM1Modules(force);

        // 2. E06 Empty / Builtin-Only / All-Offline Guidance
        auto const guidance = m_session.EvaluateGuidance(
            m_summary,
            DetectOfflineReason(),
            HasAnySoftDisconnectedDisplay(),
            m_state.canRelayPullBackToLocal);

        std::wstring gSig = std::to_wstring(static_cast<int>(guidance.kind))
            + L"|" + std::to_wstring(static_cast<int>(guidance.primaryReason))
            + L"|" + std::to_wstring(guidance.canRestoreSoftDisconnected ? 1 : 0)
            + L"|" + std::to_wstring(guidance.canRelayPullBack ? 1 : 0)
            + L"|" + std::to_wstring(snap.sequence);
        if (force || gSig != m_lastGuidanceSig)
        {
            m_lastGuidanceSig = gSig;
            m_guidanceNotices.clear();
            m_guidanceButtons.clear();
            if (guidance.kind == UIP3Shell::EmptyDisplayGuidanceKind::None)
            {
                m_guidanceHost.Child(nullptr);
                m_guidanceHost.Visibility(Visibility::Collapsed);
            }
            else if (guidance.kind == UIP3Shell::EmptyDisplayGuidanceKind::BuiltinOnly)
            {
                UIBase::Base10NoticeOptions noticeOpts{};
                noticeOpts.kind = UIBase::Base10NoticeKind::Empty;
                noticeOpts.title = L"未连接外接显示器";
                noticeOpts.reason = L"内置屏亮度仍可在上方直接调节。";
                noticeOpts.actionLabel = L"刷新";
                noticeOpts.onAction = [this, alive = m_alive] {
                    if (!alive || !*alive) return;
                    if (m_callbacks.dispatchUI) m_callbacks.dispatchUI({ UITransition::Kind::Refresh });
                };
                m_guidanceNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(noticeOpts)));
                m_guidanceHost.Child(m_guidanceNotices.back().Root());
                m_guidanceHost.Visibility(Visibility::Visible);
            }
            else
            {
                // AllOfflineRecoverable or NoDisplaysConfigured:
                // Recovery actions FIRST, then monitor config & refresh (E06).
                StackPanel stack;
                stack.Orientation(Orientation::Vertical);
                stack.Spacing(8.0);

                UIBase::Base10NoticeOptions noticeOpts{};
                noticeOpts.kind = (guidance.kind == UIP3Shell::EmptyDisplayGuidanceKind::AllOfflineRecoverable)
                    ? UIBase::Base10NoticeKind::Recoverable
                    : UIBase::Base10NoticeKind::Empty;
                noticeOpts.title = (guidance.kind == UIP3Shell::EmptyDisplayGuidanceKind::AllOfflineRecoverable)
                    ? L"全部显示器离线（可恢复）"
                    : L"尚未配置显示器";
                noticeOpts.reason = DescribeOfflineReason(guidance.primaryReason);
                m_guidanceNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(noticeOpts)));
                stack.Children().Append(m_guidanceNotices.back().Root());

                StackPanel actionRow;
                actionRow.Orientation(Orientation::Horizontal);
                actionRow.Spacing(8.0);

                if (guidance.canRestoreSoftDisconnected)
                {
                    UIBase::Base02ButtonOptions restoreOpts{};
                    restoreOpts.label = L"恢复软断开屏幕";
                    restoreOpts.variant = UIBase::Base02Variant::Prominent;
                    restoreOpts.minHeight = 30.0;
                    restoreOpts.onClick = [this, alive = m_alive] {
                        if (!alive || !*alive) return;
                        int targetIndex = -1;
                        int const mCount = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
                        for (int i = 0; i < mCount; ++i)
                        {
                            if (m_state.monitors[i].isManualSoftDisconnected
                                || m_state.monitors[i].isAutoSoftDisconnected)
                            {
                                targetIndex = i;
                                break;
                            }
                        }
                        if (targetIndex < 0)
                        {
                            int const pCount = (std::max)(0, (std::min)(m_state.physicalDisplayCount, TrayProtocol::MaxMonitors));
                            for (int i = 0; i < pCount; ++i)
                            {
                                if (m_state.physicalDisplays[i].isSoftDisconnected)
                                {
                                    targetIndex = 100 + i;
                                    break;
                                }
                            }
                        }
                        if (targetIndex >= 0)
                        {
                            if (m_callbacks.postCommand)
                            {
                                m_callbacks.postCommand(TrayProtocol::Command::ToggleDisplaySoftDisconnect, targetIndex);
                            }
                        }
                        else if (m_callbacks.postCommand)
                        {
                            m_callbacks.postCommand(TrayProtocol::Command::Refresh, 0);
                        }
                    };
                    m_guidanceButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(restoreOpts)));
                    actionRow.Children().Append(m_guidanceButtons.back().Root());
                }
                if (guidance.canRelayPullBack)
                {
                    UIBase::Base02ButtonOptions relayOpts{};
                    relayOpts.label = L"中继切回本机";
                    relayOpts.variant = UIBase::Base02Variant::Prominent;
                    relayOpts.minHeight = 30.0;
                    relayOpts.onClick = [this, alive = m_alive] {
                        if (!alive || !*alive) return;
                        if (m_callbacks.postCommand)
                        {
                            m_callbacks.postCommand(TrayProtocol::Command::PeerDdcRelayBack, -1);
                        }
                    };
                    m_guidanceButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(relayOpts)));
                    actionRow.Children().Append(m_guidanceButtons.back().Root());
                }

                UIBase::Base02ButtonOptions cfgOpts{};
                cfgOpts.label = L"显示器配置";
                cfgOpts.variant = UIBase::Base02Variant::Outlined;
                cfgOpts.minHeight = 30.0;
                cfgOpts.onClick = [this, alive = m_alive] {
                    if (!alive || !*alive) return;
                    HidePanel();
                    if (m_callbacks.openControlCenterRoute)
                    {
                        m_callbacks.openControlCenterRoute({ UITransition::Page::Display }, true);
                    }
                };
                m_guidanceButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(cfgOpts)));
                actionRow.Children().Append(m_guidanceButtons.back().Root());

                UIBase::Base02ButtonOptions refOpts{};
                refOpts.label = L"刷新";
                refOpts.variant = UIBase::Base02Variant::Outlined;
                refOpts.minHeight = 30.0;
                refOpts.onClick = [this, alive = m_alive] {
                    if (!alive || !*alive) return;
                    if (m_callbacks.dispatchUI) m_callbacks.dispatchUI({ UITransition::Kind::Refresh });
                };
                m_guidanceButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(refOpts)));
                actionRow.Children().Append(m_guidanceButtons.back().Root());

                stack.Children().Append(actionRow);
                m_guidanceHost.Child(stack);
                m_guidanceHost.Visibility(Visibility::Visible);
            }
        }
        return;
    }

    if (tab == UIP3Shell::QuickTab::Audio
        && m_callbacks.isAudioBatchEnabled
        && m_callbacks.isAudioBatchEnabled())
    {
        BuildAudioTab();
        if (force && m_audioDeck) m_audioDeck->Present(true);
        return;
    }

    std::wstring const sumSig = BuildTabContentSignature() + L"|" + std::to_wstring(snap.sequence);
    if (!force && sumSig == m_lastSummarySig) return;
    m_lastSummarySig = sumSig;

    if (tab == UIP3Shell::QuickTab::Synergy)
    {
        BuildSynergyTab();
    }
    else if (tab == UIP3Shell::QuickTab::Audio)
    {
        BuildAudioTab();
    }
}

void UIP3QuickPanel::UpdateHeaderAndFooter()
{
    if (m_calibrationBtn)
    {
        // Layout-04 (L06): shared CalibrationEntryState with the Control Center Layout page.
        bool const localActive = m_state.screenCalibrationActive && m_state.screenCalibrationIsInitiator;
        bool const peerActive = m_state.screenCalibrationActive && !m_state.screenCalibrationIsInitiator;
        auto const entry = UIP4DisplayLayout::CalibrationEntryState::Resolve(
            TotalActiveDisplayCount(), localActive, peerActive);
        switch (entry.availability)
        {
        case UIP4DisplayLayout::CalibrationAvailability::LocalActive:
            m_calibrationBtn->SetLabel(L"完成校准");
            break;
        case UIP4DisplayLayout::CalibrationAvailability::PeerOccupied:
            m_calibrationBtn->SetLabel(L"对端校准中");
            break;
        case UIP4DisplayLayout::CalibrationAvailability::Ready:
        case UIP4DisplayLayout::CalibrationAvailability::InsufficientScreens:
        default:
            m_calibrationBtn->SetLabel(L"校准屏幕");
            break;
        }
        m_calibrationBtn->SetSelected(entry.canFinish());
        m_calibrationBtn->SetEnabled(entry.canStart() || entry.canFinish());
    }
}

void UIP3QuickPanel::CancelActiveBrightnessDrag()
{
    if (!m_brightnessFlow.IsDragging()) return;
    m_brightnessFlow.CancelDrag(UIP3Shell::DragEndReason::Cancelled);
    m_themeRuntime.EndInteraction();
    SyncBrightnessSliderFromFlow(true);
}

void UIP3QuickPanel::RefreshThemeFromRuntime()
{
    ApplyThemeVisuals();
    UpdateHeaderAndFooter();
    RebuildActiveTabContent(true);
    if (IsVisible())
    {
        ResizeToFitContent();
        PositionPanel();
    }
}

void UIP3QuickPanel::ApplyState(
    UITransition::Summary const& summary,
    uint64_t revision,
    bool dragInterrupted)
{
    m_summary = summary;
    m_revision = revision;

    if (dragInterrupted)
    {
        m_hotplugNoticeText = L"目标显示器在拖动期间已断开或切换，操作已安全取消。";
    }

    bool const themeChanged = m_themeRuntime.RefreshEnvironment()
        || (m_themeRuntime.Snapshot().sequence != m_lastThemeSequence);
    if (themeChanged)
    {
        ApplyThemeVisuals();
    }

    UpdateHeaderAndFooter();
    RebuildActiveTabContent(themeChanged || dragInterrupted);
    if (dragInterrupted)
    {
        SyncBrightnessSliderFromFlow(true);
    }

    if (IsVisible())
    {
        ResizeToFitContent();
        PositionPanel();
    }
}

std::wstring UIP3QuickPanel::ActiveScreenDisplayName() const
{
    if (auto const* selected = m_summary.Target(m_summary.selected))
    {
        return selected->name.empty() ? L"显示器" : selected->name;
    }
    if (!m_summary.screens.empty())
    {
        return m_summary.screens.front().name.empty() ? L"显示器" : m_summary.screens.front().name;
    }
    return L"未连接显示器";
}

std::wstring UIP3QuickPanel::BuildScreenSelectorSignature() const
{
    std::wstring sig = m_summary.selected;
    for (auto const& s : m_summary.screens)
    {
        sig += L"|" + s.id + L":" + s.name + L":" + (s.online ? L"1" : L"0");
    }
    return sig;
}

std::wstring UIP3QuickPanel::BuildTabContentSignature() const
{
    uint64_t const hostGen = m_callbacks.getTransferHostGeneration
        ? m_callbacks.getTransferHostGeneration()
        : 1u;
    bool const isReclaimed = m_callbacks.getKvmEmergencyReclaimed
        ? m_callbacks.getKvmEmergencyReclaimed()
        : m_synergyReclaimedHint;
    std::wstring sig = std::to_wstring(static_cast<int>(m_session.ActiveTab()))
        + L"|" + std::to_wstring(m_state.peerControlConnected ? 1 : 0)
        + L"|" + std::to_wstring(m_state.peerPaired ? 1 : 0)
        + L"|" + std::to_wstring(static_cast<int>(m_state.peerStatus))
        + L"|" + std::to_wstring(m_state.peerRttMs)
        + L"|" + std::to_wstring(m_state.kvmPollingRateHz)
        + L"|" + UITransition::Text(m_state.peerHostName)
        + L"|" + std::to_wstring(m_state.hasPendingTrust ? 1 : 0)
        + L"|" + UITransition::Text(m_state.pendingTrustHostName)
        + L"|" + std::to_wstring(m_state.kvmEnabled ? 1 : 0)
        + L"|" + std::to_wstring(m_state.kvmState)
        + L"|" + std::to_wstring(m_state.kvmCrossingActive ? 1 : 0)
        + L"|" + std::to_wstring(m_state.kvmCursorLockedOnPeer ? 1 : 0)
        + L"|" + std::to_wstring(isReclaimed ? 1 : 0)
        + L"|" + std::to_wstring(m_state.clipboardSyncEnabled ? 1 : 0)
        + L"|" + std::to_wstring(m_state.remoteFileArmed ? 1 : 0)
        + L"|" + std::to_wstring(m_state.remoteFileItemCount)
        + L"|" + UITransition::Text(m_state.remoteFileName)
        + L"|" + std::to_wstring(hostGen)
        + L"|" + std::to_wstring(m_state.transferCount)
        + L"|" + std::to_wstring(m_state.transferPercent)
        + L"|" + std::to_wstring(m_state.audioOutputCount)
        + L"|" + std::to_wstring(m_state.audioHostCount)
        + L"|" + std::to_wstring(m_state.audioMicCount)
        + L"|" + std::to_wstring(m_state.showAudioMixerInPanel ? 1 : 0)
        + L"|" + std::to_wstring(m_state.audioRouterExpanded ? 1 : 0)
        + L"|" + std::to_wstring(static_cast<int>(m_state.audioViewMode))
        + L"|" + UITransition::Text(m_state.audioOutputName)
        + L"|" + std::to_wstring(m_state.autoSpeakerAecEnabled ? 1 : 0)
        + L"|" + std::to_wstring(m_state.aecCurrentlyActive ? 1 : 0);
    int const tCount = (std::max)(0, (std::min)(m_state.transferCount, TrayProtocol::MaxTransferSlots));
    for (int i = 0; i < tCount; ++i)
    {
        auto const& slot = m_state.transfers[i];
        sig += L"#" + std::to_wstring(slot.slotId)
            + L":" + std::to_wstring(slot.phase)
            + L":" + std::to_wstring(slot.percent)
            + L":" + std::to_wstring(slot.bytesDone)
            + L":" + std::to_wstring(slot.filesDone);
    }
    return sig;
}

UIP3Shell::OfflineReason UIP3QuickPanel::DetectOfflineReason() const noexcept
{
    if (HasAnySoftDisconnectedDisplay()) return UIP3Shell::OfflineReason::SoftDisconnected;
    if (m_state.isScreenOff) return UIP3Shell::OfflineReason::BrightnessScreenOff;
    if (m_state.canRelayPullBackToLocal) return UIP3Shell::OfflineReason::SwitchedToPeerHost;
    int const mCount = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    for (int i = 0; i < mCount; ++i)
    {
        if (m_state.monitors[i].isAutoSoftDisconnected)
        {
            return UIP3Shell::OfflineReason::PeerOccupiedAutoYield;
        }
    }
    return UIP3Shell::OfflineReason::None;
}

bool UIP3QuickPanel::HasAnySoftDisconnectedDisplay() const noexcept
{
    int const mCount = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    for (int i = 0; i < mCount; ++i)
    {
        if (m_state.monitors[i].isManualSoftDisconnected || m_state.monitors[i].isAutoSoftDisconnected)
        {
            return true;
        }
    }
    int const pCount = (std::max)(0, (std::min)(m_state.physicalDisplayCount, TrayProtocol::MaxMonitors));
    for (int i = 0; i < pCount; ++i)
    {
        if (m_state.physicalDisplays[i].isSoftDisconnected) return true;
    }
    return false;
}

int UIP3QuickPanel::TotalActiveDisplayCount() const noexcept
{
    return (std::max)(m_state.unifiedDisplayCount, m_state.physicalDisplayCount);
}

double UIP3QuickPanel::ScaleFactor() const
{
    UINT const dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
    return dpi == 0 ? 1.0 : static_cast<double>(dpi) / 96.0;
}

double UIP3QuickPanel::MaxPanelHeightDip() const
{
    double const scale = ScaleFactor();
    if (m_panelAnchor)
    {
        int const workH = m_panelAnchor->workArea.bottom - m_panelAnchor->workArea.top;
        if (workH > 0)
        {
            double const availDip = static_cast<double>(workH) / scale - kQuickPanelMarginDip * 2.0;
            return (std::max)(260.0, availDip);
        }
    }
    return kQuickPanelDefaultMaxHeightDip;
}

void UIP3QuickPanel::ResizeToFitContent()
{
    if (!m_headerStack || !m_bodyStack || !m_footerBorder || !m_appWindow || m_resizing)
    {
        return;
    }

    m_resizing = true;
    struct ResetFlag
    {
        bool& flag;
        ~ResetFlag() { flag = false; }
    } reset{ m_resizing };

    winrt::Windows::Foundation::Size const measureBound(
        static_cast<float>(m_panelWidthDip),
        std::numeric_limits<float>::infinity());

    m_headerStack.Measure(measureBound);
    m_bodyStack.Measure(measureBound);
    m_footerBorder.Measure(measureBound);

    double const headerH = std::ceil(static_cast<double>(m_headerStack.DesiredSize().Height));
    double const bodyH = std::ceil(static_cast<double>(m_bodyStack.DesiredSize().Height));
    double const footerH = std::ceil(static_cast<double>(m_footerBorder.DesiredSize().Height));

    double const desiredHeight = headerH + bodyH + footerH;
    double const maxHeight = MaxPanelHeightDip();
    double const height = (std::max)(200.0, (std::min)(desiredHeight, maxHeight));

    if (m_scrollViewer)
    {
        double const maxBodyH = (std::max)(80.0, height - headerH - footerH);
        m_scrollViewer.MaxHeight(maxBodyH);
        bool const needsScroll = desiredHeight > maxHeight + 1.0;
        m_scrollViewer.VerticalScrollMode(needsScroll ? ScrollMode::Auto : ScrollMode::Disabled);
    }

    double const scale = ScaleFactor();
    int const widthPx = static_cast<int>(std::lround(m_panelWidthDip * scale));
    int const heightPx = static_cast<int>(std::lround(height * scale));
    auto const size = m_appWindow.Size();
    if (size.Width != widthPx || size.Height != heightPx)
    {
        m_appWindow.Resize({ widthPx, heightPx });
    }
    ApplyRoundedRegion(widthPx, heightPx, scale);
}

void UIP3QuickPanel::ApplyRoundedRegion(int width, int height, double scale)
{
    if (m_dwmCorners || !m_hwnd) return;
    int const diameter = static_cast<int>(std::lround(32.0 * scale));
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter);
    if (region != nullptr)
    {
        if (!SetWindowRgn(m_hwnd, region, TRUE)) DeleteObject(region);
    }
}

void UIP3QuickPanel::CapturePanelAnchor()
{
    RECT iconRect{};
    bool const hasIcon = m_callbacks.trayRectProvider && m_callbacks.trayRectProvider(iconRect)
        && iconRect.right > iconRect.left && iconRect.bottom > iconRect.top;
    POINT point{};
    if (hasIcon)
    {
        point = { (iconRect.left + iconRect.right) / 2, (iconRect.top + iconRect.bottom) / 2 };
    }
    else
    {
        GetCursorPos(&point);
    }

    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &info))
    {
        m_panelAnchor.reset();
        return;
    }
    auto toRect = [](RECT rect) {
        return PanelPlacement::Rect{
            static_cast<int>(rect.left),
            static_cast<int>(rect.top),
            static_cast<int>(rect.right),
            static_cast<int>(rect.bottom)
        };
    };
    m_panelAnchor = PanelPlacement::FromMonitor(toRect(info.rcMonitor), toRect(info.rcWork));
}

void UIP3QuickPanel::PositionPanel()
{
    if (!m_appWindow || !m_panelAnchor) return;
    auto const size = m_appWindow.Size();
    int const margin = static_cast<int>(std::lround(kQuickPanelMarginDip * ScaleFactor()));
    auto const position = PanelPlacement::Place(*m_panelAnchor, size.Width, size.Height, margin);
    auto const current = m_appWindow.Position();
    if (current.X != position.x || current.Y != position.y)
    {
        m_appWindow.Move({ position.x, position.y });
    }
}

bool UIP3QuickPanel::IsVisible() const
{
    return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
}

void UIP3QuickPanel::ShowPanel()
{
    if (!m_appWindow || !m_window) return;

    if (!m_appWindow.IsVisible())
    {
        CapturePanelAnchor();
    }
    // Idempotent session transition: first open -> Screen; subsequent opens -> remembered tab; ZERO duplicate commands.
    m_session.Open();
    ApplyState(m_summary, m_revision, false);
    ResizeToFitContent();
    PositionPanel();
    if (!m_appWindow.IsVisible())
    {
        m_appWindow.Show();
    }
    m_window.Activate();
    SetForegroundWindow(m_hwnd);

    ResizeToFitContent();
    PositionPanel();
}

void UIP3QuickPanel::HidePanel()
{
    if (!m_appWindow) return;
    CancelActiveBrightnessDrag();
    CancelM1Drags();
    if (m_audioDeck) m_audioDeck->CancelActiveInteractions();
    m_session.Close();
    if (m_appWindow.IsVisible())
    {
        m_appWindow.Hide();
        m_lastHidden = std::chrono::steady_clock::now();
    }
}

void UIP3QuickPanel::TogglePanel()
{
    if (!m_appWindow) return;
    if (m_appWindow.IsVisible())
    {
        HidePanel();
        return;
    }
    if (std::chrono::steady_clock::now() - m_lastHidden < std::chrono::milliseconds(250))
    {
        return;
    }
    ShowPanel();
}


// =============================================================================
// P4a M1 Quick Controls (Display-01..Display-05, D01-D12, D21) for the Screen tab.
// Persistent sliders keep pointer capture alive across snapshots; structural sections are rebuilt
// by signature only and never while the user is dragging.
// =============================================================================

StackPanel UIP3QuickPanel::MakeCaptionedRow(
    std::wstring const& caption,
    winrt::Microsoft::UI::Xaml::UIElement const& body,
    std::vector<TextBlock>& captionSink)
{
    StackPanel row;
    row.Orientation(Orientation::Vertical);
    row.Spacing(4.0);
    TextBlock cap;
    cap.Text(winrt::hstring(caption));
    captionSink.push_back(cap);
    row.Children().Append(cap);
    row.Children().Append(body);
    return row;
}

void UIP3QuickPanel::WireSimpleSlider(
    UIBase::Base06RangeSliderControl& slider,
    bool* dragging,
    std::function<void()> onBegin,
    std::function<void(int)> onWrite)
{
    UIBase::Base06Callbacks cbs{};
    cbs.onBegin = [this, alive = m_alive, dragging, onBegin](double) {
        if (!alive || !*alive) return;
        *dragging = true;
        m_themeRuntime.BeginInteraction();
        if (onBegin) onBegin();
    };
    cbs.onPreview = [this, alive = m_alive, onWrite](double value) {
        if (!alive || !*alive) return;
        ULONGLONG const now = GetTickCount64();
        if (now - m_m1LastWriteTick < 50ULL) return;
        m_m1LastWriteTick = now;
        if (onWrite) onWrite(static_cast<int>(std::lround(value)));
    };
    cbs.onCommit = [this, alive = m_alive, dragging, onBegin, onWrite](double value, UIBase::Base06CommitReason) {
        if (!alive || !*alive) return;
        bool const wasDragging = *dragging;
        if (!wasDragging && onBegin) onBegin(); // keyboard / wheel path has no begin phase
        *dragging = false;
        if (wasDragging) m_themeRuntime.EndInteraction();
        if (onWrite) onWrite(static_cast<int>(std::lround(value)));
        SyncM1Modules(false);
    };
    cbs.onCancel = [this, alive = m_alive, dragging](UIBase::Base06CommitReason) {
        if (!alive || !*alive) return;
        if (*dragging)
        {
            *dragging = false;
            m_themeRuntime.EndInteraction();
        }
        SyncM1Modules(false);
    };
    slider.SetCallbacks(std::move(cbs));
}

void UIP3QuickPanel::BuildM1Modules()
{
    auto const& snap = m_themeRuntime.Snapshot();

    // --- D02: Tier 0 built-in WMI brightness (0..100) via Command::SetBuiltinBrightness ---
    m_builtinSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
    m_builtinSlider.SetWheelEnabled(true);
    m_builtinSlider.SetAccessibleName(L"内置屏，亮度");
    m_builtinSlider.SyncUnknown(false);
    WireSimpleSlider(m_builtinSlider, &m_builtinDragging, nullptr,
        [this, alive = m_alive](int value) {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::SetBuiltinBrightness, std::clamp(value, 0, 100));
            }
        });
    UIBase::Base01GroupOptions builtinOpts{};
    builtinOpts.compact = true;
    builtinOpts.title = L"内置屏亮度";
    builtinOpts.accessibleName = L"内置屏亮度控制";
    m_builtinGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, m_builtinSlider.Root(), std::move(builtinOpts)));
    m_builtinGroup->Root().Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_builtinGroup->Root());

    // --- D04 contrast / D05 monitor volume + mute ---
    StackPanel adjustBody;
    adjustBody.Orientation(Orientation::Vertical);
    adjustBody.Spacing(10.0);

    m_contrastSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"%", false);
    m_contrastSlider.SetWheelEnabled(true);
    m_contrastSlider.SetAccessibleName(L"显示器，对比度");
    m_contrastSlider.SyncUnknown(false);
    WireSimpleSlider(m_contrastSlider, &m_contrastDragging,
        [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::BeginContrastDrag, 0);
        },
        [this, alive = m_alive](int value) {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::SetContrast, std::clamp(value, 0, 100));
            }
        });
    m_contrastRow = MakeCaptionedRow(L"对比度", m_contrastSlider.Root(), m_m1Captions);
    adjustBody.Children().Append(m_contrastRow);

    m_volumeSlider = UIBase::Base06RangeSliderControl(snap, 0.0, 100.0, 1.0, L"", false);
    m_volumeSlider.SetWheelEnabled(true);
    m_volumeSlider.SetAccessibleName(L"显示器，音量");
    m_volumeSlider.SyncUnknown(false);
    WireSimpleSlider(m_volumeSlider, &m_volumeDragging,
        [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::BeginVolumeDrag, 0);
        },
        [this, alive = m_alive](int value) {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::SetVolume, (std::max)(0, value));
            }
        });
    m_volumeRow = MakeCaptionedRow(L"显示器音量", m_volumeSlider.Root(), m_m1Captions);
    adjustBody.Children().Append(m_volumeRow);

    m_muteToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, false, false);
    m_muteToggle->SetAccessibleName(L"显示器静音");
    m_muteToggle->OnRequestedValue([this, alive = m_alive](bool) {
        if (!alive || !*alive) return;
        if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::ToggleMute, 0);
    });
    m_muteRow = MakeCaptionedRow(L"静音", m_muteToggle->Root(), m_m1Captions);
    adjustBody.Children().Append(m_muteRow);

    UIBase::Base01GroupOptions adjustOpts{};
    adjustOpts.compact = true;
    adjustOpts.title = L"对比度与显示器音量";

    adjustOpts.accessibleName = L"对比度与显示器音量";
    m_adjustGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, adjustBody, std::move(adjustOpts)));
    m_adjustGroup->Root().Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_adjustGroup->Root());

    // --- Display-03 picture host / Display-04 input host / Display-05 recovery host ---
    m_pictureHost = Border();
    m_pictureHost.Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_pictureHost);

    m_inputHost = Border();
    m_inputHost.Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_inputHost);

    m_recoveryHost = Border();
    m_recoveryHost.Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_recoveryHost);
}

void UIP3QuickPanel::ApplyM1Theme()
{
    auto const& snap = m_themeRuntime.Snapshot();
    double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
        ? snap.environment.fontScale
        : 1.0;
    if (m_statusReadout) m_statusReadout->ApplySnapshot(snap);
    if (m_repairNotice) m_repairNotice->ApplySnapshot(snap);
    for (auto& b : m_repairButtons) b.ApplySnapshot(snap);
    if (m_builtinGroup) m_builtinGroup->ApplySnapshot(snap);
    m_builtinSlider.ApplySnapshot(snap);
    if (m_adjustGroup) m_adjustGroup->ApplySnapshot(snap);
    m_contrastSlider.ApplySnapshot(snap);
    m_volumeSlider.ApplySnapshot(snap);
    if (m_muteToggle) m_muteToggle->ApplySnapshot(snap);
    if (m_pictureGroup) m_pictureGroup->ApplySnapshot(snap);
    if (m_pictureModeGroup) m_pictureModeGroup->ApplySnapshot(snap);
    if (m_dimmingGroup) m_dimmingGroup->ApplySnapshot(snap);
    if (m_inputGroup) m_inputGroup->ApplySnapshot(snap);
    if (m_smartInputGroup) m_smartInputGroup->ApplySnapshot(snap);
    if (m_syncToggle) m_syncToggle->ApplySnapshot(snap);
    for (auto& b : m_inputButtons) b.ApplySnapshot(snap);
    for (auto& n : m_inputNotices) n.ApplySnapshot(snap);
    if (m_recoveryGroup) m_recoveryGroup->ApplySnapshot(snap);
    for (auto& r : m_recoveryReadouts) r.ApplySnapshot(snap);
    for (auto& b : m_recoveryButtons) b.ApplySnapshot(snap);
    for (auto& n : m_recoveryNotices) n.ApplySnapshot(snap);

    auto styleText = [&](TextBlock const& tb) {
        UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, scale);
        tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    };
    for (auto const& tb : m_m1Captions) styleText(tb);
    for (auto const& tb : m_inputTexts) styleText(tb);
    for (auto const& tb : m_pictureTexts) styleText(tb);
}

void UIP3QuickPanel::CancelM1Drags()
{
    bool any = false;
    if (m_builtinDragging)
    {
        m_builtinDragging = false;
        m_builtinSlider.SyncValue(0.0, false, false, false);
        any = true;
    }
    if (m_contrastDragging)
    {
        m_contrastDragging = false;
        m_contrastSlider.SyncValue(0.0, false, false, false);
        any = true;
    }
    if (m_volumeDragging)
    {
        m_volumeDragging = false;
        m_volumeSlider.SyncValue(0.0, false, false, false);
        any = true;
    }
    if (any)
    {
        m_themeRuntime.EndInteraction();
    }
}

void UIP3QuickPanel::SyncM1Modules(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    auto const proj = UIP4DisplayLayout::DisplayAdjustmentProjection::FromSnapshot(m_state);

    bool const hasSelection = !m_summary.selected.empty();
    bool const selectedIsBuiltin = m_summary.selected.starts_with(L"builtin:");
    bool const externalSelected = hasSelection && !selectedIsBuiltin;

    // D04: contrast never carries over when the selected display changes.
    if (m_lastM1SelectedKey != m_summary.selected)
    {
        CancelM1Drags();
        m_lastM1SelectedKey = m_summary.selected;
        force = true;
    }

    // The shared brightness card belongs to the EXTERNAL selection; built-in has its own WMI card (D02).
    if (m_brightnessGroup)
    {
        m_brightnessGroup->Root().Visibility(selectedIsBuiltin ? Visibility::Collapsed : Visibility::Visible);
    }

    // --- Display-01 status badge ---
    if (m_statusReadout)
    {
        if (externalSelected)
        {
            bool const online = proj.externalBrightness.online;
            std::wstring reason;
            if (online && m_state.activeChannel != TrayProtocol::TransportChannel::None)
                reason = TransportLabel(m_state.activeChannel) + L" · ";
            reason += online ? L"在线" : L"离线";
            m_statusReadout->Root().Visibility(Visibility::Visible);
            m_statusReadout->Update(
                TierLabel(m_state.selectedTier),
                L"",
                UIBase::Base09Credibility::Normal,
                reason,
                online ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Warning);
        }
        else
        {
            m_statusReadout->Root().Visibility(Visibility::Collapsed);
        }
    }

    SyncRepairNotice(force);

    // --- Display-02: built-in WMI card ---
    if (m_builtinGroup)
    {
        bool const showBuiltin = proj.builtin.showInQuickPanel;
        m_builtinGroup->Root().Visibility(showBuiltin ? Visibility::Visible : Visibility::Collapsed);
        if (showBuiltin && !m_builtinDragging)
        {
            if (proj.builtin.value.has_value())
            {
                m_builtinSlider.SyncValue(static_cast<double>(*proj.builtin.value), true, false, false);
            }
            else
            {
                m_builtinSlider.SyncUnknown(false); // never fake 0%
            }
        }
    }

    // --- Display-02: contrast + monitor volume (A01 <-> D05 mutual exclusion: hiding audio card restores D05) ---
    bool const awake = proj.externalBrightness.online && !proj.externalBrightness.sleeping;
    bool const showContrast = externalSelected && proj.contrast.visible();
    bool const showVolume = externalSelected
        && UIP4AudioSettings::AudioDeckVisibilityPolicy::ShouldShowDisplayHardwareVolume(
            m_state.showAudioMixerInPanel, proj.volume.supported);
    if (m_adjustGroup)
    {
        m_adjustGroup->Root().Visibility((showContrast || showVolume) ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_contrastRow) m_contrastRow.Visibility(showContrast ? Visibility::Visible : Visibility::Collapsed);
    if (m_volumeRow) m_volumeRow.Visibility(showVolume ? Visibility::Visible : Visibility::Collapsed);
    if (m_muteRow) m_muteRow.Visibility(showVolume ? Visibility::Visible : Visibility::Collapsed);
    if (showContrast && !m_contrastDragging)
    {
        if (proj.contrast.value.has_value())
        {
            m_contrastSlider.SyncValue(static_cast<double>(*proj.contrast.value), awake, false, false);
        }
        else
        {
            m_contrastSlider.SyncUnknown(awake);
        }
    }
    if (showVolume && !m_volumeDragging)
    {
        m_volumeSlider.SetBounds(0.0, static_cast<double>(proj.volume.maxValue), 1.0, L"");
        m_volumeSlider.SyncValue(static_cast<double>(proj.volume.value), awake, false, false);
    }
    if (showVolume && m_muteToggle)
    {
        m_muteToggle->SetConfirmedValue(proj.volume.muted, awake, false, false);
    }

    // --- Display-03: picture mode + local dimming (Smart displays ONLY, gated by online & HDR) ---
    bool const picVisible = externalSelected && proj.picture.visible();
    if (!picVisible)
    {
        if (m_pictureHost && m_pictureHost.Visibility() != Visibility::Collapsed)
        {
            m_pictureHost.Child(nullptr);
            m_pictureHost.Visibility(Visibility::Collapsed);
        }
        m_pictureGroup.reset();
        m_pictureModeGroup.reset();
        m_dimmingGroup.reset();
        m_lastPictureSig.clear();
    }
    else
    {
        bool const editable = proj.picture.pictureModeEditable();
        std::wstring const sig = std::wstring(editable ? L"1" : L"0")
            + L"|" + (proj.picture.hdrBadgeVisible() ? L"1" : L"0")
            + L"|" + (proj.picture.online ? L"1" : L"0");
        if (force || sig != m_lastPictureSig || !m_pictureGroup)
        {
            m_lastPictureSig = sig;

            UIBase::Base05OptionGroupOptions modeOpts{};
            modeOpts.selectionMode = UIBase::Base05SelectionMode::Single;
            modeOpts.equalWidths = true;
            modeOpts.accessibleName = L"画面模式";
            wchar_t const* modeNames[3] = { L"标准", L"游戏", L"电影" };
            for (int i = 0; i < 3; ++i)
            {
                UIBase::Base05OptionItem item{};
                item.id = std::to_string(i);
                item.label = modeNames[i];
                item.enabled = editable;
                item.accessibleName = std::wstring(L"画面模式，") + modeNames[i];
                modeOpts.items.push_back(std::move(item));
            }
            modeOpts.onSelectionRequested = [this, alive = m_alive](std::string const& id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired || id.empty()) return;
                if (m_callbacks.postCommand)
                {
                    m_callbacks.postCommand(TrayProtocol::Command::SetPictureMode, std::atoi(id.c_str()));
                }
            };
            m_pictureModeGroup = std::make_unique<UIBase::Base05OptionGroup>(
                UIBase::CreateBase05OptionGroup(snap, std::move(modeOpts)));

            UIBase::Base05OptionGroupOptions dimOpts{};
            dimOpts.selectionMode = UIBase::Base05SelectionMode::Single;
            dimOpts.equalWidths = true;
            dimOpts.accessibleName = L"精密控光";
            wchar_t const* dimNames[4] = { L"关", L"低", L"中", L"高" };
            for (int i = 0; i < 4; ++i)
            {
                UIBase::Base05OptionItem item{};
                item.id = std::to_string(i);
                item.label = dimNames[i];
                item.enabled = proj.picture.localDimmingEditable();
                item.accessibleName = std::wstring(L"精密控光，") + dimNames[i];
                dimOpts.items.push_back(std::move(item));
            }
            dimOpts.onSelectionRequested = [this, alive = m_alive](std::string const& id, bool desired) {
                if (!alive || !*alive) return;
                if (!desired || id.empty()) return;
                if (m_callbacks.postCommand)
                {
                    m_callbacks.postCommand(TrayProtocol::Command::SetLocalDimming, std::atoi(id.c_str()));
                }
            };
            m_dimmingGroup = std::make_unique<UIBase::Base05OptionGroup>(
                UIBase::CreateBase05OptionGroup(snap, std::move(dimOpts)));

            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(8.0);
            m_pictureTexts.clear();
            body.Children().Append(MakeCaptionedRow(L"画面模式", m_pictureModeGroup->Root(), m_pictureTexts));
            body.Children().Append(MakeCaptionedRow(L"精密控光", m_dimmingGroup->Root(), m_pictureTexts));
            if (!editable)
            {
                TextBlock note;
                note.TextWrapping(TextWrapping::Wrap);
                note.Text(proj.picture.hdrBadgeVisible()
                    ? L"HDR 开启期间画面模式与精密控光不可调节"
                    : L"显示器离线，暂不可调节");
                m_pictureTexts.push_back(note);
                body.Children().Append(note);
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.compact = true;
            grpOpts.title = L"画面与控光";
            grpOpts.collapsible = true;
            grpOpts.initiallyExpanded = m_pictureExpanded;
            grpOpts.onExpandedChanged = [this, alive = m_alive](bool expanded) {
                if (!alive || !*alive) return;
                m_pictureExpanded = expanded;
                ResizeToFitContent();
                PositionPanel();
            };
            grpOpts.accessibleName = L"画面模式与精密控光";
            m_pictureGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
            m_pictureHost.Child(m_pictureGroup->Root());
            m_pictureHost.Visibility(Visibility::Visible);
            ApplyM1Theme();
        }
        if (m_pictureModeGroup)
        {
            if (proj.picture.pictureMode >= 0)
                m_pictureModeGroup->SetSelectedIds({ std::to_string(proj.picture.pictureMode) });
            else
                m_pictureModeGroup->SetSelectedIds({});
        }
        if (m_dimmingGroup)
        {
            if (proj.picture.localDimming >= 0)
                m_dimmingGroup->SetSelectedIds({ std::to_string(proj.picture.localDimming) });
            else
                m_dimmingGroup->SetSelectedIds({});
        }
    }

    RebuildInputModule(force);
    RebuildRecoveryModule(force);
}

void UIP3QuickPanel::SyncRepairNotice(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    bool const show = m_state.bleAuthFailed && !m_summary.selected.empty();
    std::wstring const msg = UIP4DisplayLayout::BlePairingGuard::RedactSensitiveToken(
        UITransition::Text(m_state.bleRepairMessage));
    std::wstring const sig = std::wstring(show ? L"1" : L"0")
        + L"|" + (m_state.canRepairBleViaAdb ? L"1" : L"0")
        + L"|" + (m_state.bleRepairing ? L"1" : L"0")
        + L"|" + m_summary.selected + L"|" + msg
        + L"|" + std::to_wstring(snap.sequence);
    if (!force && sig == m_lastRepairSig) return;
    m_lastRepairSig = sig;

    m_repairNotice.reset();
    m_repairButtons.clear();
    if (!show)
    {
        m_repairHost.Child(nullptr);
        m_repairHost.Visibility(Visibility::Collapsed);
        return;
    }

    StackPanel stack;
    stack.Orientation(Orientation::Vertical);
    stack.Spacing(8.0);

    UIBase::Base10NoticeOptions noticeOpts{};
    noticeOpts.kind = UIBase::Base10NoticeKind::Recoverable;
    noticeOpts.title = m_state.bleRepairing ? L"正在同步修复蓝牙鉴权" : L"蓝牙鉴权失败";
    noticeOpts.reason = msg.empty() ? std::wstring(L"可通过无线 ADB 从显示器同步 Token 并重连蓝牙。") : msg;
    if (m_state.canRepairBleViaAdb && !m_state.bleRepairing)
    {
        noticeOpts.actionLabel = L"同步修复";
        noticeOpts.onAction = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::RepairBleAuth, 0);
        };
    }
    m_repairNotice = UIBase::CreateBase10InlineNotice(snap, std::move(noticeOpts));
    stack.Children().Append(m_repairNotice->Root());

    UIBase::Base02ButtonOptions jumpOpts{};
    jumpOpts.label = L"在控制中心查看此屏";
    jumpOpts.variant = UIBase::Base02Variant::Outlined;
    jumpOpts.minHeight = 30.0;
    jumpOpts.accessibleName = L"在控制中心打开此显示器的连接设置";
    jumpOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        UITransition::Route route{ UITransition::Page::Display, m_summary.selected, L"repair" };
        HidePanel();
        if (m_callbacks.openControlCenterRoute)
        {
            m_callbacks.openControlCenterRoute(route, true);
        }
    };
    m_repairButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(jumpOpts)));
    stack.Children().Append(m_repairButtons.back().Root());

    m_repairHost.Child(stack);
    m_repairHost.Visibility(Visibility::Visible);
}

void UIP3QuickPanel::RebuildInputModule(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    bool const externalSelected = !m_summary.selected.empty() && !m_summary.selected.starts_with(L"builtin:");
    bool const isSmart = m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart;
    int const ddcCount = isSmart ? 0 : (std::max)(0, (std::min)(m_state.ddcInputCount, TrayProtocol::MaxDdcInputs));
    bool const visible = externalSelected && (isSmart ? m_state.selectedSupportsInput || m_state.supportedInputsMask != 0
                                                       : (ddcCount > 0 || m_state.canRelayPullBackToLocal));
    auto const* selected = m_summary.Target(m_summary.selected);
    bool const online = selected && selected->online;

    // D08: multi-screen sync requires >= 2 online switchable screens (never available on a single screen).
    std::vector<UIP4DisplayLayout::SyncScreenTarget> candidates;
    int const monCount = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    for (int i = 0; i < monCount; ++i)
    {
        auto const& tab = m_state.monitors[i];
        UIP4DisplayLayout::SyncScreenTarget c{};
        c.stableKey = UIP4DisplayLayout::Detail::MakeStableIdFromMonitorTab(tab);
        c.displayName = UITransition::Text(tab.name);
        c.online = tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected;
        c.supportsInputSwitch = (tab.backend == TrayProtocol::DisplayBackend::Smart) || tab.supportsDdcInput;
        candidates.push_back(std::move(c));
    }
    bool const syncEligible = UIP4DisplayLayout::SyncSwitchPlan::Build(candidates, 0).eligible;

    std::wstring sig = std::wstring(visible ? L"1" : L"0") + L"|" + m_summary.selected
        + L"|" + (online ? L"1" : L"0") + L"|" + (isSmart ? L"S" : L"D")
        + L"|" + std::to_wstring(m_state.supportedInputsMask)
        + L"|" + std::to_wstring(m_state.source)
        + L"|" + (m_state.syncInputSwitch ? L"1" : L"0") + L"|" + (syncEligible ? L"1" : L"0")
        + L"|" + std::to_wstring(m_state.selectedAnchoredInputCode)
        + L"|" + (m_state.canRelayPullBackToLocal ? L"1" : L"0")
        + L"|" + std::to_wstring(snap.sequence);
    for (int i = 0; i < 4; ++i) sig += L"|" + std::to_wstring(m_state.portHostOs[i]);
    for (int i = 0; i < ddcCount; ++i)
    {
        auto const& port = m_state.ddcInputs[i];
        sig += L"#" + std::to_wstring(port.vcpOpcode) + L":" + std::to_wstring(port.code)
            + L":" + (port.isLocalAnchored ? L"1" : L"0") + L":" + UITransition::Text(port.label);
    }
    if (!force && sig == m_lastInputSig) return;
    m_lastInputSig = sig;

    m_inputButtons.clear();
    m_inputNotices.clear();
    m_inputTexts.clear();
    m_smartInputGroup.reset();
    m_syncToggle.reset();
    m_inputGroup.reset();
    if (!visible)
    {
        m_inputHost.Child(nullptr);
        m_inputHost.Visibility(Visibility::Collapsed);
        return;
    }

    StackPanel body;
    body.Orientation(Orientation::Vertical);
    body.Spacing(8.0);

    auto addText = [&](std::wstring const& text) {
        TextBlock tb;
        tb.TextWrapping(TextWrapping::Wrap);
        tb.Text(winrt::hstring(text));
        m_inputTexts.push_back(tb);
        body.Children().Append(tb);
    };

    if (isSmart)
    {
        UIBase::Base05OptionGroupOptions opts{};
        opts.selectionMode = UIBase::Base05SelectionMode::Single;
        opts.equalWidths = true;
        opts.accessibleName = L"输入源";
        for (int i = 0; i < 4; ++i)
        {
            if ((m_state.supportedInputsMask & (1u << i)) == 0u) continue;
            UIBase::Base05OptionItem item{};
            item.id = std::to_string(kSmartSourceIds[i]);
            item.label = SmartSourceName(i);
            if (m_state.portHostOs[i] == 1) item.label += L" \u00B7 Mac";
            else if (m_state.portHostOs[i] == 2) item.label += L" \u00B7 Win";
            item.enabled = online;
            item.accessibleName = L"输入源，" + item.label;
            opts.items.push_back(std::move(item));
        }
        for (int i = 0; i < 4; ++i)
        {
            if (kSmartSourceIds[i] == m_state.source) opts.selectedIds = { std::to_string(kSmartSourceIds[i]) };
        }
        opts.onSelectionRequested = [this, alive = m_alive](std::string const& id, bool desired) {
            if (!alive || !*alive) return;
            if (!desired || id.empty()) return;
            if (m_callbacks.postCommand)
            {
                m_callbacks.postCommand(TrayProtocol::Command::SwitchSource, std::atoi(id.c_str()));
            }
        };
        m_smartInputGroup = std::make_unique<UIBase::Base05OptionGroup>(
            UIBase::CreateBase05OptionGroup(snap, std::move(opts)));
        body.Children().Append(m_smartInputGroup->Root());
    }
    else
    {
        addText(L"DDC/CI 输入源");
        bool anyOneWay = false;
        for (int i = 0; i < ddcCount; ++i)
        {
            auto const& port = m_state.ddcInputs[i];
            std::wstring label = UITransition::Text(port.label);
            if (label.empty()) label = L"端口 " + std::to_wstring(port.code);
            if (port.isLocalAnchored) label += L" \u00B7 本机";
            else if (port.isPeerAnchored) label += L" \u00B7 对端";
            else anyOneWay = true;

            UIBase::Base02ButtonOptions btn{};
            btn.label = label;
            btn.variant = port.isLocalAnchored ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
            btn.minHeight = 30.0;
            btn.enabled = online;
            btn.accessibleName = L"切换输入源到" + label;
            uint8_t const op = port.vcpOpcode;
            uint16_t const code = port.code;
            btn.onClick = [this, alive = m_alive, op, code] {
                if (!alive || !*alive) return;
                if (m_callbacks.postCommand)
                {
                    m_callbacks.postCommand(
                        TrayProtocol::Command::SwitchDdcInput,
                        TrayProtocol::EncodeDdcInputCommandParam(op, code));
                }
            };
            m_inputButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(btn)));
            body.Children().Append(m_inputButtons.back().Root());
        }
        if (anyOneWay)
        {
            // D09: one-way switch warning
            UIBase::Base10NoticeOptions warn{};
            warn.kind = UIBase::Base10NoticeKind::Restricted;
            warn.title = L"单向切换";
            warn.reason = L"切换到非本机锚定端口后，本机无法直接切回，需在显示器上或对端主机操作。";
            m_inputNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(warn)));
            body.Children().Append(m_inputNotices.back().Root());
        }
    }

    // D08: sync toggle (unavailable on a single screen)
    m_syncToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, m_state.syncInputSwitch && syncEligible, false);
    m_syncToggle->SetAccessibleName(L"多屏同步切源");
    m_syncToggle->SetConfirmedValue(m_state.syncInputSwitch && syncEligible, syncEligible, false, false);
    m_syncToggle->OnRequestedValue([this, alive = m_alive](bool desired) {
        if (!alive || !*alive) return;
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(TrayProtocol::Command::SetSyncInputSwitch, desired ? 1 : 0);
        }
    });
    {
        Grid syncRow;
        AddCol(syncRow, GridUnitType::Star, 1.0);
        AddCol(syncRow, GridUnitType::Auto, 0.0);
        TextBlock syncLabel;
        syncLabel.Text(syncEligible ? L"多屏同步切源" : L"多屏同步切源（需要两块屏幕）");
        syncLabel.TextWrapping(TextWrapping::Wrap);
        syncLabel.VerticalAlignment(VerticalAlignment::Center);
        m_inputTexts.push_back(syncLabel);
        Grid::SetColumn(syncLabel, 0);
        syncRow.Children().Append(syncLabel);
        Grid::SetColumn(m_syncToggle->Root(), 1);
        syncRow.Children().Append(m_syncToggle->Root());
        body.Children().Append(syncRow);
    }

    if (syncEligible && m_state.syncInputSwitch)
    {
        int syncParam = 0;
        if (isSmart)
        {
            syncParam = m_state.source > 0 ? m_state.source : 0;
        }
        else if (m_state.selectedAnchoredInputCode != 0)
        {
            syncParam = TrayProtocol::EncodeDdcInputCommandParam(0x60, m_state.selectedAnchoredInputCode);
        }
        if (syncParam != 0)
        {
            UIBase::Base02ButtonOptions allBtn{};
            allBtn.label = L"全屏同步切换到当前端口";
            allBtn.variant = UIBase::Base02Variant::Outlined;
            allBtn.minHeight = 30.0;
            allBtn.enabled = online;
            allBtn.accessibleName = L"全部屏幕同步切换输入源";
            allBtn.onClick = [this, alive = m_alive, syncParam] {
                if (!alive || !*alive) return;
                if (m_callbacks.postCommand)
                {
                    m_callbacks.postCommand(TrayProtocol::Command::SwitchAllDisplaysInput, syncParam);
                }
            };
            m_inputButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(allBtn)));
            body.Children().Append(m_inputButtons.back().Root());
        }
    }

    if (m_state.canRelayPullBackToLocal)
    {
        UIBase::Base10NoticeOptions pull{};
        pull.kind = UIBase::Base10NoticeKind::Recoverable;
        pull.title = L"画面当前在对端主机";
        std::wstring const pullName = UITransition::Text(m_state.relayPullBackMonitorName);
        pull.reason = pullName.empty() ? std::wstring(L"可经由对端中继将输入源切回本机。")
                                       : (pullName + L" 可经由对端中继切回本机。");
        pull.actionLabel = L"中继切回本机";
        pull.onAction = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::PeerDdcRelayBack, -1);
        };
        m_inputNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(pull)));
        body.Children().Append(m_inputNotices.back().Root());
    }

    UIBase::Base01GroupOptions grpOpts{};
    grpOpts.compact = true;
    grpOpts.title = L"输入源";
    if (!isSmart) grpOpts.subtitle = L"DDC/CI · 单向切换";
    grpOpts.accessibleName = L"输入源选择";
    m_inputGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
    m_inputHost.Child(m_inputGroup->Root());
    m_inputHost.Visibility(Visibility::Visible);
    ApplyM1Theme();
}

void UIP3QuickPanel::RebuildRecoveryModule(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    bool const externalSelected = !m_summary.selected.empty() && !m_summary.selected.starts_with(L"builtin:");

    // D10: distinguish SoftDisconnected / ZeroBrightness / InputSwitched.
    UIP4DisplayLayout::DisplayOffReason reason = UIP4DisplayLayout::DisplayOffReason::None;
    int const monCount = (std::max)(0, (std::min)(m_state.monitorCount, TrayProtocol::MaxMonitors));
    bool selectedAutoYield = false;
    if (m_state.selectedMonitor >= 0 && m_state.selectedMonitor < monCount)
    {
        selectedAutoYield = m_state.monitors[m_state.selectedMonitor].isAutoSoftDisconnected;
    }
    if (m_state.selectedSoftDisconnected) reason = UIP4DisplayLayout::DisplayOffReason::SoftDisconnected;
    else if (selectedAutoYield) reason = UIP4DisplayLayout::DisplayOffReason::InputSwitched;
    else if (m_state.isScreenOff) reason = UIP4DisplayLayout::DisplayOffReason::ZeroBrightness;

    std::wstring const sig = std::wstring(externalSelected ? L"1" : L"0") + L"|" + m_summary.selected
        + L"|" + std::to_wstring(static_cast<int>(reason))
        + L"|" + (m_state.selectedCanSoftDisconnect ? L"1" : L"0")
        + L"|" + (m_state.canSwapDisplayBindings ? L"1" : L"0")
        + L"|" + std::to_wstring(snap.sequence);
    if (!force && sig == m_lastRecoverySig) return;
    m_lastRecoverySig = sig;

    m_recoveryReadouts.clear();
    m_recoveryButtons.clear();
    m_recoveryNotices.clear();
    m_recoveryGroup.reset();
    if (!externalSelected)
    {
        m_recoveryHost.Child(nullptr);
        m_recoveryHost.Visibility(Visibility::Collapsed);
        return;
    }

    StackPanel body;
    body.Orientation(Orientation::Vertical);
    body.Spacing(8.0);

    std::wstring value = L"正常显示";
    std::wstring detail;
    UITheme::SemanticTone tone = UITheme::SemanticTone::Positive;
    switch (reason)
    {
    case UIP4DisplayLayout::DisplayOffReason::SoftDisconnected:
        value = L"已软断开";
        detail = L"该屏已通过拓扑软断开，恢复后重新输出画面。";
        tone = UITheme::SemanticTone::Warning;
        break;
    case UIP4DisplayLayout::DisplayOffReason::ZeroBrightness:
        value = L"亮度归零熄屏";
        detail = L"这是软件熄屏，并非软断开；调节亮度即可唤醒。";
        tone = UITheme::SemanticTone::Warning;
        break;
    case UIP4DisplayLayout::DisplayOffReason::InputSwitched:
        value = L"输入已切走";
        detail = L"该屏输入源当前在另一台主机，可通过中继切回本机。";
        tone = UITheme::SemanticTone::Warning;
        break;
    case UIP4DisplayLayout::DisplayOffReason::None:
    default:
        break;
    }
    UIBase::Base09ReadoutOptions readoutOpts{};
    readoutOpts.compact = true;
    readoutOpts.label = L"屏幕状态";
    readoutOpts.value = value;
    readoutOpts.reason = detail;
    readoutOpts.tone = tone;
    m_recoveryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(readoutOpts)));
    body.Children().Append(m_recoveryReadouts.back().Root());

    // D12: per-display CCD soft-disconnect / restore, last active screen protected.
    bool const restoring = m_state.selectedSoftDisconnected;
    UIBase::Base02ButtonOptions softBtn{};
    softBtn.label = restoring ? L"恢复此屏" : L"软断开此屏";
    softBtn.variant = restoring ? UIBase::Base02Variant::Prominent : UIBase::Base02Variant::Outlined;
    softBtn.minHeight = 30.0;
    softBtn.enabled = restoring || m_state.selectedCanSoftDisconnect;
    softBtn.accessibleName = restoring ? L"恢复被软断开的屏幕" : L"软断开当前屏幕";
    softBtn.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(TrayProtocol::Command::ToggleDisplaySoftDisconnect, -1); // -1 == current selected screen
        }
    };
    m_recoveryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(softBtn)));
    body.Children().Append(m_recoveryButtons.back().Root());

    if (!restoring && !m_state.selectedCanSoftDisconnect)
    {
        UIBase::Base10NoticeOptions guard{};
        guard.kind = UIBase::Base10NoticeKind::Restricted;
        guard.title = L"至少保留一块屏幕显示画面";
        m_recoveryNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(guard)));
        body.Children().Append(m_recoveryNotices.back().Root());
    }

    if (m_state.canSwapDisplayBindings)
    {
        UIBase::Base02ButtonOptions swapBtn{};
        swapBtn.label = L"互换屏幕对应";
        swapBtn.variant = UIBase::Base02Variant::Outlined;
        swapBtn.minHeight = 30.0;
        swapBtn.accessibleName = L"互换两台外接屏与物理屏幕的配置对应";
        swapBtn.onClick = [this, alive = m_alive] {
            if (!alive || !*alive) return;
            if (m_callbacks.postCommand) m_callbacks.postCommand(TrayProtocol::Command::SwapDisplayBindings, 0);
        };
        m_recoveryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(swapBtn)));
        body.Children().Append(m_recoveryButtons.back().Root());
    }

    UIBase::Base01GroupOptions grpOpts{};
    grpOpts.compact = true;
    grpOpts.accessibleName = L"屏幕恢复与软断开";
    m_recoveryGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
    m_recoveryHost.Child(m_recoveryGroup->Root());
    m_recoveryHost.Visibility(Visibility::Visible);
    ApplyM1Theme();
}
