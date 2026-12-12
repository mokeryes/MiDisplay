#include "pch.h"
#include "VolumeHud.h"
#include "LiquidGlass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <commctrl.h>
#include <microsoft.ui.xaml.window.h>

using namespace winrt;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using winrt::Windows::UI::Text::FontWeights;

namespace
{
    constexpr double kCapsuleWidthDip = 296.0;
    constexpr double kCapsuleHeightDip = 72.0;
    constexpr double kIdentifyWidthDip = 360.0;
    constexpr double kIdentifyHeightDip = 118.0;
    constexpr double kProgressHeightDip = 5.0;
    constexpr double kFallbackProgressTrackDip = 150.0;

    constexpr int kDefaultAutoHideMs = 1200;
    constexpr int kInputSwitchAutoHideMs = 1250;
    constexpr int kDisplayIdentifyAutoHideMs = 1500;

    bool IsValidRect(RECT const* rect)
    {
        return rect != nullptr && (rect->right > rect->left) && (rect->bottom > rect->top);
    }

    bool IsPositiveBadgeText(std::wstring const& badge)
    {
        return badge.rfind(L"已绑定", 0) == 0 ||
               badge.find(L"在线") != std::wstring::npos ||
               badge.find(L"已连接") != std::wstring::npos;
    }

    bool IsErrorBadgeText(std::wstring const& badge)
    {
        return badge.find(L"失败") != std::wstring::npos ||
               badge.find(L"错误") != std::wstring::npos;
    }
}

VolumeHud::VolumeHud()
{
    m_window = Window();
    m_window.Title(L"MiDisplay HUD");
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    m_appWindow = m_window.AppWindow();

    wchar_t preview[8]{};
    m_preview = (GetEnvironmentVariableW(L"MIDISPLAY_PREVIEW_HUD", preview, 8) > 0 && preview[0] == L'1')
        || (GetEnvironmentVariableW(L"MONITORSWITCH_PREVIEW_HUD", preview, 8) > 0 && preview[0] == L'1');

    if (auto presenter = m_appWindow.Presenter().try_as<OverlappedPresenter>())
    {
        presenter.SetBorderAndTitleBar(false, false);
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(false);
        presenter.IsAlwaysOnTop(true);
    }

    auto style = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
    if (m_preview)
    {
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE,
            (style | WS_EX_APPWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_TOOLWINDOW);
    }
    else
    {
        SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE,
            (style | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW);
    }

    SetWindowSubclass(m_hwnd, &VolumeHud::FrameProc, 1, 0);
    SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

    m_surface = Grid();
    m_surface.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

    BuildCapsuleUi();
    BuildIdentifyUi();

    m_surface.Children().Append(m_capsuleBorder);
    m_surface.Children().Append(m_identifyBorder);
    m_window.Content(m_surface);

    using namespace winrt::Microsoft::UI::Composition::SystemBackdrops;
    if (DesktopAcrylicController::IsSupported())
    {
        m_window.DispatcherQueue().EnsureSystemDispatcherQueue();
        m_backdropConfig = SystemBackdropConfiguration();
        // HUD 永不获取焦点，强制激活态以避免亚克力在未激活窗口上退化为不透明底色。
        m_backdropConfig.IsInputActive(true);
        m_backdrop = DesktopAcrylicController();
        m_backdrop.Kind(DesktopAcrylicKind::Base);
        m_backdrop.SetSystemBackdropConfiguration(m_backdropConfig);
        m_backdrop.AddSystemBackdropTarget(
            m_window.as<winrt::Microsoft::UI::Composition::ICompositionSupportsSystemBackdrop>());
    }

    m_themeToken = m_surface.ActualThemeChanged([this](auto const&, auto const&) {
        ApplyTheme();
    });
    ApplyTheme();

    m_hideTimer = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().CreateTimer();
    m_hideTimer.Interval(std::chrono::milliseconds(kDefaultAutoHideMs));
    m_hideTimer.IsRepeating(false);
    m_hideTimerToken = m_hideTimer.Tick([this](auto const&, auto const&) {
        if (m_appWindow)
        {
            m_appWindow.Hide();
        }
    });
}

VolumeHud::~VolumeHud()
{
    if (m_surface && m_themeToken.value != 0)
    {
        m_surface.ActualThemeChanged(m_themeToken);
        m_themeToken = {};
    }
    if (m_progressTrack && m_progressSizeToken.value != 0)
    {
        m_progressTrack.SizeChanged(m_progressSizeToken);
        m_progressSizeToken = {};
    }
    if (m_hideTimer)
    {
        m_hideTimer.Stop();
        if (m_hideTimerToken.value != 0)
        {
            m_hideTimer.Tick(m_hideTimerToken);
            m_hideTimerToken = {};
        }
    }
    if (m_backdrop)
    {
        m_backdrop.Close();
    }
    if (m_hwnd)
    {
        RemoveWindowSubclass(m_hwnd, &VolumeHud::FrameProc, 1);
    }
}

LRESULT CALLBACK VolumeHud::FrameProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
{
    if (message == WM_NCCALCSIZE) return 0;
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    return DefSubclassProc(window, message, wParam, lParam);
}

void VolumeHud::BuildCapsuleUi()
{
    // 在 Win11 DWMWCP_ROUND + DesktopAcrylicController 基础上套高圆角光学玻璃胶囊壳
    m_capsuleBorder = Border();
    m_capsuleBorder.Margin(LiquidGlass::UniformThickness(3.0));
    m_capsuleBorder.CornerRadius(LiquidGlass::UniformRadius(32.0));
    m_capsuleBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_capsuleBorder.Padding(Thickness{ 14.0, 0.0, 14.0, 0.0 });
    m_capsuleBorder.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_capsuleBorder.VerticalAlignment(VerticalAlignment::Stretch);

    Grid row;
    row.ColumnSpacing(12.0);
    row.VerticalAlignment(VerticalAlignment::Center);
    {
        ColumnDefinition c0;
        c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1;
        c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2;
        c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);
        row.ColumnDefinitions().Append(c2);
    }

    // 左侧 40×40 圆形图标井
    m_iconWell = Border();
    m_iconWell.Width(40.0);
    m_iconWell.Height(40.0);
    m_iconWell.CornerRadius(LiquidGlass::UniformRadius(20.0));
    m_iconWell.VerticalAlignment(VerticalAlignment::Center);

    m_icon = FontIcon();
    m_icon.FontFamily(LiquidGlass::IconFontFamily());
    m_icon.FontSize(18.0);
    m_icon.Glyph(L"\uE994");
    m_icon.HorizontalAlignment(HorizontalAlignment::Center);
    m_icon.VerticalAlignment(VerticalAlignment::Center);
    m_iconWell.Child(m_icon);
    Grid::SetColumn(m_iconWell, 0);
    row.Children().Append(m_iconWell);

    // 中间文案 + 自绘 5px 单色墨黑胶囊进度条（彻底摒弃原生 Slider）
    StackPanel center;
    center.Spacing(7.0);
    center.VerticalAlignment(VerticalAlignment::Center);

    StackPanel titleRow;
    titleRow.Orientation(Orientation::Horizontal);
    titleRow.Spacing(5.0);
    titleRow.VerticalAlignment(VerticalAlignment::Center);

    m_monitorGlyph = FontIcon();
    m_monitorGlyph.FontFamily(LiquidGlass::IconFontFamily());
    m_monitorGlyph.Glyph(L"\uE7F4");
    m_monitorGlyph.FontSize(10.5);
    m_monitorGlyph.VerticalAlignment(VerticalAlignment::Center);
    titleRow.Children().Append(m_monitorGlyph);

    m_headline = TextBlock();
    m_headline.Text(L"Redmi G Pro 27U");
    m_headline.FontSize(12.0);
    m_headline.FontWeight(FontWeights::Medium());
    m_headline.MaxLines(1);
    m_headline.TextTrimming(TextTrimming::CharacterEllipsis);
    m_headline.VerticalAlignment(VerticalAlignment::Center);
    titleRow.Children().Append(m_headline);
    center.Children().Append(titleRow);

    m_progressTrack = Grid();
    m_progressTrack.Height(kProgressHeightDip);
    m_progressTrack.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_progressTrack.VerticalAlignment(VerticalAlignment::Center);

    m_progressBg = Border();
    m_progressBg.Height(kProgressHeightDip);
    m_progressBg.CornerRadius(LiquidGlass::UniformRadius(kProgressHeightDip * 0.5));
    m_progressBg.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_progressTrack.Children().Append(m_progressBg);

    m_progressFill = Border();
    m_progressFill.Height(kProgressHeightDip);
    m_progressFill.CornerRadius(LiquidGlass::UniformRadius(kProgressHeightDip * 0.5));
    m_progressFill.HorizontalAlignment(HorizontalAlignment::Left);
    m_progressFill.Width(0.0);
    m_progressTrack.Children().Append(m_progressFill);

    m_progressSizeToken = m_progressTrack.SizeChanged([this](auto const&, auto const&) {
        UpdateProgressBar();
    });
    center.Children().Append(m_progressTrack);

    m_switchSubtitle = TextBlock();
    m_switchSubtitle.FontSize(12.0);
    m_switchSubtitle.FontWeight(FontWeights::Medium());
    m_switchSubtitle.MaxLines(1);
    m_switchSubtitle.TextTrimming(TextTrimming::CharacterEllipsis);
    m_switchSubtitle.Visibility(Visibility::Collapsed);
    center.Children().Append(m_switchSubtitle);

    Grid::SetColumn(center, 1);
    row.Children().Append(center);

    // 右侧 24px SemiBold 等宽大号数值（音量 / 亮度% / 倒计时s / 静音）
    m_metricPanel = StackPanel();
    m_metricPanel.Orientation(Orientation::Horizontal);
    m_metricPanel.HorizontalAlignment(HorizontalAlignment::Right);
    m_metricPanel.VerticalAlignment(VerticalAlignment::Center);
    m_metricPanel.MinWidth(46.0);

    m_value = TextBlock();
    m_value.FontSize(24.0);
    m_value.FontWeight(FontWeights::SemiBold());
    m_value.TextAlignment(TextAlignment::Right);
    m_value.VerticalAlignment(VerticalAlignment::Bottom);
    LiquidGlass::SetTabularDigits(m_value);
    m_metricPanel.Children().Append(m_value);

    m_unit = TextBlock();
    m_unit.FontSize(12.0);
    m_unit.FontWeight(FontWeights::Medium());
    m_unit.VerticalAlignment(VerticalAlignment::Bottom);
    m_unit.Margin(Thickness{ 1.5, 0.0, 0.0, 3.0 });
    m_unit.Visibility(Visibility::Collapsed);
    m_metricPanel.Children().Append(m_unit);

    Grid::SetColumn(m_metricPanel, 2);
    row.Children().Append(m_metricPanel);

    m_capsuleBorder.Child(row);
}

void VolumeHud::BuildIdentifyUi()
{
    m_identifyBorder = Border();
    m_identifyBorder.Margin(LiquidGlass::UniformThickness(3.0));
    m_identifyBorder.CornerRadius(LiquidGlass::UniformRadius(Ui::kCardRadius));
    m_identifyBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_identifyBorder.Padding(LiquidGlass::UniformThickness(16.0));
    m_identifyBorder.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_identifyBorder.VerticalAlignment(VerticalAlignment::Stretch);
    m_identifyBorder.Visibility(Visibility::Collapsed);

    Grid layout;
    layout.ColumnSpacing(16.0);
    layout.VerticalAlignment(VerticalAlignment::Center);
    {
        ColumnDefinition c0;
        c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1;
        c1.Width(GridLength{ 1.0, GridUnitType::Star });
        layout.ColumnDefinitions().Append(c0);
        layout.ColumnDefinitions().Append(c1);
    }

    // 左侧 56×56 同心圆角图标/序号井（ConcentricRadius(26, 14) = 12）
    m_identifyWell = Border();
    m_identifyWell.Width(56.0);
    m_identifyWell.Height(56.0);
    m_identifyWell.CornerRadius(LiquidGlass::UniformRadius(Ui::ConcentricRadius(Ui::kCardRadius, 14.0)));
    m_identifyWell.VerticalAlignment(VerticalAlignment::Center);

    Grid wellStack;
    m_identifyIndexText = TextBlock();
    m_identifyIndexText.FontSize(30.0);
    m_identifyIndexText.FontWeight(FontWeights::SemiBold());
    m_identifyIndexText.HorizontalAlignment(HorizontalAlignment::Center);
    m_identifyIndexText.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(m_identifyIndexText);
    wellStack.Children().Append(m_identifyIndexText);

    m_identifyBigIconHost = Grid();
    m_identifyBigIconHost.HorizontalAlignment(HorizontalAlignment::Center);
    m_identifyBigIconHost.VerticalAlignment(VerticalAlignment::Center);
    m_identifyBigIconHost.Visibility(Visibility::Collapsed);
    wellStack.Children().Append(m_identifyBigIconHost);

    m_identifyWell.Child(wellStack);
    Grid::SetColumn(m_identifyWell, 0);
    layout.Children().Append(m_identifyWell);

    // 右侧：方向图标 + 屏幕名称 + 分辨率刷新率副标题 + 状态徽标
    StackPanel info;
    info.Spacing(5.0);
    info.VerticalAlignment(VerticalAlignment::Center);

    StackPanel headingRow;
    headingRow.Orientation(Orientation::Horizontal);
    headingRow.Spacing(8.0);
    headingRow.VerticalAlignment(VerticalAlignment::Center);

    m_identifyMiniIconHost = Grid();
    m_identifyMiniIconHost.VerticalAlignment(VerticalAlignment::Center);
    headingRow.Children().Append(m_identifyMiniIconHost);

    m_identifyTitle = TextBlock();
    m_identifyTitle.FontSize(18.0);
    m_identifyTitle.FontWeight(FontWeights::SemiBold());
    m_identifyTitle.MaxLines(1);
    m_identifyTitle.TextTrimming(TextTrimming::CharacterEllipsis);
    m_identifyTitle.VerticalAlignment(VerticalAlignment::Center);
    headingRow.Children().Append(m_identifyTitle);
    info.Children().Append(headingRow);

    m_identifySubtitle = TextBlock();
    m_identifySubtitle.FontSize(12.5);
    m_identifySubtitle.FontWeight(FontWeights::Medium());
    m_identifySubtitle.MaxLines(1);
    m_identifySubtitle.TextTrimming(TextTrimming::CharacterEllipsis);
    LiquidGlass::SetTabularDigits(m_identifySubtitle);
    info.Children().Append(m_identifySubtitle);

    m_identifyBadgeHost = Border();
    m_identifyBadgeHost.Margin(Thickness{ 0.0, 2.0, 0.0, 0.0 });
    m_identifyBadgeHost.HorizontalAlignment(HorizontalAlignment::Left);
    m_identifyBadgeHost.Visibility(Visibility::Collapsed);
    info.Children().Append(m_identifyBadgeHost);

    Grid::SetColumn(info, 1);
    layout.Children().Append(info);

    m_identifyBorder.Child(layout);
}

void VolumeHud::ApplyTheme()
{
    if (!m_surface)
    {
        return;
    }

    auto actualTheme = m_surface.ActualTheme();
    bool dark = (actualTheme == ElementTheme::Default)
        ? !Ui::SystemUsesLightTheme()
        : (actualTheme == ElementTheme::Dark);
    m_palette = Ui::Palette(dark, Ui::SystemHighContrast());

    BOOL dwmDark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dwmDark, sizeof(dwmDark));

    using namespace winrt::Microsoft::UI::Composition::SystemBackdrops;
    if (m_backdropConfig)
    {
        m_backdropConfig.Theme(dark ? SystemBackdropTheme::Dark : SystemBackdropTheme::Light);
    }

    if (!m_backdrop)
    {
        m_surface.Background(Ui::Brush(m_palette.AirBase));
    }
    else
    {
        m_surface.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    }

    auto glassFill = Ui::WithAlpha(
        m_palette.GlassFill,
        m_backdrop ? (dark ? 0.56 : 0.62) : (dark ? 0.94 : 0.96));
    auto glassRim = LiquidGlass::CreateGlassRimBrush(m_palette);
    auto wellFill = Ui::WithAlpha(m_palette.Tile, dark ? 0.72 : 0.68);

    if (m_capsuleBorder)
    {
        m_capsuleBorder.Background(Ui::Brush(glassFill));
        m_capsuleBorder.BorderBrush(glassRim);
    }
    if (m_iconWell)
    {
        m_iconWell.Background(Ui::Brush(wellFill));
    }

    bool dimmed = (m_mode == Mode::Volume && m_muted);
    if (m_icon)
    {
        m_icon.Foreground(Ui::Brush(dimmed ? m_palette.Titanium2 : m_palette.Ink));
    }
    if (m_monitorGlyph)
    {
        m_monitorGlyph.Foreground(Ui::Brush(m_palette.Titanium));
    }
    if (m_headline)
    {
        bool prominentHeadline = (m_mode == Mode::HoldToScreenOff || m_mode == Mode::InputSwitch);
        m_headline.Foreground(Ui::Brush(prominentHeadline ? m_palette.Ink : m_palette.Titanium));
    }
    if (m_progressBg)
    {
        m_progressBg.Background(Ui::Brush(Ui::WithAlpha(m_palette.Ink, dark ? 0.16 : 0.10)));
    }
    if (m_progressFill)
    {
        m_progressFill.Background(Ui::Brush(
            dimmed ? Ui::WithAlpha(m_palette.Titanium2, 0.45) : m_palette.Ink));
    }
    if (m_switchSubtitle)
    {
        m_switchSubtitle.Foreground(Ui::Brush(m_palette.Titanium));
    }
    if (m_value)
    {
        m_value.Foreground(Ui::Brush(dimmed ? m_palette.Titanium : m_palette.Ink));
    }
    if (m_unit)
    {
        m_unit.Foreground(Ui::Brush(m_palette.Titanium));
    }

    // 屏幕识别浮标着色
    if (m_identifyBorder)
    {
        m_identifyBorder.Background(Ui::Brush(glassFill));
        m_identifyBorder.BorderBrush(LiquidGlass::CreateGlassRimBrush(m_palette));
    }
    if (m_identifyWell)
    {
        m_identifyWell.Background(Ui::Brush(wellFill));
    }
    if (m_identifyIndexText)
    {
        m_identifyIndexText.Foreground(Ui::Brush(m_palette.Ink));
    }
    if (m_identifyTitle)
    {
        m_identifyTitle.Foreground(Ui::Brush(m_palette.Ink));
    }
    if (m_identifySubtitle)
    {
        m_identifySubtitle.Foreground(Ui::Brush(m_palette.Titanium));
    }

    if (m_mode == Mode::DisplayIdentify)
    {
        RebuildIdentifyGraphics();
    }
}

void VolumeHud::UpdateProgressBar()
{
    if (!m_progressTrack || !m_progressFill)
    {
        return;
    }
    double trackWidth = m_progressTrack.ActualWidth();
    if (trackWidth < 1.0)
    {
        trackWidth = kFallbackProgressTrackDip;
    }
    double clamped = std::clamp(m_progress, 0.0, 1.0);
    double fillWidth = (clamped > 0.0) ? std::max(kProgressHeightDip, trackWidth * clamped) : 0.0;
    m_progressFill.Width(std::min(trackWidth, fillWidth));
}

void VolumeHud::RebuildIdentifyGraphics()
{
    if (!m_identifyWell || !m_identifyBigIconHost || !m_identifyMiniIconHost || !m_identifyBadgeHost)
    {
        return;
    }

    m_identifyBigIconHost.Children().Clear();
    m_identifyMiniIconHost.Children().Clear();

    if (m_identifyScreenIndex > 0)
    {
        m_identifyIndexText.Text(hstring(std::to_wstring(m_identifyScreenIndex)));
        m_identifyIndexText.Visibility(Visibility::Visible);
        m_identifyBigIconHost.Visibility(Visibility::Collapsed);

        auto miniIcon = LiquidGlass::CreateMonitorOrientationIcon(
            false, m_identifyIsPortrait, true, m_palette, 18.0);
        m_identifyMiniIconHost.Children().Append(miniIcon);
        m_identifyMiniIconHost.Visibility(Visibility::Visible);
    }
    else
    {
        bool isBuiltin = (m_identifyScreenIndex < 0);
        m_identifyIndexText.Visibility(Visibility::Collapsed);
        auto bigIcon = LiquidGlass::CreateMonitorOrientationIcon(
            isBuiltin, m_identifyIsPortrait, true, m_palette, 32.0);
        m_identifyBigIconHost.Children().Append(bigIcon);
        m_identifyBigIconHost.Visibility(Visibility::Visible);
        m_identifyMiniIconHost.Visibility(Visibility::Collapsed);
    }

    if (!m_identifyBadgeText.empty())
    {
        bool isOnline = IsPositiveBadgeText(m_identifyBadgeText);
        bool isError = IsErrorBadgeText(m_identifyBadgeText);
        m_identifyBadgeHost.Child(
            LiquidGlass::CreateStatusPill(m_identifyBadgeText, isOnline, m_palette, isError));
        m_identifyBadgeHost.Visibility(Visibility::Visible);
    }
    else
    {
        m_identifyBadgeHost.Child(nullptr);
        m_identifyBadgeHost.Visibility(Visibility::Collapsed);
    }
}

void VolumeHud::PresentWindow(
    double dipWidth,
    double dipHeight,
    bool centerOnMonitor,
    RECT const* targetMonitorRect,
    bool autoHide,
    int autoHideMs)
{
    bool hasValidTarget = IsValidRect(targetMonitorRect);
    HMONITOR monitor = nullptr;
    if (hasValidTarget)
    {
        monitor = MonitorFromRect(targetMonitorRect, MONITOR_DEFAULTTONEAREST);
    }
    else
    {
        POINT cursor{};
        if (GetCursorPos(&cursor) != FALSE)
        {
            monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        }
        if (monitor == nullptr)
        {
            monitor = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
        }
    }

    RECT bounds{};
    bool hasBounds = false;
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE)
    {
        bounds = centerOnMonitor
            ? (hasValidTarget ? *targetMonitorRect : info.rcMonitor)
            : info.rcWork;
        hasBounds = true;
    }
    else if (hasValidTarget)
    {
        bounds = *targetMonitorRect;
        hasBounds = true;
    }

    if (hasBounds)
    {
        auto computeRect = [&](UINT dpi) -> winrt::Windows::Graphics::RectInt32 {
            double scale = static_cast<double>(dpi > 0 ? dpi : 96U) / 96.0;
            int w = static_cast<int>(std::lround(dipWidth * scale));
            int h = static_cast<int>(std::lround(dipHeight * scale));
            int boundsW = bounds.right - bounds.left;
            int boundsH = bounds.bottom - bounds.top;
            int x = bounds.left + (boundsW - w) / 2;
            int y = 0;
            if (centerOnMonitor)
            {
                y = bounds.top + (boundsH - h) / 2;
            }
            else
            {
                int bottomOffset = std::max(
                    static_cast<int>(std::lround(36.0 * scale)),
                    static_cast<int>(std::lround(boundsH * 0.08)));
                y = bounds.bottom - h - bottomOffset;
                if (y < bounds.top)
                {
                    y = bounds.top;
                }
            }
            return winrt::Windows::Graphics::RectInt32{ x, y, w, h };
        };

        UINT dpiBefore = GetDpiForWindow(m_hwnd);
        m_appWindow.MoveAndResize(computeRect(dpiBefore));
        UINT dpiAfter = GetDpiForWindow(m_hwnd);
        if (dpiAfter > 0 && dpiAfter != dpiBefore)
        {
            m_appWindow.MoveAndResize(computeRect(dpiAfter));
        }
    }

    m_appWindow.Show(false);
    SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    if (m_hideTimer)
    {
        m_hideTimer.Stop();
        if (autoHide && !m_preview && autoHideMs > 0)
        {
            m_hideTimer.Interval(std::chrono::milliseconds(autoHideMs));
            m_hideTimer.Start();
        }
    }
}

void VolumeHud::Show(int volume, int maximum, bool muted, wchar_t const* monitorName)
{
    ShowVolume(volume, maximum, muted, monitorName, nullptr);
}

void VolumeHud::ShowVolume(
    int volume,
    int maximum,
    bool muted,
    wchar_t const* monitorName,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::Volume;
    m_muted = muted;

    int safeMax = std::max(1, maximum);
    int clampedVol = std::clamp(volume, 0, safeMax);
    double ratio = static_cast<double>(clampedVol) / static_cast<double>(safeMax);
    m_progress = muted ? 0.0 : ratio;

    m_capsuleBorder.Visibility(Visibility::Visible);
    m_identifyBorder.Visibility(Visibility::Collapsed);

    m_icon.Glyph((muted || clampedVol <= 0)
        ? L"\uE74F"
        : (ratio < 0.34 ? L"\uE993" : (ratio < 0.67 ? L"\uE994" : L"\uE995")));

    std::wstring label = (monitorName && monitorName[0] != L'\0')
        ? std::wstring(monitorName)
        : std::wstring(L"Redmi G Pro 27U");
    m_monitorGlyph.Visibility(Visibility::Visible);
    m_headline.Text(hstring(label));
    m_headline.FontSize(12.0);
    m_headline.FontWeight(FontWeights::Medium());

    m_progressTrack.Visibility(Visibility::Visible);
    m_switchSubtitle.Visibility(Visibility::Collapsed);
    m_metricPanel.Visibility(Visibility::Visible);

    if (muted)
    {
        m_value.Text(L"静音");
        m_value.FontSize(14.0);
        m_value.VerticalAlignment(VerticalAlignment::Center);
    }
    else
    {
        m_value.Text(hstring(std::to_wstring(clampedVol)));
        m_value.FontSize(24.0);
        m_value.VerticalAlignment(VerticalAlignment::Bottom);
    }
    m_unit.Visibility(Visibility::Collapsed);

    ApplyTheme();
    UpdateProgressBar();
    PresentWindow(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kDefaultAutoHideMs);
}

void VolumeHud::ShowBrightness(int brightness, wchar_t const* monitorName, RECT const* targetMonitorRect)
{
    m_mode = Mode::Brightness;
    m_muted = false;

    int clamped = std::clamp(brightness, 0, 100);
    m_progress = static_cast<double>(clamped) / 100.0;

    m_capsuleBorder.Visibility(Visibility::Visible);
    m_identifyBorder.Visibility(Visibility::Collapsed);

    m_icon.Glyph(L"\uE706");

    std::wstring label = (monitorName && monitorName[0] != L'\0')
        ? std::wstring(monitorName)
        : std::wstring(L"Redmi G Pro 27U");
    m_monitorGlyph.Visibility(Visibility::Visible);
    m_headline.Text(hstring(label));
    m_headline.FontSize(12.0);
    m_headline.FontWeight(FontWeights::Medium());

    m_progressTrack.Visibility(Visibility::Visible);
    m_switchSubtitle.Visibility(Visibility::Collapsed);
    m_metricPanel.Visibility(Visibility::Visible);

    m_value.Text(hstring(std::to_wstring(clamped)));
    m_value.FontSize(24.0);
    m_value.VerticalAlignment(VerticalAlignment::Bottom);
    m_unit.Text(L"%");
    m_unit.Visibility(Visibility::Visible);

    ApplyTheme();
    UpdateProgressBar();
    PresentWindow(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kDefaultAutoHideMs);
}

void VolumeHud::ShowHoldToScreenOff(
    int remainingSeconds,
    double progress,
    wchar_t const* /*monitorName*/,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::HoldToScreenOff;
    m_muted = false;
    m_progress = std::clamp(progress, 0.0, 1.0);

    m_capsuleBorder.Visibility(Visibility::Visible);
    m_identifyBorder.Visibility(Visibility::Collapsed);

    m_icon.Glyph(L"\uE708");

    m_monitorGlyph.Visibility(Visibility::Collapsed);
    m_headline.Text(L"继续按住以熄屏");
    m_headline.FontSize(13.0);
    m_headline.FontWeight(FontWeights::SemiBold());

    m_progressTrack.Visibility(Visibility::Visible);
    m_switchSubtitle.Visibility(Visibility::Collapsed);
    m_metricPanel.Visibility(Visibility::Visible);

    int secs = std::max(1, remainingSeconds);
    m_value.Text(hstring(std::to_wstring(secs)));
    m_value.FontSize(24.0);
    m_value.VerticalAlignment(VerticalAlignment::Bottom);
    m_unit.Text(L"s");
    m_unit.Visibility(Visibility::Visible);

    ApplyTheme();
    UpdateProgressBar();
    // 持续按住倒计时不自动隐藏，等待外部 HideImmediately() 或其他 Show* 替换
    PresentWindow(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, false, 0);
}

void VolumeHud::ShowInputSwitch(
    wchar_t const* headline,
    wchar_t const* subtitle,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::InputSwitch;
    m_muted = false;
    m_progress = 0.0;

    m_capsuleBorder.Visibility(Visibility::Visible);
    m_identifyBorder.Visibility(Visibility::Collapsed);

    m_icon.Glyph(L"\uE7F4");

    m_monitorGlyph.Visibility(Visibility::Collapsed);
    std::wstring mainText = (headline && headline[0] != L'\0')
        ? std::wstring(headline)
        : std::wstring(L"切换信号源");
    m_headline.Text(hstring(mainText));
    m_headline.FontSize(13.0);
    m_headline.FontWeight(FontWeights::SemiBold());

    m_progressTrack.Visibility(Visibility::Collapsed);
    if (subtitle && subtitle[0] != L'\0')
    {
        m_switchSubtitle.Text(hstring(subtitle));
        m_switchSubtitle.Visibility(Visibility::Visible);
    }
    else
    {
        m_switchSubtitle.Visibility(Visibility::Collapsed);
    }
    m_metricPanel.Visibility(Visibility::Collapsed);

    ApplyTheme();
    PresentWindow(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kInputSwitchAutoHideMs);
}

void VolumeHud::ShowDisplayIdentify(
    int screenIndex,
    wchar_t const* title,
    wchar_t const* subtitle,
    wchar_t const* badgeText,
    bool isPortrait,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::DisplayIdentify;
    m_muted = false;
    m_identifyScreenIndex = screenIndex;
    m_identifyIsPortrait = isPortrait;
    m_identifyBadgeText = (badgeText && badgeText[0] != L'\0')
        ? std::wstring(badgeText)
        : std::wstring{};

    m_capsuleBorder.Visibility(Visibility::Collapsed);
    m_identifyBorder.Visibility(Visibility::Visible);

    std::wstring titleText = (title && title[0] != L'\0')
        ? std::wstring(title)
        : std::wstring(L"显示器");
    m_identifyTitle.Text(hstring(titleText));

    if (subtitle && subtitle[0] != L'\0')
    {
        m_identifySubtitle.Text(hstring(subtitle));
        m_identifySubtitle.Visibility(Visibility::Visible);
    }
    else
    {
        m_identifySubtitle.Visibility(Visibility::Collapsed);
    }

    ApplyTheme();
    PresentWindow(kIdentifyWidthDip, kIdentifyHeightDip, true, targetMonitorRect, true, kDisplayIdentifyAutoHideMs);
}

void VolumeHud::HideImmediately()
{
    if (m_hideTimer)
    {
        m_hideTimer.Stop();
    }
    if (m_appWindow)
    {
        m_appWindow.Hide();
    }
}
