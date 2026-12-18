#include "pch.h"

#include "ContextMenuWindow.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <commctrl.h>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "Log.h"

using namespace winrt;
using namespace winrt::Microsoft::UI;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Text::FontWeights;

namespace
{
    constexpr double kMenuWidthDip = 268.0;
    constexpr double kMenuMarginDip = 8.0;

    bool DebugNoAutoHide()
    {
        wchar_t value[8]{};
        DWORD length = GetEnvironmentVariableW(L"MIDISPLAY_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        if (length > 0 && value[0] == L'1') return true;
        length = GetEnvironmentVariableW(L"MONITORSWITCH_NO_AUTO_HIDE", value, static_cast<DWORD>(std::size(value)));
        return length > 0 && value[0] == L'1';
    }

    void AddColumn(Grid const& grid, GridUnitType type, double value)
    {
        ColumnDefinition definition;
        definition.Width(GridLength{ value, type });
        grid.ColumnDefinitions().Append(definition);
    }

    struct ContextMenuExtras
    {
        Border extraCard{ nullptr };
        Border audioDivider{ nullptr };
        Border audioRow{ nullptr };
        Border audioIconHost{ nullptr };
        TextBlock audioRowTitle{ nullptr };
        LiquidGlass::InkToggle audioToggle{};
        bool audioRowHovered{ false };

        Border calibrationRow{ nullptr };
        Border calibrationIconHost{ nullptr };
        TextBlock calibrationTitle{ nullptr };
        TextBlock calibrationSubtitle{ nullptr };
        bool calibrationHovered{ false };
        bool canCalibrate{ false };

        Border extraDivider{ nullptr };

        Border synergyRow{ nullptr };
        Border synergyIconHost{ nullptr };
        TextBlock synergyTitle{ nullptr };
        FontIcon synergyChevron{ nullptr };
        bool synergyHovered{ false };

        Grid kvmActionRow{ nullptr };
        Border kvmToggleCapsule{ nullptr };
        FontIcon kvmToggleIcon{ nullptr };
        TextBlock kvmToggleLabel{ nullptr };
        bool kvmToggleHovered{ false };
        bool kvmTogglePressed{ false };
        bool kvmCanToggle{ false };

        Border kvmReclaimCapsule{ nullptr };
        FontIcon kvmReclaimIcon{ nullptr };
        TextBlock kvmReclaimLabel{ nullptr };
        bool kvmReclaimHovered{ false };
        bool kvmReclaimPressed{ false };
    };

    std::unordered_map<ContextMenuWindow const*, ContextMenuExtras>& ExtraWidgetsMap()
    {
        static std::unordered_map<ContextMenuWindow const*, ContextMenuExtras> s_map;
        return s_map;
    }

    bool HasConfiguredSmartMonitor(TrayProtocol::Snapshot const& snap) noexcept
    {
        int const count = std::clamp(snap.monitorCount, 0, TrayProtocol::MaxMonitors);
        for (int i = 0; i < count; ++i)
        {
            if (snap.monitors[i].backend == TrayProtocol::DisplayBackend::Smart)
            {
                return true;
            }
        }
        return false;
    }

    void PostOpenSynergySettings(std::function<void()> const& fallbackOpenSettings)
    {
        HWND ep = nullptr;
        DWORD const selfPid = GetCurrentProcessId();
        while ((ep = FindWindowExW(HWND_MESSAGE, ep, L"MiDisplayUiMessages", nullptr)) != nullptr)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(ep, &pid);
            if (pid == selfPid)
            {
                PostMessageW(
                    ep,
                    TrayProtocol::Present,
                    static_cast<WPARAM>(TrayProtocol::View::SettingsSynergy),
                    0);
                return;
            }
        }
        if (fallbackOpenSettings)
        {
            fallbackOpenSettings();
        }
    }

    void BindInteractiveBorder(
        Border const& target,
        std::shared_ptr<bool> const& alive,
        std::function<void(bool hovered, bool pressed)> onVisualState,
        std::function<void()> onClick)
    {
        struct State
        {
            bool hovered{ false };
            bool pressed{ false };
        };
        auto st = std::make_shared<State>();
        auto weakTarget = winrt::make_weak(target);

        target.PointerEntered([alive, st, onVisualState](auto const&, auto const&) {
            if (!*alive) return;
            st->hovered = true;
            if (onVisualState) onVisualState(true, st->pressed);
        });

        target.PointerExited([alive, st, onVisualState](auto const&, auto const&) {
            if (!*alive) return;
            st->hovered = false;
            st->pressed = false;
            if (onVisualState) onVisualState(false, false);
        });

        target.PointerPressed([alive, st, weakTarget, onVisualState](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
            st->pressed = true;
            strong.CapturePointer(args.Pointer());
            if (onVisualState) onVisualState(st->hovered, true);
            args.Handled(true);
        });

        target.PointerReleased([alive, st, weakTarget, onVisualState, onClick](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !st->pressed) return;
            st->pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool inside = LiquidGlass::Detail::IsPointerInside(args, strong);
            if (onVisualState) onVisualState(st->hovered, false);
            args.Handled(true);
            if (inside && onClick)
            {
                onClick();
            }
        });

        auto cancelPress = [alive, st, onVisualState](auto const&, auto const&) {
            if (!*alive || !st->pressed) return;
            st->pressed = false;
            if (onVisualState) onVisualState(st->hovered, false);
        };
        target.PointerCanceled(cancelPress);
        target.PointerCaptureLost(cancelPress);
    }
}

ContextMenuWindow::ContextMenuWindow(TrayProtocol::Snapshot const& state, SendCommand send)
    : m_state(state)
    , m_send(std::move(send))
    , m_menuWidthDip(kMenuWidthDip)
{
    m_dark = !Ui::SystemUsesLightTheme();
    m_palette = Ui::Palette(m_dark, Ui::SystemHighContrast());

    m_window = Window();
    m_window.Title(L"MiDisplay 菜单");
    m_appWindow = m_window.AppWindow();
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));

    SetupWindow();
    BuildUi();
    ApplyPalette();
    ApplyState();
    ResizeToFitContent();
}

ContextMenuWindow::~ContextMenuWindow()
{
    *m_alive = false;
    ExtraWidgetsMap().erase(this);
    if (m_hwnd) RemoveWindowSubclass(m_hwnd, &ContextMenuWindow::FrameSubclassProc, 1);
}

LRESULT CALLBACK ContextMenuWindow::FrameSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    if (message == WM_NCCALCSIZE) return 0;
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(window, &ContextMenuWindow::FrameSubclassProc, subclassId);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

void ContextMenuWindow::SetupWindow()
{
    if (!m_appWindow || m_hwnd == nullptr)
    {
        return;
    }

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

    check_bool(SetWindowSubclass(m_hwnd, &ContextMenuWindow::FrameSubclassProc, 1, 0));
    check_bool(SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED));

    DWORD corner = DWMWCP_ROUND;
    m_dwmCorners = SUCCEEDED(DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner)));
    COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

    m_appWindow.Closing([this](auto const&, AppWindowClosingEventArgs const& args) {
        args.Cancel(true);
        HideMenu();
    });
    m_window.Activated([this](auto const&, WindowActivatedEventArgs const& args) {
        if (args.WindowActivationState() == WindowActivationState::Deactivated && !DebugNoAutoHide())
        {
            HideMenu();
        }
    });
}

void ContextMenuWindow::BuildUi()
{
    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    // Level 0 · Air 微光画布
    m_airBackdrop = LiquidGlass::CreateAirBackdrop(m_palette, false);
    m_root.Children().Append(m_airBackdrop);

    m_contentStack = StackPanel();
    m_contentStack.Width(m_menuWidthDip);
    m_contentStack.Spacing(10.0);
    m_contentStack.Padding(LiquidGlass::UniformThickness(14.0));

    // 1. 顶部安静页眉：左 "面板功能"，右 "X / 2"
    Grid headerRow;
    headerRow.Padding(Thickness{ 2.0, 0.0, 2.0, 0.0 });
    AddColumn(headerRow, GridUnitType::Star, 1.0);
    AddColumn(headerRow, GridUnitType::Auto, 0.0);

    m_headerTitleText = TextBlock();
    m_headerTitleText.Text(L"面板功能");
    m_headerTitleText.FontSize(13.0);
    m_headerTitleText.FontWeight(FontWeights::SemiBold());
    m_headerTitleText.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_headerTitleText, 0);
    headerRow.Children().Append(m_headerTitleText);

    m_enabledCountText = TextBlock();
    m_enabledCountText.Text(L"2 / 2");
    m_enabledCountText.FontSize(12.0);
    m_enabledCountText.FontWeight(FontWeights::Medium());
    m_enabledCountText.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(m_enabledCountText);
    Grid::SetColumn(m_enabledCountText, 1);
    headerRow.Children().Append(m_enabledCountText);
    m_contentStack.Children().Append(headerRow);

    // 2. Level 1 · 模块开关 AirCard（点击行切换不关闭浮层）
    double const innerCardRadius = Ui::ConcentricRadius(Ui::kCardRadius, 10.0);
    StackPanel moduleRows;
    moduleRows.Spacing(0.0);

    auto buildModuleRow = [&](
        Border& rowBorder,
        Border& iconHost,
        TextBlock& titleBlock,
        LiquidGlass::InkToggle& toggle,
        bool& hoverFlag,
        wchar_t const* title,
        bool initialOn,
        double topRadius,
        double bottomRadius,
        std::function<void()> onToggle)
    {
        rowBorder = Border();
        rowBorder.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        rowBorder.CornerRadius(CornerRadius{ topRadius, topRadius, bottomRadius, bottomRadius });
        rowBorder.Padding(Thickness{ 12.0, 10.0, 12.0, 10.0 });

        Grid row;
        row.ColumnSpacing(10.0);
        row.IsHitTestVisible(false);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        iconHost = Border();
        iconHost.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(iconHost, 0);
        row.Children().Append(iconHost);

        titleBlock = TextBlock();
        titleBlock.Text(hstring(title));
        titleBlock.FontSize(13.5);
        titleBlock.FontWeight(FontWeights::SemiBold());
        titleBlock.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(titleBlock, 1);
        row.Children().Append(titleBlock);

        toggle = LiquidGlass::InkToggle(m_palette, initialOn, false);
        toggle.Root().IsHitTestVisible(false);
        Grid::SetColumn(toggle.Root(), 2);
        row.Children().Append(toggle.Root());

        rowBorder.Child(row);
        Automation::AutomationProperties::SetName(rowBorder, hstring(title));

        BindInteractiveBorder(
            rowBorder,
            m_alive,
            [this, &hoverFlag](bool hovered, bool) {
                hoverFlag = hovered;
                UpdateRowVisuals();
            },
            std::move(onToggle));
    };

    buildModuleRow(
        m_pictureRow,
        m_pictureIconHost,
        m_pictureRowTitle,
        m_pictureToggle,
        m_pictureRowHovered,
        L"画面与控光",
        m_state.showPictureControls,
        innerCardRadius - 1.0,
        0.0,
        [this] {
            bool next = !m_pictureToggle.IsOn();
            m_pictureToggle.SetIsOn(next, false);
            UpdateEnabledCountText(next, m_displayToggle.IsOn());
            m_send(TrayProtocol::Command::SetShowPictureControls, next ? 1 : 0);
        });
    moduleRows.Children().Append(m_pictureRow);

    m_rowDivider = Border();
    m_rowDivider.Height(1.0);
    m_rowDivider.Margin(Thickness{ 52.0, 0.0, 12.0, 0.0 });
    m_rowDivider.HorizontalAlignment(HorizontalAlignment::Stretch);
    moduleRows.Children().Append(m_rowDivider);

    buildModuleRow(
        m_displayRow,
        m_displayIconHost,
        m_displayRowTitle,
        m_displayToggle,
        m_displayRowHovered,
        L"物理屏幕对应",
        m_state.showDisplayCard,
        0.0,
        0.0,
        [this] {
            bool next = !m_displayToggle.IsOn();
            m_displayToggle.SetIsOn(next, false);
            UpdateEnabledCountText(m_pictureToggle.IsOn(), next);
            m_send(TrayProtocol::Command::SetShowDisplayCard, next ? 1 : 0);
        });
    moduleRows.Children().Append(m_displayRow);

    auto& extras = ExtraWidgetsMap()[this];
    extras.audioDivider = Border();
    extras.audioDivider.Height(1.0);
    extras.audioDivider.Margin(Thickness{ 52.0, 0.0, 12.0, 0.0 });
    extras.audioDivider.HorizontalAlignment(HorizontalAlignment::Stretch);
    moduleRows.Children().Append(extras.audioDivider);

    buildModuleRow(
        extras.audioRow,
        extras.audioIconHost,
        extras.audioRowTitle,
        extras.audioToggle,
        extras.audioRowHovered,
        L"音频混合器",
        m_state.showAudioMixerInPanel,
        0.0,
        innerCardRadius - 1.0,
        [this] {
            auto it = ExtraWidgetsMap().find(this);
            if (it == ExtraWidgetsMap().end()) return;
            bool next = !it->second.audioToggle.IsOn();
            it->second.audioToggle.SetIsOn(next, false);
            UpdateEnabledCountText(m_pictureToggle.IsOn(), m_displayToggle.IsOn());
            m_send(TrayProtocol::Command::SetShowAudioMixer, next ? 1 : 0);
        });
    moduleRows.Children().Append(extras.audioRow);

    m_moduleCard = LiquidGlass::CreateAirCard(moduleRows, m_palette, innerCardRadius, 0.0);
    m_contentStack.Children().Append(m_moduleCard);

    // 2b. Level 1 · 实屏标尺校准与多机协同入口 AirCard
    StackPanel extraRows;
    extraRows.Spacing(0.0);

    {
        extras.calibrationRow = Border();
        extras.calibrationRow.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        extras.calibrationRow.CornerRadius(CornerRadius{ innerCardRadius - 1.0, innerCardRadius - 1.0, 0.0, 0.0 });
        extras.calibrationRow.Padding(Thickness{ 12.0, 10.0, 12.0, 10.0 });

        Grid row;
        row.ColumnSpacing(10.0);
        row.IsHitTestVisible(false);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        extras.calibrationIconHost = Border();
        extras.calibrationIconHost.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.calibrationIconHost, 0);
        row.Children().Append(extras.calibrationIconHost);

        extras.calibrationTitle = TextBlock();
        extras.calibrationTitle.Text(L"实屏标尺校准");
        extras.calibrationTitle.FontSize(13.5);
        extras.calibrationTitle.FontWeight(FontWeights::SemiBold());
        extras.calibrationTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.calibrationTitle, 1);
        row.Children().Append(extras.calibrationTitle);

        extras.calibrationSubtitle = TextBlock();
        extras.calibrationSubtitle.FontSize(11.5);
        extras.calibrationSubtitle.FontWeight(FontWeights::Medium());
        extras.calibrationSubtitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.calibrationSubtitle, 2);
        row.Children().Append(extras.calibrationSubtitle);

        extras.calibrationRow.Child(row);
        Automation::AutomationProperties::SetName(extras.calibrationRow, L"实屏标尺校准");

        BindInteractiveBorder(
            extras.calibrationRow,
            m_alive,
            [this](bool hovered, bool) {
                auto it = ExtraWidgetsMap().find(this);
                if (it == ExtraWidgetsMap().end()) return;
                it->second.calibrationHovered = hovered && it->second.canCalibrate;
                UpdateRowVisuals();
            },
            [this] {
                auto it = ExtraWidgetsMap().find(this);
                if (it == ExtraWidgetsMap().end() || !it->second.canCalibrate) return;
                HideMenu();
                m_send(TrayProtocol::Command::SetScreenCalibration, m_state.screenCalibrationActive ? 0 : 1);
            });
        extraRows.Children().Append(extras.calibrationRow);
    }

    extras.extraDivider = Border();
    extras.extraDivider.Height(1.0);
    extras.extraDivider.Margin(Thickness{ 52.0, 0.0, 12.0, 0.0 });
    extras.extraDivider.HorizontalAlignment(HorizontalAlignment::Stretch);
    extraRows.Children().Append(extras.extraDivider);

    {
        extras.synergyRow = Border();
        extras.synergyRow.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        extras.synergyRow.CornerRadius(CornerRadius{ 0.0, 0.0, innerCardRadius - 1.0, innerCardRadius - 1.0 });
        extras.synergyRow.Padding(Thickness{ 12.0, 10.0, 12.0, 10.0 });

        Grid row;
        row.ColumnSpacing(10.0);
        row.IsHitTestVisible(false);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        extras.synergyIconHost = Border();
        extras.synergyIconHost.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.synergyIconHost, 0);
        row.Children().Append(extras.synergyIconHost);

        extras.synergyTitle = TextBlock();
        extras.synergyTitle.Text(L"多机协同设置…");
        extras.synergyTitle.FontSize(13.5);
        extras.synergyTitle.FontWeight(FontWeights::SemiBold());
        extras.synergyTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.synergyTitle, 1);
        row.Children().Append(extras.synergyTitle);

        extras.synergyChevron = FontIcon();
        extras.synergyChevron.FontFamily(LiquidGlass::IconFontFamily());
        extras.synergyChevron.Glyph(L"\uE76C");
        extras.synergyChevron.FontSize(11.0);
        extras.synergyChevron.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(extras.synergyChevron, 2);
        row.Children().Append(extras.synergyChevron);

        extras.synergyRow.Child(row);
        Automation::AutomationProperties::SetName(extras.synergyRow, L"多机协同设置");

        BindInteractiveBorder(
            extras.synergyRow,
            m_alive,
            [this](bool hovered, bool) {
                auto it = ExtraWidgetsMap().find(this);
                if (it == ExtraWidgetsMap().end()) return;
                it->second.synergyHovered = hovered;
                UpdateRowVisuals();
            },
            [this] {
                HideMenu();
                PostOpenSynergySettings(OnOpenSettings);
            });
        extraRows.Children().Append(extras.synergyRow);
    }

    extras.extraCard = LiquidGlass::CreateAirCard(extraRows, m_palette, innerCardRadius, 0.0);
    m_contentStack.Children().Append(extras.extraCard);

    // 2.5 跨屏快捷胶囊行（双端对等：已配对即常驻开启/关闭跨屏，合体激活时并列显示锁定当前屏/解锁跨屏边）
    auto buildActionCapsule = [&](
        Border& capsule,
        FontIcon& icon,
        TextBlock& label,
        bool& hoverFlag,
        bool& pressFlag,
        wchar_t const* glyph,
        wchar_t const* text,
        std::function<void()> onClick)
    {
        capsule = Border();
        capsule.Height(36.0);
        capsule.CornerRadius(LiquidGlass::UniformRadius(18.0));
        capsule.BorderThickness(LiquidGlass::UniformThickness(1.0));
        capsule.HorizontalAlignment(HorizontalAlignment::Stretch);

        StackPanel inner;
        inner.Orientation(Orientation::Horizontal);
        inner.Spacing(5.0);
        inner.HorizontalAlignment(HorizontalAlignment::Center);
        inner.VerticalAlignment(VerticalAlignment::Center);
        inner.IsHitTestVisible(false);

        icon = FontIcon();
        icon.FontFamily(LiquidGlass::IconFontFamily());
        icon.Glyph(hstring(glyph));
        icon.FontSize(12.5);
        icon.VerticalAlignment(VerticalAlignment::Center);
        inner.Children().Append(icon);

        label = TextBlock();
        label.Text(hstring(text));
        label.FontSize(13.0);
        label.FontWeight(FontWeights::SemiBold());
        label.VerticalAlignment(VerticalAlignment::Center);
        inner.Children().Append(label);

        capsule.Child(inner);
        Automation::AutomationProperties::SetName(capsule, hstring(text));

        BindInteractiveBorder(
            capsule,
            m_alive,
            [this, &hoverFlag, &pressFlag](bool hovered, bool pressed) {
                hoverFlag = hovered;
                pressFlag = pressed;
                UpdateActionCapsulesVisual();
            },
            std::move(onClick));
    };

    extras.kvmActionRow = Grid();
    extras.kvmActionRow.ColumnSpacing(8.0);
    AddColumn(extras.kvmActionRow, GridUnitType::Star, 1.0);
    AddColumn(extras.kvmActionRow, GridUnitType::Auto, 1.0);
    extras.kvmActionRow.Visibility(Visibility::Collapsed);

    buildActionCapsule(
        extras.kvmToggleCapsule,
        extras.kvmToggleIcon,
        extras.kvmToggleLabel,
        extras.kvmToggleHovered,
        extras.kvmTogglePressed,
        L"\uE8AB",
        L"开启跨屏",
        [this] {
            if (auto it = ExtraWidgetsMap().find(this); it == ExtraWidgetsMap().end() || !it->second.kvmCanToggle)
            {
                return;
            }
            HideMenu();
            m_send(TrayProtocol::Command::ToggleKvmCrossing, 0);
        });
    Grid::SetColumn(extras.kvmToggleCapsule, 0);
    extras.kvmActionRow.Children().Append(extras.kvmToggleCapsule);

    buildActionCapsule(
        extras.kvmReclaimCapsule,
        extras.kvmReclaimIcon,
        extras.kvmReclaimLabel,
        extras.kvmReclaimHovered,
        extras.kvmReclaimPressed,
        L"\uE72E",
        L"锁定当前屏",
        [this] {
            HideMenu();
            m_send(TrayProtocol::Command::ToggleSoftKvmCursorLock, 0);
        });
    extras.kvmReclaimCapsule.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
    extras.kvmReclaimCapsule.Visibility(Visibility::Collapsed);
    Grid::SetColumn(extras.kvmReclaimCapsule, 1);
    extras.kvmActionRow.Children().Append(extras.kvmReclaimCapsule);
    m_contentStack.Children().Append(extras.kvmActionRow);

    // 3. Level 2 · 快捷双玻璃胶囊按钮行（刷新 / 设置）
    Grid actionRow;
    actionRow.ColumnSpacing(8.0);
    AddColumn(actionRow, GridUnitType::Star, 1.0);
    AddColumn(actionRow, GridUnitType::Star, 1.0);

    buildActionCapsule(
        m_refreshCapsule,
        m_refreshIcon,
        m_refreshLabel,
        m_refreshHovered,
        m_refreshPressed,
        L"\uE72C",
        L"刷新",
        [this] {
            HideMenu();
            m_send(TrayProtocol::Command::Refresh, 0);
        });
    Grid::SetColumn(m_refreshCapsule, 0);
    actionRow.Children().Append(m_refreshCapsule);

    buildActionCapsule(
        m_settingsCapsule,
        m_settingsIcon,
        m_settingsLabel,
        m_settingsHovered,
        m_settingsPressed,
        L"\uE713",
        L"设置",
        [this] {
            HideMenu();
            if (OnOpenSettings)
            {
                OnOpenSettings();
            }
        });
    Grid::SetColumn(m_settingsCapsule, 1);
    actionRow.Children().Append(m_settingsCapsule);
    m_contentStack.Children().Append(actionRow);

    // 4. 底部居中退出按钮（悬停转 Ember）
    m_quitButton = Border();
    m_quitButton.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    m_quitButton.CornerRadius(LiquidGlass::UniformRadius(10.0));
    m_quitButton.Padding(Thickness{ 8.0, 4.0, 8.0, 4.0 });
    m_quitButton.HorizontalAlignment(HorizontalAlignment::Stretch);

    StackPanel quitInner;
    quitInner.Orientation(Orientation::Horizontal);
    quitInner.Spacing(5.0);
    quitInner.HorizontalAlignment(HorizontalAlignment::Center);
    quitInner.VerticalAlignment(VerticalAlignment::Center);
    quitInner.IsHitTestVisible(false);

    m_quitIcon = FontIcon();
    m_quitIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_quitIcon.Glyph(L"\uE7E8");
    m_quitIcon.FontSize(11.5);
    m_quitIcon.VerticalAlignment(VerticalAlignment::Center);
    quitInner.Children().Append(m_quitIcon);

    m_quitText = TextBlock();
    m_quitText.Text(L"退出 MiDisplay");
    m_quitText.FontSize(12.5);
    m_quitText.FontWeight(FontWeights::Medium());
    m_quitText.VerticalAlignment(VerticalAlignment::Center);
    quitInner.Children().Append(m_quitText);

    m_quitButton.Child(quitInner);
    Automation::AutomationProperties::SetName(m_quitButton, L"退出 MiDisplay");

    BindInteractiveBorder(
        m_quitButton,
        m_alive,
        [this](bool hovered, bool pressed) {
            m_quitHovered = hovered;
            m_quitPressed = pressed;
            UpdateQuitButtonVisual();
        },
        [this] {
            HideMenu();
            if (OnExit)
            {
                OnExit();
            }
        });
    m_contentStack.Children().Append(m_quitButton);

    m_root.Children().Append(m_contentStack);
    m_window.Content(m_root);

    // Escape 自动收起
    m_root.KeyDown([this](auto const&, KeyRoutedEventArgs const& args) {
        if (args.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            HideMenu();
            args.Handled(true);
        }
    });

    m_root.ActualThemeChanged([this](auto const&, auto const&) {
        ApplyPalette();
    });
}

void ContextMenuWindow::ApplyPalette()
{
    if (!m_root)
    {
        return;
    }

    bool dark = !Ui::SystemUsesLightTheme();
    auto actual = m_root.ActualTheme();
    if (actual == ElementTheme::Dark)
    {
        dark = true;
    }
    else if (actual == ElementTheme::Light)
    {
        dark = false;
    }
    m_dark = dark;
    m_palette = Ui::Palette(m_dark, Ui::SystemHighContrast());

    if (m_hwnd)
    {
        BOOL dwmDark = m_dark ? TRUE : FALSE;
        DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dwmDark, sizeof(dwmDark));
    }

    LiquidGlass::ApplyAirBackdrop(m_airBackdrop, m_palette, false);

    if (m_headerTitleText) m_headerTitleText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_enabledCountText) m_enabledCountText.Foreground(Ui::Brush(m_palette.Titanium));

    LiquidGlass::ApplyAirCardPalette(m_moduleCard, m_palette);
    if (m_pictureIconHost)
    {
        m_pictureIconHost.Child(LiquidGlass::CreateAirIconWell(L"\uE793", m_palette, 30.0, 13.5, 8.0));
    }
    if (m_displayIconHost)
    {
        m_displayIconHost.Child(LiquidGlass::CreateAirIconWell(L"\uE7F4", m_palette, 30.0, 13.5, 8.0));
    }
    if (m_pictureRowTitle) m_pictureRowTitle.Foreground(Ui::Brush(m_palette.Ink));
    if (m_displayRowTitle) m_displayRowTitle.Foreground(Ui::Brush(m_palette.Ink));
    if (m_rowDivider) m_rowDivider.Background(Ui::Brush(m_palette.Hairline));

    m_pictureToggle.ApplyPalette(m_palette);
    m_displayToggle.ApplyPalette(m_palette);

    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end())
    {
        auto& extras = it->second;
        if (extras.audioDivider) extras.audioDivider.Background(Ui::Brush(m_palette.Hairline));
        if (extras.audioIconHost)
        {
            extras.audioIconHost.Child(LiquidGlass::CreateAirIconWell(L"\uE767", m_palette, 30.0, 13.5, 8.0));
        }
        if (extras.audioRowTitle) extras.audioRowTitle.Foreground(Ui::Brush(m_palette.Ink));
        extras.audioToggle.ApplyPalette(m_palette);
        LiquidGlass::ApplyAirCardPalette(extras.extraCard, m_palette);
        if (extras.calibrationIconHost)
        {
            extras.calibrationIconHost.Child(LiquidGlass::CreateAirIconWell(L"\uE740", m_palette, 30.0, 13.5, 8.0));
        }
        if (extras.synergyIconHost)
        {
            extras.synergyIconHost.Child(LiquidGlass::CreateAirIconWell(L"\uE7F8", m_palette, 30.0, 13.5, 8.0));
        }
        if (extras.calibrationTitle) extras.calibrationTitle.Foreground(Ui::Brush(m_palette.Ink));
        if (extras.calibrationSubtitle)
        {
            extras.calibrationSubtitle.Foreground(Ui::Brush(
                m_state.screenCalibrationActive ? m_palette.JadeText : m_palette.Titanium2));
        }
        if (extras.extraDivider) extras.extraDivider.Background(Ui::Brush(m_palette.Hairline));
        if (extras.synergyTitle) extras.synergyTitle.Foreground(Ui::Brush(m_palette.Ink));
        if (extras.synergyChevron) extras.synergyChevron.Foreground(Ui::Brush(m_palette.Titanium));
    }

    UpdateRowVisuals();
    UpdateActionCapsulesVisual();
    UpdateQuitButtonVisual();
}

void ContextMenuWindow::UpdateRowVisuals()
{
    auto transparent = Ui::Rgba(0, 0, 0, 0);
    auto hoverBg = Ui::WithAlpha(m_palette.TileHover, 0.65);
    if (m_pictureRow)
    {
        m_pictureRow.Background(Ui::Brush(m_pictureRowHovered ? hoverBg : transparent));
    }
    if (m_displayRow)
    {
        m_displayRow.Background(Ui::Brush(m_displayRowHovered ? hoverBg : transparent));
    }
    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end())
    {
        auto const& extras = it->second;
        if (extras.audioRow)
        {
            extras.audioRow.Background(Ui::Brush(extras.audioRowHovered ? hoverBg : transparent));
        }
        if (extras.calibrationRow)
        {
            extras.calibrationRow.Background(Ui::Brush(
                (extras.calibrationHovered && extras.canCalibrate) ? hoverBg : transparent));
        }
        if (extras.synergyRow)
        {
            extras.synergyRow.Background(Ui::Brush(extras.synergyHovered ? hoverBg : transparent));
        }
    }
}

void ContextMenuWindow::UpdateActionCapsulesVisual()
{
    auto rim = LiquidGlass::CreateGlassRimBrush(m_palette);
    auto fg = Ui::Brush(m_palette.Ink);

    if (m_refreshCapsule)
    {
        m_refreshCapsule.Background(Ui::Brush(m_refreshHovered ? m_palette.GlassHover : m_palette.GlassFill));
        m_refreshCapsule.BorderBrush(rim);
        m_refreshCapsule.Opacity(m_refreshPressed ? 0.80 : 1.0);
    }
    if (m_refreshIcon) m_refreshIcon.Foreground(fg);
    if (m_refreshLabel) m_refreshLabel.Foreground(fg);

    if (m_settingsCapsule)
    {
        m_settingsCapsule.Background(Ui::Brush(m_settingsHovered ? m_palette.GlassHover : m_palette.GlassFill));
        m_settingsCapsule.BorderBrush(LiquidGlass::CreateGlassRimBrush(m_palette));
        m_settingsCapsule.Opacity(m_settingsPressed ? 0.80 : 1.0);
    }
    if (m_settingsIcon) m_settingsIcon.Foreground(fg);
    if (m_settingsLabel) m_settingsLabel.Foreground(fg);

    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end())
    {
        auto& extras = it->second;
        if (extras.kvmToggleCapsule)
        {
            bool const active = m_state.kvmCrossingActive;
            auto const bg = active
                ? (extras.kvmToggleHovered ? Ui::WithAlpha(m_palette.InkCapsuleFill, 0.88) : m_palette.InkCapsuleFill)
                : (extras.kvmToggleHovered && extras.kvmCanToggle ? m_palette.GlassHover : m_palette.GlassFill);
            auto const textFg = Ui::Brush(active ? m_palette.InkCapsuleText : m_palette.Ink);
            extras.kvmToggleCapsule.Background(Ui::Brush(bg));
            extras.kvmToggleCapsule.BorderBrush(LiquidGlass::CreateGlassRimBrush(m_palette));
            extras.kvmToggleCapsule.Opacity(!extras.kvmCanToggle ? 0.45 : (extras.kvmTogglePressed ? 0.80 : 1.0));
            if (extras.kvmToggleIcon) extras.kvmToggleIcon.Foreground(textFg);
            if (extras.kvmToggleLabel) extras.kvmToggleLabel.Foreground(textFg);
        }
        if (extras.kvmReclaimCapsule)
        {
            extras.kvmReclaimCapsule.Background(Ui::Brush(extras.kvmReclaimHovered ? m_palette.GlassHover : m_palette.GlassFill));
            extras.kvmReclaimCapsule.BorderBrush(LiquidGlass::CreateGlassRimBrush(m_palette));
            extras.kvmReclaimCapsule.Opacity(extras.kvmReclaimPressed ? 0.80 : 1.0);
            if (extras.kvmReclaimIcon) extras.kvmReclaimIcon.Foreground(fg);
            if (extras.kvmReclaimLabel) extras.kvmReclaimLabel.Foreground(fg);
        }
    }
}

void ContextMenuWindow::UpdateQuitButtonVisual()
{
    auto color = m_quitHovered ? m_palette.Ember : m_palette.Titanium;
    auto brush = Ui::Brush(color);
    if (m_quitIcon) m_quitIcon.Foreground(brush);
    if (m_quitText) m_quitText.Foreground(brush);
    if (m_quitButton) m_quitButton.Opacity(m_quitPressed ? 0.75 : 1.0);
}

void ContextMenuWindow::UpdateEnabledCountText(bool pictureOn, bool displayOn)
{
    if (!m_enabledCountText)
    {
        return;
    }
    bool audioOn = m_state.showAudioMixerInPanel;
    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end() && it->second.audioToggle.Root())
    {
        audioOn = it->second.audioToggle.IsOn();
    }
    bool const hasSmart = HasConfiguredSmartMonitor(m_state);
    if (hasSmart)
    {
        int count = (pictureOn ? 1 : 0) + (displayOn ? 1 : 0) + (audioOn ? 1 : 0);
        m_enabledCountText.Text(hstring(std::to_wstring(count) + L" / 3"));
    }
    else
    {
        int count = (displayOn ? 1 : 0) + (audioOn ? 1 : 0);
        m_enabledCountText.Text(hstring(std::to_wstring(count) + L" / 2"));
    }
}

void ContextMenuWindow::ApplyState()
{
    bool const hasSmart = HasConfiguredSmartMonitor(m_state);
    double const innerCardRadius = Ui::ConcentricRadius(Ui::kCardRadius, 10.0);
    if (m_pictureRow)
    {
        m_pictureRow.Visibility(hasSmart ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_rowDivider)
    {
        m_rowDivider.Visibility(hasSmart ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_displayRow)
    {
        m_displayRow.CornerRadius(hasSmart
            ? CornerRadius{ 0.0, 0.0, 0.0, 0.0 }
            : CornerRadius{ innerCardRadius - 1.0, innerCardRadius - 1.0, 0.0, 0.0 });
    }

    m_pictureToggle.SetIsOn(m_state.showPictureControls, false);
    m_displayToggle.SetIsOn(m_state.showDisplayCard, false);
    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end())
    {
        it->second.audioToggle.SetIsOn(m_state.showAudioMixerInPanel, false);
    }
    UpdateEnabledCountText(m_state.showPictureControls, m_state.showDisplayCard);

    if (auto it = ExtraWidgetsMap().find(this); it != ExtraWidgetsMap().end())
    {
        auto& extras = it->second;
        int const totalDisplays = std::max(m_state.unifiedDisplayCount, m_state.physicalDisplayCount);
        extras.canCalibrate = (totalDisplays >= 2) || m_state.screenCalibrationActive;
        if (!extras.canCalibrate)
        {
            extras.calibrationHovered = false;
        }
        if (extras.calibrationRow)
        {
            extras.calibrationRow.Opacity(extras.canCalibrate ? 1.0 : 0.45);
            extras.calibrationRow.IsHitTestVisible(extras.canCalibrate);
        }
        if (extras.calibrationTitle)
        {
            extras.calibrationTitle.Text(m_state.screenCalibrationActive ? L"退出实屏标尺校准" : L"实屏标尺校准");
        }
        if (extras.calibrationSubtitle)
        {
            if (m_state.screenCalibrationActive)
            {
                extras.calibrationSubtitle.Text(L"进行中");
                extras.calibrationSubtitle.Foreground(Ui::Brush(m_palette.JadeText));
            }
            else if (!extras.canCalibrate)
            {
                extras.calibrationSubtitle.Text(L"需 ≥2 屏");
                extras.calibrationSubtitle.Foreground(Ui::Brush(m_palette.Titanium2));
            }
            else
            {
                extras.calibrationSubtitle.Text(L"");
            }
        }

        bool const showKvmRow = m_state.peerPaired;
        extras.kvmCanToggle = showKvmRow && m_state.kvmEnabled && m_state.peerControlConnected;
        if (!extras.kvmCanToggle)
        {
            extras.kvmToggleHovered = false;
            extras.kvmTogglePressed = false;
        }
        if (extras.kvmActionRow)
        {
            extras.kvmActionRow.Visibility(showKvmRow ? Visibility::Visible : Visibility::Collapsed);
        }
        if (extras.kvmToggleCapsule)
        {
            extras.kvmToggleCapsule.IsHitTestVisible(extras.kvmCanToggle);
            wchar_t const* toggleText = m_state.kvmCrossingActive ? L"关闭跨屏" : L"开启跨屏";
            if (extras.kvmToggleLabel)
            {
                extras.kvmToggleLabel.Text(toggleText);
            }
            Automation::AutomationProperties::SetName(extras.kvmToggleCapsule, toggleText);
        }
        if (extras.kvmReclaimCapsule)
        {
            bool const showCursorLock = showKvmRow && m_state.kvmCrossingActive;
            extras.kvmReclaimCapsule.Visibility(showCursorLock ? Visibility::Visible : Visibility::Collapsed);
            wchar_t const* lockText = m_state.kvmCursorLockedOnPeer ? L"解锁跨屏边" : L"锁定当前屏";
            wchar_t const* lockGlyph = m_state.kvmCursorLockedOnPeer ? L"\uE785" : L"\uE72E";
            if (extras.kvmReclaimLabel)
            {
                extras.kvmReclaimLabel.Text(lockText);
            }
            if (extras.kvmReclaimIcon)
            {
                extras.kvmReclaimIcon.Glyph(hstring(lockGlyph));
            }
            Automation::AutomationProperties::SetName(extras.kvmReclaimCapsule, lockText);
            if (!showCursorLock)
            {
                extras.kvmReclaimHovered = false;
                extras.kvmReclaimPressed = false;
            }
        }
    }

    UpdateRowVisuals();
    UpdateActionCapsulesVisual();
    if (IsVisible())
    {
        ResizeToFitContent();
    }
}

double ContextMenuWindow::ScaleFactor() const
{
    UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
    return dpi == 0 ? 1.0 : static_cast<double>(dpi) / 96.0;
}

void ContextMenuWindow::ResizeToFitContent()
{
    if (!m_contentStack || !m_appWindow || m_resizing)
    {
        return;
    }

    m_resizing = true;
    struct ResetFlag
    {
        bool& flag;
        ~ResetFlag() { flag = false; }
    } reset{ m_resizing };

    m_contentStack.Measure(winrt::Windows::Foundation::Size(
        static_cast<float>(m_menuWidthDip),
        std::numeric_limits<float>::infinity()));

    double height = std::max(120.0, std::ceil(static_cast<double>(m_contentStack.DesiredSize().Height)));
    double scale = ScaleFactor();
    int widthPx = static_cast<int>(std::lround(m_menuWidthDip * scale));
    int heightPx = static_cast<int>(std::lround(height * scale));

    auto size = m_appWindow.Size();
    if (size.Width != widthPx || size.Height != heightPx)
    {
        m_appWindow.Resize({ widthPx, heightPx });
    }
    ApplyRoundedRegion(widthPx, heightPx, scale);
}

void ContextMenuWindow::ApplyRoundedRegion(int width, int height, double scale)
{
    if (m_dwmCorners || m_hwnd == nullptr)
    {
        return;
    }
    int diameter = static_cast<int>(std::lround(32.0 * scale));
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter);
    if (region != nullptr)
    {
        if (!SetWindowRgn(m_hwnd, region, TRUE)) DeleteObject(region);
    }
}

void ContextMenuWindow::CaptureAnchor()
{
    RECT iconRect{};
    bool hasIcon = m_trayRectProvider && m_trayRectProvider(iconRect)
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
    // 记录托盘图标中心 / 鼠标点击点，菜单据此水平跟随而不是永远贴到工作区最右下角
    m_anchor->point = PanelPlacement::Position{ static_cast<int>(point.x), static_cast<int>(point.y) };
}

void ContextMenuWindow::PositionMenu()
{
    if (!m_appWindow || !m_anchor) return;
    auto size = m_appWindow.Size();
    int margin = static_cast<int>(std::lround(kMenuMarginDip * ScaleFactor()));
    auto position = PanelPlacement::PlaceMenu(*m_anchor, size.Width, size.Height, margin);
    auto current = m_appWindow.Position();
    if (current.X != position.x || current.Y != position.y)
    {
        m_appWindow.Move({ position.x, position.y });
    }
}

bool ContextMenuWindow::IsVisible() const
{
    return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
}

void ContextMenuWindow::ShowMenu()
{
    if (!m_appWindow || !m_window)
    {
        return;
    }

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

void ContextMenuWindow::HideMenu()
{
    if (!m_appWindow)
    {
        return;
    }
    if (m_appWindow.IsVisible())
    {
        m_appWindow.Hide();
        m_lastHidden = std::chrono::steady_clock::now();
    }
}

void ContextMenuWindow::ToggleMenu()
{
    if (!m_appWindow)
    {
        return;
    }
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
