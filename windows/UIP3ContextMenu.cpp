#include "pch.h"
#include "UIP3ContextMenu.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <limits>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "LiquidGlass.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace
{
    constexpr double kP3MenuWidthDip = 268.0;
    constexpr double kP3MenuMarginDip = 8.0;

    bool DebugNoAutoHide()
    {
        wchar_t value[8]{};
        DWORD length = GetEnvironmentVariableW(L"MIDISPLAY_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        if (length > 0 && value[0] == L'1') return true;
        length = GetEnvironmentVariableW(L"MONITORSWITCH_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        return length > 0 && value[0] == L'1';
    }

    wchar_t const* GlyphForAction(UIP3Shell::ContextMenuActionId action) noexcept
    {
        switch (action)
        {
        case UIP3Shell::ContextMenuActionId::TogglePictureControls: return L"\uE790";
        case UIP3Shell::ContextMenuActionId::ToggleDisplayCard:     return L"\uE7F4";
        case UIP3Shell::ContextMenuActionId::ToggleAudioMixer:      return L"\uE767";
        case UIP3Shell::ContextMenuActionId::ToggleKvmCrossing:     return L"\uE8AB";
        case UIP3Shell::ContextMenuActionId::ToggleKvmCursorLock:   return L"\uE72E";
        case UIP3Shell::ContextMenuActionId::StartOrFinishCalibration: return L"\uE7FB";
        case UIP3Shell::ContextMenuActionId::OpenSynergySettings:   return L"\uE703";
        case UIP3Shell::ContextMenuActionId::Refresh:               return L"\uE72C";
        case UIP3Shell::ContextMenuActionId::OpenControlCenter:     return L"\uE713";
        case UIP3Shell::ContextMenuActionId::Quit:                  return L"\uE7E8";
        }
        return L"\uE713";
    }
}

UIP3ContextMenu::UIP3ContextMenu(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_state(state)
    , m_themeRuntime(themeRuntime)
    , m_callbacks(std::move(callbacks))
    , m_menuWidthDip(kP3MenuWidthDip)
{
    m_window = Window();
    m_window.Title(L"MiDisplay 菜单");
    m_appWindow = m_window.AppWindow();
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    Ui::ApplyAppWindowIcon(m_hwnd);

    SetupWindow();
    BuildUi();
    ApplyThemeVisuals();
    ApplyState();
    ResizeToFitContent();
}

UIP3ContextMenu::~UIP3ContextMenu()
{
    if (m_alive) *m_alive = false;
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
        RemoveWindowSubclass(m_hwnd, &UIP3ContextMenu::FrameSubclassProc, 1);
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

LRESULT CALLBACK UIP3ContextMenu::FrameSubclassProc(
    HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (message == WM_NCCALCSIZE) return 0;
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(window, &UIP3ContextMenu::FrameSubclassProc, subclassId);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

void UIP3ContextMenu::SetupWindow()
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
    exStyle = (exStyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle);

    check_bool(SetWindowSubclass(m_hwnd, &UIP3ContextMenu::FrameSubclassProc, 1, 0));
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
        HideMenu();
    });
    m_activatedToken = m_window.Activated([this, alive = m_alive](auto const&, WindowActivatedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.WindowActivationState() == WindowActivationState::Deactivated && !DebugNoAutoHide())
        {
            HideMenu();
        }
    });
}

void UIP3ContextMenu::BuildUi()
{
    auto const palette = m_themeRuntime.Palette();

    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    m_airBackdrop = LiquidGlass::CreateAirBackdrop(palette, false);
    m_root.Children().Append(m_airBackdrop);

    m_contentStack = StackPanel();
    m_contentStack.Width(m_menuWidthDip);
    m_contentStack.Orientation(Orientation::Vertical);
    m_contentStack.Spacing(10.0);
    m_contentStack.Padding(UIThemeWin::ToThickness(12.0));

    m_headerTitle = TextBlock();
    m_headerTitle.Text(L"MiDisplay 快捷菜单");
    m_headerTitle.Margin(UIThemeWin::ToThickness(4.0, 0.0, 4.0, 0.0));
    m_contentStack.Children().Append(m_headerTitle);

    m_sectionsHost = StackPanel();
    m_sectionsHost.Orientation(Orientation::Vertical);
    m_sectionsHost.Spacing(10.0);
    m_contentStack.Children().Append(m_sectionsHost);

    m_root.Children().Append(m_contentStack);

    m_actualThemeChangedToken = m_root.ActualThemeChanged([this, alive = m_alive](auto const&, auto const&) {
        if (!alive || !*alive) return;
        if (m_themeRuntime.RefreshEnvironment())
        {
            m_themeRuntime.NotifyThemeObservers();
        }
    });

    // Esc dismisses context menu without quitting app
    m_previewKeyDownToken = m_root.PreviewKeyDown([this, alive = m_alive](auto const&, KeyRoutedEventArgs const& args) {
        if (!alive || !*alive) return;
        if (args.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            HideMenu();
            args.Handled(true);
        }
    });

    m_window.Content(m_root);
}

void UIP3ContextMenu::ApplyThemeVisuals()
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
    if (m_headerTitle)
    {
        UIThemeWin::ApplyFontSpec(m_headerTitle, snap.tokens.typeCaption, scale);
        m_headerTitle.FontWeight(UIThemeWin::ToFontWeight(600));
        m_headerTitle.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    }

    m_lastThemeSequence = snap.sequence;
}

UIP3Shell::ContextMenuContext UIP3ContextMenu::BuildContext() const noexcept
{
    UIP3Shell::ContextMenuContext ctx{};
    ctx.visibility.showPictureControls = m_state.showPictureControls;
    ctx.visibility.showDisplayCard = m_state.showDisplayCard;
    ctx.visibility.showAudioMixer = m_state.showAudioMixerInPanel;
    ctx.peerConnected = m_state.peerControlConnected;
    ctx.kvmEnabled = m_state.kvmEnabled;
    ctx.kvmCrossingActive = m_state.kvmCrossingActive;
    ctx.kvmCursorLocked = m_state.kvmCursorLockedOnPeer;
    ctx.kvmEmergencyReclaimed = m_callbacks.getKvmEmergencyReclaimed
        ? m_callbacks.getKvmEmergencyReclaimed()
        : false;
    ctx.calibrationActive = m_state.screenCalibrationActive;
    ctx.totalActiveDisplays = (std::max)(m_state.unifiedDisplayCount, m_state.physicalDisplayCount);
    ctx.isQuitting = false;
    return ctx;
}

void UIP3ContextMenu::ExecuteAction(
    UIP3Shell::ContextMenuActionId action,
    std::optional<bool> toggleDesired)
{
    switch (action)
    {
    case UIP3Shell::ContextMenuActionId::TogglePictureControls:
        if (m_callbacks.postCommand)
        {
            bool const next = toggleDesired.value_or(!m_state.showPictureControls);
            m_callbacks.postCommand(TrayProtocol::Command::SetShowPictureControls, next ? 1 : 0);
        }
        break;
    case UIP3Shell::ContextMenuActionId::ToggleDisplayCard:
        if (m_callbacks.postCommand)
        {
            bool const next = toggleDesired.value_or(!m_state.showDisplayCard);
            m_callbacks.postCommand(TrayProtocol::Command::SetShowDisplayCard, next ? 1 : 0);
        }
        break;
    case UIP3Shell::ContextMenuActionId::ToggleAudioMixer:
        if (m_callbacks.postCommand)
        {
            bool const next = toggleDesired.value_or(!m_state.showAudioMixerInPanel);
            m_callbacks.postCommand(TrayProtocol::Command::SetShowAudioMixer, next ? 1 : 0);
        }
        break;
    case UIP3Shell::ContextMenuActionId::ToggleKvmCrossing:
        HideMenu();
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(TrayProtocol::Command::ToggleKvmCrossing, 0);
        }
        break;
    case UIP3Shell::ContextMenuActionId::ToggleKvmCursorLock:
        HideMenu();
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(TrayProtocol::Command::ToggleSoftKvmCursorLock, 0);
        }
        break;
    case UIP3Shell::ContextMenuActionId::StartOrFinishCalibration:
        HideMenu();
        if (m_callbacks.postCommand)
        {
            m_callbacks.postCommand(
                TrayProtocol::Command::SetScreenCalibration,
                m_state.screenCalibrationActive ? 0 : 1);
        }
        break;
    case UIP3Shell::ContextMenuActionId::OpenSynergySettings:
        HideMenu();
        if (m_callbacks.openRoute)
        {
            m_callbacks.openRoute({ UITransition::Page::Peer });
        }
        break;
    case UIP3Shell::ContextMenuActionId::Refresh:
        HideMenu();
        if (m_callbacks.dispatchUI)
        {
            m_callbacks.dispatchUI({ UITransition::Kind::Refresh });
        }
        break;
    case UIP3Shell::ContextMenuActionId::OpenControlCenter:
        HideMenu();
        if (m_callbacks.openControlCenter)
        {
            m_callbacks.openControlCenter();
        }
        break;
    case UIP3Shell::ContextMenuActionId::Quit:
        HideMenu();
        if (m_callbacks.requestExit)
        {
            m_callbacks.requestExit();
        }
        break;
    }
}

void UIP3ContextMenu::RebuildSections(bool force)
{
    if (!m_sectionsHost) return;

    auto const& snap = m_themeRuntime.Snapshot();
    auto const ctx = BuildContext();
    auto const sections = UIP3Shell::BuildContextMenuSections(ctx);

    std::wstring sig = std::to_wstring(snap.sequence);
    for (auto const& sec : sections)
    {
        sig += L"#" + std::to_wstring(static_cast<int>(sec.kind));
        for (auto const& item : sec.items)
        {
            sig += L"|" + std::to_wstring(static_cast<int>(item.action))
                + L":" + item.label
                + L":" + (item.checked ? L"1" : L"0")
                + L":" + (item.enabled ? L"1" : L"0");
        }
    }
    if (!force && sig == m_lastSectionsSig) return;
    m_lastSectionsSig = sig;

    m_sectionsHost.Children().Clear();
    m_sectionGroups.clear();
    m_sectionRows.clear();
    m_sectionToggles.clear();
    m_sectionButtons.clear();

    for (auto const& section : sections)
    {
        StackPanel sectionBody;
        sectionBody.Orientation(Orientation::Vertical);
        sectionBody.Spacing(6.0);

        if (section.kind == UIP3Shell::ContextMenuSectionKind::ModuleVisibility)
        {
            // Section 1: Module visibility toggles (E07 — never stops background services)
            for (size_t i = 0; i < section.items.size(); ++i)
            {
                auto const& item = section.items[i];
                m_sectionToggles.emplace_back(snap, item.checked, false);
                auto& toggle = m_sectionToggles.back();
                toggle.SetConfirmedValue(item.checked, item.enabled);
                toggle.SetAccessibleName(item.label);
                auto const act = item.action;
                toggle.OnRequestedValue([this, alive = m_alive, act](bool desired) {
                    if (!alive || !*alive) return;
                    ExecuteAction(act, desired);
                });

                UIBase::Base03RowOptions rowOpts{};
                rowOpts.title = item.label;
                rowOpts.iconGlyph = GlyphForAction(item.action);
                rowOpts.mode = UIBase::Base03Mode::ReadOnly;
                rowOpts.showSeparator = (i + 1 < section.items.size());
                rowOpts.trailingControl = toggle.Root();
                rowOpts.accessibleName = item.label;
                m_sectionRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
                sectionBody.Children().Append(m_sectionRows.back().Root());
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"面板模块显示";
            grpOpts.accessibleName = L"面板模块显示开关";
            m_sectionGroups.push_back(UIBase::CreateBase01Group(snap, sectionBody, std::move(grpOpts)));
            m_sectionsHost.Children().Append(m_sectionGroups.back().Root());
        }
        else if (section.kind == UIP3Shell::ContextMenuSectionKind::KvmAndCalibration)
        {
            // Section 2: KVM & Screen Calibration
            for (auto const& item : section.items)
            {
                UIBase::Base02ButtonOptions btnOpts{};
                btnOpts.label = item.label;
                btnOpts.leadingGlyph = GlyphForAction(item.action);
                btnOpts.variant = item.checked
                    ? UIBase::Base02Variant::Prominent
                    : UIBase::Base02Variant::Standard;
                btnOpts.enabled = item.enabled;
                btnOpts.selected = item.checked;
                btnOpts.minHeight = 32.0;
                btnOpts.accessibleName = item.label;
                auto const act = item.action;
                btnOpts.onClick = [this, alive = m_alive, act] {
                    if (!alive || !*alive) return;
                    ExecuteAction(act);
                };
                m_sectionButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(btnOpts)));
                sectionBody.Children().Append(m_sectionButtons.back().Root());
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"协同与校准";
            grpOpts.accessibleName = L"协同与实屏校准操作";
            m_sectionGroups.push_back(UIBase::CreateBase01Group(snap, sectionBody, std::move(grpOpts)));
            m_sectionsHost.Children().Append(m_sectionGroups.back().Root());
        }
        else
        {
            // Section 3: Refresh, Open Control Center, Quit (E10)
            for (auto const& item : section.items)
            {
                UIBase::Base02ButtonOptions btnOpts{};
                btnOpts.label = item.label;
                btnOpts.leadingGlyph = GlyphForAction(item.action);
                btnOpts.variant = (item.action == UIP3Shell::ContextMenuActionId::Quit)
                    ? UIBase::Base02Variant::Destructive
                    : UIBase::Base02Variant::Outlined;
                btnOpts.enabled = item.enabled;
                btnOpts.minHeight = 32.0;
                btnOpts.accessibleName = item.label;
                auto const act = item.action;
                btnOpts.onClick = [this, alive = m_alive, act] {
                    if (!alive || !*alive) return;
                    ExecuteAction(act);
                };
                m_sectionButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(btnOpts)));
                sectionBody.Children().Append(m_sectionButtons.back().Root());
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.accessibleName = L"应用操作";
            m_sectionGroups.push_back(UIBase::CreateBase01Group(snap, sectionBody, std::move(grpOpts)));
            m_sectionsHost.Children().Append(m_sectionGroups.back().Root());
        }
    }
}

void UIP3ContextMenu::RefreshThemeFromRuntime()
{
    ApplyThemeVisuals();
    RebuildSections(true);
    if (IsVisible())
    {
        ResizeToFitContent();
        PositionMenu();
    }
}

void UIP3ContextMenu::ApplyState()
{
    bool const themeChanged = m_themeRuntime.RefreshEnvironment()
        || (m_themeRuntime.Snapshot().sequence != m_lastThemeSequence);
    if (themeChanged)
    {
        ApplyThemeVisuals();
    }
    RebuildSections(themeChanged);

    if (IsVisible())
    {
        ResizeToFitContent();
        PositionMenu();
    }
}

double UIP3ContextMenu::ScaleFactor() const
{
    UINT const dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
    return dpi == 0 ? 1.0 : static_cast<double>(dpi) / 96.0;
}

void UIP3ContextMenu::ResizeToFitContent()
{
    if (!m_contentStack || !m_appWindow || m_resizing) return;

    m_resizing = true;
    struct ResetFlag
    {
        bool& flag;
        ~ResetFlag() { flag = false; }
    } reset{ m_resizing };

    m_contentStack.Measure(winrt::Windows::Foundation::Size(
        static_cast<float>(m_menuWidthDip),
        std::numeric_limits<float>::infinity()));

    double const desired = std::ceil(static_cast<double>(m_contentStack.DesiredSize().Height));
    double const height = (std::max)(140.0, desired);
    double const scale = ScaleFactor();
    int const widthPx = static_cast<int>(std::lround(m_menuWidthDip * scale));
    int const heightPx = static_cast<int>(std::lround(height * scale));

    auto const size = m_appWindow.Size();
    if (size.Width != widthPx || size.Height != heightPx)
    {
        m_appWindow.Resize({ widthPx, heightPx });
    }
    ApplyRoundedRegion(widthPx, heightPx, scale);
}

void UIP3ContextMenu::ApplyRoundedRegion(int width, int height, double scale)
{
    if (m_dwmCorners || !m_hwnd) return;
    int const diameter = static_cast<int>(std::lround(32.0 * scale));
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter);
    if (region != nullptr)
    {
        if (!SetWindowRgn(m_hwnd, region, TRUE)) DeleteObject(region);
    }
}

void UIP3ContextMenu::CaptureAnchor()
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
        m_anchor.reset();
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
    m_anchor = PanelPlacement::FromMonitor(toRect(info.rcMonitor), toRect(info.rcWork));
    m_anchor->point = PanelPlacement::Position{ static_cast<int>(point.x), static_cast<int>(point.y) };
}

void UIP3ContextMenu::PositionMenu()
{
    if (!m_appWindow || !m_anchor) return;
    auto const size = m_appWindow.Size();
    int const margin = static_cast<int>(std::lround(kP3MenuMarginDip * ScaleFactor()));
    auto const position = PanelPlacement::PlaceMenu(*m_anchor, size.Width, size.Height, margin);
    auto const current = m_appWindow.Position();
    if (current.X != position.x || current.Y != position.y)
    {
        m_appWindow.Move({ position.x, position.y });
    }
}

bool UIP3ContextMenu::IsVisible() const
{
    return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
}

void UIP3ContextMenu::ShowMenu()
{
    if (!m_appWindow || !m_window) return;
    if (!m_appWindow.IsVisible()) CaptureAnchor();
    ApplyState();
    ResizeToFitContent();
    PositionMenu();
    if (!m_appWindow.IsVisible())
    {
        m_appWindow.Show();
    }
    m_window.Activate();
    SetForegroundWindow(m_hwnd);
    ResizeToFitContent();
    PositionMenu();
}

void UIP3ContextMenu::HideMenu()
{
    if (!m_appWindow) return;
    if (m_appWindow.IsVisible())
    {
        m_appWindow.Hide();
        m_lastHidden = std::chrono::steady_clock::now();
    }
}

void UIP3ContextMenu::ToggleMenu()
{
    if (!m_appWindow) return;
    if (m_appWindow.IsVisible())
    {
        HideMenu();
        return;
    }
    if (std::chrono::steady_clock::now() - m_lastHidden < std::chrono::milliseconds(250))
    {
        return;
    }
    ShowMenu();
}
