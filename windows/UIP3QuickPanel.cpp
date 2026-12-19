#include "pch.h"
#include "UIP3QuickPanel.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <limits>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "LiquidGlass.h"
#include "Log.h"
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
        if (m_root && m_previewKeyDownToken.value)
        {
            m_root.PreviewKeyDown(m_previewKeyDownToken);
            m_previewKeyDownToken = {};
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
    m_headerStack.Spacing(10.0);
    m_headerStack.Padding(UIThemeWin::ToThickness(16.0, 14.0, 16.0, 10.0));
    Grid::SetRow(m_headerStack, 0);

    Grid topBar;
    AddCol(topBar, GridUnitType::Star, 1.0);
    AddCol(topBar, GridUnitType::Auto, 0.0);
    topBar.ColumnSpacing(8.0);

    StackPanel titleBox;
    titleBox.Orientation(Orientation::Vertical);
    titleBox.Spacing(1.0);
    titleBox.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(titleBox, 0);

    m_eyebrowText = TextBlock();
    m_eyebrowText.Text(L"MiDisplay");
    titleBox.Children().Append(m_eyebrowText);

    m_titleText = TextBlock();
    m_titleText.Text(L"未连接显示器");
    m_titleText.MaxLines(1);
    m_titleText.TextTrimming(TextTrimming::CharacterEllipsis);
    titleBox.Children().Append(m_titleText);
    topBar.Children().Append(titleBox);

    StackPanel actionRow;
    actionRow.Orientation(Orientation::Horizontal);
    actionRow.Spacing(6.0);
    actionRow.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(actionRow, 1);

    UIBase::Base02ButtonOptions refreshOpts{};
    refreshOpts.label = L"刷新";
    refreshOpts.leadingGlyph = L"\uE72C";
    refreshOpts.variant = UIBase::Base02Variant::Outlined;
    refreshOpts.minHeight = 30.0;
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
    ccOpts.variant = UIBase::Base02Variant::Outlined;
    ccOpts.minHeight = 30.0;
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
    for (auto tab : UIP3Shell::kAllQuickTabs)
    {
        UIBase::Base05OptionItem item{};
        item.id = QuickTabIdUtf8(tab);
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
    calOpts.label = L"实屏校准";
    calOpts.leadingGlyph = L"\uE7FB";
    calOpts.variant = UIBase::Base02Variant::Outlined;
    calOpts.minHeight = 30.0;
    calOpts.accessibleName = L"开始或退出实屏校准";
    calOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(
                TrayProtocol::Command::SetScreenCalibration,
                m_state.screenCalibrationActive ? 0 : 1);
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

    // INTERACTION.md §3.2 Esc priority: Calibration -> Active Drag -> Dismiss Quick Panel (never quits app)
    m_previewKeyDownToken = m_root.PreviewKeyDown([this, alive = m_alive](auto const&, KeyRoutedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.Key() != winrt::Windows::System::VirtualKey::Escape) return;

        UIP3Shell::EscContext ctx{};
        ctx.calibrationActive = m_state.screenCalibrationActive;
        ctx.inAppTransientActive = m_brightnessFlow.IsDragging();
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
    brightGroupOpts.title = L"亮度控制";
    brightGroupOpts.subtitle = L"按稳定屏幕身份锁定写入，拖动中断不落盘";
    brightGroupOpts.accessibleName = L"亮度控制分组";
    m_brightnessGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, brightnessBody, std::move(brightGroupOpts)));
    m_screenTabHost.Children().Append(m_brightnessGroup->Root());

    // 3. E06 Guidance container (Builtin-only / All-offline recovery / No displays)
    m_guidanceHost = Border();
    m_guidanceHost.Visibility(Visibility::Collapsed);
    m_screenTabHost.Children().Append(m_guidanceHost);
}

void UIP3QuickPanel::BuildSynergyTab()
{
    auto const& snap = m_themeRuntime.Snapshot();
    m_synergyTabHost.Children().Clear();
    m_summaryGroups.clear();
    m_summaryButtons.clear();
    m_summaryReadouts.clear();
    m_summaryProgress.clear();

    StackPanel content;
    content.Orientation(Orientation::Vertical);
    content.Spacing(10.0);

    std::wstring peerVal = m_state.peerControlConnected ? L"已连接" : (m_state.peerPaired ? L"已配对未连接" : L"单机模式");
    std::wstring peerReason;
    if (m_state.peerControlConnected)
    {
        std::wstring hostName = UITransition::Text(m_state.peerHostName);
        peerReason = hostName.empty() ? L"对端主机在线" : hostName;
        if (m_state.peerRttMs >= 0)
        {
            peerReason += L" \u00B7 RTT " + std::to_wstring(m_state.peerRttMs) + L" ms";
        }
    }
    UIBase::Base09ReadoutOptions peerOpts{};
    peerOpts.label = L"双机协同连接";
    peerOpts.value = peerVal;
    peerOpts.reason = peerReason;
    peerOpts.tone = m_state.peerControlConnected
        ? UITheme::SemanticTone::Positive
        : UITheme::SemanticTone::Neutral;
    m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(peerOpts)));
    content.Children().Append(m_summaryReadouts.back().Root());

    std::wstring kvmVal = L"未开启";
    UITheme::SemanticTone kvmTone = UITheme::SemanticTone::Neutral;
    if (m_state.kvmEnabled && m_state.kvmCrossingActive)
    {
        kvmVal = m_state.kvmCursorLockedOnPeer ? L"光标已锁定" : L"跨屏键鼠运行中";
        kvmTone = m_state.kvmCursorLockedOnPeer
            ? UITheme::SemanticTone::Warning
            : UITheme::SemanticTone::Positive;
    }
    UIBase::Base09ReadoutOptions kvmOpts{};
    kvmOpts.label = L"键鼠共享";
    kvmOpts.value = kvmVal;
    kvmOpts.tone = kvmTone;
    m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(kvmOpts)));
    content.Children().Append(m_summaryReadouts.back().Root());

    // Flat Base-11 progress if any active/paused transfer exists
    int const tCount = (std::max)(0, (std::min)(m_state.transferCount, TrayProtocol::MaxTransferSlots));
    bool showedTransfer = false;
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
        m_summaryProgress.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(progOpts)));
        content.Children().Append(m_summaryProgress.back().Root());
        showedTransfer = true;
        break;
    }
    if (!showedTransfer)
    {
        UIBase::Base09ReadoutOptions txOpts{};
        txOpts.label = L"文件传输";
        txOpts.value = L"空闲";
        txOpts.tone = UITheme::SemanticTone::Neutral;
        m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(txOpts)));
        content.Children().Append(m_summaryReadouts.back().Root());
    }

    UIBase::Base02ButtonOptions jumpOpts{};
    jumpOpts.label = L"在控制中心管理协同";
    jumpOpts.variant = UIBase::Base02Variant::Standard;
    jumpOpts.minHeight = 32.0;
    jumpOpts.accessibleName = L"打开多机协同设置";
    jumpOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        HidePanel();
        if (m_callbacks.openControlCenterRoute)
        {
            m_callbacks.openControlCenterRoute({ UITransition::Page::Peer }, true);
        }
    };
    m_summaryButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(jumpOpts)));
    content.Children().Append(m_summaryButtons.back().Root());

    UIBase::Base01GroupOptions grpOpts{};
    grpOpts.title = L"多机协同摘要";
    grpOpts.subtitle = L"只读状态预览，完整配置请在控制中心操作";
    m_summaryGroups.push_back(UIBase::CreateBase01Group(snap, content, std::move(grpOpts)));
    m_synergyTabHost.Children().Append(m_summaryGroups.back().Root());
}

void UIP3QuickPanel::BuildAudioTab()
{
    auto const& snap = m_themeRuntime.Snapshot();
    m_audioTabHost.Children().Clear();
    m_summaryGroups.clear();
    m_summaryButtons.clear();
    m_summaryReadouts.clear();
    m_summaryProgress.clear();

    StackPanel content;
    content.Orientation(Orientation::Vertical);
    content.Spacing(10.0);

    std::wstring outName = UITransition::Text(m_state.audioOutputName);
    if (outName.empty()) outName = L"系统默认输出";

    UIBase::Base09ReadoutOptions outOpts{};
    outOpts.label = L"当前音频输出";
    outOpts.value = outName;
    outOpts.reason = L"已发现 " + std::to_wstring((std::max)(0, m_state.audioOutputCount)) + L" 个输出设备";
    outOpts.tone = (m_state.audioOutputCount > 0)
        ? UITheme::SemanticTone::Positive
        : UITheme::SemanticTone::Neutral;
    m_summaryReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(outOpts)));
    content.Children().Append(m_summaryReadouts.back().Root());

    UIBase::Base09ReadoutOptions aecOpts{};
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

    if (m_airBackdrop)
    {
        LiquidGlass::ApplyAirBackdrop(m_airBackdrop, palette, false);
    }
    if (m_eyebrowText)
    {
        UIThemeWin::ApplyFontSpec(m_eyebrowText, snap.tokens.typeCaption, scale);
        m_eyebrowText.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    }
    if (m_titleText)
    {
        UIThemeWin::ApplyFontSpec(m_titleText, snap.tokens.typeSection, scale);
        m_titleText.FontSize((std::max)(15.0, 16.0 * scale));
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
        opts.reason = L"尚未获取到硬件亮度读数（不假冒 0%），请稍候或刷新状态。";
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
            for (auto const& s : m_summary.screens)
            {
                if (s.id.empty()) continue;
                UIBase::Base05OptionItem item{};
                item.id = Util::WideToUtf8(s.id);
                item.label = s.name.empty() ? L"显示器" : s.name;
                item.enabled = true;
                item.accessibleName = item.label + (s.online ? L"，在线" : L"，离线");
                opts.items.push_back(std::move(item));
            }
            if (!m_summary.selected.empty())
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
                emptyLbl.Text(L"未发现显示器");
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
        else if (m_screenSelector && !m_summary.selected.empty())
        {
            m_screenSelector->SetSelectedIds({ Util::WideToUtf8(m_summary.selected) });
        }

        if (m_detailBtn)
        {
            m_detailBtn->SetEnabled(!m_summary.selected.empty());
        }

        SyncBrightnessSliderFromFlow(false);
        RefreshHotplugOrStateNotice();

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
    if (m_titleText)
    {
        m_titleText.Text(winrt::hstring(ActiveScreenDisplayName()));
    }
    if (m_calibrationBtn)
    {
        bool const active = m_state.screenCalibrationActive;
        bool const canCalibrate = active || TotalActiveDisplayCount() >= 2;
        m_calibrationBtn->SetLabel(active ? L"完成校准" : L"实屏校准");
        m_calibrationBtn->SetSelected(active);
        m_calibrationBtn->SetEnabled(canCalibrate);
    }
}

void UIP3QuickPanel::CancelActiveBrightnessDrag()
{
    if (!m_brightnessFlow.IsDragging()) return;
    m_brightnessFlow.CancelDrag(UIP3Shell::DragEndReason::Cancelled);
    m_themeRuntime.EndInteraction();
    SyncBrightnessSliderFromFlow(true);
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
    std::wstring sig = std::to_wstring(static_cast<int>(m_session.ActiveTab()))
        + L"|" + std::to_wstring(m_state.peerControlConnected ? 1 : 0)
        + L"|" + std::to_wstring(m_state.peerPaired ? 1 : 0)
        + L"|" + std::to_wstring(m_state.peerRttMs)
        + L"|" + UITransition::Text(m_state.peerHostName)
        + L"|" + std::to_wstring(m_state.kvmEnabled ? 1 : 0)
        + L"|" + std::to_wstring(m_state.kvmCrossingActive ? 1 : 0)
        + L"|" + std::to_wstring(m_state.kvmCursorLockedOnPeer ? 1 : 0)
        + L"|" + std::to_wstring(m_state.transferCount)
        + L"|" + std::to_wstring(m_state.transferPercent)
        + L"|" + std::to_wstring(m_state.audioOutputCount)
        + L"|" + UITransition::Text(m_state.audioOutputName)
        + L"|" + std::to_wstring(m_state.autoSpeakerAecEnabled ? 1 : 0)
        + L"|" + std::to_wstring(m_state.aecCurrentlyActive ? 1 : 0);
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
