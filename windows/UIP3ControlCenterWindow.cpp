#include "pch.h"
#include "UIP3ControlCenterWindow.h"

#include <algorithm>
#include <cmath>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "LiquidGlass.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace
{
    constexpr double kControlCenterDefaultWidthDip = 780.0;
    constexpr double kControlCenterDefaultHeightDip = 680.0;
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
            ApplyThemeVisuals();
            RebuildSidebar(true);
            SwitchVisiblePage(m_navState.CurrentRoute().page, true);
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
    backOpts.minHeight = 30.0;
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
    fwdOpts.minHeight = 30.0;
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

    UIBase::Base02ButtonOptions refOpts{};
    refOpts.label = L"刷新状态";
    refOpts.leadingGlyph = L"\uE72C";
    refOpts.variant = UIBase::Base02Variant::Outlined;
    refOpts.minHeight = 30.0;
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
    m_sidebarStack.Spacing(10.0);
    m_sidebarStack.Padding(UIThemeWin::ToThickness(12.0, 12.0, 12.0, 16.0));
    sidebarScroll.Content(m_sidebarStack);
    bodySplit.Children().Append(sidebarScroll);

    m_sidebarDivider = Border();
    m_sidebarDivider.Width(1.0);
    m_sidebarDivider.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetColumn(m_sidebarDivider, 1);
    bodySplit.Children().Append(m_sidebarDivider);

    ScrollViewer contentScroll;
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
    BuildDisplayPagePersistent();
    contentOuter.Children().Append(m_displayPageHost);

    m_themePageHost = StackPanel();
    m_themePageHost.Orientation(Orientation::Vertical);
    m_themePageHost.Spacing(14.0);
    m_themePageHost.Visibility(Visibility::Collapsed);
    contentOuter.Children().Append(m_themePageHost);

    contentScroll.Content(contentOuter);
    bodySplit.Children().Append(contentScroll);
    m_root.Children().Append(bodySplit);

    // INTERACTION.md §3.2 Esc priority: Calibration -> Active Drag -> Hide Control Center (never quits app)
    m_previewKeyDownToken = m_root.PreviewKeyDown([this, alive = m_alive](auto const&, KeyRoutedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.Key() != winrt::Windows::System::VirtualKey::Escape) return;

        UIP3Shell::EscContext ctx{};
        ctx.calibrationActive = m_state.screenCalibrationActive;
        ctx.inAppTransientActive = m_brightnessFlow.IsDragging();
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
            CancelActiveBrightnessDrag();
            args.Handled(true);
            break;
        case UIP3Shell::EscAction::HideControlCenter:
            Hide();
            args.Handled(true);
            break;
        default:
            break;
        }
    });

    m_window.Content(m_root);
    m_window.SetTitleBar(m_dragRegion);
}

void UIP3ControlCenterWindow::BuildDisplayPagePersistent()
{
    auto const& snap = m_themeRuntime.Snapshot();

    // 1. Display-01 Screen selector container
    m_displaySelectorHost = Border();
    m_displayPageHost.Children().Append(m_displaySelectorHost);

    // 2. Display-02 Brightness card (shared BrightnessFlowController hotplug lock)
    StackPanel brightnessBody;
    brightnessBody.Orientation(Orientation::Vertical);
    brightnessBody.Spacing(10.0);

    m_displayBrightnessSlider = UIBase::Base06RangeSliderControl(snap, 1.0, 100.0, 1.0, L"%", false);
    m_displayBrightnessSlider.SetWheelEnabled(true);
    m_displayBrightnessSlider.SetAccessibleName(L"显示器，亮度");
    m_displayBrightnessSlider.SyncUnknown(false);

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
            RefreshDisplayHotplugOrStateNotice();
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
            SyncDisplayBrightnessSlider(true);
            RefreshDisplayHotplugOrStateNotice();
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
                    SyncDisplayBrightnessSlider(true);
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
            SyncDisplayBrightnessSlider(false);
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
        SyncDisplayBrightnessSlider(false);
        RefreshDisplayHotplugOrStateNotice();
    };
    sliderCbs.onCancel = [this, alive = m_alive](UIBase::Base06CommitReason reason) {
        if (!alive || !*alive) return;
        m_themeRuntime.EndInteraction();
        m_brightnessFlow.CancelDrag(
            reason == UIBase::Base06CommitReason::CaptureLost
                ? UIP3Shell::DragEndReason::CaptureLost
                : UIP3Shell::DragEndReason::Cancelled);
        SyncDisplayBrightnessSlider(true);
    };
    m_displayBrightnessSlider.SetCallbacks(std::move(sliderCbs));
    brightnessBody.Children().Append(m_displayBrightnessSlider.Root());

    m_displayNoticeHost = Border();
    m_displayNoticeHost.Visibility(Visibility::Collapsed);
    brightnessBody.Children().Append(m_displayNoticeHost);

    UIBase::Base01GroupOptions brightOpts{};
    brightOpts.title = L"显示器亮度（Display-02）";
    brightOpts.subtitle = L"与快捷面板共享稳定身份锁与热插拔中断保护";
    brightOpts.accessibleName = L"显示器亮度控制";
    m_displayBrightnessGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, brightnessBody, std::move(brightOpts)));
    m_displayPageHost.Children().Append(m_displayBrightnessGroup->Root());

    // 3. Link to legacy Monitor Settings for unmigrated M1/M2 advanced controls
    StackPanel legacyBody;
    legacyBody.Orientation(Orientation::Vertical);
    legacyBody.Spacing(10.0);

    TextBlock legacyHint;
    legacyHint.Text(L"输入源端口学习、无线 ADB / 蓝牙配对、排列画布与高级硬件调光将在后续批次迁移，当前可直接跳转经典显示器设置。");
    legacyHint.TextWrapping(TextWrapping::Wrap);
    UIThemeWin::ApplyFontSpec(legacyHint, snap.tokens.typeCaption, snap.environment.fontScale);
    legacyHint.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    legacyBody.Children().Append(legacyHint);

    UIBase::Base02ButtonOptions legacyBtnOpts{};
    legacyBtnOpts.label = L"打开经典显示器高级设置";
    legacyBtnOpts.leadingGlyph = L"\uE713";
    legacyBtnOpts.variant = UIBase::Base02Variant::Outlined;
    legacyBtnOpts.minHeight = 32.0;
    legacyBtnOpts.accessibleName = L"打开经典显示器高级设置";
    legacyBtnOpts.onClick = [this, alive = m_alive] {
        if (!alive || !*alive) return;
        if (m_callbacks.openLegacyMonitorsPane)
        {
            m_callbacks.openLegacyMonitorsPane();
        }
    };
    m_legacyMonitorsBtn = std::make_unique<UIBase::Base02Button>(
        UIBase::CreateBase02ActionButton(snap, std::move(legacyBtnOpts)));
    legacyBody.Children().Append(m_legacyMonitorsBtn->Root());

    UIBase::Base01GroupOptions legacyGrpOpts{};
    legacyGrpOpts.title = L"高级显示器配置（经典兼容入口）";
    m_legacyFallbackGroup = std::make_unique<UIBase::Base01Group>(
        UIBase::CreateBase01Group(snap, legacyBody, std::move(legacyGrpOpts)));
    m_displayPageHost.Children().Append(m_legacyFallbackGroup->Root());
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

    ApplyTitleBarTheme();
    if (m_airBackdrop)
    {
        LiquidGlass::ApplyAirBackdrop(m_airBackdrop, palette, false);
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
    if (m_displaySelector) m_displaySelector->ApplySnapshot(snap);
    if (m_displayBrightnessGroup) m_displayBrightnessGroup->ApplySnapshot(snap);
    m_displayBrightnessSlider.ApplySnapshot(snap);
    if (m_legacyFallbackGroup) m_legacyFallbackGroup->ApplySnapshot(snap);
    if (m_legacyMonitorsBtn) m_legacyMonitorsBtn->ApplySnapshot(snap);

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
        groupBox.Spacing(4.0);

        TextBlock groupHdr;
        groupHdr.Text(winrt::hstring(UIP3Shell::NavGroupTitle(group)));
        groupHdr.Margin(UIThemeWin::ToThickness(6.0, 2.0, 6.0, 2.0));
        UIThemeWin::ApplyFontSpec(groupHdr, snap.tokens.typeCaption, scale);
        groupHdr.FontWeight(UIThemeWin::ToFontWeight(600));
        groupHdr.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
        groupBox.Children().Append(groupHdr);

        for (auto const& item : UIP3Shell::PagesInGroup(group))
        {
            bool const isSelected = (item.page == activePage);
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
        if (m_navState.CurrentRoute().page == UITransition::Page::Display)
        {
            UpdateDisplayPage(true);
        }
    };
    m_missingTargetNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
    m_missingTargetNoticeHost.Child(m_missingTargetNotice->Root());
    m_missingTargetNoticeHost.Visibility(Visibility::Visible);
}

void UIP3ControlCenterWindow::SwitchVisiblePage(UITransition::Page page, bool forceRebuild)
{
    if (m_homePageHost)
    {
        m_homePageHost.Visibility(page == UITransition::Page::Home ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_displayPageHost)
    {
        m_displayPageHost.Visibility(page == UITransition::Page::Display ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_themePageHost)
    {
        m_themePageHost.Visibility(page == UITransition::Page::Theme ? Visibility::Visible : Visibility::Collapsed);
    }

    if (page == UITransition::Page::Home)
    {
        std::wstring const sig = BuildHomeSignature() + L"|" + std::to_wstring(m_themeRuntime.Snapshot().sequence);
        if (forceRebuild || sig != m_lastHomeSig)
        {
            m_lastHomeSig = sig;
            RebuildHomePage();
        }
    }
    else if (page == UITransition::Page::Display)
    {
        UpdateDisplayPage(forceRebuild);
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

    m_homePageHost.Children().Clear();
    m_homeGroups.clear();
    m_homeRows.clear();
    m_homeReadouts.clear();
    m_homeNotices.clear();
    m_homeProgress.clear();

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
    dispGrpOpts.title = L"桌面屏幕概览";
    dispGrpOpts.subtitle = L"只读状态总览，点击任意屏幕跳转到对应详情页";
    m_homeGroups.push_back(UIBase::CreateBase01Group(snap, displaysList, std::move(dispGrpOpts)));
    m_homePageHost.Children().Append(m_homeGroups.back().Root());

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
    seamRowOpts.summary = L"只读入口，点击前往排列与实屏校准";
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
    audRowOpts.summary = L"只读摘要，点击前往音频协同设置";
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

void UIP3ControlCenterWindow::UpdateDisplayPage(bool force)
{
    auto const& snap = m_themeRuntime.Snapshot();
    bool const suspendedByMissingNotice = !m_navState.MissingTargetNotice().empty();
    std::wstring const selSig = BuildDisplaySelectorSignature()
        + L"|" + (suspendedByMissingNotice ? L"1" : L"0")
        + L"|" + std::to_wstring(snap.sequence);
    if (force || selSig != m_lastDisplaySelectorSig)
    {
        m_lastDisplaySelectorSig = selSig;
        UIBase::Base05OptionGroupOptions opts{};
        opts.selectionMode = UIBase::Base05SelectionMode::Single;
        opts.accessibleName = L"控制中心显示器选择";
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
        if (!suspendedByMissingNotice && !m_summary.selected.empty())
        {
            opts.selectedIds = { Util::WideToUtf8(m_summary.selected) };
        }
        opts.onSelectionRequested = [this, alive = m_alive](std::string const& utf8Id, bool desired) {
            if (!alive || !*alive) return;
            if (!desired) return;
            std::wstring const targetId = Util::Utf8ToWide(utf8Id);
            if (targetId.empty()) return;
            m_hotplugNoticeText.clear();
            if (!m_navState.MissingTargetNotice().empty())
            {
                m_navState.ClearMissingTargetNotice();
                UpdateToolbarAndNotices();
                if (m_displaySelector)
                {
                    m_displaySelector->SetSelectedIds({ utf8Id });
                }
                SyncDisplayBrightnessSlider(true);
                RefreshDisplayHotplugOrStateNotice();
            }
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
            m_displaySelector.reset();
            UIBase::Base10NoticeOptions emptyOpts{};
            emptyOpts.kind = UIBase::Base10NoticeKind::Empty;
            emptyOpts.title = L"未检测到显示器";
            emptyOpts.reason = L"连接显示器后即可在此按稳定身份调节亮度。";
            m_displayEmptyNotice = UIBase::CreateBase10InlineNotice(snap, std::move(emptyOpts));
            m_displaySelectorHost.Child(m_displayEmptyNotice->Root());
        }
        else
        {
            m_displayEmptyNotice.reset();
            m_displaySelector = std::make_unique<UIBase::Base05OptionGroup>(
                UIBase::CreateBase05OptionGroup(snap, std::move(opts)));
            m_displaySelectorHost.Child(m_displaySelector->Root());
        }
    }
    else if (m_displaySelector)
    {
        if (suspendedByMissingNotice || m_summary.selected.empty())
        {
            m_displaySelector->SetSelectedIds({});
        }
        else
        {
            m_displaySelector->SetSelectedIds({ Util::WideToUtf8(m_summary.selected) });
        }
    }

    SyncDisplayBrightnessSlider(false);
    RefreshDisplayHotplugOrStateNotice();
}

void UIP3ControlCenterWindow::SyncDisplayBrightnessSlider(bool forceResetDrag)
{
    if (!m_navState.MissingTargetNotice().empty())
    {
        m_displayBrightnessSlider.SetAccessibleName(L"显示器，亮度");
        m_displayBrightnessSlider.SetBounds(1.0, 100.0, 1.0, L"%");
        m_displayBrightnessSlider.SyncUnsupported();
        return;
    }

    auto const* selected = m_summary.Target(m_summary.selected);
    m_displayBrightnessSlider.SetAccessibleName(ActiveScreenDisplayName() + L"，亮度");

    if (!selected)
    {
        m_displayBrightnessSlider.SetBounds(1.0, 100.0, 1.0, L"%");
        m_displayBrightnessSlider.SyncUnsupported();
        return;
    }

    int const minVal = UITransition::MinimumBrightness(selected->id);
    m_displayBrightnessSlider.SetBounds(static_cast<double>(minVal), 100.0, 1.0, L"%");

    if (!forceResetDrag && m_brightnessFlow.IsDragging() && m_brightnessFlow.ShouldIgnoreReadback(selected->id))
    {
        return;
    }

    auto const avail = UIP3Shell::BrightnessFlowController::ResolveAvailability(selected->id, m_summary);
    switch (avail)
    {
    case UITheme::RangeAvailability::Unsupported:
        m_displayBrightnessSlider.SyncUnsupported();
        break;
    case UITheme::RangeAvailability::Unknown:
        m_displayBrightnessSlider.SyncUnknown(false);
        break;
    case UITheme::RangeAvailability::Available:
        if (selected->brightness.has_value())
        {
            if (forceResetDrag)
            {
                m_displayBrightnessSlider.SyncValue(static_cast<double>(*selected->brightness), false, false, false);
            }
            m_displayBrightnessSlider.SyncValue(static_cast<double>(*selected->brightness), true, false, false);
        }
        else
        {
            m_displayBrightnessSlider.SyncUnknown(false);
        }
        break;
    }
}

void UIP3ControlCenterWindow::RefreshDisplayHotplugOrStateNotice()
{
    if (!m_displayNoticeHost) return;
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
        opts.reason = L"显示器暂不可达，请检查连接或刷新状态。";
        sig = L"offline|" + selected->id;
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
        opts.title = L"亮度读数未知";
        opts.reason = L"尚未获取到硬件亮度值（不假冒 0%），请稍候或刷新。";
        sig = L"unknown|" + selected->id;
    }

    sig += L"|" + std::to_wstring(snap.sequence);
    if (sig == m_lastDisplayNoticeSig) return;
    m_lastDisplayNoticeSig = sig;

    if (!show)
    {
        m_displayStateNotice.reset();
        m_displayNoticeHost.Child(nullptr);
        m_displayNoticeHost.Visibility(Visibility::Collapsed);
        return;
    }

    m_displayStateNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
    m_displayNoticeHost.Child(m_displayStateNotice->Root());
    m_displayNoticeHost.Visibility(Visibility::Visible);
}

void UIP3ControlCenterWindow::RebuildThemePage()
{
    // Shell-07 Appearance & Theme Center Skeleton:
    // Top: Module visibility preferences (E07, shared with Shell-04).
    // Bottom: Read-only active theme metadata + built-in catalog + preview override indicator + P5 notice.
    if (!m_themePageHost) return;
    auto const& snap = m_themeRuntime.Snapshot();
    UIP3Shell::ModuleVisibilityPrefs prefs{};
    prefs.showPictureControls = m_state.showPictureControls;
    prefs.showDisplayCard = m_state.showDisplayCard;
    prefs.showAudioMixer = m_state.showAudioMixerInPanel;
    auto const skeleton = m_themeRuntime.BuildSkeletonState(prefs);

    m_themePageHost.Children().Clear();
    m_themeGroups.clear();
    m_themeRows.clear();
    m_themeToggles.clear();
    m_themeReadouts.clear();
    m_themeNotices.clear();

    // Top Group: Module Visibility (E07)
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
        L"控制面板内是否展示画面模式与局部控光模块（不停止后台服务）",
        L"\uE790",
        skeleton.moduleVisibility.showPictureControls,
        true,
        TrayProtocol::Command::SetShowPictureControls);
    addVisRow(
        L"显示物理屏幕卡片",
        L"控制面板内是否展示物理屏幕摘要卡片",
        L"\uE7F4",
        skeleton.moduleVisibility.showDisplayCard,
        true,
        TrayProtocol::Command::SetShowDisplayCard);
    addVisRow(
        L"显示音频混音卡",
        L"控制面板内是否展示跨设备音频混合器",
        L"\uE767",
        skeleton.moduleVisibility.showAudioMixer,
        false,
        TrayProtocol::Command::SetShowAudioMixer);

    UIBase::Base01GroupOptions visGrpOpts{};
    visGrpOpts.title = L"面板模块显示偏好";
    visGrpOpts.subtitle = L"与托盘右键菜单共享同一份显示偏好，仅控制界面显隐";
    m_themeGroups.push_back(UIBase::CreateBase01Group(snap, visList, std::move(visGrpOpts)));
    m_themePageHost.Children().Append(m_themeGroups.back().Root());

    // Bottom Group: Read-Only Theme Center Skeleton (ZERO live apply / ZERO registry writes)
    StackPanel themeBody;
    themeBody.Orientation(Orientation::Vertical);
    themeBody.Spacing(12.0);

    Grid metaGrid;
    AddCol(metaGrid, GridUnitType::Star, 1.0);
    AddCol(metaGrid, GridUnitType::Star, 1.0);
    metaGrid.ColumnSpacing(12.0);

    UIBase::Base09ReadoutOptions activeThemeOpts{};
    activeThemeOpts.label = L"当前生效主题";
    activeThemeOpts.value = m_themeRuntime.ActiveThemeDisplayName();
    activeThemeOpts.reason = L"ID: " + skeleton.activeThemeId
        + L" \u00B7 " + (skeleton.isPreviewInjected ? L"只读环境变量预览覆盖" : L"默认内置主题");
    activeThemeOpts.tone = skeleton.isPreviewInjected
        ? UITheme::SemanticTone::Warning
        : UITheme::SemanticTone::Positive;
    m_themeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(activeThemeOpts)));
    Grid::SetColumn(m_themeReadouts.back().Root(), 0);
    metaGrid.Children().Append(m_themeReadouts.back().Root());

    UIBase::Base09ReadoutOptions modeOpts{};
    modeOpts.label = L"外观模式";
    modeOpts.value = AppearanceLabel(skeleton.activeAppearance);
    modeOpts.reason = L"当前实际渲染：" + ResolvedModeLabel(snap.effectiveMode);
    modeOpts.tone = UITheme::SemanticTone::Neutral;
    m_themeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(modeOpts)));
    Grid::SetColumn(m_themeReadouts.back().Root(), 1);
    metaGrid.Children().Append(m_themeReadouts.back().Root());

    themeBody.Children().Append(metaGrid);

    // Built-in theme catalog (read-only rows)
    StackPanel catalogStack;
    catalogStack.Orientation(Orientation::Vertical);
    catalogStack.Spacing(4.0);
    for (size_t i = 0; i < skeleton.availableThemeIds.size(); ++i)
    {
        std::wstring const tid(skeleton.availableThemeIds[i]);
        bool const isCurrent = (tid == skeleton.activeThemeId);
        std::wstring const title = (tid == UIP3Shell::kThemeLiquidGlass)
            ? L"Liquid Glass（默认）"
            : L"Hybrid Neumorphism（官方二号主题）";

        UIBase::Base09ReadoutOptions tagOpts{};
        tagOpts.label = L"状态";
        tagOpts.value = isCurrent ? L"当前生效" : L"内置就绪";
        tagOpts.tone = isCurrent ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral;
        m_themeReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(tagOpts)));

        UIBase::Base03RowOptions rowOpts{};
        rowOpts.title = title;
        rowOpts.summary = L"标识：" + tid;
        rowOpts.iconGlyph = L"\uE790";
        rowOpts.mode = UIBase::Base03Mode::ReadOnly;
        rowOpts.showSeparator = (i + 1 < skeleton.availableThemeIds.size());
        rowOpts.trailingControl = m_themeReadouts.back().Root();
        m_themeRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
        catalogStack.Children().Append(m_themeRows.back().Root());
    }
    themeBody.Children().Append(catalogStack);

    UIBase::Base10NoticeOptions p5NoticeOpts{};
    p5NoticeOpts.kind = UIBase::Base10NoticeKind::Restricted;
    p5NoticeOpts.title = L"动态主题切换将在 P5 阶段解锁";
    p5NoticeOpts.reason = L"当前版本为只读主题中心骨架，不写入注册表配置；开发者可通过环境变量 MIDISPLAY_UI_THEME_ID 与 MIDISPLAY_UI_APPEARANCE 进行内存级只读预览。";
    m_themeNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(p5NoticeOpts)));
    themeBody.Children().Append(m_themeNotices.back().Root());

    UIBase::Base01GroupOptions themeGrpOpts{};
    themeGrpOpts.title = L"外观与主题中心（只读骨架）";
    m_themeGroups.push_back(UIBase::CreateBase01Group(snap, themeBody, std::move(themeGrpOpts)));
    m_themePageHost.Children().Append(m_themeGroups.back().Root());
}

void UIP3ControlCenterWindow::CancelActiveBrightnessDrag()
{
    if (!m_brightnessFlow.IsDragging()) return;
    m_brightnessFlow.CancelDrag(UIP3Shell::DragEndReason::Cancelled);
    m_themeRuntime.EndInteraction();
    SyncDisplayBrightnessSlider(true);
}

void UIP3ControlCenterWindow::PresentRoute(
    UITransition::Route const& route,
    UITransition::Summary const& summary,
    uint64_t revision)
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
    Show();
}

void UIP3ControlCenterWindow::ApplyState(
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

    m_navState.ReconcileSummary(m_summary);

    bool const themeChanged = m_themeRuntime.RefreshEnvironment()
        || (m_themeRuntime.Snapshot().sequence != m_lastThemeSequence);
    if (themeChanged)
    {
        ApplyThemeVisuals();
    }

    RebuildSidebar(themeChanged);
    UpdateToolbarAndNotices();
    SwitchVisiblePage(m_navState.CurrentRoute().page, themeChanged || dragInterrupted);
    if (dragInterrupted)
    {
        SyncDisplayBrightnessSlider(true);
    }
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
        if (maxW >= 640.0) wDip = (std::min)(wDip, maxW);
        if (maxH >= 500.0) hDip = (std::min)(hDip, maxH);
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
    CancelActiveBrightnessDrag();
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

std::wstring UIP3ControlCenterWindow::ActiveScreenDisplayName() const
{
    if (auto const* selected = m_summary.Target(m_summary.selected))
    {
        return selected->name.empty() ? L"显示器" : selected->name;
    }
    return L"显示器";
}

std::wstring UIP3ControlCenterWindow::BuildDisplaySelectorSignature() const
{
    std::wstring sig = m_summary.selected;
    for (auto const& s : m_summary.screens)
    {
        sig += L"|" + s.id + L":" + s.name + L":" + (s.online ? L"1" : L"0");
    }
    return sig;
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
    return std::to_wstring(m_state.showPictureControls ? 1 : 0)
        + L"|" + std::to_wstring(m_state.showDisplayCard ? 1 : 0)
        + L"|" + std::to_wstring(m_state.showAudioMixerInPanel ? 1 : 0)
        + L"|" + m_themeRuntime.ActiveThemeId()
        + L"|" + std::to_wstring(static_cast<int>(m_themeRuntime.ActiveAppearance()));
}
