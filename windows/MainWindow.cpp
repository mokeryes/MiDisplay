#include "pch.h"

#include "MainWindow.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <limits>
#include <commctrl.h>
#include <microsoft.ui.xaml.window.h>
#include <winrt/Windows.System.h>

#include "BleProtocol.h"
#include "ClipboardAndFileSync.h"
#include "Device.h"
#include "Log.h"
#include "TrayIcon.h"

bool SendAudioMixerCommand(HWND trayHwnd, TrayProtocol::AudioMixerCommandPayload const& payload);
#include "TransferCapsuleHud.h"

using namespace winrt;
using namespace winrt::Microsoft::UI;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Text::FontWeights;
using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;

namespace
{
    constexpr double kPanelWidthDip = 376.0;
    constexpr double kDefaultMaxHeightDip = 760.0;
    constexpr double kPanelMarginDip = 8.0;

    // 截图/调试用：设置 MIDISPLAY_NO_AUTO_HIDE=1（兼容 MONITORSWITCH_NO_AUTO_HIDE）时，面板失活不自动收起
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

    void AddRow(Grid const& grid, GridUnitType type, double value)
    {
        RowDefinition definition;
        definition.Height(GridLength{ value, type });
        grid.RowDefinitions().Append(definition);
    }

    Border CreateHairlineDivider(UiPalette const& p)
    {
        Border line;
        line.Height(1.0);
        line.HorizontalAlignment(HorizontalAlignment::Stretch);
        line.Background(Ui::Brush(p.Hairline));
        return line;
    }

    // 主机系统桌面布局剪影徽标（方案 A · 精工线框，默认隐藏，由 UpdateSourceTiles 按端口租约点亮）
    LiquidGlass::DesktopSilhouetteElements CreateHostOsSilhouetteBadge()
    {
        auto silhouette = LiquidGlass::CreateDesktopSilhouette(
            22.0, false, Ui::Rgb(0x11, 0x11, 0x14));
        silhouette.root.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        return silhouette;
    }

    bool IsSuccessRepairMessage(std::wstring const& msg)
    {
        return msg.find(L"已通过") != std::wstring::npos ||
               msg.find(L"成功") != std::wstring::npos ||
               msg.find(L"已同步") != std::wstring::npos ||
               msg.find(L"完成") != std::wstring::npos;
    }

    // 统一给交互 Border 绑定 PointerEntered/Exited/Pressed/Released/Canceled/CaptureLost
    void BindInteractiveBorder(
        Border const& target,
        std::shared_ptr<bool> const& alive,
        std::function<bool()> isEnabled,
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

        target.PointerEntered([alive, st, isEnabled, onVisualState](auto const&, auto const&) {
            if (!*alive) return;
            st->hovered = !isEnabled || isEnabled();
            if (onVisualState) onVisualState(st->hovered, st->pressed);
        });

        target.PointerExited([alive, st, onVisualState](auto const&, auto const&) {
            if (!*alive) return;
            st->hovered = false;
            st->pressed = false;
            if (onVisualState) onVisualState(false, false);
        });

        target.PointerPressed([alive, st, weakTarget, isEnabled, onVisualState](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong) return;
            if (isEnabled && !isEnabled()) return;
            if (!LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
            st->pressed = true;
            strong.CapturePointer(args.Pointer());
            if (onVisualState) onVisualState(st->hovered, true);
            args.Handled(true);
        });

        target.PointerReleased([alive, st, weakTarget, isEnabled, onVisualState, onClick](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !st->pressed) return;
            st->pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool inside = LiquidGlass::Detail::IsPointerInside(args, strong);
            bool enabled = !isEnabled || isEnabled();
            if (onVisualState) onVisualState(st->hovered && enabled, false);
            args.Handled(true);
            if (inside && enabled && onClick)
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

    struct MainWindowP1Extras
    {
        // Tier 0 笔记本内屏调光卡片
        Border builtinCard{ nullptr };
        TextBlock builtinNameText{ nullptr };
        Border builtinBadge{ nullptr };
        TextBlock builtinBadgeText{ nullptr };
        TextBlock builtinValueText{ nullptr };
        TextBlock builtinUnitText{ nullptr };
        FontIcon builtinDimIcon{ nullptr };
        FontIcon builtinBrightIcon{ nullptr };
        LiquidGlass::PrecisionSlider builtinSlider;
        bool builtinDragging{ false };
        ULONGLONG lastBuiltinSendTick{ 0 };
        int lastBuiltinSentValue{ -1 };

        // VCP 0x12 硬件对比度区块（位于 SlidersCard 内）
        Border contrastDivider{ nullptr };
        StackPanel contrastBlock{ nullptr };
        TextBlock contrastLabel{ nullptr };
        Border contrastBadge{ nullptr };
        TextBlock contrastBadgeText{ nullptr };
        TextBlock contrastValueText{ nullptr };
        TextBlock contrastUnitText{ nullptr };
        FontIcon contrastLowIcon{ nullptr };
        FontIcon contrastHighIcon{ nullptr };
        LiquidGlass::PrecisionSlider contrastSlider;
        bool contrastDragging{ false };
        ULONGLONG lastContrastSendTick{ 0 };
        int lastContrastSentValue{ -1 };

        // 快捷胶囊条（Tier 4 Alpha 遮罩一键切换 + 单屏物理软开关，位于 SlidersCard 底部）
        Border quickCapsulesDivider{ nullptr };
        StackPanel quickCapsulesRow{ nullptr };
        Border alphaOverlayPill{ nullptr };
        FontIcon alphaOverlayIcon{ nullptr };
        TextBlock alphaOverlayText{ nullptr };
        bool alphaOverlayHovered{ false };
        bool alphaOverlayPressed{ false };

        Border softDisconnectPill{ nullptr };
        FontIcon softDisconnectIcon{ nullptr };
        TextBlock softDisconnectText{ nullptr };
        bool softDisconnectHovered{ false };
        bool softDisconnectPressed{ false };

        // 物理屏幕卡片头部：[校准排列] 快捷胶囊 + 全部识别按钮（纯图标胶囊 + Hover 悬浮提示）
        Border calibratePill{ nullptr };
        FontIcon calibrateIcon{ nullptr };
        bool calibrateHovered{ false };
        bool calibratePressed{ false };

        Border identifyAllPill{ nullptr };
        FontIcon identifyAllIcon{ nullptr };
        bool identifyAllHovered{ false };
        bool identifyAllPressed{ false };

        std::wstring lastDisplayP1Sig;
    };

    std::unordered_map<MainWindow const*, MainWindowP1Extras>& P1ExtrasMap()
    {
        static std::unordered_map<MainWindow const*, MainWindowP1Extras> s_map;
        return s_map;
    }
}

MainWindow::MainWindow(TrayProtocol::Snapshot const& state, SendCommand send)
    : m_state(state)
    , m_send(std::move(send))
    , m_panelWidthDip(kPanelWidthDip)
{
    Log::Line(L"MainWindow: begin");
    m_dark = !Ui::SystemUsesLightTheme();
    m_palette = Ui::Palette(m_dark, Ui::SystemHighContrast());

    m_window = Window();
    m_window.Title(L"MiDisplay");
    m_appWindow = m_window.AppWindow();
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    Ui::ApplyAppWindowIcon(m_hwnd);
    Log::Line(L"MainWindow: window created");

    SetupWindow();
    Log::Line(L"MainWindow: chrome ready");
    BuildUi();
    Log::Line(L"MainWindow: ui built");
    ApplyPalette();
    ApplyState();
    ResizeToFitContent();
    Log::Line(L"MainWindow: ready");
}

MainWindow::~MainWindow()
{
    *m_alive = false;
    P1ExtrasMap().erase(this);
    if (m_hwnd) RemoveWindowSubclass(m_hwnd, &MainWindow::FrameSubclassProc, 1);
}

LRESULT CALLBACK MainWindow::FrameSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR)
{
    // 隐藏标题栏后，WinUI 普通窗口仍可能保留非客户区边缘。
    // 整个客户区交给 XAML Air 画布绘制，DWM 仅负责外侧阴影和圆角。
    if (message == WM_NCCALCSIZE) return 0;
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(window, &MainWindow::FrameSubclassProc, subclassId);
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

void MainWindow::SetupWindow()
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
    // 调试显示模式保留普通窗口入口，便于桌面自动化捕获托盘面板。
    if (DebugNoAutoHide())
    {
        exStyle = (exStyle | WS_EX_APPWINDOW) & ~WS_EX_TOOLWINDOW;
    }
    else
    {
        exStyle = (exStyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    }
    SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, exStyle);
    check_bool(SetWindowSubclass(m_hwnd, &MainWindow::FrameSubclassProc, 1, 0));
    check_bool(SetWindowPos(m_hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED));

    // Win11 用 DWM 圆角；Win10 上 SetWindowRgn 兜底（见 ApplyRoundedRegion）
    DWORD corner = DWMWCP_ROUND;
    m_dwmCorners = SUCCEEDED(DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner)));
    COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

    m_appWindow.Closing([this](auto const&, AppWindowClosingEventArgs const& args) {
        args.Cancel(true);
        HidePanel();
    });
    m_window.Activated([this](auto const&, WindowActivatedEventArgs const& args) {
        if (args.WindowActivationState() == WindowActivationState::Deactivated && !DebugNoAutoHide())
        {
            HidePanel();
        }
    });
}

void MainWindow::BuildUi()
{
    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    // Level 0 · Air 微光画布
    m_airBackdrop = LiquidGlass::CreateAirBackdrop(m_palette, false);
    m_root.Children().Append(m_airBackdrop);

    // 滚动壳（工作区高度不足时自动纵向滚动防裁切）
    m_scrollViewer = ScrollViewer();
    m_scrollViewer.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    m_scrollViewer.HorizontalScrollMode(ScrollMode::Disabled);
    m_scrollViewer.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
    m_scrollViewer.VerticalScrollMode(ScrollMode::Auto);

    m_contentStack = StackPanel();
    m_contentStack.Width(m_panelWidthDip);
    m_contentStack.Spacing(12.0);
    m_contentStack.Padding(Thickness{ 16.0, 14.0, 16.0, 14.0 });

    // 1. 顶部悬浮 Header
    m_contentStack.Children().Append(BuildTopHeaderBar());

    // 2. 多显示器分段玻璃胶囊（>= 2 台时显示；>= 3 台时纯图标 + 在线绿/灰点 + 完整名悬浮）
    m_monitorSwitcherHost = Border();
    m_monitorSwitcherHost.Height(38.0);
    m_monitorSwitcherHost.CornerRadius(LiquidGlass::UniformRadius(19.0));
    m_monitorSwitcherHost.Padding(LiquidGlass::UniformThickness(3.0));
    m_monitorSwitcherHost.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_monitorSwitcherHost.Visibility(Visibility::Collapsed);
    m_contentStack.Children().Append(m_monitorSwitcherHost);

    // 3. 跨机文件粘贴 / 实时传输常驻卡、未配置空态引导卡 & 蓝牙修复/告警横幅
    m_transferBannerHost = Border();
    m_transferBannerHost.Visibility(Visibility::Collapsed);
    m_contentStack.Children().Append(m_transferBannerHost);

    m_contentStack.Children().Append(BuildEmptyStateCard());

    m_bleBannerHost = Border();
    m_bleBannerHost.Visibility(Visibility::Collapsed);
    m_contentStack.Children().Append(m_bleBannerHost);

    // 4. 信号源 AirCard
    m_contentStack.Children().Append(BuildSourceCard());

    // 5. 背光、对比度与音量 AirCard
    m_contentStack.Children().Append(BuildSlidersCard());

    // 5b. Tier 0 笔记本内屏调光 AirCard（检测到内置屏时自动展示）
    {
        auto& p1 = P1ExtrasMap()[this];
        StackPanel builtinBody;
        builtinBody.Spacing(8.0);

        Grid head;
        AddColumn(head, GridUnitType::Star, 1.0);
        AddColumn(head, GridUnitType::Auto, 0.0);

        StackPanel leftHead;
        leftHead.Orientation(Orientation::Horizontal);
        leftHead.Spacing(6.0);
        leftHead.VerticalAlignment(VerticalAlignment::Bottom);
        leftHead.Margin(Thickness{ 0.0, 0.0, 0.0, 2.0 });

        p1.builtinNameText = TextBlock();
        p1.builtinNameText.Text(L"内置屏幕");
        p1.builtinNameText.FontSize(13.0);
        p1.builtinNameText.FontWeight(FontWeights::Medium());
        p1.builtinNameText.MaxLines(1);
        p1.builtinNameText.TextTrimming(TextTrimming::CharacterEllipsis);
        p1.builtinNameText.VerticalAlignment(VerticalAlignment::Center);
        leftHead.Children().Append(p1.builtinNameText);

        p1.builtinBadge = Border();
        p1.builtinBadge.CornerRadius(LiquidGlass::UniformRadius(9.0));
        p1.builtinBadge.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
        p1.builtinBadge.BorderThickness(LiquidGlass::UniformThickness(1.0));
        p1.builtinBadge.VerticalAlignment(VerticalAlignment::Center);

        p1.builtinBadgeText = TextBlock();
        p1.builtinBadgeText.Text(L"内屏 WMI");
        p1.builtinBadgeText.FontSize(10.5);
        p1.builtinBadgeText.FontWeight(FontWeights::Medium());
        p1.builtinBadge.Child(p1.builtinBadgeText);
        leftHead.Children().Append(p1.builtinBadge);

        Grid::SetColumn(leftHead, 0);
        head.Children().Append(leftHead);

        StackPanel numRow;
        numRow.Orientation(Orientation::Horizontal);
        numRow.Spacing(2.0);
        numRow.VerticalAlignment(VerticalAlignment::Bottom);

        p1.builtinValueText = TextBlock();
        p1.builtinValueText.Text(L"100");
        p1.builtinValueText.FontSize(22.0);
        p1.builtinValueText.FontWeight(FontWeights::SemiBold());
        p1.builtinValueText.VerticalAlignment(VerticalAlignment::Bottom);
        LiquidGlass::SetTabularDigits(p1.builtinValueText);
        numRow.Children().Append(p1.builtinValueText);

        p1.builtinUnitText = TextBlock();
        p1.builtinUnitText.Text(L"%");
        p1.builtinUnitText.FontSize(11.5);
        p1.builtinUnitText.FontWeight(FontWeights::Medium());
        p1.builtinUnitText.VerticalAlignment(VerticalAlignment::Bottom);
        p1.builtinUnitText.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });
        numRow.Children().Append(p1.builtinUnitText);

        Grid::SetColumn(numRow, 1);
        head.Children().Append(numRow);
        builtinBody.Children().Append(head);

        Grid sliderRow;
        sliderRow.ColumnSpacing(8.0);
        AddColumn(sliderRow, GridUnitType::Auto, 0.0);
        AddColumn(sliderRow, GridUnitType::Star, 1.0);
        AddColumn(sliderRow, GridUnitType::Auto, 0.0);

        p1.builtinDimIcon = FontIcon();
        p1.builtinDimIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.builtinDimIcon.Glyph(L"\uE7F8");
        p1.builtinDimIcon.FontSize(12.0);
        p1.builtinDimIcon.Width(22.0);
        p1.builtinDimIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.builtinDimIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(p1.builtinDimIcon, 0);
        sliderRow.Children().Append(p1.builtinDimIcon);

        p1.builtinSlider = LiquidGlass::PrecisionSlider(m_palette, 0.0, 100.0);
        p1.builtinSlider.SetAccessibleName(L"内置屏幕亮度");
        p1.builtinSlider.OnValueChanged([this](double value) {
            auto it = P1ExtrasMap().find(this);
            if (it == P1ExtrasMap().end()) return;
            auto& ex = it->second;
            int target = std::clamp(static_cast<int>(std::lround(value)), 0, 100);
            if (ex.builtinValueText) ex.builtinValueText.Text(hstring(std::to_wstring(target)));
            if (ex.builtinDragging)
            {
                ULONGLONG now = GetTickCount64();
                if (target != ex.lastBuiltinSentValue && (now - ex.lastBuiltinSendTick) >= 60ULL)
                {
                    ex.lastBuiltinSendTick = now;
                    ex.lastBuiltinSentValue = target;
                    m_send(TrayProtocol::Command::SetBuiltinBrightness, target);
                }
            }
        });
        p1.builtinSlider.OnEditingChanged([this](bool editing) {
            auto it = P1ExtrasMap().find(this);
            if (it == P1ExtrasMap().end()) return;
            auto& ex = it->second;
            ex.builtinDragging = editing;
            if (!editing)
            {
                int target = std::clamp(static_cast<int>(std::lround(ex.builtinSlider.Value())), 0, 100);
                ex.lastBuiltinSendTick = GetTickCount64();
                ex.lastBuiltinSentValue = target;
                m_send(TrayProtocol::Command::SetBuiltinBrightness, target);
            }
        });
        Grid::SetColumn(p1.builtinSlider.Root(), 1);
        sliderRow.Children().Append(p1.builtinSlider.Root());

        p1.builtinBrightIcon = FontIcon();
        p1.builtinBrightIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.builtinBrightIcon.Glyph(L"\uE706");
        p1.builtinBrightIcon.FontSize(13.5);
        p1.builtinBrightIcon.Width(22.0);
        p1.builtinBrightIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.builtinBrightIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(p1.builtinBrightIcon, 2);
        sliderRow.Children().Append(p1.builtinBrightIcon);

        builtinBody.Children().Append(sliderRow);
        p1.builtinCard = LiquidGlass::CreateAirCard(builtinBody, m_palette, Ui::kCardRadius, Ui::kCardPadding);
        p1.builtinCard.Visibility(Visibility::Collapsed);
        m_contentStack.Children().Append(p1.builtinCard);
    }

    // 6. 画面与控光可折叠 AirCard
    m_contentStack.Children().Append(BuildPictureCard());

    // 6.5 跨设备音频路由 AirCard（亮度/画质卡下方、物理屏幕卡上方）
    m_audioMixerDeck = std::make_unique<AudioMixerDeckControl>(
        m_palette,
        [](TrayProtocol::AudioMixerCommandPayload const& payload) {
            SendAudioMixerCommand(nullptr, payload);
        },
        [this](TrayProtocol::Command cmd, int value) {
            if (m_send) m_send(cmd, value);
        });
    if (m_audioMixerDeck)
    {
        auto alive = m_alive;
        m_audioMixerDeck->OnOpenAudioSettings = [this, alive]() {
            if (!*alive) return;
            HidePanel();
            if (OnOpenAudioSettings)
            {
                OnOpenAudioSettings();
            }
            else if (OnOpenSettings)
            {
                OnOpenSettings();
            }
        };
        m_audioMixerDeck->OnLayoutChanged = [this, alive]() {
            if (!*alive) return;
            ResizeToFitContent();
            if (m_appWindow && m_appWindow.IsVisible())
            {
                PositionPanel();
            }
        };
    }
    if (m_audioMixerDeck && m_audioMixerDeck->Root())
    {
        m_audioMixerDeck->Root().Visibility(m_state.showAudioMixerInPanel ? Visibility::Visible : Visibility::Collapsed);
        m_contentStack.Children().Append(m_audioMixerDeck->Root());
    }

    // 7. 物理屏幕与互换对应 AirCard
    m_contentStack.Children().Append(BuildDisplayCard());

    // 8. 极简克制底栏
    m_contentStack.Children().Append(BuildQuietFooter());

    m_scrollViewer.Content(m_contentStack);
    m_root.Children().Append(m_scrollViewer);
    m_window.Content(m_root);

    // Escape 快捷收起面板
    m_root.KeyDown([this](auto const&, KeyRoutedEventArgs const& args) {
        if (args.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            HidePanel();
            args.Handled(true);
        }
    });

    m_root.Loaded([this](auto const&, auto const&) {
        if (auto xamlRoot = m_root.XamlRoot())
        {
            xamlRoot.Changed([this](auto const&, auto const&) {
                ResizeToFitContent();
                if (m_appWindow && m_appWindow.IsVisible())
                {
                    PositionPanel();
                }
            });
        }
    });

    m_root.ActualThemeChanged([this](auto const&, auto const&) {
        ApplyPalette();
        if (m_appWindow && m_appWindow.IsVisible())
        {
            ResizeToFitContent();
            PositionPanel();
        }
    });
}

UIElement MainWindow::BuildTopHeaderBar()
{
    Grid header;
    header.ColumnSpacing(10.0);
    header.Padding(Thickness{ 2.0, 0.0, 2.0, 0.0 });
    AddColumn(header, GridUnitType::Star, 1.0);
    AddColumn(header, GridUnitType::Auto, 0.0);

    StackPanel titles;
    titles.Spacing(2.0);
    titles.VerticalAlignment(VerticalAlignment::Center);

    m_eyebrowText = TextBlock();
    m_eyebrowText.FontSize(12.0);
    m_eyebrowText.FontWeight(FontWeights::Medium());
    m_eyebrowText.MaxLines(1);
    m_eyebrowText.TextTrimming(TextTrimming::CharacterEllipsis);
    m_eyebrowText.Text(L"多显示器硬件控制");
    LiquidGlass::SetTabularDigits(m_eyebrowText);
    titles.Children().Append(m_eyebrowText);

    m_titleText = TextBlock();
    m_titleText.FontSize(22.0);
    m_titleText.FontWeight(FontWeights::Bold());
    m_titleText.MaxLines(1);
    m_titleText.TextTrimming(TextTrimming::CharacterEllipsis);
    m_titleText.Text(L"MiDisplay");
    titles.Children().Append(m_titleText);

    Grid::SetColumn(titles, 0);
    header.Children().Append(titles);

    m_headerButtonsHost = StackPanel();
    m_headerButtonsHost.Orientation(Orientation::Horizontal);
    m_headerButtonsHost.Spacing(8.0);
    m_headerButtonsHost.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_headerButtonsHost, 1);
    header.Children().Append(m_headerButtonsHost);

    RebuildHeaderButtons();
    return header;
}

void MainWindow::RebuildHeaderButtons()
{
    if (!m_headerButtonsHost)
    {
        return;
    }
    m_headerButtonsHost.Children().Clear();

    auto alive = m_alive;
    auto refreshBtn = LiquidGlass::CreateGlassCircleButton(
        L"\uE72C",
        L"刷新状态并测速",
        m_palette,
        [this, alive] {
            if (!*alive) return;
            m_send(TrayProtocol::Command::Refresh, 0);
        },
        34.0,
        false);

    auto settingsBtn = LiquidGlass::CreateGlassCircleButton(
        L"\uE713",
        L"打开设置",
        m_palette,
        [this, alive] {
            if (!*alive) return;
            OpenSettings();
        },
        34.0,
        false);

    m_headerButtonsHost.Children().Append(refreshBtn);
    m_headerButtonsHost.Children().Append(settingsBtn);
}

UIElement MainWindow::BuildEmptyStateCard()
{
    StackPanel body;
    body.Spacing(14.0);

    Grid topRow;
    topRow.ColumnSpacing(12.0);
    AddColumn(topRow, GridUnitType::Auto, 0.0);
    AddColumn(topRow, GridUnitType::Star, 1.0);

    m_emptyIconWellHost = Border();
    m_emptyIconWellHost.VerticalAlignment(VerticalAlignment::Top);
    Grid::SetColumn(m_emptyIconWellHost, 0);
    topRow.Children().Append(m_emptyIconWellHost);

    StackPanel textCol;
    textCol.Spacing(4.0);
    textCol.VerticalAlignment(VerticalAlignment::Center);

    m_emptyTitleText = TextBlock();
    m_emptyTitleText.Text(L"尚未检测到外接显示器");
    m_emptyTitleText.FontSize(16.0);
    m_emptyTitleText.FontWeight(FontWeights::SemiBold());
    textCol.Children().Append(m_emptyTitleText);

    m_emptyDescText = TextBlock();
    m_emptyDescText.Text(L"接入支持 DDC/CI 的外接显示器即可直接控制亮度与信号源，也可在设置中配对多台电脑开启跨屏协同。");
    m_emptyDescText.FontSize(12.5);
    m_emptyDescText.TextWrapping(TextWrapping::Wrap);
    textCol.Children().Append(m_emptyDescText);

    Grid::SetColumn(textCol, 1);
    topRow.Children().Append(textCol);
    body.Children().Append(topRow);

    m_emptyActionHost = Border();
    m_emptyActionHost.HorizontalAlignment(HorizontalAlignment::Right);
    body.Children().Append(m_emptyActionHost);

    m_emptyCard = LiquidGlass::CreateAirCard(body, m_palette, Ui::kCardRadius, 18.0);
    m_emptyCard.Visibility(Visibility::Collapsed);
    RebuildEmptyCardAction();
    return m_emptyCard;
}

void MainWindow::RebuildEmptyCardAction()
{
    if (m_emptyIconWellHost)
    {
        m_emptyIconWellHost.Child(
            LiquidGlass::CreateAirIconWell(L"\uE7F4", m_palette, 42.0, 19.0, 12.0));
    }
    if (m_emptyActionHost)
    {
        auto alive = m_alive;
        m_emptyActionHost.Child(LiquidGlass::CreateInkCapsuleButton(
            L"打开设置 →",
            m_palette,
            [this, alive] {
                if (!*alive) return;
                OpenSettings();
            },
            true,
            36.0));
    }
}

UIElement MainWindow::BuildSourceCard()
{
    StackPanel body;
    body.Spacing(10.0);

    // 卡片头：左 "信号源" + 当前源名；右 [多屏同步胶囊] + [StatusPill]
    Grid header;
    header.ColumnSpacing(6.0);
    AddColumn(header, GridUnitType::Star, 1.0);
    AddColumn(header, GridUnitType::Auto, 0.0);

    StackPanel leftHead;
    leftHead.Orientation(Orientation::Horizontal);
    leftHead.Spacing(6.0);
    leftHead.VerticalAlignment(VerticalAlignment::Center);

    m_sourceTitleText = TextBlock();
    m_sourceTitleText.Text(L"信号源");
    m_sourceTitleText.FontSize(14.0);
    m_sourceTitleText.FontWeight(FontWeights::SemiBold());
    m_sourceTitleText.VerticalAlignment(VerticalAlignment::Center);
    leftHead.Children().Append(m_sourceTitleText);

    m_currentSourceText = TextBlock();
    m_currentSourceText.FontSize(12.5);
    m_currentSourceText.FontWeight(FontWeights::Medium());
    m_currentSourceText.VerticalAlignment(VerticalAlignment::Center);
    m_currentSourceText.Visibility(Visibility::Collapsed);
    leftHead.Children().Append(m_currentSourceText);

    Grid::SetColumn(leftHead, 0);
    header.Children().Append(leftHead);

    StackPanel rightHead;
    rightHead.Orientation(Orientation::Horizontal);
    rightHead.Spacing(6.0);
    rightHead.VerticalAlignment(VerticalAlignment::Center);

    // 多屏同步纯图标胶囊开关（>= 2 台时显示，完整说明放悬浮提示）
    m_syncToggleBorder = Border();
    m_syncToggleBorder.Width(30.0);
    m_syncToggleBorder.Height(26.0);
    m_syncToggleBorder.CornerRadius(LiquidGlass::UniformRadius(13.0));
    m_syncToggleBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_syncToggleBorder.VerticalAlignment(VerticalAlignment::Center);
    m_syncToggleBorder.Visibility(Visibility::Collapsed);

    m_syncToggleIcon = FontIcon();
    m_syncToggleIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_syncToggleIcon.Glyph(L"\uE7F4");
    m_syncToggleIcon.FontSize(13.0);
    m_syncToggleIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_syncToggleIcon.VerticalAlignment(VerticalAlignment::Center);
    m_syncToggleIcon.IsHitTestVisible(false);

    m_syncToggleBorder.Child(m_syncToggleIcon);
    Automation::AutomationProperties::SetName(m_syncToggleBorder, L"多屏同步切换信号源");
    ToolTipService::SetToolTip(m_syncToggleBorder, box_value(L"多屏同步切换信号源"));

    BindInteractiveBorder(
        m_syncToggleBorder,
        m_alive,
        nullptr,
        [this](bool hovered, bool pressed) {
            m_syncToggleHovered = hovered;
            m_syncTogglePressed = pressed;
            UpdateSyncToggleVisual();
        },
        [this] {
            m_send(TrayProtocol::Command::SetSyncInputSwitch, m_state.syncInputSwitch ? 0 : 1);
        });
    rightHead.Children().Append(m_syncToggleBorder);

    m_statusPillHost = Border();
    m_statusPillHost.VerticalAlignment(VerticalAlignment::Center);
    rightHead.Children().Append(m_statusPillHost);

    Grid::SetColumn(rightHead, 1);
    header.Children().Append(rightHead);
    body.Children().Append(header);

    // 动态同心瓷片网格（根据 supportedInputsMask 自动在单行 3 列 / 2×2 等布局间切换）
    m_sourceGrid = Grid();
    m_sourceGrid.ColumnSpacing(8.0);
    m_sourceGrid.RowSpacing(8.0);
    m_lastSourceLayoutMask = 0;

    m_sourceTiles.clear();
    m_sourceTiles.reserve(kSourceCount);

    for (size_t i = 0; i < kSourceCount; ++i)
    {
        auto const& item = kSourceItems[i];
        SourceTile tile;
        tile.id = item.id;
        tile.name = item.name;

        tile.root = Border();
        tile.root.Height(42.0);
        tile.root.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        tile.root.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        tile.root.BorderThickness(LiquidGlass::UniformThickness(1.0));
        tile.root.HorizontalAlignment(HorizontalAlignment::Stretch);

        Grid row;
        row.ColumnSpacing(0.0);
        row.VerticalAlignment(VerticalAlignment::Center);
        row.IsHitTestVisible(false);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        tile.icon = FontIcon();
        tile.icon.FontFamily(LiquidGlass::IconFontFamily());
        tile.icon.Glyph(item.id == 30 ? L"\uE88E" : L"\uE7F4");
        tile.icon.FontSize(14.0);
        tile.icon.Margin(Thickness{ 0.0, 0.0, 8.0, 0.0 });
        tile.icon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(tile.icon, 0);
        row.Children().Append(tile.icon);

        tile.label = TextBlock();
        tile.label.Text(hstring(item.name));
        tile.label.FontSize(13.5);
        tile.label.FontWeight(FontWeights::SemiBold());
        tile.label.MaxLines(1);
        tile.label.TextTrimming(TextTrimming::CharacterEllipsis);
        tile.label.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(tile.label, 1);
        row.Children().Append(tile.label);

        tile.trailing = StackPanel();
        tile.trailing.Orientation(Orientation::Horizontal);
        tile.trailing.Spacing(5.0);
        tile.trailing.Margin(Thickness{ 6.0, 0.0, 0.0, 0.0 });
        tile.trailing.VerticalAlignment(VerticalAlignment::Center);

        tile.osSilhouette = CreateHostOsSilhouetteBadge();
        tile.trailing.Children().Append(tile.osSilhouette.root);

        tile.check = FontIcon();
        tile.check.FontFamily(LiquidGlass::IconFontFamily());
        tile.check.Glyph(L"\uE73E");
        tile.check.FontSize(11.5);
        tile.check.VerticalAlignment(VerticalAlignment::Center);
        tile.check.Visibility(Visibility::Collapsed);
        tile.trailing.Children().Append(tile.check);

        Grid::SetColumn(tile.trailing, 2);
        row.Children().Append(tile.trailing);

        tile.root.Child(row);
        Automation::AutomationProperties::SetName(tile.root, hstring(std::wstring(L"信号源 ") + item.name));
        ToolTipService::SetToolTip(tile.root, box_value(std::wstring(L"切换至 ") + item.name));

        Grid::SetRow(tile.root, static_cast<int>(i / 2));
        Grid::SetColumn(tile.root, static_cast<int>(i % 2));
        m_sourceGrid.Children().Append(tile.root);
        m_sourceTiles.push_back(std::move(tile));

        size_t tileIndex = i;
        int sourceId = item.id;
        BindInteractiveBorder(
            m_sourceTiles[tileIndex].root,
            m_alive,
            [this, tileIndex] {
                return tileIndex < m_sourceTiles.size() && m_sourceTiles[tileIndex].enabled;
            },
            [this, tileIndex](bool hovered, bool pressed) {
                if (tileIndex >= m_sourceTiles.size()) return;
                m_sourceTiles[tileIndex].hovered = hovered;
                m_sourceTiles[tileIndex].pressed = pressed;
                UpdateSourceTiles();
            },
            [this, sourceId] {
                if (m_state.syncInputSwitch && m_state.monitorCount >= 2)
                {
                    m_send(TrayProtocol::Command::SwitchAllDisplaysInput, sourceId);
                }
                else
                {
                    m_send(TrayProtocol::Command::SwitchSource, sourceId);
                }
            });
    }

    body.Children().Append(m_sourceGrid);

    // DDC/CI 单向切源瓷片网格（非智能外接屏 VCP 0x60 候选端口 + 用户自定义端口）
    m_ddcSourceGrid = Grid();
    m_ddcSourceGrid.ColumnSpacing(8.0);
    m_ddcSourceGrid.RowSpacing(8.0);
    m_ddcSourceGrid.Visibility(Visibility::Collapsed);
    body.Children().Append(m_ddcSourceGrid);

    m_ddcSourceHintText = TextBlock();
    m_ddcSourceHintText.Text(L"单向切出 · 未配对 Peer Link 时切走后需在对端设备切回");
    m_ddcSourceHintText.FontSize(11.0);
    m_ddcSourceHintText.TextWrapping(TextWrapping::Wrap);
    m_ddcSourceHintText.Visibility(Visibility::Collapsed);
    body.Children().Append(m_ddcSourceHintText);

    m_sourceCard = LiquidGlass::CreateAirCard(body, m_palette, Ui::kCardRadius, Ui::kCardPadding);
    return m_sourceCard;
}

UIElement MainWindow::BuildSlidersCard()
{
    StackPanel body;
    body.Spacing(12.0);

    // —— 背光区块 ——
    StackPanel backlightBlock;
    backlightBlock.Spacing(8.0);

    Grid backlightHead;
    AddColumn(backlightHead, GridUnitType::Star, 1.0);
    AddColumn(backlightHead, GridUnitType::Auto, 0.0);

    StackPanel backlightLeftHead;
    backlightLeftHead.Orientation(Orientation::Horizontal);
    backlightLeftHead.Spacing(6.0);
    backlightLeftHead.VerticalAlignment(VerticalAlignment::Bottom);
    backlightLeftHead.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });

    m_backlightLabel = TextBlock();
    m_backlightLabel.Text(L"背光");
    m_backlightLabel.FontSize(13.0);
    m_backlightLabel.FontWeight(FontWeights::Medium());
    m_backlightLabel.VerticalAlignment(VerticalAlignment::Center);
    backlightLeftHead.Children().Append(m_backlightLabel);

    m_gammaModeBadge = Border();
    m_gammaModeBadge.CornerRadius(LiquidGlass::UniformRadius(9.0));
    m_gammaModeBadge.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
    m_gammaModeBadge.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_gammaModeBadge.VerticalAlignment(VerticalAlignment::Center);
    m_gammaModeBadge.Visibility(Visibility::Collapsed);

    m_gammaModeBadgeText = TextBlock();
    m_gammaModeBadgeText.Text(L"软件调光模式");
    m_gammaModeBadgeText.FontSize(10.5);
    m_gammaModeBadgeText.FontWeight(FontWeights::Medium());
    m_gammaModeBadge.Child(m_gammaModeBadgeText);
    backlightLeftHead.Children().Append(m_gammaModeBadge);

    Grid::SetColumn(backlightLeftHead, 0);
    backlightHead.Children().Append(backlightLeftHead);

    StackPanel backlightNumRow;
    backlightNumRow.Orientation(Orientation::Horizontal);
    backlightNumRow.Spacing(2.0);
    backlightNumRow.VerticalAlignment(VerticalAlignment::Bottom);

    m_backlightValueText = TextBlock();
    m_backlightValueText.Text(L"—");
    m_backlightValueText.FontSize(26.0);
    m_backlightValueText.FontWeight(FontWeights::SemiBold());
    m_backlightValueText.VerticalAlignment(VerticalAlignment::Bottom);
    LiquidGlass::SetTabularDigits(m_backlightValueText);
    backlightNumRow.Children().Append(m_backlightValueText);

    m_backlightUnitText = TextBlock();
    m_backlightUnitText.Text(L"%");
    m_backlightUnitText.FontSize(12.0);
    m_backlightUnitText.FontWeight(FontWeights::Medium());
    m_backlightUnitText.VerticalAlignment(VerticalAlignment::Bottom);
    m_backlightUnitText.Margin(Thickness{ 0.0, 0.0, 0.0, 4.0 });
    m_backlightUnitText.Visibility(Visibility::Collapsed);
    backlightNumRow.Children().Append(m_backlightUnitText);

    Grid::SetColumn(backlightNumRow, 1);
    backlightHead.Children().Append(backlightNumRow);
    backlightBlock.Children().Append(backlightHead);

    Grid backlightSliderRow;
    backlightSliderRow.ColumnSpacing(8.0);
    AddColumn(backlightSliderRow, GridUnitType::Auto, 0.0);
    AddColumn(backlightSliderRow, GridUnitType::Star, 1.0);
    AddColumn(backlightSliderRow, GridUnitType::Auto, 0.0);

    m_sunDimIcon = FontIcon();
    m_sunDimIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_sunDimIcon.Glyph(L"\uE706");
    m_sunDimIcon.FontSize(12.0);
    m_sunDimIcon.Width(22.0);
    m_sunDimIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_sunDimIcon.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_sunDimIcon, 0);
    backlightSliderRow.Children().Append(m_sunDimIcon);

    m_backlightSlider = LiquidGlass::PrecisionSlider(m_palette, 1.0, 100.0);
    m_backlightSlider.SetAccessibleName(L"背光");
    m_backlightSlider.OnValueChanged([this](double value) {
        UpdateBacklightReadout();
        if (m_backlightDragging)
        {
            int minVal = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart) ? 1 : 0;
            int target = std::clamp(static_cast<int>(std::lround(value)), minVal, 100);
            ULONGLONG now = GetTickCount64();
            if (target != m_lastBacklightSentValue && (now - m_lastBacklightSendTick) >= 80ULL)
            {
                m_lastBacklightSendTick = now;
                m_lastBacklightSentValue = target;
                m_send(TrayProtocol::Command::SetBacklight, target);
            }
        }
    });
    m_backlightSlider.OnEditingChanged([this](bool editing) {
        m_backlightDragging = editing;
        if (editing)
        {
            m_lastBacklightSendTick = 0;
            m_lastBacklightSentValue = -1;
            m_send(TrayProtocol::Command::BeginBacklightDrag, 0);
        }
        else
        {
            int minVal = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart) ? 1 : 0;
            int target = std::clamp(static_cast<int>(std::lround(m_backlightSlider.Value())), minVal, 100);
            m_lastBacklightSendTick = GetTickCount64();
            m_lastBacklightSentValue = target;
            m_send(TrayProtocol::Command::SetBacklight, target);
        }
        UpdateBacklightReadout();
    });
    Grid::SetColumn(m_backlightSlider.Root(), 1);
    backlightSliderRow.Children().Append(m_backlightSlider.Root());

    m_sunBrightIcon = FontIcon();
    m_sunBrightIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_sunBrightIcon.Glyph(L"\uE706");
    m_sunBrightIcon.FontSize(14.0);
    m_sunBrightIcon.Width(22.0);
    m_sunBrightIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_sunBrightIcon.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_sunBrightIcon, 2);
    backlightSliderRow.Children().Append(m_sunBrightIcon);

    backlightBlock.Children().Append(backlightSliderRow);
    body.Children().Append(backlightBlock);

    // 1px Hairline 分割线
    m_slidersDivider = CreateHairlineDivider(m_palette);
    body.Children().Append(m_slidersDivider);

    // —— 音量区块 ——
    m_volumeBlock = StackPanel();
    m_volumeBlock.Spacing(8.0);

    Grid volumeHead;
    AddColumn(volumeHead, GridUnitType::Star, 1.0);
    AddColumn(volumeHead, GridUnitType::Auto, 0.0);

    m_volumeLabel = TextBlock();
    m_volumeLabel.Text(L"音量");
    m_volumeLabel.FontSize(13.0);
    m_volumeLabel.FontWeight(FontWeights::Medium());
    m_volumeLabel.VerticalAlignment(VerticalAlignment::Bottom);
    m_volumeLabel.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });
    Grid::SetColumn(m_volumeLabel, 0);
    volumeHead.Children().Append(m_volumeLabel);

    m_volumeValueText = TextBlock();
    m_volumeValueText.Text(L"—");
    m_volumeValueText.FontSize(26.0);
    m_volumeValueText.FontWeight(FontWeights::SemiBold());
    m_volumeValueText.HorizontalAlignment(HorizontalAlignment::Right);
    m_volumeValueText.VerticalAlignment(VerticalAlignment::Bottom);
    LiquidGlass::SetTabularDigits(m_volumeValueText);
    Grid::SetColumn(m_volumeValueText, 1);
    volumeHead.Children().Append(m_volumeValueText);
    m_volumeBlock.Children().Append(volumeHead);

    Grid volumeSliderRow;
    volumeSliderRow.ColumnSpacing(8.0);
    AddColumn(volumeSliderRow, GridUnitType::Auto, 0.0);
    AddColumn(volumeSliderRow, GridUnitType::Star, 1.0);
    AddColumn(volumeSliderRow, GridUnitType::Auto, 0.0);

    // 28×28 圆形静音按钮
    m_muteButtonBorder = Border();
    m_muteButtonBorder.Width(28.0);
    m_muteButtonBorder.Height(28.0);
    m_muteButtonBorder.CornerRadius(LiquidGlass::UniformRadius(14.0));
    m_muteButtonBorder.VerticalAlignment(VerticalAlignment::Center);

    m_muteIcon = FontIcon();
    m_muteIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_muteIcon.Glyph(L"\uE994");
    m_muteIcon.FontSize(13.0);
    m_muteIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_muteIcon.VerticalAlignment(VerticalAlignment::Center);
    m_muteButtonBorder.Child(m_muteIcon);

    Automation::AutomationProperties::SetName(m_muteButtonBorder, L"静音或取消静音");
    ToolTipService::SetToolTip(m_muteButtonBorder, box_value(L"静音 / 取消静音"));

    BindInteractiveBorder(
        m_muteButtonBorder,
        m_alive,
        [this] { return m_state.online; },
        [this](bool hovered, bool pressed) {
            m_muteHovered = hovered;
            m_mutePressed = pressed;
            UpdateMuteButtonVisual();
        },
        [this] {
            m_send(TrayProtocol::Command::ToggleMute, 0);
        });
    Grid::SetColumn(m_muteButtonBorder, 0);
    volumeSliderRow.Children().Append(m_muteButtonBorder);

    m_volumeSlider = LiquidGlass::PrecisionSlider(m_palette, 0.0, 100.0);
    m_volumeSlider.SetAccessibleName(L"音量");
    m_volumeSlider.OnValueChanged([this](double value) {
        UpdateVolumeReadout();
        UpdateMuteButtonVisual();
        if (m_volumeDragging)
        {
            int maxVol = std::max(1, m_state.maximum);
            int target = std::clamp(static_cast<int>(std::lround(value)), 0, maxVol);
            ULONGLONG now = GetTickCount64();
            if (target != m_lastVolumeSentValue && (m_lastVolumeSendTick == 0ULL || (now - m_lastVolumeSendTick) >= 50ULL))
            {
                m_lastVolumeSendTick = now;
                m_lastVolumeSentValue = target;
                m_send(TrayProtocol::Command::SetVolume, target);
            }
        }
    });
    m_volumeSlider.OnEditingChanged([this](bool editing) {
        m_volumeDragging = editing;
        if (editing)
        {
            m_lastVolumeSendTick = 0;
            m_lastVolumeSentValue = -1;
            m_send(TrayProtocol::Command::BeginVolumeDrag, 0);
        }
        else
        {
            int maxVol = std::max(1, m_state.maximum);
            int target = std::clamp(static_cast<int>(std::lround(m_volumeSlider.Value())), 0, maxVol);
            m_lastVolumeSendTick = GetTickCount64();
            m_lastVolumeSentValue = target;
            m_send(TrayProtocol::Command::SetVolume, target);
        }
        UpdateVolumeReadout();
        UpdateMuteButtonVisual();
    });
    Grid::SetColumn(m_volumeSlider.Root(), 1);
    volumeSliderRow.Children().Append(m_volumeSlider.Root());

    m_volumeMaxIcon = FontIcon();
    m_volumeMaxIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_volumeMaxIcon.Glyph(L"\uE995");
    m_volumeMaxIcon.FontSize(13.0);
    m_volumeMaxIcon.Width(22.0);
    m_volumeMaxIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_volumeMaxIcon.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_volumeMaxIcon, 2);
    volumeSliderRow.Children().Append(m_volumeMaxIcon);

    m_volumeBlock.Children().Append(volumeSliderRow);
    body.Children().Append(m_volumeBlock);

    // —— 硬件对比度 (VCP 0x12) 区块（仅 Tier 2 DDC 且支持 0x12 时显示）——
    {
        auto& p1 = P1ExtrasMap()[this];
        p1.contrastDivider = CreateHairlineDivider(m_palette);
        p1.contrastDivider.Visibility(Visibility::Collapsed);
        body.Children().Append(p1.contrastDivider);

        p1.contrastBlock = StackPanel();
        p1.contrastBlock.Spacing(8.0);
        p1.contrastBlock.Visibility(Visibility::Collapsed);

        Grid contrastHead;
        AddColumn(contrastHead, GridUnitType::Star, 1.0);
        AddColumn(contrastHead, GridUnitType::Auto, 0.0);

        StackPanel cLeftHead;
        cLeftHead.Orientation(Orientation::Horizontal);
        cLeftHead.Spacing(6.0);
        cLeftHead.VerticalAlignment(VerticalAlignment::Bottom);
        cLeftHead.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });

        p1.contrastLabel = TextBlock();
        p1.contrastLabel.Text(L"对比度");
        p1.contrastLabel.FontSize(13.0);
        p1.contrastLabel.FontWeight(FontWeights::Medium());
        p1.contrastLabel.VerticalAlignment(VerticalAlignment::Center);
        cLeftHead.Children().Append(p1.contrastLabel);

        p1.contrastBadge = Border();
        p1.contrastBadge.CornerRadius(LiquidGlass::UniformRadius(9.0));
        p1.contrastBadge.Padding(Thickness{ 6.0, 2.0, 6.0, 2.0 });
        p1.contrastBadge.BorderThickness(LiquidGlass::UniformThickness(1.0));
        p1.contrastBadge.VerticalAlignment(VerticalAlignment::Center);

        p1.contrastBadgeText = TextBlock();
        p1.contrastBadgeText.Text(L"VCP 0x12");
        p1.contrastBadgeText.FontSize(10.0);
        p1.contrastBadgeText.FontWeight(FontWeights::Medium());
        p1.contrastBadge.Child(p1.contrastBadgeText);
        cLeftHead.Children().Append(p1.contrastBadge);

        Grid::SetColumn(cLeftHead, 0);
        contrastHead.Children().Append(cLeftHead);

        StackPanel cNumRow;
        cNumRow.Orientation(Orientation::Horizontal);
        cNumRow.Spacing(2.0);
        cNumRow.VerticalAlignment(VerticalAlignment::Bottom);

        p1.contrastValueText = TextBlock();
        p1.contrastValueText.Text(L"50");
        p1.contrastValueText.FontSize(22.0);
        p1.contrastValueText.FontWeight(FontWeights::SemiBold());
        p1.contrastValueText.VerticalAlignment(VerticalAlignment::Bottom);
        LiquidGlass::SetTabularDigits(p1.contrastValueText);
        cNumRow.Children().Append(p1.contrastValueText);

        p1.contrastUnitText = TextBlock();
        p1.contrastUnitText.Text(L"%");
        p1.contrastUnitText.FontSize(11.5);
        p1.contrastUnitText.FontWeight(FontWeights::Medium());
        p1.contrastUnitText.VerticalAlignment(VerticalAlignment::Bottom);
        p1.contrastUnitText.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });
        cNumRow.Children().Append(p1.contrastUnitText);

        Grid::SetColumn(cNumRow, 1);
        contrastHead.Children().Append(cNumRow);
        p1.contrastBlock.Children().Append(contrastHead);

        Grid contrastSliderRow;
        contrastSliderRow.ColumnSpacing(8.0);
        AddColumn(contrastSliderRow, GridUnitType::Auto, 0.0);
        AddColumn(contrastSliderRow, GridUnitType::Star, 1.0);
        AddColumn(contrastSliderRow, GridUnitType::Auto, 0.0);

        p1.contrastLowIcon = FontIcon();
        p1.contrastLowIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.contrastLowIcon.Glyph(L"\uE793");
        p1.contrastLowIcon.FontSize(11.5);
        p1.contrastLowIcon.Width(22.0);
        p1.contrastLowIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.contrastLowIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(p1.contrastLowIcon, 0);
        contrastSliderRow.Children().Append(p1.contrastLowIcon);

        p1.contrastSlider = LiquidGlass::PrecisionSlider(m_palette, 0.0, 100.0);
        p1.contrastSlider.SetAccessibleName(L"硬件对比度");
        p1.contrastSlider.OnValueChanged([this](double value) {
            auto it = P1ExtrasMap().find(this);
            if (it == P1ExtrasMap().end()) return;
            auto& ex = it->second;
            int target = std::clamp(static_cast<int>(std::lround(value)), 0, 100);
            if (ex.contrastValueText) ex.contrastValueText.Text(hstring(std::to_wstring(target)));
            if (ex.contrastDragging)
            {
                ULONGLONG now = GetTickCount64();
                if (target != ex.lastContrastSentValue && (now - ex.lastContrastSendTick) >= 80ULL)
                {
                    ex.lastContrastSendTick = now;
                    ex.lastContrastSentValue = target;
                    m_send(TrayProtocol::Command::SetContrast, target);
                }
            }
        });
        p1.contrastSlider.OnEditingChanged([this](bool editing) {
            auto it = P1ExtrasMap().find(this);
            if (it == P1ExtrasMap().end()) return;
            auto& ex = it->second;
            ex.contrastDragging = editing;
            if (editing)
            {
                ex.lastContrastSendTick = 0;
                ex.lastContrastSentValue = -1;
                m_send(TrayProtocol::Command::BeginContrastDrag, 0);
            }
            else
            {
                int target = std::clamp(static_cast<int>(std::lround(ex.contrastSlider.Value())), 0, 100);
                ex.lastContrastSendTick = GetTickCount64();
                ex.lastContrastSentValue = target;
                m_send(TrayProtocol::Command::SetContrast, target);
            }
        });
        Grid::SetColumn(p1.contrastSlider.Root(), 1);
        contrastSliderRow.Children().Append(p1.contrastSlider.Root());

        p1.contrastHighIcon = FontIcon();
        p1.contrastHighIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.contrastHighIcon.Glyph(L"\uE793");
        p1.contrastHighIcon.FontSize(14.0);
        p1.contrastHighIcon.Width(22.0);
        p1.contrastHighIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.contrastHighIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(p1.contrastHighIcon, 2);
        contrastSliderRow.Children().Append(p1.contrastHighIcon);

        p1.contrastBlock.Children().Append(contrastSliderRow);
        body.Children().Append(p1.contrastBlock);

        // —— 快捷控制胶囊条：Tier 4 Alpha 遮罩一键切换 + 单屏物理软开关 ——
        p1.quickCapsulesDivider = CreateHairlineDivider(m_palette);
        p1.quickCapsulesDivider.Visibility(Visibility::Collapsed);
        body.Children().Append(p1.quickCapsulesDivider);

        p1.quickCapsulesRow = StackPanel();
        p1.quickCapsulesRow.Orientation(Orientation::Horizontal);
        p1.quickCapsulesRow.Spacing(8.0);
        p1.quickCapsulesRow.Visibility(Visibility::Collapsed);

        auto buildQuickCapsule = [&](
            Border& pill,
            FontIcon& icon,
            TextBlock& text,
            wchar_t const* glyph,
            wchar_t const* label,
            wchar_t const* tooltip,
            bool& hoveredFlag,
            bool& pressedFlag,
            std::function<void()> onClick)
        {
            pill = Border();
            pill.Height(28.0);
            pill.CornerRadius(LiquidGlass::UniformRadius(14.0));
            pill.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
            pill.BorderThickness(LiquidGlass::UniformThickness(1.0));
            pill.VerticalAlignment(VerticalAlignment::Center);

            StackPanel inner;
            inner.Orientation(Orientation::Horizontal);
            inner.Spacing(5.0);
            inner.VerticalAlignment(VerticalAlignment::Center);
            inner.IsHitTestVisible(false);

            icon = FontIcon();
            icon.FontFamily(LiquidGlass::IconFontFamily());
            icon.Glyph(hstring(glyph));
            icon.FontSize(11.5);
            icon.VerticalAlignment(VerticalAlignment::Center);
            inner.Children().Append(icon);

            text = TextBlock();
            text.Text(hstring(label));
            text.FontSize(11.5);
            text.FontWeight(FontWeights::SemiBold());
            text.VerticalAlignment(VerticalAlignment::Center);
            inner.Children().Append(text);

            pill.Child(inner);
            Automation::AutomationProperties::SetName(pill, hstring(label));
            ToolTipService::SetToolTip(pill, box_value(tooltip));

            BindInteractiveBorder(
                pill,
                m_alive,
                nullptr,
                [this, &hoveredFlag, &pressedFlag](bool hovered, bool pressed) {
                    hoveredFlag = hovered;
                    pressedFlag = pressed;
                    ApplyPalette();
                },
                std::move(onClick));
        };

        buildQuickCapsule(
            p1.alphaOverlayPill,
            p1.alphaOverlayIcon,
            p1.alphaOverlayText,
            L"\uE708",
            L"Alpha 遮罩",
            L"一键切换 Tier 4 点击穿透黑色遮罩调光（兼容 HDR / 虚拟屏）",
            p1.alphaOverlayHovered,
            p1.alphaOverlayPressed,
            [this] {
                m_send(TrayProtocol::Command::SetForceAlphaOverlay, m_state.selectedForceAlphaOverlay ? 0 : 1);
            });
        p1.quickCapsulesRow.Children().Append(p1.alphaOverlayPill);

        buildQuickCapsule(
            p1.softDisconnectPill,
            p1.softDisconnectIcon,
            p1.softDisconnectText,
            L"\uE7E8",
            L"物理软断开",
            L"通过 CCD 临时软断开/恢复当前屏幕输出（保留系统多屏布局）",
            p1.softDisconnectHovered,
            p1.softDisconnectPressed,
            [this] {
                m_send(TrayProtocol::Command::ToggleDisplaySoftDisconnect, -1);
            });
        p1.quickCapsulesRow.Children().Append(p1.softDisconnectPill);

        body.Children().Append(p1.quickCapsulesRow);
    }

    m_slidersCard = LiquidGlass::CreateAirCard(body, m_palette, Ui::kCardRadius, Ui::kCardPadding);
    return m_slidersCard;
}

UIElement MainWindow::BuildPictureCard()
{
    StackPanel body;
    body.Spacing(11.0);

    // 折叠头（整行可点击）
    m_pictureHeaderButton = Border();
    m_pictureHeaderButton.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    m_pictureHeaderButton.Padding(Thickness{ 0.0, 2.0, 0.0, 2.0 });

    Grid headerGrid;
    headerGrid.ColumnSpacing(6.0);
    headerGrid.IsHitTestVisible(false);
    AddColumn(headerGrid, GridUnitType::Auto, 0.0);
    AddColumn(headerGrid, GridUnitType::Star, 1.0);
    AddColumn(headerGrid, GridUnitType::Auto, 0.0);

    m_pictureTitleText = TextBlock();
    m_pictureTitleText.Text(L"画面与控光");
    m_pictureTitleText.FontSize(14.0);
    m_pictureTitleText.FontWeight(FontWeights::SemiBold());
    m_pictureTitleText.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_pictureTitleText, 0);
    headerGrid.Children().Append(m_pictureTitleText);

    m_pictureSummaryText = TextBlock();
    m_pictureSummaryText.FontSize(12.0);
    m_pictureSummaryText.FontWeight(FontWeights::Medium());
    m_pictureSummaryText.HorizontalAlignment(HorizontalAlignment::Right);
    m_pictureSummaryText.VerticalAlignment(VerticalAlignment::Center);
    m_pictureSummaryText.MaxLines(1);
    m_pictureSummaryText.TextTrimming(TextTrimming::CharacterEllipsis);
    Grid::SetColumn(m_pictureSummaryText, 1);
    headerGrid.Children().Append(m_pictureSummaryText);

    m_pictureChevron = FontIcon();
    m_pictureChevron.FontFamily(LiquidGlass::IconFontFamily());
    m_pictureChevron.Glyph(L"\uE76C");
    m_pictureChevron.FontSize(11.0);
    m_pictureChevron.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_pictureChevron, 2);
    headerGrid.Children().Append(m_pictureChevron);

    m_pictureHeaderButton.Child(headerGrid);
    Automation::AutomationProperties::SetName(m_pictureHeaderButton, L"展开或收起画面与控光");

    BindInteractiveBorder(
        m_pictureHeaderButton,
        m_alive,
        nullptr,
        nullptr,
        [this] {
            m_expandPictureControls = !m_expandPictureControls;
            UpdatePictureCard();
            ResizeToFitContent();
            if (m_appWindow && m_appWindow.IsVisible())
            {
                PositionPanel();
            }
        });
    body.Children().Append(m_pictureHeaderButton);

    // 可折叠内容区（默认收起，与 macOS 一致）
    m_pictureBodyPanel = StackPanel();
    m_pictureBodyPanel.Spacing(11.0);
    m_pictureBodyPanel.Visibility(Visibility::Collapsed);

    m_pictureDivider = CreateHairlineDivider(m_palette);
    m_pictureBodyPanel.Children().Append(m_pictureDivider);

    // 1. 画面模式（标准 0 / 游戏 1 / 电影 2）+ HDR 徽标
    StackPanel modeBlock;
    modeBlock.Spacing(6.0);

    StackPanel modeHead;
    modeHead.Orientation(Orientation::Horizontal);
    modeHead.Spacing(6.0);
    modeHead.VerticalAlignment(VerticalAlignment::Center);

    m_pictureModeLabel = TextBlock();
    m_pictureModeLabel.Text(L"画面模式");
    m_pictureModeLabel.FontSize(12.5);
    m_pictureModeLabel.FontWeight(FontWeights::Medium());
    m_pictureModeLabel.VerticalAlignment(VerticalAlignment::Center);
    modeHead.Children().Append(m_pictureModeLabel);

    m_hdrBadge = Border();
    m_hdrBadge.CornerRadius(LiquidGlass::UniformRadius(9.0));
    m_hdrBadge.Padding(Thickness{ 6.0, 2.0, 6.0, 2.0 });
    m_hdrBadge.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_hdrBadge.VerticalAlignment(VerticalAlignment::Center);
    m_hdrBadge.Visibility(Visibility::Collapsed);

    m_hdrBadgeText = TextBlock();
    m_hdrBadgeText.Text(L"HDR");
    m_hdrBadgeText.FontSize(10.0);
    m_hdrBadgeText.FontWeight(FontWeights::Bold());
    m_hdrBadge.Child(m_hdrBadgeText);
    modeHead.Children().Append(m_hdrBadge);
    modeBlock.Children().Append(modeHead);

    auto buildOptionTrack = [this](
        std::vector<std::pair<int, wchar_t const*>> const& defs,
        std::vector<OptionPill>& storage,
        TrayProtocol::Command command,
        wchar_t const* groupName) -> Border
    {
        Border track;
        track.CornerRadius(LiquidGlass::UniformRadius(17.0));
        track.Padding(LiquidGlass::UniformThickness(3.0));
        track.BorderThickness(LiquidGlass::UniformThickness(1.0));

        Grid grid;
        grid.ColumnSpacing(4.0);
        storage.clear();
        storage.reserve(defs.size());

        for (size_t i = 0; i < defs.size(); ++i)
        {
            AddColumn(grid, GridUnitType::Star, 1.0);

            OptionPill pill;
            pill.value = defs[i].first;
            pill.label = defs[i].second;

            pill.root = Border();
            pill.root.Height(28.0);
            pill.root.CornerRadius(LiquidGlass::UniformRadius(14.0));
            pill.root.HorizontalAlignment(HorizontalAlignment::Stretch);

            pill.text = TextBlock();
            pill.text.Text(hstring(defs[i].second));
            pill.text.FontSize(12.5);
            pill.text.HorizontalAlignment(HorizontalAlignment::Center);
            pill.text.VerticalAlignment(VerticalAlignment::Center);
            pill.text.IsHitTestVisible(false);
            pill.root.Child(pill.text);

            Automation::AutomationProperties::SetName(
                pill.root, hstring(std::wstring(groupName) + L" " + defs[i].second));

            Grid::SetColumn(pill.root, static_cast<int>(i));
            grid.Children().Append(pill.root);
            storage.push_back(std::move(pill));

            size_t idx = i;
            int val = defs[i].first;
            BindInteractiveBorder(
                storage[idx].root,
                m_alive,
                [&storage, idx] { return idx < storage.size() && storage[idx].enabled; },
                [this, &storage, idx](bool hovered, bool pressed) {
                    if (idx >= storage.size()) return;
                    storage[idx].hovered = hovered;
                    storage[idx].pressed = pressed;
                    UpdatePictureOptionVisuals();
                },
                [this, command, val] {
                    m_send(command, val);
                });
        }

        track.Child(grid);
        return track;
    };

    m_pictureModeTrack = buildOptionTrack(
        { { 0, L"标准" }, { 1, L"游戏" }, { 2, L"电影" } },
        m_pictureModePills,
        TrayProtocol::Command::SetPictureMode,
        L"画面模式");
    modeBlock.Children().Append(m_pictureModeTrack);
    m_pictureBodyPanel.Children().Append(modeBlock);

    // 2. 精密控光（关 0 / 低 1 / 中 2 / 高 3）
    StackPanel dimmingBlock;
    dimmingBlock.Spacing(6.0);

    m_dimmingLabel = TextBlock();
    m_dimmingLabel.Text(L"精密控光");
    m_dimmingLabel.FontSize(12.5);
    m_dimmingLabel.FontWeight(FontWeights::Medium());
    dimmingBlock.Children().Append(m_dimmingLabel);

    m_dimmingTrack = buildOptionTrack(
        { { 0, L"关" }, { 1, L"低" }, { 2, L"中" }, { 3, L"高" } },
        m_dimmingPills,
        TrayProtocol::Command::SetLocalDimming,
        L"精密控光");
    dimmingBlock.Children().Append(m_dimmingTrack);
    m_pictureBodyPanel.Children().Append(dimmingBlock);

    body.Children().Append(m_pictureBodyPanel);
    m_pictureCard = LiquidGlass::CreateAirCard(body, m_palette, Ui::kCardRadius, Ui::kCardPadding);
    return m_pictureCard;
}

UIElement MainWindow::BuildDisplayCard()
{
    StackPanel body;
    body.Spacing(10.0);

    Grid header;
    header.ColumnSpacing(6.0);
    AddColumn(header, GridUnitType::Star, 1.0);
    AddColumn(header, GridUnitType::Auto, 0.0);

    StackPanel leftHead;
    leftHead.Orientation(Orientation::Horizontal);
    leftHead.Spacing(6.0);
    leftHead.VerticalAlignment(VerticalAlignment::Center);

    m_displayTitleText = TextBlock();
    m_displayTitleText.Text(L"物理屏幕");
    m_displayTitleText.FontSize(14.0);
    m_displayTitleText.FontWeight(FontWeights::SemiBold());
    m_displayTitleText.VerticalAlignment(VerticalAlignment::Center);
    leftHead.Children().Append(m_displayTitleText);

    m_displayCountText = TextBlock();
    m_displayCountText.FontSize(12.5);
    m_displayCountText.FontWeight(FontWeights::Medium());
    m_displayCountText.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(m_displayCountText);
    leftHead.Children().Append(m_displayCountText);

    Grid::SetColumn(leftHead, 0);
    header.Children().Append(leftHead);

    // 「⇄ 互换对应」纯图标胶囊按钮（\uE8AB + Hover 悬浮提示）
    m_swapButtonBorder = Border();
    m_swapButtonBorder.Width(28.0);
    m_swapButtonBorder.Height(26.0);
    m_swapButtonBorder.CornerRadius(LiquidGlass::UniformRadius(13.0));
    m_swapButtonBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_swapButtonBorder.VerticalAlignment(VerticalAlignment::Center);
    m_swapButtonBorder.Visibility(Visibility::Collapsed);

    m_swapButtonIcon = FontIcon();
    m_swapButtonIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_swapButtonIcon.Glyph(L"\uE8AB");
    m_swapButtonIcon.FontSize(12.5);
    m_swapButtonIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_swapButtonIcon.VerticalAlignment(VerticalAlignment::Center);
    m_swapButtonIcon.IsHitTestVisible(false);

    m_swapButtonBorder.Child(m_swapButtonIcon);
    Automation::AutomationProperties::SetName(m_swapButtonBorder, L"互换两台显示器屏幕对应关系");
    ToolTipService::SetToolTip(m_swapButtonBorder,
        box_value(L"互换两台显示器屏幕对应关系"));

    BindInteractiveBorder(
        m_swapButtonBorder,
        m_alive,
        nullptr,
        [this](bool hovered, bool pressed) {
            m_swapHovered = hovered;
            m_swapPressed = pressed;
            UpdateSwapButtonVisual();
        },
        [this] {
            m_send(TrayProtocol::Command::SwapDisplayBindings, 0);
        });

    StackPanel displayHeaderActions;
    displayHeaderActions.Orientation(Orientation::Horizontal);
    displayHeaderActions.Spacing(6.0);
    displayHeaderActions.VerticalAlignment(VerticalAlignment::Center);

    // 识别全部屏幕 + 校准多屏物理排列（纯图标胶囊 + Hover 悬浮提示）
    {
        auto& p1 = P1ExtrasMap()[this];

        p1.identifyAllPill = Border();
        p1.identifyAllPill.Width(28.0);
        p1.identifyAllPill.Height(26.0);
        p1.identifyAllPill.CornerRadius(LiquidGlass::UniformRadius(13.0));
        p1.identifyAllPill.BorderThickness(LiquidGlass::UniformThickness(1.0));
        p1.identifyAllPill.VerticalAlignment(VerticalAlignment::Center);

        p1.identifyAllIcon = FontIcon();
        p1.identifyAllIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.identifyAllIcon.Glyph(L"\uE946");
        p1.identifyAllIcon.FontSize(12.5);
        p1.identifyAllIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.identifyAllIcon.VerticalAlignment(VerticalAlignment::Center);
        p1.identifyAllIcon.IsHitTestVisible(false);

        p1.identifyAllPill.Child(p1.identifyAllIcon);
        Automation::AutomationProperties::SetName(p1.identifyAllPill, L"识别全部屏幕");
        ToolTipService::SetToolTip(p1.identifyAllPill, box_value(L"在全部物理屏幕同时弹出独立识别卡"));
        BindInteractiveBorder(
            p1.identifyAllPill,
            m_alive,
            nullptr,
            [this](bool hovered, bool pressed) {
                if (auto it = P1ExtrasMap().find(this); it != P1ExtrasMap().end())
                {
                    it->second.identifyAllHovered = hovered;
                    it->second.identifyAllPressed = pressed;
                    UpdateSwapButtonVisual();
                }
            },
            [this] {
                m_send(TrayProtocol::Command::IdentifyMonitor, -1);
            });
        displayHeaderActions.Children().Append(p1.identifyAllPill);

        p1.calibratePill = Border();
        p1.calibratePill.Width(28.0);
        p1.calibratePill.Height(26.0);
        p1.calibratePill.CornerRadius(LiquidGlass::UniformRadius(13.0));
        p1.calibratePill.BorderThickness(LiquidGlass::UniformThickness(1.0));
        p1.calibratePill.VerticalAlignment(VerticalAlignment::Center);

        p1.calibrateIcon = FontIcon();
        p1.calibrateIcon.FontFamily(LiquidGlass::IconFontFamily());
        p1.calibrateIcon.Glyph(L"\uE7F4");
        p1.calibrateIcon.FontSize(12.5);
        p1.calibrateIcon.HorizontalAlignment(HorizontalAlignment::Center);
        p1.calibrateIcon.VerticalAlignment(VerticalAlignment::Center);
        p1.calibrateIcon.IsHitTestVisible(false);

        p1.calibratePill.Child(p1.calibrateIcon);
        Automation::AutomationProperties::SetName(p1.calibratePill, L"校准多屏物理排列");
        ToolTipService::SetToolTip(p1.calibratePill, box_value(L"校准多屏物理排列"));
        BindInteractiveBorder(
            p1.calibratePill,
            m_alive,
            nullptr,
            [this](bool hovered, bool pressed) {
                if (auto it = P1ExtrasMap().find(this); it != P1ExtrasMap().end())
                {
                    it->second.calibrateHovered = hovered;
                    it->second.calibratePressed = pressed;
                    UpdateSwapButtonVisual();
                }
            },
            [this] {
                if (m_state.physicalDisplayCount >= 2 || m_state.peerControlConnected || m_state.screenCalibrationActive)
                {
                    HidePanel();
                    m_send(TrayProtocol::Command::SetScreenCalibration, m_state.screenCalibrationActive ? 0 : 1);
                }
                else
                {
                    OpenSettings();
                }
            });
        displayHeaderActions.Children().Append(p1.calibratePill);
    }

    displayHeaderActions.Children().Append(m_swapButtonBorder);
    Grid::SetColumn(displayHeaderActions, 1);
    header.Children().Append(displayHeaderActions);
    body.Children().Append(header);

    m_displayListPanel = StackPanel();
    m_displayListPanel.Spacing(8.0);
    body.Children().Append(m_displayListPanel);

    m_displayCard = LiquidGlass::CreateAirCard(body, m_palette, Ui::kCardRadius, Ui::kCardPadding);
    m_displayCard.Visibility(Visibility::Collapsed);
    return m_displayCard;
}

UIElement MainWindow::BuildQuietFooter()
{
    Grid footer;
    footer.Padding(Thickness{ 4.0, 2.0, 4.0, 0.0 });
    AddColumn(footer, GridUnitType::Star, 1.0);
    AddColumn(footer, GridUnitType::Auto, 0.0);

    m_footerBrandText = TextBlock();
    m_footerBrandText.Text(L"MiDisplay");
    m_footerBrandText.FontSize(12.0);
    m_footerBrandText.FontWeight(FontWeights::Medium());
    m_footerBrandText.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_footerBrandText, 0);
    footer.Children().Append(m_footerBrandText);

    m_exitButtonBorder = Border();
    m_exitButtonBorder.Width(30.0);
    m_exitButtonBorder.Height(26.0);
    m_exitButtonBorder.CornerRadius(LiquidGlass::UniformRadius(13.0));
    m_exitButtonBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_exitButtonBorder.VerticalAlignment(VerticalAlignment::Center);

    m_exitButtonIcon = FontIcon();
    m_exitButtonIcon.FontFamily(LiquidGlass::IconFontFamily());
    m_exitButtonIcon.Glyph(L"\uE7E8");
    m_exitButtonIcon.FontSize(12.5);
    m_exitButtonIcon.HorizontalAlignment(HorizontalAlignment::Center);
    m_exitButtonIcon.VerticalAlignment(VerticalAlignment::Center);
    m_exitButtonIcon.IsHitTestVisible(false);
    m_exitButtonBorder.Child(m_exitButtonIcon);

    Automation::AutomationProperties::SetName(m_exitButtonBorder, L"退出 MiDisplay");
    ToolTipService::SetToolTip(m_exitButtonBorder, box_value(L"退出 MiDisplay"));

    BindInteractiveBorder(
        m_exitButtonBorder,
        m_alive,
        nullptr,
        [this](bool hovered, bool pressed) {
            m_exitHovered = hovered;
            m_exitPressed = pressed;
            UpdateExitButtonVisual();
        },
        [this] {
            if (OnExit)
            {
                OnExit();
            }
        });

    Grid::SetColumn(m_exitButtonBorder, 1);
    footer.Children().Append(m_exitButtonBorder);
    return footer;
}

void MainWindow::ApplyPalette()
{
    if (!m_root)
    {
        return;
    }

    bool dark = !Ui::SystemUsesLightTheme();
    auto actualTheme = m_root.ActualTheme();
    if (actualTheme == ElementTheme::Dark)
    {
        dark = true;
    }
    else if (actualTheme == ElementTheme::Light)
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

    // Level 0 · Air 画布
    LiquidGlass::ApplyAirBackdrop(m_airBackdrop, m_palette, false);

    // Header
    if (m_eyebrowText) m_eyebrowText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_titleText) m_titleText.Foreground(Ui::Brush(m_palette.Ink));
    RebuildHeaderButtons();

    // 多屏分段玻璃胶囊
    UpdateMonitorSwitcher(true);

    // 空态引导卡
    LiquidGlass::ApplyAirCardPalette(m_emptyCard, m_palette);
    if (m_emptyTitleText) m_emptyTitleText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_emptyDescText) m_emptyDescText.Foreground(Ui::Brush(m_palette.Titanium));
    RebuildEmptyCardAction();

    // 跨机文件待粘贴/传输常驻卡 & 蓝牙修复横幅
    RebuildTransferBannerIfNeeded(true);
    RebuildBleBannerIfNeeded(true);

    // 信号源卡
    LiquidGlass::ApplyAirCardPalette(m_sourceCard, m_palette);
    if (m_sourceTitleText) m_sourceTitleText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_currentSourceText) m_currentSourceText.Foreground(Ui::Brush(m_palette.Titanium));
    UpdateSyncToggleVisual();
    UpdateStatusPillIfNeeded(true);
    UpdateSourceTiles();

    // 背光与音量卡
    LiquidGlass::ApplyAirCardPalette(m_slidersCard, m_palette);
    if (m_backlightLabel) m_backlightLabel.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_backlightUnitText) m_backlightUnitText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_sunDimIcon) m_sunDimIcon.Foreground(Ui::Brush(m_palette.Titanium2));
    if (m_slidersDivider) m_slidersDivider.Background(Ui::Brush(m_palette.Hairline));
    if (m_volumeLabel) m_volumeLabel.Foreground(Ui::Brush(m_palette.Titanium));
    m_backlightSlider.ApplyPalette(m_palette);
    m_volumeSlider.ApplyPalette(m_palette);
    if (m_audioMixerDeck)
    {
        m_audioMixerDeck->ApplyPalette(m_palette);
    }
    UpdateBacklightReadout();
    UpdateVolumeReadout();
    UpdateMuteButtonVisual();

    // P1 扩展控件调色（Tier 0 内屏卡 / VCP 0x12 对比度 / Alpha 遮罩与软断开快捷胶囊）
    if (auto it = P1ExtrasMap().find(this); it != P1ExtrasMap().end())
    {
        auto& p1 = it->second;
        LiquidGlass::ApplyAirCardPalette(p1.builtinCard, m_palette);
        if (p1.builtinNameText) p1.builtinNameText.Foreground(Ui::Brush(m_palette.Ink));
        if (p1.builtinBadge)
        {
            p1.builtinBadge.Background(Ui::Brush(m_palette.Tile));
            p1.builtinBadge.BorderBrush(Ui::Brush(m_palette.Hairline));
        }
        if (p1.builtinBadgeText) p1.builtinBadgeText.Foreground(Ui::Brush(m_palette.Titanium));
        if (p1.builtinValueText) p1.builtinValueText.Foreground(Ui::Brush(m_palette.Ink));
        if (p1.builtinUnitText) p1.builtinUnitText.Foreground(Ui::Brush(m_palette.Titanium));
        if (p1.builtinDimIcon) p1.builtinDimIcon.Foreground(Ui::Brush(m_palette.Titanium2));
        if (p1.builtinBrightIcon) p1.builtinBrightIcon.Foreground(Ui::Brush(m_palette.Ink));
        p1.builtinSlider.ApplyPalette(m_palette);

        if (p1.contrastDivider) p1.contrastDivider.Background(Ui::Brush(m_palette.Hairline));
        if (p1.contrastLabel) p1.contrastLabel.Foreground(Ui::Brush(m_palette.Titanium));
        if (p1.contrastBadge)
        {
            p1.contrastBadge.Background(Ui::Brush(m_palette.Tile));
            p1.contrastBadge.BorderBrush(Ui::Brush(m_palette.Hairline));
        }
        if (p1.contrastBadgeText) p1.contrastBadgeText.Foreground(Ui::Brush(m_palette.Titanium));
        if (p1.contrastValueText) p1.contrastValueText.Foreground(Ui::Brush(m_state.online ? m_palette.Ink : m_palette.Titanium2));
        if (p1.contrastUnitText) p1.contrastUnitText.Foreground(Ui::Brush(m_palette.Titanium));
        if (p1.contrastLowIcon) p1.contrastLowIcon.Foreground(Ui::Brush(m_palette.Titanium2));
        if (p1.contrastHighIcon) p1.contrastHighIcon.Foreground(Ui::Brush(m_state.online ? m_palette.Ink : m_palette.Titanium2));
        p1.contrastSlider.ApplyPalette(m_palette);

        if (p1.quickCapsulesDivider) p1.quickCapsulesDivider.Background(Ui::Brush(m_palette.Hairline));
        bool const alphaOn = m_state.selectedForceAlphaOverlay
            || (m_state.selectedTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
        if (p1.alphaOverlayPill)
        {
            p1.alphaOverlayPill.Background(Ui::Brush(alphaOn
                ? m_palette.InkCapsuleFill
                : (p1.alphaOverlayHovered ? m_palette.TileHover : m_palette.Tile)));
            p1.alphaOverlayPill.BorderBrush(Ui::Brush(alphaOn ? m_palette.InkCapsuleFill : m_palette.Hairline));
            p1.alphaOverlayPill.Opacity(p1.alphaOverlayPressed ? 0.78 : 1.0);
        }
        auto alphaFg = Ui::Brush(alphaOn ? m_palette.InkCapsuleText : m_palette.Ink);
        if (p1.alphaOverlayIcon) p1.alphaOverlayIcon.Foreground(alphaFg);
        if (p1.alphaOverlayText) p1.alphaOverlayText.Foreground(alphaFg);

        bool const softDisc = m_state.selectedSoftDisconnected;
        if (p1.softDisconnectPill)
        {
            p1.softDisconnectPill.Background(Ui::Brush(softDisc
                ? m_palette.InkCapsuleFill
                : (p1.softDisconnectHovered ? m_palette.TileHover : m_palette.Tile)));
            p1.softDisconnectPill.BorderBrush(Ui::Brush(softDisc ? m_palette.InkCapsuleFill : m_palette.Hairline));
            p1.softDisconnectPill.Opacity(p1.softDisconnectPressed ? 0.78 : 1.0);
        }
        auto sdFg = Ui::Brush(softDisc ? m_palette.InkCapsuleText : m_palette.Ink);
        if (p1.softDisconnectIcon) p1.softDisconnectIcon.Foreground(sdFg);
        if (p1.softDisconnectText) p1.softDisconnectText.Foreground(sdFg);
    }

    // 画面与控光卡
    LiquidGlass::ApplyAirCardPalette(m_pictureCard, m_palette);
    if (m_pictureTitleText) m_pictureTitleText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_pictureSummaryText) m_pictureSummaryText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_pictureChevron) m_pictureChevron.Foreground(Ui::Brush(m_palette.Titanium2));
    if (m_pictureDivider) m_pictureDivider.Background(Ui::Brush(m_palette.Hairline));
    if (m_pictureModeLabel) m_pictureModeLabel.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_hdrBadge)
    {
        m_hdrBadge.Background(Ui::Brush(m_palette.Tile));
        m_hdrBadge.BorderBrush(Ui::Brush(m_palette.Hairline));
    }
    if (m_hdrBadgeText) m_hdrBadgeText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_pictureModeTrack)
    {
        m_pictureModeTrack.Background(Ui::Brush(m_palette.Tile));
        m_pictureModeTrack.BorderBrush(Ui::Brush(m_palette.Hairline));
    }
    if (m_dimmingLabel) m_dimmingLabel.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_dimmingTrack)
    {
        m_dimmingTrack.Background(Ui::Brush(m_palette.Tile));
        m_dimmingTrack.BorderBrush(Ui::Brush(m_palette.Hairline));
    }
    UpdatePictureOptionVisuals();

    // 物理屏幕卡
    LiquidGlass::ApplyAirCardPalette(m_displayCard, m_palette);
    if (m_displayTitleText) m_displayTitleText.Foreground(Ui::Brush(m_palette.Ink));
    if (m_displayCountText) m_displayCountText.Foreground(Ui::Brush(m_palette.Titanium));
    UpdateSwapButtonVisual();
    RebuildDisplayListIfNeeded(true);

    // 极简底栏
    if (m_ddcSourceHintText) m_ddcSourceHintText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_gammaModeBadge)
    {
        m_gammaModeBadge.Background(Ui::Brush(m_palette.Tile));
        m_gammaModeBadge.BorderBrush(Ui::Brush(m_palette.Hairline));
    }
    if (m_gammaModeBadgeText) m_gammaModeBadgeText.Foreground(Ui::Brush(m_palette.Titanium));
    RebuildDdcSourceTilesIfNeeded(true);
    if (m_footerBrandText) m_footerBrandText.Foreground(Ui::Brush(m_palette.Titanium2));
    UpdateExitButtonVisual();
}

void MainWindow::ApplyState()
{
    bool configured = m_state.configured;
    bool const isSmart = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart);
    bool const isDdc = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Ddc);
    bool const isGamma = (m_state.selectedBackend == TrayProtocol::DisplayBackend::SoftwareGamma);

    UpdateHeader();
    UpdateMonitorSwitcher(false);

    if (m_emptyCard)
    {
        m_emptyCard.Visibility(configured ? Visibility::Collapsed : Visibility::Visible);
    }
    if (m_sourceCard)
    {
        bool showSourceCard = configured && (isSmart || (isDdc && m_state.selectedSupportsInput));
        m_sourceCard.Visibility(showSourceCard ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_slidersCard)
    {
        m_slidersCard.Visibility(configured ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_backlightLabel)
    {
        m_backlightLabel.Text(isSmart ? L"背光" : L"亮度");
    }
    if (m_gammaModeBadge)
    {
        bool const isAlpha = (m_state.selectedTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
        m_gammaModeBadge.Visibility((isGamma || isAlpha) ? Visibility::Visible : Visibility::Collapsed);
        if (m_gammaModeBadgeText)
        {
            if (isAlpha)
            {
                m_gammaModeBadgeText.Text(m_state.selectedHdrActive ? L"HDR Alpha 遮罩" : L"Alpha 遮罩模式");
            }
            else
            {
                m_gammaModeBadgeText.Text(L"软件调光模式");
            }
        }
    }
    // 收编旧音量滑块：当三栏音频混合器在主面板显示时，隐藏显示器卡内的旧音量条
    bool const showLegacyVolume = m_state.selectedSupportsVolume && !m_state.showAudioMixerInPanel;
    if (m_slidersDivider)
    {
        m_slidersDivider.Visibility(showLegacyVolume ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_volumeBlock)
    {
        m_volumeBlock.Visibility(showLegacyVolume ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_audioMixerDeck && m_audioMixerDeck->Root())
    {
        m_audioMixerDeck->Root().Visibility(m_state.showAudioMixerInPanel ? Visibility::Visible : Visibility::Collapsed);
        m_audioMixerDeck->Update(m_state);
    }

    // 同步 P1 面板扩展控件状态（Tier 0 内屏调光 / VCP 0x12 对比度 / Alpha 遮罩一键切换 / 单屏物理软开关）
    if (auto it = P1ExtrasMap().find(this); it != P1ExtrasMap().end())
    {
        auto& p1 = it->second;
        if (p1.builtinCard)
        {
            p1.builtinCard.Visibility(m_state.hasBuiltinDisplay ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_state.hasBuiltinDisplay)
        {
            if (p1.builtinNameText)
            {
                p1.builtinNameText.Text(hstring(m_state.builtinDisplayName[0] != L'\0'
                    ? std::wstring(m_state.builtinDisplayName) : std::wstring(L"内置屏幕")));
            }
            if (p1.builtinBadgeText)
            {
                p1.builtinBadgeText.Text(m_state.builtinBrightnessSupported ? L"Tier 0 WMI" : L"Alpha 遮罩");
            }
            p1.builtinSlider.SetEnabled(true);
            if (!p1.builtinDragging)
            {
                int bv = std::clamp(m_state.builtinBrightness, 0, 100);
                p1.builtinSlider.SetValue(static_cast<double>(bv));
                if (p1.builtinValueText) p1.builtinValueText.Text(hstring(std::to_wstring(bv)));
            }
        }

        bool const showContrast = configured && m_state.selectedSupportsContrast;
        if (p1.contrastDivider) p1.contrastDivider.Visibility(showContrast ? Visibility::Visible : Visibility::Collapsed);
        if (p1.contrastBlock) p1.contrastBlock.Visibility(showContrast ? Visibility::Visible : Visibility::Collapsed);
        if (showContrast)
        {
            p1.contrastSlider.SetEnabled(m_state.online);
            if (!p1.contrastDragging)
            {
                int cv = std::clamp(m_state.selectedContrast, 0, 100);
                p1.contrastSlider.SetValue(static_cast<double>(cv));
                if (p1.contrastValueText) p1.contrastValueText.Text(hstring(std::to_wstring(cv)));
            }
        }

        bool const showAlphaPill = configured && !isSmart;
        bool const showSoftDiscPill = configured && m_state.selectedCanSoftDisconnect;
        bool const showQuickRow = showAlphaPill || showSoftDiscPill;
        if (p1.quickCapsulesDivider) p1.quickCapsulesDivider.Visibility(showQuickRow ? Visibility::Visible : Visibility::Collapsed);
        if (p1.quickCapsulesRow) p1.quickCapsulesRow.Visibility(showQuickRow ? Visibility::Visible : Visibility::Collapsed);
        if (p1.alphaOverlayPill)
        {
            p1.alphaOverlayPill.Visibility(showAlphaPill ? Visibility::Visible : Visibility::Collapsed);
            bool const alphaOn = m_state.selectedForceAlphaOverlay
                || (m_state.selectedTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
            p1.alphaOverlayPill.Background(Ui::Brush(alphaOn
                ? m_palette.InkCapsuleFill
                : (p1.alphaOverlayHovered ? m_palette.TileHover : m_palette.Tile)));
            p1.alphaOverlayPill.BorderBrush(Ui::Brush(alphaOn ? m_palette.InkCapsuleFill : m_palette.Hairline));
            auto alphaFg = Ui::Brush(alphaOn ? m_palette.InkCapsuleText : m_palette.Ink);
            if (p1.alphaOverlayIcon) p1.alphaOverlayIcon.Foreground(alphaFg);
            if (p1.alphaOverlayText)
            {
                p1.alphaOverlayText.Foreground(alphaFg);
                p1.alphaOverlayText.Text(m_state.selectedForceAlphaOverlay
                    ? L"Alpha 遮罩 · 开"
                    : (m_state.selectedTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay ? L"Alpha 遮罩 · 自动" : L"Alpha 遮罩"));
            }
        }
        if (p1.softDisconnectPill)
        {
            p1.softDisconnectPill.Visibility(showSoftDiscPill ? Visibility::Visible : Visibility::Collapsed);
            bool const softDisc = m_state.selectedSoftDisconnected;
            p1.softDisconnectPill.Background(Ui::Brush(softDisc
                ? m_palette.InkCapsuleFill
                : (p1.softDisconnectHovered ? m_palette.TileHover : m_palette.Tile)));
            p1.softDisconnectPill.BorderBrush(Ui::Brush(softDisc ? m_palette.InkCapsuleFill : m_palette.Hairline));
            auto sdFg = Ui::Brush(softDisc ? m_palette.InkCapsuleText : m_palette.Ink);
            if (p1.softDisconnectIcon) p1.softDisconnectIcon.Foreground(sdFg);
            if (p1.softDisconnectText)
            {
                p1.softDisconnectText.Foreground(sdFg);
                p1.softDisconnectText.Text(softDisc ? L"恢复此屏输出" : L"软断开此屏");
            }
        }
        if (p1.calibratePill)
        {
            ToolTipService::SetToolTip(
                p1.calibratePill,
                box_value(m_state.screenCalibrationActive ? L"结束多屏物理排列校准" : L"校准多屏物理排列"));
        }
    }

    RebuildTransferBannerIfNeeded(false);
    RebuildBleBannerIfNeeded(false);

    if (configured)
    {
        if (m_currentSourceText)
        {
            if (isSmart && m_state.online && m_state.source >= 0)
            {
                m_currentSourceText.Text(hstring(SourceName(m_state.source)));
                m_currentSourceText.Visibility(Visibility::Visible);
            }
            else if (isDdc)
            {
                m_currentSourceText.Text(L"单向切换");
                m_currentSourceText.Visibility(Visibility::Visible);
            }
            else
            {
                m_currentSourceText.Visibility(Visibility::Collapsed);
            }
        }
        if (m_syncToggleBorder)
        {
            m_syncToggleBorder.Visibility((m_state.monitorCount >= 2) ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_sourceGrid)
        {
            m_sourceGrid.Visibility(isSmart ? Visibility::Visible : Visibility::Collapsed);
        }
        bool showDdcArea = (isDdc && m_state.selectedSupportsInput) || (!isSmart && m_state.canRelayPullBackToLocal);
        if (m_sourceCard && !isSmart)
        {
            m_sourceCard.Visibility(showDdcArea ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_ddcSourceGrid)
        {
            m_ddcSourceGrid.Visibility(showDdcArea ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_ddcSourceHintText)
        {
            m_ddcSourceHintText.Visibility(showDdcArea ? Visibility::Visible : Visibility::Collapsed);
            if (m_state.relayStatusMessage[0] != L'\0')
            {
                m_ddcSourceHintText.Text(hstring(m_state.relayStatusMessage));
            }
            else if (m_state.canRelayPullBackToLocal && m_state.peerHostName[0] != L'\0')
            {
                m_ddcSourceHintText.Text(hstring(std::wstring(L"协同中继就绪 · 可经由 ") + m_state.peerHostName + L" 双向切换"));
            }
            else
            {
                m_ddcSourceHintText.Text(L"单向发送 DDC/CI VCP 0x60 切换输入源");
            }
        }
        UpdateSyncToggleVisual();
        UpdateStatusPillIfNeeded(false);
        if (isSmart)
        {
            UpdateSourceTiles();
        }
        else if (showDdcArea)
        {
            RebuildDdcSourceTilesIfNeeded(false);
        }
        UpdateSlidersFromState();
        UpdateBacklightReadout();
        UpdateVolumeReadout();
        UpdateMuteButtonVisual();
    }

    UpdatePictureCard();
    UpdateDisplayCard(false);

    if (m_appWindow && m_appWindow.IsVisible())
    {
        ResizeToFitContent();
        PositionPanel();
    }
}

bool MainWindow::HasAnyOnlineMonitor() const
{
    if (m_state.online)
    {
        return true;
    }
    int count = std::clamp(m_state.monitorCount, 0, TrayProtocol::MaxMonitors);
    for (int i = 0; i < count; ++i)
    {
        if (m_state.monitors[i].online)
        {
            return true;
        }
    }
    return false;
}

std::wstring MainWindow::FormatEyebrow() const
{
    if (!m_state.configured)
    {
        return L"多显示器硬件控制";
    }

    std::wstring summary(m_state.statusSummary);
    // 眉标仅展示多显示器数量与通道延迟摘要；当前信号源已在卡片 1 头部展示，去掉冗余后缀避免截断
    auto pos = summary.find(L" · 当前:");
    if (pos != std::wstring::npos)
    {
        summary.erase(pos);
    }
    if (summary.empty())
    {
        summary = m_state.online ? L"已连接" : L"未连接";
    }

    if (m_state.monitorCount >= 2)
    {
        return std::to_wstring(m_state.monitorCount) + L" 台显示器 · " + summary;
    }
    return summary;
}

std::wstring MainWindow::FormatShortChannelBadge() const
{
    if (!m_state.online || m_state.activeChannel == TrayProtocol::TransportChannel::None)
    {
        return L"离线";
    }
    if (m_state.activeChannel == TrayProtocol::TransportChannel::Ddc)
    {
        return L"DDC/CI";
    }
    if (m_state.activeChannel == TrayProtocol::TransportChannel::AlphaOverlay)
    {
        return L"Alpha 遮罩";
    }
    if (m_state.activeChannel == TrayProtocol::TransportChannel::BuiltinWmi)
    {
        return L"内屏 WMI";
    }
    if (m_state.activeChannel == TrayProtocol::TransportChannel::SoftwareGamma)
    {
        return L"软件调光";
    }
    std::wstring name = (m_state.activeChannel == TrayProtocol::TransportChannel::Bluetooth)
        ? L"蓝牙"
        : L"ADB";
    if (m_state.activeLatencyMs >= 0)
    {
        return name + L" " + std::to_wstring(m_state.activeLatencyMs) + L"ms";
    }
    return name + L"在线";
}

void MainWindow::UpdateHeader()
{
    if (m_eyebrowText)
    {
        m_eyebrowText.Text(hstring(FormatEyebrow()));
    }
    if (m_titleText)
    {
        std::wstring title = (m_state.configured && m_state.selectedName[0] != L'\0')
            ? std::wstring(m_state.selectedName)
            : std::wstring(L"MiDisplay");
        m_titleText.Text(hstring(title));
    }
}

void MainWindow::UpdateMonitorSwitcher(bool force)
{
    if (!m_monitorSwitcherHost)
    {
        return;
    }

    int const count = std::clamp(m_state.monitorCount, 0, TrayProtocol::MaxMonitors);
    if (count < 2)
    {
        m_monitorSwitcherHost.Visibility(Visibility::Collapsed);
        if (!m_lastMonitorSig.empty())
        {
            m_lastMonitorSig.clear();
            m_lastMonitorSelected = -1;
            m_monitorSwitcherHost.Child(nullptr);
        }
        return;
    }

    m_monitorSwitcherHost.Visibility(Visibility::Visible);
    int const selectedIdx = std::clamp(m_state.selectedMonitor, 0, count - 1);
    int const physCount = std::clamp(m_state.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);

    std::vector<MonitorSignatureItem> sig;
    sig.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        auto const& mon = m_state.monitors[i];
        std::wstring name(mon.name);
        if (name.empty())
        {
            name = L"显示器 " + std::to_wstring(i + 1);
        }
        bool isPortrait = false;
        if (mon.stableKey[0] != L'\0')
        {
            for (int p = 0; p < physCount; ++p)
            {
                if (std::wcscmp(m_state.physicalDisplays[p].stableKey, mon.stableKey) == 0)
                {
                    isPortrait = m_state.physicalDisplays[p].isPortrait;
                    break;
                }
            }
        }
        sig.push_back(MonitorSignatureItem{ std::move(name), mon.online, mon.isBuiltin, isPortrait });
    }

    if (!force && sig == m_lastMonitorSig && selectedIdx == m_lastMonitorSelected && m_dark == m_lastMonitorDark)
    {
        return;
    }
    m_lastMonitorSig = sig;
    m_lastMonitorSelected = selectedIdx;
    m_lastMonitorDark = m_dark;

    m_monitorSwitcherHost.Background(Ui::Brush(m_palette.GlassFill));
    m_monitorSwitcherHost.BorderBrush(LiquidGlass::CreateGlassRimBrush(m_palette));

    Grid grid;
    grid.ColumnSpacing(2.0);
    bool const iconOnly = (count >= 3);
    auto const hoverWash = Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.08 : 0.05);
    auto const transparent = Ui::Rgba(0, 0, 0, 0);

    for (int i = 0; i < count; ++i)
    {
        AddColumn(grid, GridUnitType::Star, 1.0);
        auto const& item = sig[static_cast<size_t>(i)];
        bool const selected = (i == selectedIdx);

        Border pill;
        pill.Height(30.0);
        pill.CornerRadius(LiquidGlass::UniformRadius(15.0));
        pill.Padding(Thickness{ iconOnly ? 6.0 : 10.0, 0.0, iconOnly ? 6.0 : 10.0, 0.0 });
        pill.HorizontalAlignment(HorizontalAlignment::Stretch);
        pill.VerticalAlignment(VerticalAlignment::Center);
        pill.Background(Ui::Brush(selected ? m_palette.InkCapsuleFill : transparent));

        StackPanel inner;
        inner.Orientation(Orientation::Horizontal);
        inner.Spacing(5.0);
        inner.HorizontalAlignment(HorizontalAlignment::Center);
        inner.VerticalAlignment(VerticalAlignment::Center);
        inner.IsHitTestVisible(false);

        XamlEllipse dot;
        dot.Width(6.0);
        dot.Height(6.0);
        dot.Fill(Ui::Brush(item.online ? m_palette.Jade : m_palette.Titanium2));
        dot.VerticalAlignment(VerticalAlignment::Center);
        inner.Children().Append(dot);

        UiPalette iconPal = m_palette;
        iconPal.Ink = selected ? m_palette.InkCapsuleText : m_palette.Titanium;
        inner.Children().Append(LiquidGlass::CreateMonitorOrientationIcon(
            item.isBuiltin, item.isPortrait, selected, iconPal, 18.0));

        if (!iconOnly)
        {
            TextBlock text;
            text.Text(hstring(item.name));
            text.FontSize(12.5);
            text.FontWeight(selected ? FontWeights::SemiBold() : FontWeights::Medium());
            text.Foreground(Ui::Brush(selected ? m_palette.InkCapsuleText : m_palette.Titanium));
            text.TextTrimming(TextTrimming::CharacterEllipsis);
            text.MaxLines(1);
            text.VerticalAlignment(VerticalAlignment::Center);
            inner.Children().Append(text);
        }

        pill.Child(inner);

        std::wstring tip = item.name + (item.online ? L"（在线）" : L"（离线）");
        Automation::AutomationProperties::SetName(pill, hstring(tip));
        ToolTipService::SetToolTip(pill, box_value(hstring(tip)));

        if (!selected)
        {
            auto weakPill = winrt::make_weak(pill);
            BindInteractiveBorder(
                pill,
                m_alive,
                nullptr,
                [weakPill, hoverWash, transparent](bool hovered, bool pressed) {
                    if (auto strong = weakPill.get())
                    {
                        strong.Background(Ui::Brush(hovered ? hoverWash : transparent));
                        strong.Opacity(pressed ? 0.80 : 1.0);
                    }
                },
                [this, i]() {
                    m_volumeDragging = false;
                    m_backlightDragging = false;
                    m_send(TrayProtocol::Command::SelectMonitor, i);
                });
        }

        Grid::SetColumn(pill, i);
        grid.Children().Append(pill);
    }

    m_monitorSwitcherHost.Child(grid);
}

void MainWindow::RebuildTransferBannerIfNeeded(bool force)
{
    if (!m_transferBannerHost) return;

    auto isDisplayablePhase = [](int phase) noexcept {
        return phase == 1 || phase == 2 || phase == 3 || phase == 5;
    };
    auto phaseRank = [](int phase) noexcept {
        switch (phase)
        {
        case 1: return 0; // Running
        case 5: return 1; // Paused
        case 3: return 2; // Failed
        case 2: return 3; // Completed
        default: return 4;
        }
    };

    std::vector<TrayProtocol::TransferSlotItem> visibleTransfers;
    int const slotCount = std::clamp(m_state.transferCount, 0, TrayProtocol::MaxTransferSlots);
    visibleTransfers.reserve(static_cast<size_t>(slotCount));
    for (int i = 0; i < slotCount; ++i)
    {
        auto const& slot = m_state.transfers[i];
        if (isDisplayablePhase(slot.phase))
        {
            visibleTransfers.push_back(slot);
        }
    }

    // 兼容旧单槽镜像兜底（transferCount == 0 但顶层字段仍有可见传输时）
    if (visibleTransfers.empty() && isDisplayablePhase(m_state.transferPhase))
    {
        TrayProtocol::TransferSlotItem legacy{};
        legacy.slotId = 0;
        legacy.direction = m_state.transferDirection;
        legacy.phase = m_state.transferPhase;
        legacy.manifestFinal = m_state.transferManifestFinal;
        legacy.capsuleVisible = m_state.transferCapsuleVisible;
        legacy.filesDone = m_state.transferFilesDone;
        legacy.totalFiles = m_state.transferTotalFiles;
        legacy.bytesDone = m_state.transferBytesDone;
        legacy.totalBytes = m_state.transferTotalBytes;
        legacy.percent = m_state.transferPercent;
        legacy.bytesPerSec = m_state.transferBytesPerSec;
        legacy.etaSeconds = m_state.transferEtaSeconds;
        std::copy_n(m_state.transferHeadline, std::size(legacy.headline), legacy.headline);
        legacy.headline[std::size(legacy.headline) - 1] = L'\0';
        std::copy_n(m_state.transferError, std::size(legacy.error), legacy.error);
        legacy.error[std::size(legacy.error) - 1] = L'\0';
        std::copy_n(m_state.transferFirstPath, std::size(legacy.firstPath), legacy.firstPath);
        legacy.firstPath[std::size(legacy.firstPath) - 1] = L'\0';
        std::copy_n(m_state.transferDestDir, std::size(legacy.destDir), legacy.destDir);
        legacy.destDir[std::size(legacy.destDir) - 1] = L'\0';
        visibleTransfers.push_back(legacy);
    }

    std::stable_sort(visibleTransfers.begin(), visibleTransfers.end(), [&](auto const& a, auto const& b) {
        return phaseRank(a.phase) < phaseRank(b.phase);
    });

    // 独立判定待粘贴跨机文件条与传输列表，大文件传输期间仍可随时一键粘贴新复制的跨机文件
    bool const showTransfer = !visibleTransfers.empty();
    bool const showPending = m_state.remoteFileArmed;

    if (!showTransfer && !showPending)
    {
        m_transferBannerHost.Visibility(Visibility::Collapsed);
        if (!m_lastTransferBannerSig.empty())
        {
            m_lastTransferBannerSig.clear();
            m_transferBannerHost.Child(nullptr);
        }
        return;
    }

    std::wstring sig = std::to_wstring(static_cast<int>(m_dark))
        + L"|P:" + (showPending ? L"1" : L"0")
        + L"|" + std::to_wstring(m_state.remoteFileItemCount)
        + L"|" + (m_state.remoteFileHasDirs ? L"1" : L"0")
        + L"|" + std::to_wstring(m_state.remoteFileKnownBytes)
        + L"|" + std::wstring(m_state.remoteFileName)
        + L"|T:" + std::to_wstring(visibleTransfers.size());

    for (auto const& slot : visibleTransfers)
    {
        sig += L"#";
        sig += std::to_wstring(slot.slotId);
        sig += L",";
        sig += std::to_wstring(slot.direction);
        sig += L",";
        sig += std::to_wstring(slot.phase);
        sig += L",";
        sig += (slot.manifestFinal ? L"1" : L"0");
        sig += (slot.isDropFallback ? L"1" : L"0");
        sig += L",";
        sig += std::to_wstring(slot.filesDone) + L"/" + std::to_wstring(slot.totalFiles);
        sig += L",";
        sig += std::to_wstring(slot.bytesDone) + L"/" + std::to_wstring(slot.totalBytes);
        sig += L",";
        sig += std::to_wstring(slot.percent);
        sig += L",";
        sig += std::to_wstring(static_cast<int>(std::lround(slot.bytesPerSec / 1024.0)));
        sig += L",";
        sig += std::to_wstring(slot.etaSeconds);
        sig += L",";
        sig += std::wstring(slot.headline);
        sig += L",";
        sig += std::wstring(slot.error);
        sig += L",";
        sig += std::wstring(slot.firstPath);
        sig += L",";
        sig += std::wstring(slot.destDir);
    }

    m_transferBannerHost.Visibility(Visibility::Visible);
    if (!force && sig == m_lastTransferBannerSig)
    {
        return;
    }
    m_lastTransferBannerSig = sig;

    auto alive = m_alive;
    StackPanel sectionStack;
    sectionStack.Spacing(10.0);

    if (showPending)
    {
        StackPanel pendingBody;
        pendingBody.Spacing(8.0);

        Grid topRow;
        topRow.ColumnSpacing(8.0);
        AddColumn(topRow, GridUnitType::Star, 1.0);
        AddColumn(topRow, GridUnitType::Auto, 0.0);

        StackPanel info;
        info.Spacing(2.0);
        TextBlock badge;
        badge.Text(L"待粘贴跨机文件");
        badge.FontSize(11.5);
        badge.FontWeight(FontWeights::SemiBold());
        badge.Foreground(Ui::Brush(m_palette.Titanium));
        info.Children().Append(badge);

        std::wstring fileName = m_state.remoteFileName[0] != L'\0'
            ? std::wstring(m_state.remoteFileName)
            : (std::to_wstring(m_state.remoteFileItemCount) + L" 项文件");
        TextBlock nameTxt;
        nameTxt.Text(hstring(fileName));
        nameTxt.FontSize(13.5);
        nameTxt.FontWeight(FontWeights::SemiBold());
        nameTxt.Foreground(Ui::Brush(m_palette.Ink));
        nameTxt.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(nameTxt);

        std::wstring meta = L"按 Ctrl+V 直接粘贴到当前窗口";
        if (m_state.remoteFileKnownBytes > 0)
        {
            meta = TransferHud::FormatByteSizeW(m_state.remoteFileKnownBytes)
                + (m_state.remoteFileHasDirs ? L"+ · " : L" · ") + meta;
        }
        TextBlock metaTxt;
        metaTxt.Text(hstring(meta));
        metaTxt.FontSize(11.5);
        metaTxt.Foreground(Ui::Brush(m_palette.Titanium));
        info.Children().Append(metaTxt);

        Grid::SetColumn(info, 0);
        topRow.Children().Append(info);

        auto dismissBtn = LiquidGlass::CreateInkCapsuleButton(
            L"×",
            m_palette,
            [this, alive] {
                if (!*alive) return;
                m_send(TrayProtocol::Command::DismissRemoteFileIndex, 0);
            },
            /*prominent=*/false,
            26.0);
        dismissBtn.VerticalAlignment(VerticalAlignment::Top);
        Grid::SetColumn(dismissBtn, 1);
        topRow.Children().Append(dismissBtn);
        pendingBody.Children().Append(topRow);

        auto pasteBtn = LiquidGlass::CreateInkCapsuleButton(
            L"粘贴至默认目录",
            m_palette,
            [this, alive] {
                if (!*alive) return;
                m_send(TrayProtocol::Command::PasteRemoteFilesToDefault, 0);
            },
            /*prominent=*/true,
            30.0);
        pasteBtn.HorizontalAlignment(HorizontalAlignment::Left);
        pendingBody.Children().Append(pasteBtn);

        sectionStack.Children().Append(LiquidGlass::CreateAirCard(pendingBody, m_palette));
    }

    if (showTransfer)
    {
        auto const amberColor = m_dark ? Ui::Rgb(0xF5, 0x9E, 0x0B) : Ui::Rgb(0xC2, 0x6A, 0x08);
        auto const trackColor = Ui::WithAlpha(m_palette.Ink, m_dark ? 0.14 : 0.10);

        StackPanel transferCardBody;
        transferCardBody.Spacing(10.0);

        if (visibleTransfers.size() > 1)
        {
            int runningCnt = 0;
            int pausedCnt = 0;
            for (auto const& slot : visibleTransfers)
            {
                if (slot.phase == 1) ++runningCnt;
                else if (slot.phase == 5) ++pausedCnt;
            }

            Grid headerRow;
            headerRow.ColumnSpacing(8.0);
            AddColumn(headerRow, GridUnitType::Star, 1.0);
            AddColumn(headerRow, GridUnitType::Auto, 0.0);

            TextBlock headerTitle;
            headerTitle.Text(L"跨机文件传输");
            headerTitle.FontSize(12.5);
            headerTitle.FontWeight(FontWeights::SemiBold());
            headerTitle.Foreground(Ui::Brush(m_palette.Ink));
            Grid::SetColumn(headerTitle, 0);
            headerRow.Children().Append(headerTitle);

            std::wstring summary;
            if (runningCnt > 0 && pausedCnt > 0)
            {
                summary = std::to_wstring(runningCnt) + L" 项传输中 · " + std::to_wstring(pausedCnt) + L" 项已暂停";
            }
            else if (runningCnt > 0)
            {
                summary = std::to_wstring(runningCnt) + L" 项传输中";
            }
            else if (pausedCnt > 0)
            {
                summary = std::to_wstring(pausedCnt) + L" 项已暂停";
            }
            else
            {
                summary = std::to_wstring(visibleTransfers.size()) + L" 项记录";
            }
            TextBlock headerMeta;
            headerMeta.Text(hstring(summary));
            headerMeta.FontSize(11.5);
            headerMeta.Foreground(Ui::Brush(m_palette.Titanium));
            headerMeta.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(headerMeta, 1);
            headerRow.Children().Append(headerMeta);

            transferCardBody.Children().Append(headerRow);
        }

        StackPanel listPanel;
        listPanel.Spacing(8.0);

        bool const multiCard = (visibleTransfers.size() > 1);
        for (auto const& slot : visibleTransfers)
        {
            uint32_t const slotId = slot.slotId;
            bool const isRunning = (slot.phase == 1);
            bool const isCompleted = (slot.phase == 2);
            bool const isFailed = (slot.phase == 3);
            bool const isPaused = (slot.phase == 5);
            bool const isSending = (slot.direction == 1);
            bool const isDropFallback = isCompleted && !isSending
                && (slot.isDropFallback
                    || std::wstring_view(slot.error).rfind(TransferHud::kFallbackNoticeMarker, 0) == 0);

            StackPanel itemBody;
            itemBody.Spacing(6.0);

            Grid topRow;
            topRow.ColumnSpacing(8.0);
            AddColumn(topRow, GridUnitType::Star, 1.0);
            AddColumn(topRow, GridUnitType::Auto, 0.0);

            StackPanel titleCol;
            titleCol.Spacing(2.0);
            TextBlock phaseLabel;
            if (isDropFallback) phaseLabel.Text(L"未识别落点目录，已存至默认目录");
            else if (isCompleted) phaseLabel.Text(isSending ? L"已发送至对端" : L"跨机接收完成");
            else if (isFailed) phaseLabel.Text(L"跨机传输失败");
            else if (isPaused) phaseLabel.Text(isSending ? L"发送已暂停" : L"接收已暂停");
            else phaseLabel.Text(isSending ? L"正在发送至对端" : L"正在接收跨机文件");
            phaseLabel.FontSize(11.5);
            phaseLabel.FontWeight(FontWeights::SemiBold());
            phaseLabel.Foreground(Ui::Brush(
                isDropFallback ? amberColor : (isCompleted ? m_palette.Jade : (isFailed ? m_palette.Ember : m_palette.Titanium))));
            titleCol.Children().Append(phaseLabel);

            std::wstring title = slot.headline[0] != L'\0' ? std::wstring(slot.headline) : L"跨机文件";
            if (slot.totalFiles > 1)
            {
                title += L" (" + std::to_wstring(slot.filesDone) + L"/" + std::to_wstring(slot.totalFiles) + L")";
            }
            TextBlock headlineTxt;
            headlineTxt.Text(hstring(title));
            headlineTxt.FontSize(13.0);
            headlineTxt.FontWeight(FontWeights::SemiBold());
            headlineTxt.Foreground(Ui::Brush(m_palette.Ink));
            headlineTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            titleCol.Children().Append(headlineTxt);
            Grid::SetColumn(titleCol, 0);
            topRow.Children().Append(titleCol);

            StackPanel rightCol;
            rightCol.Orientation(Orientation::Horizontal);
            rightCol.Spacing(6.0);
            rightCol.VerticalAlignment(VerticalAlignment::Center);

            TextBlock pctTxt;
            if (isCompleted) pctTxt.Text(L"100%");
            else if (isFailed) pctTxt.Text(L"失败");
            else if (isPaused) pctTxt.Text(slot.manifestFinal ? hstring(std::to_wstring(std::clamp(slot.percent, 0, 100)) + L"%") : L"已暂停");
            else if (!slot.manifestFinal) pctTxt.Text(L"…");
            else pctTxt.Text(hstring(std::to_wstring(std::clamp(slot.percent, 0, 100)) + L"%"));
            pctTxt.FontSize(12.5);
            pctTxt.FontWeight(FontWeights::SemiBold());
            LiquidGlass::SetTabularDigits(pctTxt);
            pctTxt.Foreground(Ui::Brush(
                isDropFallback ? amberColor : (isCompleted ? m_palette.Jade : (isFailed ? m_palette.Ember : (isPaused ? m_palette.Titanium : m_palette.Ink)))));
            pctTxt.VerticalAlignment(VerticalAlignment::Center);
            rightCol.Children().Append(pctTxt);

            if (isCompleted || isFailed)
            {
                auto dismissBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"×",
                    m_palette,
                    [this, alive, slotId] {
                        if (!*alive) return;
                        m_send(TrayProtocol::Command::DismissTransferCapsule, static_cast<int>(slotId));
                    },
                    /*prominent=*/false,
                    24.0);
                rightCol.Children().Append(dismissBtn);
            }
            Grid::SetColumn(rightCol, 1);
            topRow.Children().Append(rightCol);
            itemBody.Children().Append(topRow);

            // 次级状态行（大小 / EWMA 速度 / ETA / 暂停态 / 回退默认目录 / 错误）
            std::wstring detail;
            if (isFailed)
            {
                detail = slot.error[0] != L'\0' ? std::wstring(slot.error) : L"传输中断";
            }
            else if (isDropFallback)
            {
                detail = TransferHud::FormatFallbackPathSummaryW(std::wstring(slot.destDir), 30);
                if (slot.bytesDone > 0)
                {
                    detail += L" · " + TransferHud::FormatByteSizeW(slot.bytesDone);
                }
            }
            else if (isPaused)
            {
                detail = L"已暂停 · " + TransferHud::FormatByteSizeW(slot.bytesDone);
                if (slot.totalBytes > 0)
                {
                    detail += L" / " + TransferHud::FormatByteSizeW(slot.totalBytes);
                }
            }
            else if (isCompleted)
            {
                detail = TransferHud::FormatByteSizeW(slot.bytesDone)
                    + (isSending ? L" · 对端已落盘校验" : L" · 已通过 SHA-256 校验");
            }
            else if (!slot.manifestFinal)
            {
                detail = L"正在计算大小…";
                if (slot.bytesDone > 0) detail += L" · " + TransferHud::FormatByteSizeW(slot.bytesDone);
            }
            else
            {
                detail = TransferHud::FormatByteSizeW(slot.bytesDone) + L" / " + TransferHud::FormatByteSizeW(slot.totalBytes);
                auto spd = TransferHud::FormatSpeedW(slot.bytesPerSec);
                if (!spd.empty()) detail += L" · " + spd;
                auto eta = TransferHud::FormatEtaW(slot.etaSeconds);
                if (!eta.empty()) detail += L" · " + eta;
            }
            TextBlock detailTxt;
            detailTxt.Text(hstring(detail));
            detailTxt.FontSize(11.5);
            LiquidGlass::SetTabularDigits(detailTxt);
            detailTxt.Foreground(Ui::Brush(
                isFailed ? m_palette.Ember : (isDropFallback ? amberColor : m_palette.Titanium)));
            detailTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            itemBody.Children().Append(detailTxt);

            // 4 DIP 进度条（Jade 运行/完成 / Titanium 暂停 / Amber 回退 / Ember 失败）
            Grid barHost;
            barHost.Height(4.0);
            Border track;
            track.Height(4.0);
            track.CornerRadius(CornerRadius{ 2.0, 2.0, 2.0, 2.0 });
            track.Background(Ui::Brush(trackColor));

            double ratio = 0.0;
            if (isCompleted || isFailed) ratio = 1.0;
            else if (!slot.manifestFinal) ratio = 0.25;
            else ratio = std::clamp(static_cast<double>(slot.percent) / 100.0, 0.02, 1.0);

            Border fill;
            fill.Height(4.0);
            fill.CornerRadius(CornerRadius{ 2.0, 2.0, 2.0, 2.0 });
            fill.Background(Ui::Brush(
                isDropFallback ? amberColor : (isFailed ? m_palette.Ember : (isPaused ? m_palette.Titanium : m_palette.Jade))));

            if (ratio >= 0.999)
            {
                barHost.Children().Append(track);
                fill.HorizontalAlignment(HorizontalAlignment::Stretch);
                barHost.Children().Append(fill);
            }
            else
            {
                AddColumn(barHost, GridUnitType::Star, ratio);
                AddColumn(barHost, GridUnitType::Star, std::max(0.001, 1.0 - ratio));
                Grid::SetColumnSpan(track, 2);
                barHost.Children().Append(track);
                Grid::SetColumn(fill, 0);
                barHost.Children().Append(fill);
            }
            itemBody.Children().Append(barHost);

            // 操作按钮行（按值捕获 uint32_t slotId，绝不悬空引用循环变量）
            if (isRunning)
            {
                StackPanel actionRow;
                actionRow.Orientation(Orientation::Horizontal);
                actionRow.Spacing(6.0);

                auto pauseBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"暂停",
                    m_palette,
                    [this, alive, slotId] {
                        if (!*alive) return;
                        m_send(TrayProtocol::Command::PauseFileTransfer, static_cast<int>(slotId));
                    },
                    /*prominent=*/false,
                    26.0);
                actionRow.Children().Append(pauseBtn);

                auto cancelBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"取消",
                    m_palette,
                    [this, alive, slotId] {
                        if (!*alive) return;
                        m_send(TrayProtocol::Command::CancelFileTransfer, static_cast<int>(slotId));
                    },
                    /*prominent=*/false,
                    26.0);
                actionRow.Children().Append(cancelBtn);
                itemBody.Children().Append(actionRow);
            }
            else if (isPaused)
            {
                StackPanel actionRow;
                actionRow.Orientation(Orientation::Horizontal);
                actionRow.Spacing(6.0);

                auto resumeBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"继续",
                    m_palette,
                    [this, alive, slotId] {
                        if (!*alive) return;
                        m_send(TrayProtocol::Command::ResumeFileTransfer, static_cast<int>(slotId));
                    },
                    /*prominent=*/true,
                    26.0);
                actionRow.Children().Append(resumeBtn);

                auto cancelBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"取消",
                    m_palette,
                    [this, alive, slotId] {
                        if (!*alive) return;
                        m_send(TrayProtocol::Command::CancelFileTransfer, static_cast<int>(slotId));
                    },
                    /*prominent=*/false,
                    26.0);
                actionRow.Children().Append(cancelBtn);
                itemBody.Children().Append(actionRow);
            }
            else if (isCompleted && !isSending)
            {
                std::wstring firstPath(slot.firstPath);
                std::wstring destDir(slot.destDir);
                auto openBtn = LiquidGlass::CreateInkCapsuleButton(
                    isDropFallback ? L"打开定位" : L"打开目录",
                    m_palette,
                    [firstPath, destDir] {
                        ClipboardAndFileSync::OpenFolderAndSelectPath(firstPath, destDir);
                    },
                    /*prominent=*/true,
                    28.0);
                openBtn.HorizontalAlignment(HorizontalAlignment::Left);
                itemBody.Children().Append(openBtn);
            }

            if (multiCard)
            {
                listPanel.Children().Append(
                    LiquidGlass::CreateAirInnerTile(itemBody, m_palette, Ui::kInnerTileRadius, 10.0));
            }
            else
            {
                listPanel.Children().Append(itemBody);
            }
        }

        if (visibleTransfers.size() > 4)
        {
            ScrollViewer transferScroller;
            transferScroller.MaxHeight(340.0);
            transferScroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
            transferScroller.HorizontalScrollMode(ScrollMode::Disabled);
            transferScroller.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
            transferScroller.VerticalScrollMode(ScrollMode::Auto);
            transferScroller.Content(listPanel);
            transferCardBody.Children().Append(transferScroller);
        }
        else
        {
            transferCardBody.Children().Append(listPanel);
        }

        sectionStack.Children().Append(LiquidGlass::CreateAirCard(transferCardBody, m_palette));
    }

    m_transferBannerHost.Child(sectionStack);
}

void MainWindow::RebuildBleBannerIfNeeded(bool force)
{
    if (!m_bleBannerHost)
    {
        return;
    }

    bool showBle = m_state.configured &&
        (m_state.bleAuthFailed || m_state.bleRepairing || m_state.bleRepairMessage[0] != L'\0');
    bool showAdbMissing = m_state.configured && m_state.adbMissing && !showBle;

    if (!showBle && !showAdbMissing)
    {
        m_bleBannerHost.Visibility(Visibility::Collapsed);
        if (!m_lastBleBannerSig.empty())
        {
            m_lastBleBannerSig.clear();
            m_bleBannerHost.Child(nullptr);
        }
        return;
    }

    std::wstring msg(m_state.bleRepairMessage);
    std::wstring sig = std::to_wstring(static_cast<int>(m_dark))
        + L"|" + (showBle ? L"B" : L"A")
        + L"|" + (m_state.bleAuthFailed ? L"1" : L"0")
        + L"|" + (m_state.bleRepairing ? L"1" : L"0")
        + L"|" + (m_state.canRepairBleViaAdb ? L"1" : L"0")
        + L"|" + msg;

    m_bleBannerHost.Visibility(Visibility::Visible);
    if (!force && sig == m_lastBleBannerSig)
    {
        return;
    }
    m_lastBleBannerSig = sig;

    StackPanel content;
    content.Spacing(8.0);
    auto alive = m_alive;

    if (showAdbMissing)
    {
        Grid row;
        row.ColumnSpacing(8.0);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);

        FontIcon icon;
        icon.FontFamily(LiquidGlass::IconFontFamily());
        icon.Glyph(L"\uE7BA");
        icon.FontSize(13.0);
        icon.Foreground(Ui::Brush(m_palette.Ember));
        icon.VerticalAlignment(VerticalAlignment::Top);
        icon.Margin(Thickness{ 0.0, 2.0, 0.0, 0.0 });
        Grid::SetColumn(icon, 0);
        row.Children().Append(icon);

        TextBlock text;
        text.Text(L"未找到 adb 工具，请安装 Android platform-tools 或在设置中改用蓝牙连接。");
        text.FontSize(12.0);
        text.Foreground(Ui::Brush(m_palette.Ember));
        text.TextWrapping(TextWrapping::Wrap);
        Grid::SetColumn(text, 1);
        row.Children().Append(text);

        content.Children().Append(row);

        auto openBtn = LiquidGlass::CreateInkCapsuleButton(
            L"打开设置",
            m_palette,
            [this, alive] {
                if (!*alive) return;
                OpenSettings();
            },
            false,
            28.0);
        openBtn.HorizontalAlignment(HorizontalAlignment::Left);
        content.Children().Append(openBtn);
    }
    else if (m_state.bleRepairing)
    {
        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(8.0);
        row.VerticalAlignment(VerticalAlignment::Center);

        ProgressRing ring;
        ring.Width(14.0);
        ring.Height(14.0);
        ring.IsActive(true);
        row.Children().Append(ring);

        TextBlock text;
        text.Text(hstring(msg.empty() ? L"正在通过无线 ADB 同步修复蓝牙配对密钥…" : msg));
        text.FontSize(12.0);
        text.FontWeight(FontWeights::Medium());
        text.Foreground(Ui::Brush(m_palette.Ink));
        text.TextWrapping(TextWrapping::Wrap);
        text.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(text);

        content.Children().Append(row);
    }
    else
    {
        bool isSuccess = !msg.empty() && IsSuccessRepairMessage(msg) && !m_state.bleAuthFailed;
        auto tone = isSuccess ? m_palette.Jade : m_palette.Ember;

        Grid row;
        row.ColumnSpacing(8.0);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);

        FontIcon icon;
        icon.FontFamily(LiquidGlass::IconFontFamily());
        icon.Glyph(isSuccess ? L"\uE73E" : L"\uE7BA");
        icon.FontSize(13.0);
        icon.Foreground(Ui::Brush(tone));
        icon.VerticalAlignment(VerticalAlignment::Top);
        icon.Margin(Thickness{ 0.0, 2.0, 0.0, 0.0 });
        Grid::SetColumn(icon, 0);
        row.Children().Append(icon);

        std::wstring displayMsg = msg;
        if (displayMsg.empty())
        {
            displayMsg = m_state.canRepairBleViaAdb
                ? L"蓝牙配对密钥不一致，可通过无线 ADB 将当前密钥重新写入显示器并自动重连。"
                : L"蓝牙配对密钥不一致，请在设置中检查配对或启用无线 ADB 一键修复。";
        }

        TextBlock text;
        text.Text(hstring(displayMsg));
        text.FontSize(12.0);
        text.FontWeight(isSuccess ? FontWeights::Medium() : FontWeights::Normal());
        text.Foreground(Ui::Brush(tone));
        text.TextWrapping(TextWrapping::Wrap);
        Grid::SetColumn(text, 1);
        row.Children().Append(text);

        content.Children().Append(row);

        if (m_state.canRepairBleViaAdb && !isSuccess)
        {
            auto repairBtn = LiquidGlass::CreateInkCapsuleButton(
                L"通过 ADB 同步修复",
                m_palette,
                [this, alive] {
                    if (!*alive) return;
                    m_send(TrayProtocol::Command::RepairBleAuth, 0);
                },
                true,
                30.0);
            repairBtn.HorizontalAlignment(HorizontalAlignment::Left);
            content.Children().Append(repairBtn);
        }
    }

    m_bleBannerHost.Child(LiquidGlass::CreateAirCard(content, m_palette, Ui::kCardRadius, 12.0));
}

void MainWindow::UpdateSyncToggleVisual()
{
    if (!m_syncToggleBorder || !m_syncToggleIcon)
    {
        return;
    }

    bool active = m_state.syncInputSwitch;
    if (active)
    {
        m_syncToggleBorder.Background(Ui::Brush(m_palette.InkCapsuleFill));
        m_syncToggleBorder.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        m_syncToggleBorder.Opacity(m_syncTogglePressed ? 0.80 : (m_syncToggleHovered ? 0.94 : 1.0));
        m_syncToggleIcon.Foreground(Ui::Brush(m_palette.InkCapsuleText));
    }
    else
    {
        m_syncToggleBorder.Background(Ui::Brush(m_syncToggleHovered ? m_palette.TileHover : m_palette.Tile));
        m_syncToggleBorder.BorderBrush(Ui::Brush(m_palette.Hairline));
        m_syncToggleBorder.Opacity(m_syncTogglePressed ? 0.82 : 1.0);
        m_syncToggleIcon.Foreground(Ui::Brush(m_palette.Titanium));
    }
    ToolTipService::SetToolTip(
        m_syncToggleBorder,
        box_value(active ? L"多屏同步切换信号源（已开启）" : L"多屏同步切换信号源（未开启）"));
}

void MainWindow::UpdateStatusPillIfNeeded(bool force)
{
    if (!m_statusPillHost)
    {
        return;
    }
    std::wstring badge = FormatShortChannelBadge();
    auto const channel = m_state.activeChannel;
    if (!force && m_statusPillInitialized &&
        badge == m_lastStatusPillText &&
        channel == m_lastStatusPillChannel &&
        m_state.online == m_lastStatusPillOnline &&
        m_dark == m_lastStatusPillDark)
    {
        return;
    }
    m_lastStatusPillText = badge;
    m_lastStatusPillChannel = channel;
    m_lastStatusPillOnline = m_state.online;
    m_lastStatusPillDark = m_dark;
    m_statusPillInitialized = true;

    wchar_t const* transportGlyph = L"\uE7F4";
    switch (channel)
    {
    case TrayProtocol::TransportChannel::Bluetooth: transportGlyph = L"\uE702"; break;
    case TrayProtocol::TransportChannel::Adb: transportGlyph = L"\uE88E"; break;
    case TrayProtocol::TransportChannel::Ddc: transportGlyph = L"\uE7F4"; break;
    case TrayProtocol::TransportChannel::AlphaOverlay: transportGlyph = L"\uE708"; break;
    case TrayProtocol::TransportChannel::BuiltinWmi: transportGlyph = L"\uE7F8"; break;
    case TrayProtocol::TransportChannel::SoftwareGamma: transportGlyph = L"\uE706"; break;
    case TrayProtocol::TransportChannel::None:
    default:
        transportGlyph = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart) ? L"\uE702" : L"\uE7F4";
        break;
    }

    Border pill;
    pill.Height(26.0);
    pill.CornerRadius(LiquidGlass::UniformRadius(13.0));
    pill.Padding(Thickness{ 8.0, 0.0, 8.0, 0.0 });
    pill.Background(Ui::Brush(m_state.online ? m_palette.JadeWash : m_palette.Tile));
    pill.VerticalAlignment(VerticalAlignment::Center);

    StackPanel row;
    row.Orientation(Orientation::Horizontal);
    row.Spacing(5.0);
    row.VerticalAlignment(VerticalAlignment::Center);
    row.IsHitTestVisible(false);

    FontIcon icon;
    icon.FontFamily(LiquidGlass::IconFontFamily());
    icon.Glyph(hstring(transportGlyph));
    icon.FontSize(12.5);
    icon.Foreground(Ui::Brush(m_state.online ? m_palette.JadeText : m_palette.Titanium));
    icon.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(icon);

    XamlEllipse dot;
    dot.Width(6.0);
    dot.Height(6.0);
    dot.Fill(Ui::Brush(m_state.online ? m_palette.Jade : m_palette.Titanium2));
    dot.VerticalAlignment(VerticalAlignment::Center);
    row.Children().Append(dot);

    pill.Child(row);
    std::wstring tip = L"连接状态：" + badge;
    Automation::AutomationProperties::SetName(pill, hstring(tip));
    ToolTipService::SetToolTip(pill, box_value(hstring(tip)));
    m_statusPillHost.Child(pill);
}

void MainWindow::UpdateSourceTiles()
{
    bool canSwitch = m_state.online || (m_state.monitorCount >= 2 && m_state.syncInputSwitch && HasAnyOnlineMonitor());
    int currentSource = m_state.source;
    uint8_t effectiveMask = (m_state.supportedInputsMask != 0)
        ? m_state.supportedInputsMask
        : BleProtocol::kDefaultSupportedInputsMask;

    std::vector<size_t> visibleIndices;
    visibleIndices.reserve(m_sourceTiles.size());
    size_t visibleCount = 0;
    for (auto const& tile : m_sourceTiles)
    {
        if (BleProtocol::IsSourceSupportedByMask(tile.id, effectiveMask)) ++visibleCount;
    }
    double const osSilhouetteWidth = (visibleCount == 3) ? 19.0 : 22.0;

    for (size_t i = 0; i < m_sourceTiles.size(); ++i)
    {
        auto& tile = m_sourceTiles[i];
        bool supported = BleProtocol::IsSourceSupportedByMask(tile.id, effectiveMask);
        tile.root.Visibility(supported ? Visibility::Visible : Visibility::Collapsed);
        if (!supported)
        {
            tile.enabled = false;
            tile.selected = false;
            tile.hovered = false;
            tile.pressed = false;
            continue;
        }
        visibleIndices.push_back(i);

        tile.enabled = canSwitch;
        tile.selected = m_state.online && (currentSource == tile.id);

        if (tile.selected)
        {
            tile.root.Background(Ui::Brush(m_palette.InkCapsuleFill));
            tile.root.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            tile.root.Opacity(tile.pressed ? 0.82 : 1.0);
            auto fg = Ui::Brush(m_palette.InkCapsuleText);
            tile.icon.Foreground(fg);
            tile.label.Foreground(fg);
            tile.label.FontWeight(FontWeights::SemiBold());
            tile.check.Foreground(fg);
            tile.check.Visibility(Visibility::Visible);
        }
        else
        {
            tile.root.Background(Ui::Brush(
                (tile.hovered && tile.enabled) ? m_palette.TileHover : m_palette.Tile));
            tile.root.BorderBrush(Ui::Brush(m_palette.Hairline));
            tile.root.Opacity(tile.enabled ? (tile.pressed ? 0.85 : 1.0) : 0.65);
            auto fg = Ui::Brush(tile.enabled ? m_palette.Ink : m_palette.Titanium2);
            tile.icon.Foreground(fg);
            tile.label.Foreground(fg);
            tile.label.FontWeight(FontWeights::SemiBold());
            tile.check.Visibility(Visibility::Collapsed);
        }

        // 方案 A 桌面布局剪影主机 OS 标识（仅在端口已知归属时显示，高对比墨黑 / 选中态反白，零第三方商标）
        auto hostOs = (m_state.online && i < std::size(m_state.portHostOs))
            ? static_cast<BleProtocol::ConnectedHostOS>(m_state.portHostOs[i])
            : BleProtocol::ConnectedHostOS::None;
        auto emblemColor = tile.selected
            ? Ui::WithAlpha(m_palette.InkCapsuleText, 0.96)
            : (tile.enabled ? Ui::WithAlpha(m_palette.Ink, 0.86) : m_palette.Titanium2);

        if (tile.osSilhouette.root)
        {
            if (hostOs == BleProtocol::ConnectedHostOS::Win || hostOs == BleProtocol::ConnectedHostOS::Mac)
            {
                bool const isMac = (hostOs == BleProtocol::ConnectedHostOS::Mac);
                LiquidGlass::UpdateDesktopSilhouette(tile.osSilhouette, osSilhouetteWidth, isMac, emblemColor);
                tile.osSilhouette.root.Visibility(Visibility::Visible);
                ToolTipService::SetToolTip(
                    tile.root,
                    box_value(std::wstring(L"切换至 ") + tile.name + (isMac ? L"（已连接 macOS）" : L"（已连接 Windows）")));
            }
            else
            {
                tile.osSilhouette.root.Visibility(Visibility::Collapsed);
                ToolTipService::SetToolTip(tile.root, box_value(std::wstring(L"切换至 ") + tile.name));
            }
        }
    }

    if (m_sourceGrid && effectiveMask != m_lastSourceLayoutMask)
    {
        m_lastSourceLayoutMask = effectiveMask;
        m_sourceGrid.ColumnDefinitions().Clear();
        m_sourceGrid.RowDefinitions().Clear();

        size_t count = visibleIndices.size();
        if (count == 3)
        {
            // 3 个物理输入源（DP / HDMI 1 / HDMI 2）采用单行 3 等分紧凑排布（与 macOS 对齐：隐藏冗余前置显示器图标，确保 HDMI 1 完整不截断）
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            AddRow(m_sourceGrid, GridUnitType::Auto, 0.0);
            for (size_t k = 0; k < count; ++k)
            {
                auto& tile = m_sourceTiles[visibleIndices[k]];
                Grid::SetRow(tile.root, 0);
                Grid::SetColumn(tile.root, static_cast<int>(k));
                Grid::SetColumnSpan(tile.root, 1);
                if (tile.icon) tile.icon.Visibility(Visibility::Collapsed);
                if (tile.label) tile.label.FontSize(13.0);
                if (tile.trailing)
                {
                    tile.trailing.Spacing(4.0);
                    tile.trailing.Margin(Thickness{ 4.0, 0.0, 0.0, 0.0 });
                }
                tile.root.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
            }
        }
        else if (count == 1)
        {
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            AddRow(m_sourceGrid, GridUnitType::Auto, 0.0);
            auto& tile = m_sourceTiles[visibleIndices[0]];
            Grid::SetRow(tile.root, 0);
            Grid::SetColumn(tile.root, 0);
            Grid::SetColumnSpan(tile.root, 1);
            if (tile.icon) tile.icon.Visibility(Visibility::Visible);
            if (tile.label) tile.label.FontSize(13.5);
            if (tile.trailing)
            {
                tile.trailing.Spacing(5.0);
                tile.trailing.Margin(Thickness{ 6.0, 0.0, 0.0, 0.0 });
            }
            tile.root.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        }
        else
        {
            // 4 个（2×2）或 2 个（1×2）保持双列等宽布局
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            AddColumn(m_sourceGrid, GridUnitType::Star, 1.0);
            size_t rows = (count + 1) / 2;
            for (size_t r = 0; r < rows; ++r)
            {
                AddRow(m_sourceGrid, GridUnitType::Auto, 0.0);
            }
            for (size_t k = 0; k < count; ++k)
            {
                auto& tile = m_sourceTiles[visibleIndices[k]];
                Grid::SetRow(tile.root, static_cast<int>(k / 2));
                Grid::SetColumn(tile.root, static_cast<int>(k % 2));
                Grid::SetColumnSpan(tile.root, 1);
                if (tile.icon) tile.icon.Visibility(Visibility::Visible);
                if (tile.label) tile.label.FontSize(13.5);
                if (tile.trailing)
                {
                    tile.trailing.Spacing(5.0);
                    tile.trailing.Margin(Thickness{ 6.0, 0.0, 0.0, 0.0 });
                }
                tile.root.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
            }
        }
    }
}

void MainWindow::RebuildDdcSourceTilesIfNeeded(bool force)
{
    if (!m_ddcSourceGrid) return;
    int count = std::clamp(m_state.ddcInputCount, 0, TrayProtocol::MaxDdcInputs);
    bool showRelayBack = m_state.canRelayPullBackToLocal;
    std::wstring peerName = m_state.peerHostName[0] != L'\0' ? std::wstring(m_state.peerHostName) : L"协同主机";
    std::wstring sig = std::to_wstring(count) + L"|" + (m_state.online ? L"1" : L"0")
        + L"|" + (showRelayBack ? L"R1" : L"R0")
        + L"|" + peerName
        + L"|" + std::wstring(m_state.relayPullBackMonitorName);
    for (int i = 0; i < count; ++i)
    {
        auto const& item = m_state.ddcInputs[i];
        sig += L"|" + std::to_wstring(item.vcpOpcode) + L":" + std::to_wstring(item.code) + L":" + std::wstring(item.label)
            + (item.isLocalAnchored ? L"*A" : L"")
            + (item.isPeerAnchored ? L"*P" : L"")
            + (item.isCustom ? L"*C" : L"");
    }

    if (!force && m_lastDdcInputDark == m_dark && sig == m_lastDdcInputSig)
    {
        return;
    }
    m_lastDdcInputSig = sig;
    m_lastDdcInputDark = m_dark;

    m_ddcSourceGrid.Children().Clear();
    m_ddcSourceGrid.ColumnDefinitions().Clear();
    m_ddcSourceGrid.RowDefinitions().Clear();

    if (count == 0 && !showRelayBack) return;

    int cols = (count <= 1) ? 1 : (count == 3 ? 3 : 2);
    int rows = (count > 0 ? (count + cols - 1) / cols : 0) + (showRelayBack ? 1 : 0);
    for (int c = 0; c < cols; ++c) AddColumn(m_ddcSourceGrid, GridUnitType::Star, 1.0);
    for (int r = 0; r < rows; ++r) AddRow(m_ddcSourceGrid, GridUnitType::Auto, 0.0);

    bool enabled = m_state.online;
    for (int i = 0; i < count; ++i)
    {
        auto const& item = m_state.ddcInputs[i];
        int const encodedParam = TrayProtocol::EncodeDdcInputCommandParam(item.vcpOpcode, item.code);
        std::wstring labelStr = item.label[0] != L'\0' ? std::wstring(item.label) : L"输入";
        if (item.isPeerAnchored)
        {
            labelStr = L"切换至 " + peerName;
        }

        Border tile;
        tile.Height(40.0);
        tile.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        tile.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
        tile.BorderThickness(LiquidGlass::UniformThickness(1.0));
        tile.Background(Ui::Brush(item.isPeerAnchored ? m_palette.InkCapsuleFill : m_palette.Tile));
        tile.BorderBrush(Ui::Brush(item.isPeerAnchored ? m_palette.InkCapsuleFill : m_palette.Hairline));
        tile.HorizontalAlignment(HorizontalAlignment::Stretch);
        tile.Opacity(enabled ? 1.0 : 0.6);

        Grid row;
        row.ColumnSpacing(4.0);
        row.VerticalAlignment(VerticalAlignment::Center);
        row.IsHitTestVisible(false);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        TextBlock txt;
        txt.Text(hstring(labelStr));
        txt.FontSize(13.0);
        txt.FontWeight(FontWeights::SemiBold());
        txt.Foreground(Ui::Brush(
            item.isPeerAnchored
                ? m_palette.InkCapsuleText
                : (enabled ? m_palette.Ink : m_palette.Titanium2)));
        txt.MaxLines(1);
        txt.TextTrimming(TextTrimming::CharacterEllipsis);
        txt.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(txt, 0);
        row.Children().Append(txt);

        if (item.isLocalAnchored)
        {
            TextBlock anchorTag;
            anchorTag.Text(L"本机");
            anchorTag.FontSize(10.5);
            anchorTag.FontWeight(FontWeights::Medium());
            anchorTag.Foreground(Ui::Brush(m_palette.Jade));
            anchorTag.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(anchorTag, 1);
            row.Children().Append(anchorTag);
        }
        else if (item.isPeerAnchored && item.label[0] != L'\0')
        {
            TextBlock peerPortTag;
            peerPortTag.Text(hstring(item.label));
            peerPortTag.FontSize(10.5);
            peerPortTag.FontWeight(FontWeights::Medium());
            peerPortTag.Foreground(Ui::Brush(Ui::WithAlpha(m_palette.InkCapsuleText, 0.72)));
            peerPortTag.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(peerPortTag, 1);
            row.Children().Append(peerPortTag);
        }

        tile.Child(row);
        Automation::AutomationProperties::SetName(tile, hstring(L"DDC 切源 " + labelStr));
        ToolTipService::SetToolTip(tile, box_value(L"发送单向 VCP 0x60 切换至 " + labelStr));

        auto tileCopy = tile;
        bool isPeerTile = item.isPeerAnchored;
        BindInteractiveBorder(
            tile,
            m_alive,
            [enabled] { return enabled; },
            [this, tileCopy, enabled, isPeerTile](bool hovered, bool pressed) {
                if (isPeerTile)
                {
                    tileCopy.Opacity(enabled ? (pressed ? 0.78 : (hovered ? 0.90 : 1.0)) : 0.6);
                }
                else
                {
                    tileCopy.Background(Ui::Brush((hovered && enabled) ? m_palette.TileHover : m_palette.Tile));
                    tileCopy.Opacity(enabled ? (pressed ? 0.82 : 1.0) : 0.6);
                }
            },
            [this, encodedParam] {
                if (m_state.syncInputSwitch && m_state.monitorCount >= 2)
                {
                    m_send(TrayProtocol::Command::SwitchAllDisplaysInput, encodedParam);
                }
                else
                {
                    m_send(TrayProtocol::Command::SwitchDdcInput, encodedParam);
                }
            });

        Grid::SetRow(tile, i / cols);
        Grid::SetColumn(tile, i % cols);
        m_ddcSourceGrid.Children().Append(tile);
    }

    if (showRelayBack)
    {
        int relayRow = rows - 1;
        std::wstring relayTitle = L"切回本机";
        if (m_state.relayPullBackMonitorName[0] != L'\0')
        {
            relayTitle += L" · " + std::wstring(m_state.relayPullBackMonitorName);
        }

        Border relayTile;
        relayTile.Height(38.0);
        relayTile.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        relayTile.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        relayTile.BorderThickness(LiquidGlass::UniformThickness(1.0));
        relayTile.Background(Ui::Brush(m_palette.JadeWash));
        relayTile.BorderBrush(Ui::Brush(Ui::WithAlpha(m_palette.Jade, 0.35)));
        relayTile.HorizontalAlignment(HorizontalAlignment::Stretch);

        Grid rRow;
        rRow.ColumnSpacing(6.0);
        rRow.VerticalAlignment(VerticalAlignment::Center);
        rRow.IsHitTestVisible(false);
        AddColumn(rRow, GridUnitType::Star, 1.0);
        AddColumn(rRow, GridUnitType::Auto, 0.0);

        TextBlock rTxt;
        rTxt.Text(hstring(relayTitle));
        rTxt.FontSize(12.5);
        rTxt.FontWeight(FontWeights::SemiBold());
        rTxt.Foreground(Ui::Brush(m_palette.Jade));
        rTxt.MaxLines(1);
        rTxt.TextTrimming(TextTrimming::CharacterEllipsis);
        rTxt.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(rTxt, 0);
        rRow.Children().Append(rTxt);

        TextBlock rTag;
        rTag.Text(L"协同中继");
        rTag.FontSize(10.5);
        rTag.FontWeight(FontWeights::Medium());
        rTag.Foreground(Ui::Brush(m_palette.Titanium));
        rTag.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(rTag, 1);
        rRow.Children().Append(rTag);

        relayTile.Child(rRow);
        Automation::AutomationProperties::SetName(relayTile, hstring(relayTitle));
        ToolTipService::SetToolTip(relayTile, box_value(L"通过双机协同通道请求对端执行 VCP 0x60 将显示器切回本机"));

        auto relayTileCopy = relayTile;
        BindInteractiveBorder(
            relayTile,
            m_alive,
            [] { return true; },
            [this, relayTileCopy](bool hovered, bool pressed) {
                relayTileCopy.Opacity(pressed ? 0.76 : (hovered ? 0.90 : 1.0));
            },
            [this] {
                m_send(TrayProtocol::Command::PeerDdcRelayBack, -1);
            });

        Grid::SetRow(relayTile, relayRow);
        Grid::SetColumn(relayTile, 0);
        Grid::SetColumnSpan(relayTile, cols);
        m_ddcSourceGrid.Children().Append(relayTile);
    }
}

void MainWindow::UpdateSlidersFromState()
{
    int minBacklight = (m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart) ? 1 : 0;
    m_backlightSlider.SetRange(static_cast<double>(minBacklight), 100.0);
    m_backlightSlider.SetEnabled(m_state.online);
    if (!m_backlightDragging)
    {
        int clamped = std::clamp(m_state.backlight, minBacklight, 100);
        m_backlightSlider.SetValue(static_cast<double>(clamped));
    }

    int maxVol = std::max(1, m_state.maximum);
    m_volumeSlider.SetRange(0.0, static_cast<double>(maxVol));
    m_volumeSlider.SetEnabled(m_state.online && m_state.selectedSupportsVolume);
    if (!m_volumeDragging)
    {
        int clamped = std::clamp(m_state.volume, 0, maxVol);
        m_volumeSlider.SetValue(static_cast<double>(clamped));
    }
}

void MainWindow::UpdateBacklightReadout()
{
    if (!m_backlightValueText || !m_backlightUnitText)
    {
        return;
    }

    if (m_state.online)
    {
        int val = (m_state.isScreenOff && !m_backlightDragging)
            ? 0
            : std::clamp(static_cast<int>(std::lround(m_backlightSlider.Value())), 0, 100);
        m_backlightValueText.Text(hstring(std::to_wstring(val)));
        m_backlightValueText.Foreground(Ui::Brush(m_palette.Ink));
        m_backlightUnitText.Visibility(Visibility::Visible);
    }
    else
    {
        m_backlightValueText.Text(L"—");
        m_backlightValueText.Foreground(Ui::Brush(m_palette.Titanium2));
        m_backlightUnitText.Visibility(Visibility::Collapsed);
    }

    if (m_sunBrightIcon)
    {
        m_sunBrightIcon.Foreground(Ui::Brush(m_state.online ? m_palette.Ink : m_palette.Titanium2));
    }
}

void MainWindow::UpdateVolumeReadout()
{
    if (!m_volumeValueText)
    {
        return;
    }

    if (!m_state.online)
    {
        m_volumeValueText.Text(L"—");
        m_volumeValueText.FontSize(26.0);
        m_volumeValueText.Foreground(Ui::Brush(m_palette.Titanium2));
        m_volumeValueText.Margin(Thickness{ 0.0, 0.0, 0.0, 0.0 });
    }
    else if (m_state.muted && !m_volumeDragging)
    {
        m_volumeValueText.Text(L"静音");
        m_volumeValueText.FontSize(15.0);
        m_volumeValueText.Foreground(Ui::Brush(m_palette.Titanium));
        m_volumeValueText.Margin(Thickness{ 0.0, 0.0, 0.0, 3.0 });
    }
    else
    {
        int val = std::max(0, static_cast<int>(std::lround(m_volumeSlider.Value())));
        m_volumeValueText.Text(hstring(std::to_wstring(val)));
        m_volumeValueText.FontSize(26.0);
        m_volumeValueText.Foreground(Ui::Brush(m_palette.Ink));
        m_volumeValueText.Margin(Thickness{ 0.0, 0.0, 0.0, 0.0 });
    }

    if (m_volumeMaxIcon)
    {
        m_volumeMaxIcon.Foreground(Ui::Brush(
            (m_state.online && !m_state.muted) ? m_palette.Ink : m_palette.Titanium2));
    }
}

void MainWindow::UpdateMuteButtonVisual()
{
    if (!m_muteButtonBorder || !m_muteIcon)
    {
        return;
    }

    bool online = m_state.online;
    bool muted = m_state.muted;
    double val = m_volumeSlider.Value();
    double maxVol = static_cast<double>(std::max(1, m_state.maximum));

    wchar_t const* glyph = L"\uE994";
    if (muted || val <= 0.0)
    {
        glyph = L"\uE74F";
    }
    else if (val < maxVol * 0.4)
    {
        glyph = L"\uE993";
    }
    m_muteIcon.Glyph(glyph);
    m_muteIcon.Foreground(Ui::Brush((online && !muted) ? m_palette.Ink : m_palette.Titanium2));

    m_muteButtonBorder.Background(Ui::Brush(
        (m_muteHovered && online) ? m_palette.TileHover : m_palette.Tile));
    m_muteButtonBorder.Opacity(online ? (m_mutePressed ? 0.80 : 1.0) : 0.55);
}

void MainWindow::UpdatePictureCard()
{
    if (!m_pictureCard)
    {
        return;
    }

    bool visible = m_state.configured
        && m_state.showPictureControls
        && m_state.selectedBackend == TrayProtocol::DisplayBackend::Smart;
    m_pictureCard.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
    if (!visible)
    {
        return;
    }

    if (m_pictureSummaryText)
    {
        std::wstring summary = m_state.online ? std::wstring(m_state.pictureSummary) : std::wstring{};
        m_pictureSummaryText.Text(hstring(summary));
        m_pictureSummaryText.Visibility(summary.empty() ? Visibility::Collapsed : Visibility::Visible);
    }

    if (m_pictureChevron)
    {
        m_pictureChevron.Glyph(m_expandPictureControls ? L"\uE70D" : L"\uE76C");
    }

    if (m_pictureBodyPanel)
    {
        m_pictureBodyPanel.Visibility(m_expandPictureControls ? Visibility::Visible : Visibility::Collapsed);
    }

    if (m_hdrBadge)
    {
        m_hdrBadge.Visibility((m_state.online && m_state.isHdr) ? Visibility::Visible : Visibility::Collapsed);
    }

    UpdatePictureOptionVisuals();
}

void MainWindow::UpdatePictureOptionVisuals()
{
    bool online = m_state.online;
    auto transparent = Ui::Rgba(0, 0, 0, 0);

    auto refreshGroup = [&](std::vector<OptionPill>& pills, int activeValue) {
        for (auto& pill : pills)
        {
            pill.enabled = online;
            pill.selected = online && (activeValue == pill.value);
            if (pill.selected)
            {
                pill.root.Background(Ui::Brush(m_palette.InkCapsuleFill));
                pill.root.Opacity(pill.pressed ? 0.82 : 1.0);
                pill.text.Foreground(Ui::Brush(m_palette.InkCapsuleText));
                pill.text.FontWeight(FontWeights::SemiBold());
            }
            else
            {
                pill.root.Background(Ui::Brush(
                    (pill.hovered && online) ? m_palette.TileHover : transparent));
                pill.root.Opacity(online ? (pill.pressed ? 0.82 : 1.0) : 0.65);
                pill.text.Foreground(Ui::Brush(
                    online ? (pill.hovered ? m_palette.Ink : m_palette.Titanium) : m_palette.Titanium2));
                pill.text.FontWeight(FontWeights::Medium());
            }
        }
    };

    refreshGroup(m_pictureModePills, m_state.pictureMode);
    refreshGroup(m_dimmingPills, m_state.localDimming);
}

void MainWindow::UpdateDisplayCard(bool force)
{
    if (!m_displayCard)
    {
        return;
    }

    int count = std::clamp(m_state.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);
    bool visible = m_state.showDisplayCard && count > 0;
    m_displayCard.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
    if (!visible)
    {
        return;
    }

    if (m_displayCountText)
    {
        m_displayCountText.Text(hstring(std::to_wstring(count) + L" 台连接"));
    }
    if (m_swapButtonBorder)
    {
        m_swapButtonBorder.Visibility(m_state.canSwapDisplayBindings ? Visibility::Visible : Visibility::Collapsed);
    }
    UpdateSwapButtonVisual();
    RebuildDisplayListIfNeeded(force);
}

void MainWindow::RebuildDisplayListIfNeeded(bool force)
{
    if (!m_displayListPanel)
    {
        return;
    }

    int count = std::clamp(m_state.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);
    std::vector<DisplaySignatureItem> sig;
    sig.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        auto const& slot = m_state.physicalDisplays[i];
        sig.push_back(DisplaySignatureItem{
            slot.title,
            slot.subtitle,
            slot.boundMonitorName,
            slot.isBuiltin,
            slot.isPortrait,
            slot.isSmartMonitor,
            slot.backend
        });
    }

    std::wstring p1DisplaySig;
    for (int i = 0; i < count; ++i)
    {
        auto const& slot = m_state.physicalDisplays[i];
        p1DisplaySig += std::to_wstring(static_cast<int>(slot.controlTier))
            + (slot.isSoftDisconnected ? L"D" : L"A") + L"|";
    }
    auto& p1Ref = P1ExtrasMap()[this];
    if (!force && m_lastDisplayDark == m_dark && sig == m_lastDisplaySig && p1DisplaySig == p1Ref.lastDisplayP1Sig)
    {
        return;
    }
    m_lastDisplaySig = sig;
    m_lastDisplayDark = m_dark;
    p1Ref.lastDisplayP1Sig = p1DisplaySig;

    m_displayListPanel.Children().Clear();

    for (int idx = 0; idx < count; ++idx)
    {
        auto const& item = sig[static_cast<size_t>(idx)];
        auto const& physSlot = m_state.physicalDisplays[idx];
        Grid row;
        row.ColumnSpacing(10.0);
        AddColumn(row, GridUnitType::Auto, 0.0);
        AddColumn(row, GridUnitType::Star, 1.0);
        AddColumn(row, GridUnitType::Auto, 0.0);

        // 32×32 同心圆角方向图标框
        Border iconBox;
        iconBox.Width(32.0);
        iconBox.Height(32.0);
        iconBox.CornerRadius(LiquidGlass::UniformRadius(Ui::ConcentricRadius(Ui::kInnerTileRadius, 4.0)));
        iconBox.Background(Ui::Brush(m_palette.Surface));
        iconBox.VerticalAlignment(VerticalAlignment::Center);
        iconBox.Child(LiquidGlass::CreateMonitorOrientationIcon(
            item.isBuiltin, item.isPortrait, true, m_palette, 22.0));
        Grid::SetColumn(iconBox, 0);
        row.Children().Append(iconBox);

        // 屏幕名称 + 分辨率刷新率副标题
        StackPanel info;
        info.Spacing(2.0);
        info.VerticalAlignment(VerticalAlignment::Center);

        TextBlock title;
        title.Text(hstring(item.title.empty() ? L"显示器" : item.title));
        title.FontSize(13.0);
        title.FontWeight(FontWeights::Medium());
        title.Foreground(Ui::Brush(m_palette.Ink));
        title.MaxLines(1);
        title.TextTrimming(TextTrimming::CharacterEllipsis);
        info.Children().Append(title);

        if (!item.subtitle.empty())
        {
            TextBlock sub;
            sub.Text(hstring(item.subtitle));
            sub.FontSize(11.5);
            sub.Foreground(Ui::Brush(m_palette.Titanium));
            sub.MaxLines(1);
            sub.TextTrimming(TextTrimming::CharacterEllipsis);
            LiquidGlass::SetTabularDigits(sub);
            info.Children().Append(sub);
        }

        Grid::SetColumn(info, 1);
        row.Children().Append(info);

        // 右侧已关联显示器名或五级控制层胶囊 + 单屏软断开按钮
        StackPanel rightBox;
        rightBox.Orientation(Orientation::Horizontal);
        rightBox.Spacing(6.0);
        rightBox.VerticalAlignment(VerticalAlignment::Center);

        std::wstring rightBadgeText = item.boundMonitorName;
        if (item.isBuiltin)
        {
            rightBadgeText = (physSlot.controlTier == TrayProtocol::DisplayControlTier::Tier0BuiltinWmi)
                ? L"Tier 0 WMI" : L"内置屏";
        }
        else if (!item.isSmartMonitor)
        {
            switch (physSlot.controlTier)
            {
            case TrayProtocol::DisplayControlTier::Tier2Ddc: rightBadgeText = L"DDC/CI"; break;
            case TrayProtocol::DisplayControlTier::Tier4AlphaOverlay: rightBadgeText = L"Alpha 遮罩"; break;
            default: rightBadgeText = L"软件调光"; break;
            }
        }
        if (!rightBadgeText.empty())
        {
            Border badge;
            badge.CornerRadius(LiquidGlass::UniformRadius(10.0));
            badge.Padding(Thickness{ 8.0, 3.0, 8.0, 3.0 });
            badge.Background(Ui::Brush(m_palette.Surface));
            badge.BorderThickness(LiquidGlass::UniformThickness(1.0));
            badge.BorderBrush(Ui::Brush(m_palette.Hairline));
            badge.VerticalAlignment(VerticalAlignment::Center);

            TextBlock badgeText;
            badgeText.Text(hstring(rightBadgeText));
            badgeText.FontSize(11.0);
            badgeText.FontWeight(FontWeights::SemiBold());
            badgeText.Foreground(Ui::Brush(m_palette.Ink));
            badgeText.MaxLines(1);
            badgeText.TextTrimming(TextTrimming::CharacterEllipsis);
            badge.Child(badgeText);
            rightBox.Children().Append(badge);
        }

        if (!item.isBuiltin && (count >= 2 || physSlot.isSoftDisconnected))
        {
            Border sdBtn;
            sdBtn.Width(28.0);
            sdBtn.Height(26.0);
            sdBtn.CornerRadius(LiquidGlass::UniformRadius(13.0));
            sdBtn.Background(Ui::Brush(physSlot.isSoftDisconnected ? m_palette.InkCapsuleFill : m_palette.Tile));
            sdBtn.BorderThickness(LiquidGlass::UniformThickness(1.0));
            sdBtn.BorderBrush(Ui::Brush(physSlot.isSoftDisconnected ? m_palette.InkCapsuleFill : m_palette.Hairline));
            sdBtn.VerticalAlignment(VerticalAlignment::Center);

            FontIcon sdIcon;
            sdIcon.FontFamily(LiquidGlass::IconFontFamily());
            sdIcon.Glyph(L"\uE7E8");
            sdIcon.FontSize(12.0);
            sdIcon.Foreground(Ui::Brush(physSlot.isSoftDisconnected ? m_palette.InkCapsuleText : m_palette.Titanium));
            sdIcon.HorizontalAlignment(HorizontalAlignment::Center);
            sdIcon.VerticalAlignment(VerticalAlignment::Center);
            sdIcon.IsHitTestVisible(false);
            sdBtn.Child(sdIcon);

            std::wstring sdTip = physSlot.isSoftDisconnected
                ? L"恢复此屏幕 CCD 输出"
                : L"临时软断开此屏幕（保留布局）";
            Automation::AutomationProperties::SetName(sdBtn, hstring(sdTip));
            ToolTipService::SetToolTip(sdBtn, box_value(hstring(sdTip)));

            auto weakSd = winrt::make_weak(sdBtn);
            bool isDisc = physSlot.isSoftDisconnected;
            BindInteractiveBorder(
                sdBtn,
                m_alive,
                nullptr,
                [this, weakSd, isDisc](bool hovered, bool pressed) {
                    if (auto sdCopy = weakSd.get())
                    {
                        if (!isDisc) sdCopy.Background(Ui::Brush(hovered ? m_palette.TileHover : m_palette.Tile));
                        sdCopy.Opacity(pressed ? 0.75 : 1.0);
                    }
                },
                [this, idx] {
                    m_send(TrayProtocol::Command::ToggleDisplaySoftDisconnect, 100 + idx);
                });
            rightBox.Children().Append(sdBtn);
        }

        Grid::SetColumn(rightBox, 2);
        row.Children().Append(rightBox);

        auto tile = LiquidGlass::CreateAirInnerTile(row, m_palette, Ui::kInnerTileRadius, 8.0, false, false);
        m_displayListPanel.Children().Append(tile);
    }
}

void MainWindow::UpdateSwapButtonVisual()
{
    if (auto it = P1ExtrasMap().find(this); it != P1ExtrasMap().end())
    {
        auto& p1 = it->second;
        if (p1.identifyAllPill)
        {
            p1.identifyAllPill.Background(Ui::Brush(p1.identifyAllHovered ? m_palette.TileHover : m_palette.Tile));
            p1.identifyAllPill.BorderBrush(Ui::Brush(m_palette.Hairline));
            p1.identifyAllPill.Opacity(p1.identifyAllPressed ? 0.80 : 1.0);
        }
        if (p1.identifyAllIcon) p1.identifyAllIcon.Foreground(Ui::Brush(m_palette.Ink));

        bool const calActive = m_state.screenCalibrationActive;
        if (p1.calibratePill)
        {
            p1.calibratePill.Background(Ui::Brush(calActive
                ? m_palette.InkCapsuleFill
                : (p1.calibrateHovered ? m_palette.TileHover : m_palette.Tile)));
            p1.calibratePill.BorderBrush(Ui::Brush(calActive ? m_palette.InkCapsuleFill : m_palette.Hairline));
            p1.calibratePill.Opacity(p1.calibratePressed ? 0.80 : 1.0);
        }
        if (p1.calibrateIcon)
        {
            p1.calibrateIcon.Foreground(Ui::Brush(calActive ? m_palette.InkCapsuleText : m_palette.Ink));
        }
    }
    if (!m_swapButtonBorder || !m_swapButtonIcon)
    {
        return;
    }
    m_swapButtonBorder.Background(Ui::Brush(m_swapHovered ? m_palette.TileHover : m_palette.Tile));
    m_swapButtonBorder.BorderBrush(Ui::Brush(m_palette.Hairline));
    m_swapButtonBorder.Opacity(m_swapPressed ? 0.80 : 1.0);
    m_swapButtonIcon.Foreground(Ui::Brush(m_palette.Ink));
}

void MainWindow::UpdateExitButtonVisual()
{
    if (!m_exitButtonBorder || !m_exitButtonIcon)
    {
        return;
    }
    m_exitButtonBorder.Background(Ui::Brush(m_exitHovered ? m_palette.EmberWash : m_palette.Tile));
    m_exitButtonBorder.BorderBrush(Ui::Brush(m_exitHovered ? Ui::WithAlpha(m_palette.Ember, 0.35) : m_palette.Hairline));
    m_exitButtonIcon.Foreground(Ui::Brush(m_exitHovered ? m_palette.Ember : m_palette.Titanium));
    m_exitButtonBorder.Opacity(m_exitPressed ? 0.72 : 1.0);
}

void MainWindow::OpenSettings()
{
    HidePanel();
    if (OnOpenSettings)
    {
        OnOpenSettings();
    }
}

double MainWindow::ScaleFactor() const
{
    UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
    return dpi == 0 ? 1.0 : static_cast<double>(dpi) / 96.0;
}

double MainWindow::MaxPanelHeightDip() const
{
    double scale = ScaleFactor();
    if (m_panelAnchor)
    {
        int workH = m_panelAnchor->workArea.bottom - m_panelAnchor->workArea.top;
        if (workH > 0)
        {
            double availDip = static_cast<double>(workH) / scale - kPanelMarginDip * 2.0;
            return std::max(260.0, availDip);
        }
    }
    return kDefaultMaxHeightDip;
}

void MainWindow::ResizeToFitContent()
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
        static_cast<float>(m_panelWidthDip),
        std::numeric_limits<float>::infinity()));

    double desiredHeight = std::ceil(static_cast<double>(m_contentStack.DesiredSize().Height));
    double maxHeight = MaxPanelHeightDip();
    double height = std::clamp(desiredHeight, 120.0, maxHeight);

    if (m_scrollViewer)
    {
        bool needsScroll = desiredHeight > maxHeight + 1.0;
        m_scrollViewer.VerticalScrollMode(needsScroll ? ScrollMode::Auto : ScrollMode::Disabled);
    }

    double scale = ScaleFactor();
    int widthPx = static_cast<int>(std::lround(m_panelWidthDip * scale));
    int heightPx = static_cast<int>(std::lround(height * scale));
    // WM_NCCALCSIZE 已使窗口与客户区一致，直接设置外部尺寸。
    auto size = m_appWindow.Size();
    if (size.Width != widthPx || size.Height != heightPx)
    {
        m_appWindow.Resize({ widthPx, heightPx });
    }
    ApplyRoundedRegion(widthPx, heightPx, scale);
}

void MainWindow::ApplyRoundedRegion(int width, int height, double scale)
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

void MainWindow::CapturePanelAnchor()
{
    // 只在打开时用图标选择屏幕；不保存抽屉中图标的临时位置。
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

void MainWindow::PositionPanel()
{
    if (!m_appWindow || !m_panelAnchor) return;
    auto size = m_appWindow.Size();
    int margin = static_cast<int>(std::lround(kPanelMarginDip * ScaleFactor()));
    auto position = PanelPlacement::Place(*m_panelAnchor, size.Width, size.Height, margin);
    auto current = m_appWindow.Position();
    if (current.X != position.x || current.Y != position.y)
    {
        m_appWindow.Move({ position.x, position.y });
    }
}

bool MainWindow::IsVisible() const
{
    return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
}

void MainWindow::ShowPanel()
{
    if (!m_appWindow || !m_window)
    {
        return;
    }

    if (!m_appWindow.IsVisible()) CapturePanelAnchor();
    ApplyState();
    ResizeToFitContent();
    PositionPanel();
    if (!m_appWindow.IsVisible())
    {
        m_appWindow.Show();
    }
    if (m_audioMixerDeck)
    {
        m_audioMixerDeck->SetPanelVisible(true);
    }
    m_window.Activate();
    SetForegroundWindow(m_hwnd);

    // 跨屏时 DPI 会变，显示后再校正一次
    ResizeToFitContent();
    PositionPanel();
    if (DebugNoAutoHide())
    {
        RECT outer{}, client{};
        POINT origin{};
        GetWindowRect(m_hwnd, &outer);
        GetClientRect(m_hwnd, &client);
        ClientToScreen(m_hwnd, &origin);
        Log::Line(L"Panel geometry: position=" + std::to_wstring(outer.left) + L"," + std::to_wstring(outer.top)
            + L" outer=" + std::to_wstring(outer.right - outer.left) + L"x" + std::to_wstring(outer.bottom - outer.top)
            + L" client=" + std::to_wstring(client.right) + L"x" + std::to_wstring(client.bottom)
            + L" inset=" + std::to_wstring(origin.x - outer.left) + L"," + std::to_wstring(origin.y - outer.top));
    }
}

void MainWindow::HidePanel()
{
    if (!m_appWindow)
    {
        return;
    }
    if (m_audioMixerDeck)
    {
        m_audioMixerDeck->SetPanelVisible(false);
    }
    if (m_appWindow.IsVisible())
    {
        m_appWindow.Hide();
        m_lastHidden = std::chrono::steady_clock::now();
    }
}

void MainWindow::TogglePanel()
{
    if (!m_appWindow)
    {
        return;
    }
    if (m_appWindow.IsVisible())
    {
        HidePanel();
        return;
    }
    // 点击托盘图标会先让面板失去激活（从而被隐藏），这一次点击不应再把它打开
    if (std::chrono::steady_clock::now() - m_lastHidden < std::chrono::milliseconds(250))
    {
        return;
    }
    ShowPanel();
}
