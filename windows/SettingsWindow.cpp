#include "pch.h"
#include "SettingsWindow.h"

#include <algorithm>
#include <cmath>
#include <commdlg.h>
#include <filesystem>
#include <future>
#include <microsoft.ui.xaml.window.h>
#include <shellapi.h>
#include <sstream>
#include <thread>

#include <winrt/Windows.ApplicationModel.DataTransfer.h>

#include "Adb.h"
#include "AppLogger.h"
#include "BleProtocol.h"
#include "ClipboardAndFileSync.h"
#include "LanScanner.h"
#include "Log.h"
#include "Startup.h"
#include "Util.h"
#include "Version.h"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::ApplicationModel::DataTransfer::DataPackageOperation;
using winrt::Windows::ApplicationModel::DataTransfer::StandardDataFormats;
using winrt::Windows::UI::Text::FontWeights;

namespace
{
    // 严格隔离 wingdi.h 的 Rectangle / Ellipse 宏与全局函数，严禁 using namespace Shapes！
    using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;
    using XamlRectangle = winrt::Microsoft::UI::Xaml::Shapes::Rectangle;

    constexpr double kWindowWidthDip = 780.0;
    constexpr double kWindowHeightDip = 600.0;
    constexpr double kTitleBarHeightDip = 32.0;
    constexpr double kSidebarWidthDip = 268.0;

    FontFamily MonospaceFontFamily()
    {
        return FontFamily(L"Cascadia Mono, Consolas, Courier New");
    }

    ScreenIpBinding::BindableProfile ToBindable(Config::MonitorProfile const& src)
    {
        ScreenIpBinding::BindableProfile out;
        out.id = src.id;
        out.name = src.name;
        out.linkedDisplayKey = src.linkedDisplayKey;
        out.adbEnabled = src.adbEnabled;
        out.adbAddress = Util::WideToUtf8(src.adbAddress);
        out.bleEnabled = src.bleEnabled;
        out.bleDeviceId = src.bleDeviceId;
        out.bleToken = src.bleToken;
        out.bleAddress = src.bleAddress;
        return out;
    }

    Config::MonitorProfile FromBindable(ScreenIpBinding::BindableProfile const& src)
    {
        Config::MonitorProfile out;
        out.id = src.id;
        out.name = src.name;
        out.linkedDisplayKey = src.linkedDisplayKey;
        out.adbEnabled = src.adbEnabled;
        out.adbAddress = Util::Utf8ToWide(src.adbAddress);
        out.bleEnabled = src.bleEnabled;
        out.bleDeviceId = src.bleDeviceId;
        out.bleToken = src.bleToken;
        out.bleAddress = src.bleAddress;
        return out;
    }

    std::vector<SystemDisplay::MonitorIdentityEntry> BuildIdentityEntries(
        std::vector<ScreenIpBinding::BindableProfile> const& profiles)
    {
        std::vector<SystemDisplay::MonitorIdentityEntry> entries;
        entries.reserve(profiles.size());
        for (auto const& p : profiles)
        {
            SystemDisplay::MonitorIdentityEntry e;
            e.monitorId = p.id;
            e.name = p.name;
            e.linkedDisplayKey = !p.linkedDisplayKey.empty()
                ? p.linkedDisplayKey
                : (p.isAutoSoftDisconnected
                    ? (L"__soft_disconnected__:" + Util::Utf8ToWide(p.id))
                    : std::wstring{});
            e.isOnline = true;
            entries.push_back(std::move(e));
        }
        return entries;
    }

    Border CreateHairline(UiPalette const& p, Thickness margin = Thickness{ 0.0, 10.0, 0.0, 10.0 })
    {
        Border line;
        line.Height(1.0);
        line.HorizontalAlignment(HorizontalAlignment::Stretch);
        line.Background(Ui::Brush(p.Hairline));
        line.Margin(margin);
        return line;
    }

    // 覆写 WinUI TextBox 全部默认蓝色焦点/悬停资源为单色 Ink / Tile 体系
    void StyleAirTextBox(TextBox const& box, UiPalette const& p, bool monospace = false)
    {
        if (!box)
        {
            return;
        }
        box.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        box.BorderThickness(LiquidGlass::UniformThickness(1.0));
        box.Padding(Thickness{ 11.0, 7.0, 11.0, 7.0 });
        box.FontSize(monospace ? 13.0 : 13.5);
        if (monospace)
        {
            box.FontFamily(MonospaceFontFamily());
        }
        box.Background(Ui::Brush(p.Tile));
        box.Foreground(Ui::Brush(p.Ink));
        box.BorderBrush(Ui::Brush(p.Hairline));

        auto res = box.Resources();
        res.Insert(box_value(L"TextControlBackground"), Ui::Brush(p.Tile));
        res.Insert(box_value(L"TextControlBackgroundPointerOver"), Ui::Brush(p.TileHover));
        res.Insert(box_value(L"TextControlBackgroundFocused"), Ui::Brush(p.Tile));
        res.Insert(box_value(L"TextControlBorderBrush"), Ui::Brush(p.Hairline));
        res.Insert(box_value(L"TextControlBorderBrushPointerOver"), Ui::Brush(Ui::WithAlpha(p.Ink, 0.28)));
        res.Insert(box_value(L"TextControlBorderBrushFocused"), Ui::Brush(p.Ink));
        res.Insert(box_value(L"TextControlForeground"), Ui::Brush(p.Ink));
        res.Insert(box_value(L"TextControlForegroundPointerOver"), Ui::Brush(p.Ink));
        res.Insert(box_value(L"TextControlForegroundFocused"), Ui::Brush(p.Ink));
        res.Insert(box_value(L"TextControlPlaceholderForeground"), Ui::Brush(p.Titanium2));
        res.Insert(box_value(L"TextControlPlaceholderForegroundPointerOver"), Ui::Brush(p.Titanium2));
        res.Insert(box_value(L"TextControlPlaceholderForegroundFocused"), Ui::Brush(p.Titanium2));
        res.Insert(box_value(L"TextControlSelectionHighlightColor"), Ui::Brush(Ui::WithAlpha(p.Ink, 0.22)));
    }

    Border CreateMainDisplayBadge(UiPalette const& p)
    {
        Border badge;
        badge.CornerRadius(LiquidGlass::UniformRadius(9.0));
        badge.Padding(Thickness{ 7.0, 1.5, 7.0, 2.0 });
        badge.Background(Ui::Brush(p.InkCapsuleFill));
        badge.VerticalAlignment(VerticalAlignment::Center);

        TextBlock txt;
        txt.Text(L"主屏");
        txt.FontSize(11.0);
        txt.FontWeight(FontWeights::SemiBold());
        txt.Foreground(Ui::Brush(p.InkCapsuleText));
        badge.Child(txt);
        return badge;
    }

    Border CreateCompactTagPill(std::wstring const& text, UiPalette const& p)
    {
        Border badge;
        badge.CornerRadius(LiquidGlass::UniformRadius(9.0));
        badge.Padding(Thickness{ 8.0, 2.0, 8.0, 2.0 });
        badge.Background(Ui::Brush(p.Surface));
        badge.BorderThickness(LiquidGlass::UniformThickness(0.75));
        badge.BorderBrush(Ui::Brush(p.Hairline));
        badge.VerticalAlignment(VerticalAlignment::Center);

        TextBlock txt;
        txt.Text(hstring(text));
        txt.FontSize(11.5);
        txt.FontWeight(FontWeights::Medium());
        txt.Foreground(Ui::Brush(p.Titanium));
        badge.Child(txt);
        return badge;
    }

    Border CreateJadeTagPill(std::wstring const& text, UiPalette const& p)
    {
        Border badge;
        badge.CornerRadius(LiquidGlass::UniformRadius(9.0));
        badge.Padding(Thickness{ 8.0, 2.0, 8.0, 2.0 });
        badge.Background(Ui::Brush(p.JadeWash));
        badge.BorderThickness(LiquidGlass::UniformThickness(0.75));
        badge.BorderBrush(Ui::Brush(Ui::WithAlpha(p.Jade, 0.28)));
        badge.VerticalAlignment(VerticalAlignment::Center);

        TextBlock txt;
        txt.Text(hstring(text));
        txt.FontSize(11.5);
        txt.FontWeight(FontWeights::SemiBold());
        txt.Foreground(Ui::Brush(p.Jade));
        badge.Child(txt);
        return badge;
    }

    // 2×3 精密拖拽握点（与 macOS DragGripDots 1:1 视觉一致）
    StackPanel CreateDragGripDots(winrt::Windows::UI::Color const& color)
    {
        StackPanel hStack;
        hStack.Orientation(Orientation::Horizontal);
        hStack.Spacing(2.0);
        hStack.VerticalAlignment(VerticalAlignment::Center);
        hStack.Opacity(0.78);
        hStack.IsHitTestVisible(false);

        auto brush = Ui::Brush(color);
        for (int col = 0; col < 2; ++col)
        {
            StackPanel vStack;
            vStack.Orientation(Orientation::Vertical);
            vStack.Spacing(2.0);
            for (int row = 0; row < 3; ++row)
            {
                XamlEllipse dot;
                dot.Width(2.2);
                dot.Height(2.2);
                dot.Fill(brush);
                vStack.Children().Append(dot);
            }
            hStack.Children().Append(vStack);
        }
        return hStack;
    }

    enum class IpPillTone
    {
        Connected,
        Failed,
        Neutral,
    };

    // 屏幕 IP 胶囊（可拖拽 + 可选右侧 × 解绑按钮 + 可选点选回调）
    Border CreateScreenIpPill(
        std::wstring const& ipText,
        IpPillTone tone,
        UiPalette const& p,
        std::function<void()> onUnlink,
        std::function<void()> onClick)
    {
        winrt::Windows::UI::Color fg{};
        winrt::Windows::UI::Color bg{};
        winrt::Windows::UI::Color border{};

        switch (tone)
        {
        case IpPillTone::Connected:
            fg = p.Jade;
            bg = p.JadeWash;
            border = Ui::WithAlpha(p.Jade, 0.28);
            break;
        case IpPillTone::Failed:
            fg = p.Ember;
            bg = p.EmberWash;
            border = Ui::WithAlpha(p.Ember, 0.28);
            break;
        case IpPillTone::Neutral:
            fg = p.Titanium;
            bg = p.Tile;
            border = p.Hairline;
            break;
        }

        double pillRadius = Ui::ConcentricRadius(Ui::kInnerTileRadius, 4.0);
        Border pill;
        pill.CornerRadius(LiquidGlass::UniformRadius(pillRadius));
        pill.Padding(Thickness{ 8.0, 4.0, 6.0, 4.0 });
        pill.Background(Ui::Brush(bg));
        pill.BorderThickness(LiquidGlass::UniformThickness(0.75));
        pill.BorderBrush(Ui::Brush(border));
        pill.HorizontalAlignment(HorizontalAlignment::Stretch);
        pill.CanDrag(true);

        Grid row;
        row.ColumnSpacing(6.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);
        row.ColumnDefinitions().Append(c2);

        auto grip = CreateDragGripDots(tone == IpPillTone::Neutral ? p.Titanium : fg);
        Grid::SetColumn(grip, 0);
        row.Children().Append(grip);

        TextBlock ipLabel;
        ipLabel.Text(hstring(ipText));
        ipLabel.FontFamily(MonospaceFontFamily());
        ipLabel.FontSize(12.0);
        ipLabel.FontWeight(FontWeights::SemiBold());
        ipLabel.Foreground(Ui::Brush(fg));
        ipLabel.MaxLines(1);
        ipLabel.TextTrimming(TextTrimming::CharacterEllipsis);
        ipLabel.VerticalAlignment(VerticalAlignment::Center);
        ipLabel.IsHitTestVisible(false);
        Grid::SetColumn(ipLabel, 1);
        row.Children().Append(ipLabel);

        if (onUnlink)
        {
            Border closeBtn;
            closeBtn.Width(20.0);
            closeBtn.Height(20.0);
            closeBtn.CornerRadius(LiquidGlass::UniformRadius(10.0));
            closeBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            closeBtn.VerticalAlignment(VerticalAlignment::Center);
            ToolTipService::SetToolTip(closeBtn, box_value(L"解除该屏幕的 IP 绑定并移入待分配池"));
            Automation::AutomationProperties::SetName(closeBtn, L"解绑 IP");

            FontIcon xIcon;
            xIcon.FontFamily(LiquidGlass::IconFontFamily());
            xIcon.Glyph(L"\uE711");
            xIcon.FontSize(9.0);
            xIcon.Foreground(Ui::Brush(tone == IpPillTone::Neutral ? p.Titanium : fg));
            xIcon.HorizontalAlignment(HorizontalAlignment::Center);
            xIcon.VerticalAlignment(VerticalAlignment::Center);
            xIcon.IsHitTestVisible(false);
            closeBtn.Child(xIcon);

            auto hoverBg = Ui::WithAlpha(p.Ink, p.IsDark ? 0.18 : 0.09);
            auto weakClose = winrt::make_weak(closeBtn);
            closeBtn.PointerEntered([weakClose, hoverBg](auto const&, auto const&) {
                if (auto s = weakClose.get()) s.Background(Ui::Brush(hoverBg));
            });
            closeBtn.PointerExited([weakClose](auto const&, auto const&) {
                if (auto s = weakClose.get()) s.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            });
            closeBtn.Tapped([onUnlink = std::move(onUnlink)](auto const&, TappedRoutedEventArgs const& args) {
                args.Handled(true);
                onUnlink();
            });
            Grid::SetColumn(closeBtn, 2);
            row.Children().Append(closeBtn);
        }

        pill.Child(row);

        if (onClick)
        {
            auto hoverBg = p.TileHover;
            auto normalBg = bg;
            auto weakPill = winrt::make_weak(pill);
            pill.PointerEntered([weakPill, hoverBg](auto const&, auto const&) {
                if (auto s = weakPill.get()) s.Background(Ui::Brush(hoverBg));
            });
            pill.PointerExited([weakPill, normalBg](auto const&, auto const&) {
                if (auto s = weakPill.get()) s.Background(Ui::Brush(normalBg));
            });
            pill.Tapped([onClick = std::move(onClick)](auto const&, TappedRoutedEventArgs const& args) {
                args.Handled(true);
                onClick();
            });
        }

        return pill;
    }

    // 醒目 / 告警配色胶囊（用于删除离线配置等高危动作）
    Border CreateEmberCapsuleButton(
        std::wstring const& label,
        UiPalette const& p,
        std::function<void()> onClick,
        double height = 30.0)
    {
        Border btn;
        btn.Height(height);
        btn.CornerRadius(LiquidGlass::UniformRadius(height * 0.5));
        btn.Padding(Thickness{ 14.0, 0.0, 14.0, 0.0 });
        btn.Background(Ui::Brush(p.EmberWash));
        btn.BorderThickness(LiquidGlass::UniformThickness(0.75));
        btn.BorderBrush(Ui::Brush(Ui::WithAlpha(p.Ember, 0.30)));
        btn.VerticalAlignment(VerticalAlignment::Center);

        TextBlock txt;
        txt.Text(hstring(label));
        txt.FontSize(12.5);
        txt.FontWeight(FontWeights::SemiBold());
        txt.Foreground(Ui::Brush(p.Ember));
        txt.VerticalAlignment(VerticalAlignment::Center);
        txt.IsHitTestVisible(false);
        btn.Child(txt);

        auto weakBtn = winrt::make_weak(btn);
        auto normalBg = p.EmberWash;
        auto hoverBg = Ui::WithAlpha(p.Ember, p.IsDark ? 0.24 : 0.16);
        btn.PointerEntered([weakBtn, hoverBg](auto const&, auto const&) {
            if (auto s = weakBtn.get()) s.Background(Ui::Brush(hoverBg));
        });
        btn.PointerExited([weakBtn, normalBg](auto const&, auto const&) {
            if (auto s = weakBtn.get()) s.Background(Ui::Brush(normalBg));
        });
        btn.Tapped([onClick = std::move(onClick)](auto const&, TappedRoutedEventArgs const& args) {
            args.Handled(true);
            if (onClick) onClick();
        });
        return btn;
    }

    int MediaTargetModeToSegmentIndex(Hotkeys::ControlTargetMode mode) noexcept
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::CursorScreen: return 0;
        case Hotkeys::ControlTargetMode::SelectedMonitor: return 1;
        case Hotkeys::ControlTargetMode::AllOnline: return 2;
        case Hotkeys::ControlTargetMode::FixedMonitor: return 1;
        }
        return 0;
    }

    Hotkeys::ControlTargetMode SegmentIndexToMediaTargetMode(int idx) noexcept
    {
        switch (idx)
        {
        case 0: return Hotkeys::ControlTargetMode::CursorScreen;
        case 1: return Hotkeys::ControlTargetMode::SelectedMonitor;
        case 2: return Hotkeys::ControlTargetMode::AllOnline;
        default: return Hotkeys::ControlTargetMode::CursorScreen;
        }
    }

    std::wstring MediaTargetModeDescription(Hotkeys::ControlTargetMode mode)
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::CursorScreen:
            return L"按鼠标所在物理屏幕自动控制对应外接显示器（内置屏自动放行系统音量）";
        case Hotkeys::ControlTargetMode::SelectedMonitor:
            return L"始终控制主面板当前选中的显示器";
        case Hotkeys::ControlTargetMode::AllOnline:
            return L"同步调节所有已连接的红米显示器";
        case Hotkeys::ControlTargetMode::FixedMonitor:
            return L"控制指定显示器";
        }
        return {};
    }

    int InputTargetModeToSegmentIndex(Hotkeys::ControlTargetMode mode) noexcept
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::AllOnline: return 0;
        case Hotkeys::ControlTargetMode::CursorScreen: return 1;
        case Hotkeys::ControlTargetMode::SelectedMonitor: return 2;
        case Hotkeys::ControlTargetMode::FixedMonitor: return 2;
        }
        return 0;
    }

    Hotkeys::ControlTargetMode SegmentIndexToInputTargetMode(int idx) noexcept
    {
        switch (idx)
        {
        case 0: return Hotkeys::ControlTargetMode::AllOnline;
        case 1: return Hotkeys::ControlTargetMode::CursorScreen;
        case 2: return Hotkeys::ControlTargetMode::SelectedMonitor;
        default: return Hotkeys::ControlTargetMode::AllOnline;
        }
    }

    std::wstring InputTargetModeDescription(Hotkeys::ControlTargetMode mode)
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::AllOnline:
            return L"一键将所有已连接红米显示器联动切换至同一信号源（软 KVM）";
        case Hotkeys::ControlTargetMode::CursorScreen:
            return L"切换鼠标所在物理屏幕对应的显示器，内置屏自动回退当前选中";
        case Hotkeys::ControlTargetMode::SelectedMonitor:
            return L"仅切换主面板当前选中的显示器信号源";
        case Hotkeys::ControlTargetMode::FixedMonitor:
            return L"切换指定显示器信号源";
        }
        return {};
    }

    std::wstring TruncateReleaseNotes(std::string const& notesUtf8)
    {
        std::wstring wide = Util::Trim(Util::Utf8ToWide(notesUtf8));
        if (wide.empty()) return {};
        // 压缩多余换行并截断到合理展示长度
        std::wstring out;
        out.reserve(std::min<size_t>(wide.size(), 180));
        bool lastSpace = false;
        for (wchar_t ch : wide)
        {
            if (ch == L'\r' || ch == L'\n' || ch == L'\t')
            {
                if (!lastSpace && !out.empty())
                {
                    out.push_back(L' ');
                    lastSpace = true;
                }
            }
            else if (ch == L'#' || ch == L'*')
            {
                continue;
            }
            else
            {
                out.push_back(ch);
                lastSpace = (ch == L' ');
            }
            if (out.size() >= 150)
            {
                out += L"…";
                break;
            }
        }
        return Util::Trim(out);
    }

    void OpenUrlInBrowser(std::string_view urlUtf8)
    {
        if (urlUtf8.empty()) return;
        std::wstring wide = Util::Utf8ToWide(urlUtf8);
        ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    std::atomic<SettingsWindow*> g_activeHotkeyRecorder{ nullptr };
} // namespace

SettingsWindow::SettingsWindow()
{
    m_dispatcher = DispatcherQueue::GetForCurrentThread();
    m_window = Window();
    m_window.ExtendsContentIntoTitleBar(true);
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    m_window.Title(L"MiDisplay — 显示器设置");
    m_appWindow = m_window.AppWindow();
    m_appWindow.Title(L"MiDisplay — 显示器设置");

    if (auto presenter = m_appWindow.Presenter().try_as<OverlappedPresenter>())
    {
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(true);
    }

    // Win11 圆角窗口外观
    DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    m_appWindow.Closing([this](auto const&, AppWindowClosingEventArgs const& args) {
        args.Cancel(true);
        Hide();
    });

    m_window.Activated([this](auto const&, WindowActivatedEventArgs const& args) {
        if (args.WindowActivationState() == WindowActivationState::Deactivated)
        {
            CancelHotkeyRecording();
        }
    });

    m_palette = Ui::Palette(!Ui::SystemUsesLightTheme());
    BuildUi();
    ApplyTheme();

    m_root.ActualThemeChanged([this](auto const&, auto const&) {
        ApplyTheme();
    });

    m_root.Loaded([this](auto const&, auto const&) {
        ConfigureWindowSize(false);
        if (auto xamlRoot = m_root.XamlRoot())
        {
            xamlRoot.Changed([this](auto const&, auto const&) {
                ConfigureWindowSize(false);
            });
        }
    });
}

SettingsWindow::~SettingsWindow()
{
    m_alive->store(false);
    if (m_updateCancelFlag)
    {
        m_updateCancelFlag->store(true);
    }
    CancelHotkeyRecording();
    UninstallRecordingKeyboardHook();
    StopBleDiscovery();
}

void SettingsWindow::BuildUi()
{
    m_root = Grid();
    m_root.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_root.VerticalAlignment(VerticalAlignment::Stretch);

    RowDefinition rDrag;   rDrag.Height(GridLength{ kTitleBarHeightDip, GridUnitType::Pixel });
    RowDefinition rHeader; rHeader.Height(GridLength{ 0.0, GridUnitType::Auto });
    RowDefinition rBody;   rBody.Height(GridLength{ 1.0, GridUnitType::Star });
    m_root.RowDefinitions().Append(rDrag);
    m_root.RowDefinitions().Append(rHeader);
    m_root.RowDefinitions().Append(rBody);

    // Level 0 · Air 微光画布覆盖全窗口（穿透沉浸标题栏）
    m_backdrop = LiquidGlass::CreateAirBackdrop(m_palette, false);
    Grid::SetRow(m_backdrop, 0);
    Grid::SetRowSpan(m_backdrop, 3);
    m_root.Children().Append(m_backdrop);

    // 顶部可拖拽沉浸标题栏热区（系统关闭/最小化按钮自动悬浮于右上角）
    m_dragRegion = Grid();
    m_dragRegion.Height(kTitleBarHeightDip);
    m_dragRegion.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_dragRegion.VerticalAlignment(VerticalAlignment::Top);
    m_dragRegion.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    Grid::SetRow(m_dragRegion, 0);
    m_root.Children().Append(m_dragRegion);

    // Level 2 · 顶部悬浮玻璃导航栏（透明底、无硬分割线）
    Grid topHeaderBar;
    topHeaderBar.Padding(Thickness{ 20.0, 2.0, 20.0, 14.0 });
    topHeaderBar.ColumnSpacing(12.0);
    ColumnDefinition hCol0; hCol0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition hCol1; hCol1.Width(GridLength{ 0.0, GridUnitType::Auto });
    topHeaderBar.ColumnDefinitions().Append(hCol0);
    topHeaderBar.ColumnDefinitions().Append(hCol1);

    m_headerTitle = TextBlock();
    m_headerTitle.Text(L"显示器设置");
    m_headerTitle.FontSize(22.0);
    m_headerTitle.FontWeight(FontWeights::Bold());
    m_headerTitle.Foreground(Ui::Brush(m_palette.Ink));
    m_headerTitle.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_headerTitle, 0);
    topHeaderBar.Children().Append(m_headerTitle);

    StackPanel topRightControls;
    topRightControls.Orientation(Orientation::Horizontal);
    topRightControls.Spacing(10.0);
    topRightControls.VerticalAlignment(VerticalAlignment::Center);

    m_paneSegment = LiquidGlass::SegmentedCapsule(m_palette, 36.0, true);
    m_paneSegment.Root().Width(324.0);
    m_paneSegment.SetLabels({ L"显示器", L"双机协同", L"通用与快捷键" }, 0);
    m_paneSegment.OnSelectionChanged([this](int idx) {
        if (idx == 0) SwitchPane(Pane::Monitors);
        else if (idx == 1) SwitchPane(Pane::Synergy);
        else SwitchPane(Pane::General);
    });
    topRightControls.Children().Append(m_paneSegment.Root());

    m_contextActionHost = Grid();
    m_contextActionHost.VerticalAlignment(VerticalAlignment::Center);
    topRightControls.Children().Append(m_contextActionHost);

    Grid::SetColumn(topRightControls, 1);
    topHeaderBar.Children().Append(topRightControls);

    Grid::SetRow(topHeaderBar, 1);
    m_root.Children().Append(topHeaderBar);

    // 页签 1：显示器双栏宿主（左栏 268 DIP + 间距 16 DIP + 右栏 * 自适应滚动）
    m_monitorsPaneHost = Grid();
    m_monitorsPaneHost.Padding(Thickness{ 20.0, 0.0, 20.0, 18.0 });
    m_monitorsPaneHost.ColumnSpacing(16.0);
    ColumnDefinition mCol0; mCol0.Width(GridLength{ kSidebarWidthDip, GridUnitType::Pixel });
    ColumnDefinition mCol1; mCol1.Width(GridLength{ 1.0, GridUnitType::Star });
    m_monitorsPaneHost.ColumnDefinitions().Append(mCol0);
    m_monitorsPaneHost.ColumnDefinitions().Append(mCol1);

    m_sidebarCardHost = Grid();
    m_sidebarCardHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_sidebarCardHost.VerticalAlignment(VerticalAlignment::Stretch);
    Grid::SetColumn(m_sidebarCardHost, 0);
    m_monitorsPaneHost.Children().Append(m_sidebarCardHost);

    ScrollViewer detailScroll;
    detailScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    detailScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    m_detailStack = StackPanel();
    m_detailStack.Spacing(12.0);
    m_detailStack.Padding(Thickness{ 0.0, 0.0, 2.0, 6.0 });
    detailScroll.Content(m_detailStack);
    Grid::SetColumn(detailScroll, 1);
    m_monitorsPaneHost.Children().Append(detailScroll);

    Grid::SetRow(m_monitorsPaneHost, 2);
    m_root.Children().Append(m_monitorsPaneHost);

    // 页签 2：双机协同滚动宿主
    m_synergyPaneHost = ScrollViewer();
    m_synergyPaneHost.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    m_synergyPaneHost.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    m_synergyPaneHost.Visibility(Visibility::Collapsed);

    m_synergyStack = StackPanel();
    m_synergyStack.Spacing(14.0);
    m_synergyStack.Padding(Thickness{ 20.0, 0.0, 20.0, 24.0 });
    m_synergyPaneHost.Content(m_synergyStack);

    Grid::SetRow(m_synergyPaneHost, 2);
    m_root.Children().Append(m_synergyPaneHost);

    // 页签 3：通用与快捷键滚动宿主
    m_generalPaneHost = ScrollViewer();
    m_generalPaneHost.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    m_generalPaneHost.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    m_generalPaneHost.Visibility(Visibility::Collapsed);

    m_generalStack = StackPanel();
    m_generalStack.Spacing(14.0);
    m_generalStack.Padding(Thickness{ 20.0, 0.0, 20.0, 24.0 });
    m_generalPaneHost.Content(m_generalStack);

    Grid::SetRow(m_generalPaneHost, 2);
    m_root.Children().Append(m_generalPaneHost);

    // 根键盘拦截：优先处理快捷键录制，其次处理 Esc 关闭
    m_root.PreviewKeyDown([this](auto const&, KeyRoutedEventArgs const& args) {
        if (m_recordingAction.has_value())
        {
            if (HandleHotkeyRecordingKeyDown(args))
            {
                return;
            }
        }
        if (args.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            Hide();
            args.Handled(true);
        }
    });

    m_window.Content(m_root);
    m_window.SetTitleBar(m_dragRegion);

    RebuildTopContextButton();
    RebuildSynergyPane();
    RebuildGeneralPane();
}

void SettingsWindow::ApplyTitleBarTheme()
{
    if (!m_appWindow || !AppWindowTitleBar::IsCustomizationSupported())
    {
        return;
    }
    auto titleBar = m_appWindow.TitleBar();
    titleBar.ExtendsContentIntoTitleBar(true);
    titleBar.ButtonBackgroundColor(Ui::Rgba(0, 0, 0, 0));
    titleBar.ButtonInactiveBackgroundColor(Ui::Rgba(0, 0, 0, 0));
    titleBar.ButtonForegroundColor(m_palette.Ink);
    titleBar.ButtonInactiveForegroundColor(m_palette.Titanium);
    titleBar.ButtonHoverBackgroundColor(Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.10 : 0.06));
    titleBar.ButtonHoverForegroundColor(m_palette.Ink);
    titleBar.ButtonPressedBackgroundColor(Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.16 : 0.11));
    titleBar.ButtonPressedForegroundColor(m_palette.Ink);
}

void SettingsWindow::ApplyTheme()
{
    if (!m_root)
    {
        return;
    }

    auto const theme = m_root.ActualTheme();
    bool const dark = (theme == ElementTheme::Default)
        ? !Ui::SystemUsesLightTheme()
        : (theme == ElementTheme::Dark);

    BOOL dwmDark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dwmDark, sizeof(dwmDark));

    m_palette = Ui::Palette(dark);
    ApplyTitleBarTheme();

    LiquidGlass::ApplyAirBackdrop(m_backdrop, m_palette, false);
    if (m_headerTitle)
    {
        m_headerTitle.Foreground(Ui::Brush(m_palette.Ink));
    }
    m_paneSegment.ApplyPalette(m_palette);
    RebuildTopContextButton();
    RebuildMonitorsPane();
    m_lastSynergySig.clear();
    RebuildSynergyPane();
    RebuildGeneralPane();
}

void SettingsWindow::ConfigureWindowSize(bool center)
{
    if (!m_appWindow || !m_hwnd)
    {
        return;
    }
    double scale = static_cast<double>(GetDpiForWindow(m_hwnd)) / 96.0;
    if (scale <= 0.0) scale = 1.0;

    double wDip = kWindowWidthDip;
    double hDip = kWindowHeightDip;

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (GetMonitorInfoW(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
    {
        double maxW = static_cast<double>(monitor.rcWork.right - monitor.rcWork.left) / scale - 32.0;
        double maxH = static_cast<double>(monitor.rcWork.bottom - monitor.rcWork.top) / scale - 32.0;
        if (maxW >= 620.0) wDip = std::min(wDip, maxW);
        if (maxH >= 480.0) hDip = std::min(hDip, maxH);
    }

    m_appWindow.ResizeClient({
        static_cast<int>(std::ceil(wDip * scale)),
        static_cast<int>(std::ceil(hDip * scale))
    });

    if (center)
    {
        CenterOnScreen();
    }
}

void SettingsWindow::CenterOnScreen()
{
    if (!m_appWindow) return;
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &info)) return;
    auto size = m_appWindow.Size();
    int x = info.rcWork.left + (info.rcWork.right - info.rcWork.left - size.Width) / 2;
    int y = info.rcWork.top + (info.rcWork.bottom - info.rcWork.top - size.Height) / 2;
    m_appWindow.Move({ x, y });
}

void SettingsWindow::SwitchPane(Pane pane)
{
    if (m_activePane == pane)
    {
        return;
    }
    if (m_activePane == Pane::Monitors)
    {
        CommitPendingEdits();
    }
    CancelHotkeyRecording();
    if (pane != Pane::Monitors)
    {
        StopBleDiscovery();
    }

    m_activePane = pane;
    wchar_t const* headerText = L"显示器设置";
    wchar_t const* winTitle = L"MiDisplay — 显示器设置";
    int segIdx = 0;
    if (pane == Pane::Synergy)
    {
        headerText = L"双机协同";
        winTitle = L"MiDisplay — 双机协同";
        segIdx = 1;
    }
    else if (pane == Pane::General)
    {
        headerText = L"通用与快捷键";
        winTitle = L"MiDisplay — 通用与快捷键";
        segIdx = 2;
    }
    if (m_headerTitle)
    {
        m_headerTitle.Text(headerText);
    }
    if (m_window)
    {
        m_window.Title(winTitle);
    }
    if (m_appWindow)
    {
        m_appWindow.Title(winTitle);
    }
    m_paneSegment.SetSelectedIndex(segIdx, false);
    if (m_monitorsPaneHost)
    {
        m_monitorsPaneHost.Visibility(pane == Pane::Monitors ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_synergyPaneHost)
    {
        m_synergyPaneHost.Visibility(pane == Pane::Synergy ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_generalPaneHost)
    {
        m_generalPaneHost.Visibility(pane == Pane::General ? Visibility::Visible : Visibility::Collapsed);
    }
    if (pane == Pane::Synergy)
    {
        m_lastSynergySig.clear();
        RebuildSynergyPane();
    }
    else if (pane == Pane::General)
    {
        if (ComputeUnionSupportedInputsMask() != m_lastRenderedHotkeyInputsMask)
        {
            RebuildGeneralPane();
        }
        SyncGeneralControlsFromConfig();
        RefreshLogSizeLabel();
    }
    RebuildTopContextButton();
}

void SettingsWindow::RebuildTopContextButton()
{
    if (!m_contextActionHost) return;
    m_contextActionHost.Children().Clear();

    if (m_activePane == Pane::Monitors)
    {
        auto btn = LiquidGlass::CreateGlassCircleButton(
            L"\uE72C",
            m_lanScanning ? L"正在扫描局域网 IP…" : L"刷新屏幕拓扑并扫描局域网 IP",
            m_palette,
            [this] {
                if (m_lanScanning) return;
                ReloadMonitorsAndDisplays();
                StartLanScan();
            },
            36.0,
            m_lanScanning);
        m_contextActionHost.Children().Append(btn);
    }
    else
    {
        bool checking = (m_updateStage == UpdateStage::Checking);
        auto btn = LiquidGlass::CreateGlassCircleButton(
            L"\uE896",
            checking ? L"正在检查更新…" : L"检查软件更新",
            m_palette,
            [this] {
                StartCheckForUpdates();
            },
            36.0,
            checking);
        m_contextActionHost.Children().Append(btn);
    }
}

void SettingsWindow::Show()
{
    bool wasHidden = !m_appWindow.IsVisible();
    if (wasHidden)
    {
        ReloadMonitorsAndDisplays();
        if (ComputeUnionSupportedInputsMask() != m_lastRenderedHotkeyInputsMask)
        {
            RebuildGeneralPane();
        }
        SyncGeneralControlsFromConfig();
        RefreshLogSizeLabel();
        if (m_activePane == Pane::Synergy && BuildSynergySignature() != m_lastSynergySig)
        {
            RebuildSynergyPane();
        }
        ConfigureWindowSize(true);
    }
    else
    {
        if (ComputeUnionSupportedInputsMask() != m_lastRenderedHotkeyInputsMask)
        {
            RebuildGeneralPane();
        }
        if (m_activePane == Pane::Synergy && BuildSynergySignature() != m_lastSynergySig)
        {
            RebuildSynergyPane();
        }
        SyncGeneralControlsFromConfig();
        RefreshLogSizeLabel();
    }

    m_appWindow.Show();
    m_window.Activate();
    SetForegroundWindow(m_hwnd);
    ConfigureWindowSize(false);

    // 首次打开且尚未配好显示器（或从未自动扫过）时自动扫描局域网 IP
    bool hasConfiguredTransport = false;
    for (auto const& p : m_bindableProfiles)
    {
        if (p.HasValidAdb() || p.HasValidBle())
        {
            hasConfiguredTransport = true;
            break;
        }
    }
    if (!hasConfiguredTransport || !m_hasAutoScanned)
    {
        m_hasAutoScanned = true;
        StartLanScan();
    }
}

void SettingsWindow::Hide()
{
    CommitPendingEdits();
    CancelHotkeyRecording();
    UninstallRecordingKeyboardHook();
    StopBleDiscovery();
    if (m_appWindow)
    {
        m_appWindow.Hide();
    }
}

void SettingsWindow::ApplySnapshot(TrayProtocol::Snapshot const& state)
{
    bool authRepairStateChanged = m_hasSnapshot && (
        m_snapshot.bleAuthFailed != state.bleAuthFailed ||
        m_snapshot.bleRepairing != state.bleRepairing ||
        m_snapshot.canRepairBleViaAdb != state.canRepairBleViaAdb ||
        std::wstring_view(m_snapshot.bleRepairMessage) != std::wstring_view(state.bleRepairMessage));

    bool softDisconnectChanged = false;
    if (m_hasSnapshot)
    {
        if (m_snapshot.monitorCount != state.monitorCount)
        {
            softDisconnectChanged = true;
        }
        else
        {
            int count = std::clamp(state.monitorCount, 0, TrayProtocol::MaxMonitors);
            for (int i = 0; i < count; ++i)
            {
                if (m_snapshot.monitors[i].isAutoSoftDisconnected != state.monitors[i].isAutoSoftDisconnected)
                {
                    softDisconnectChanged = true;
                    break;
                }
            }
        }
    }

    m_snapshot = state;
    m_hasSnapshot = true;

    for (auto& prof : m_bindableProfiles)
    {
        bool autoDisc = false;
        if (auto snapIdxOpt = FindSnapshotMonitorIndexById(prof.id))
        {
            if (*snapIdxOpt >= 0 && *snapIdxOpt < m_snapshot.monitorCount)
            {
                autoDisc = m_snapshot.monitors[*snapIdxOpt].isAutoSoftDisconnected;
            }
        }
        if (prof.isAutoSoftDisconnected != autoDisc)
        {
            prof.isAutoSoftDisconnected = autoDisc;
            softDisconnectChanged = true;
        }
    }

    // 同步在线状态到运行时缓存（绝不打断正在进行的手动输入）
    auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
        m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));

    for (auto const& prof : m_bindableProfiles)
    {
        auto snapIdxOpt = FindSnapshotMonitorIndexById(prof.id);
        if (!snapIdxOpt || *snapIdxOpt < 0 || *snapIdxOpt >= m_snapshot.monitorCount) continue;
        int snapIdx = *snapIdxOpt;

        std::wstring rtKey;
        auto it = mapping.displayKeyByMonitorId.find(prof.id);
        if (it != mapping.displayKeyByMonitorId.end())
        {
            rtKey = it->second;
        }
        else
        {
            rtKey = L"offline:" + Util::Utf8ToWide(prof.id);
        }

        auto& rt = m_runtimeByKey[rtKey];
        bool isSelectedSnap = (snapIdx == m_snapshot.selectedMonitor);
        bool adbOnline = m_snapshot.monitors[snapIdx].adbOnline ||
            (isSelectedSnap && (m_snapshot.activeChannel == TrayProtocol::TransportChannel::Adb
                || m_snapshot.standbyChannel == TrayProtocol::TransportChannel::Adb));

        if (adbOnline && prof.adbEnabled && rt.adbVisual != AdbVisualState::Connecting)
        {
            rt.adbVisual = AdbVisualState::Connected;
            if (rt.adbMessage.empty())
            {
                if (isSelectedSnap && m_snapshot.activeChannel == TrayProtocol::TransportChannel::Adb && m_snapshot.activeLatencyMs > 0)
                {
                    rt.adbLatencyMs = m_snapshot.activeLatencyMs;
                    rt.adbMessage = L"✓ 已连接 (" + std::to_wstring(rt.adbLatencyMs) + L"ms)";
                }
                else
                {
                    rt.adbMessage = L"✓ 已连接";
                }
            }
        }
    }

    if (IsVisible() && m_activePane == Pane::Monitors)
    {
        bool anyFieldFocused =
            (m_nameField && m_nameField.FocusState() != FocusState::Unfocused) ||
            (m_adbIpField && m_adbIpField.FocusState() != FocusState::Unfocused) ||
            (m_bleDeviceIdField && m_bleDeviceIdField.FocusState() != FocusState::Unfocused) ||
            (m_bleTokenField && m_bleTokenField.FocusState() != FocusState::Unfocused);
        if ((authRepairStateChanged || softDisconnectChanged) && !anyFieldFocused)
        {
            if (softDisconnectChanged)
            {
                m_physicalDisplays = SystemDisplay::EnumerateActiveDisplays();
                std::stable_sort(m_physicalDisplays.begin(), m_physicalDisplays.end(), SystemDisplay::CompareAllDisplayOrder);
                SystemDisplay::PopulateSpatialTags(m_physicalDisplays);
                EnsureValidSelection();
                RebuildMonitorsPane();
            }
            else
            {
                RebuildMonitorDetail();
            }
        }
        RefreshLiveIndicatorsFromSnapshot();
    }
    else if (m_activePane == Pane::Synergy && !m_canvasDragging)
    {
        bool codeFocused = (m_peerCodeInputField && m_peerCodeInputField.FocusState() != FocusState::Unfocused);
        if (!codeFocused)
        {
            std::wstring sig = BuildSynergySignature();
            if (sig != m_lastSynergySig)
            {
                RebuildSynergyPane();
            }
        }
    }
    else if (IsVisible() && m_activePane == Pane::General && !m_recordingAction.has_value())
    {
        if (ComputeUnionSupportedInputsMask() != m_lastRenderedHotkeyInputsMask)
        {
            RebuildGeneralPane();
            SyncGeneralControlsFromConfig();
        }
    }
}

// ============================================================================
// 页签 1：显示器拓扑、扫描与绑定
// ============================================================================

void SettingsWindow::ReloadMonitorsAndDisplays()
{
    m_physicalDisplays = SystemDisplay::EnumerateActiveDisplays();
    std::stable_sort(m_physicalDisplays.begin(), m_physicalDisplays.end(), SystemDisplay::CompareAllDisplayOrder);
    SystemDisplay::PopulateSpatialTags(m_physicalDisplays);

    auto loaded = Config::LoadMonitors();
    m_bindableProfiles.clear();
    m_bindableProfiles.reserve(loaded.size());
    m_lastSavedProfiles.clear();
    m_lastSavedProfiles.reserve(loaded.size());
    for (auto const& m : loaded)
    {
        m_bindableProfiles.push_back(ToBindable(m));
        Config::MonitorProfile normalized = FromBindable(m_bindableProfiles.back());
        if (auto normAdb = Config::Normalize(normalized.adbAddress))
        {
            normalized.adbAddress = *normAdb;
        }
        if (!normalized.bleDeviceId.empty())
        {
            normalized.bleDeviceId = BleProtocol::NormalizeDeviceId(normalized.bleDeviceId).value_or(normalized.bleDeviceId);
        }
        m_lastSavedProfiles.push_back(std::move(normalized));
    }
    m_hasSavedProfilesSnapshot = true;

    // 初始化运行时状态（保留已有的探测结果）
    auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
        m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));

    for (auto const& prof : m_bindableProfiles)
    {
        std::wstring rtKey;
        auto it = mapping.displayKeyByMonitorId.find(prof.id);
        rtKey = (it != mapping.displayKeyByMonitorId.end())
            ? it->second
            : (L"offline:" + Util::Utf8ToWide(prof.id));

        auto& rt = m_runtimeByKey[rtKey];
        if (!prof.adbEnabled)
        {
            rt.adbVisual = AdbVisualState::Off;
        }
        else if (rt.adbVisual == AdbVisualState::Off && !prof.adbAddress.empty())
        {
            rt.adbVisual = AdbVisualState::Unverified;
        }
    }

    if (m_hasSnapshot)
    {
        ApplySnapshot(m_snapshot);
    }

    EnsureValidSelection();
    RebuildMonitorsPane();
}

void SettingsWindow::EnsureValidSelection()
{
    auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
        m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));

    if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay)
    {
        for (auto const& d : m_physicalDisplays)
        {
            if (d.IsExternalDisplay() && d.stableKey == m_selectedDisplayKey)
            {
                return;
            }
        }
    }
    else if (m_selectionKind == SidebarSelectionKind::OfflineProfile)
    {
        for (auto const& p : m_bindableProfiles)
        {
            if (p.id == m_selectedOfflineProfileId && !mapping.displayKeyByMonitorId.contains(p.id))
            {
                return;
            }
        }
    }

    // 默认优先选中第一块智能外接物理屏，其次选中第一块普通外接物理屏（DDC/CI 或软件调光）
    for (auto const& d : m_physicalDisplays)
    {
        if (d.IsConfigurableSmartMonitor())
        {
            m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
            m_selectedDisplayKey = d.stableKey;
            m_selectedOfflineProfileId.clear();
            return;
        }
    }
    for (auto const& d : m_physicalDisplays)
    {
        if (d.IsExternalDisplay())
        {
            m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
            m_selectedDisplayKey = d.stableKey;
            m_selectedOfflineProfileId.clear();
            return;
        }
    }

    // 若本机未物理连接智能外接屏（仅有内置屏 / 普通外接屏 / 远程桌面），默认选中第一个未物理连接的已保存配置
    for (auto const& p : m_bindableProfiles)
    {
        if (!mapping.displayKeyByMonitorId.contains(p.id))
        {
            m_selectionKind = SidebarSelectionKind::OfflineProfile;
            m_selectedOfflineProfileId = p.id;
            m_selectedDisplayKey.clear();
            return;
        }
    }

    m_selectionKind = SidebarSelectionKind::None;
    m_selectedDisplayKey.clear();
    m_selectedOfflineProfileId.clear();
}

void SettingsWindow::StartLanScan()
{
    if (m_lanScanning)
    {
        return;
    }
    m_lanScanning = true;
    RebuildTopContextButton();
    RebuildSidebar();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;

    std::thread([this, alive, dispatcher] {
        // 并发执行局域网 TCP:5555 扫描与 `adb devices` 查询
        auto connectedFuture = std::async(std::launch::async, [] {
            return Adb::ConnectedDevices();
        });
        auto lanFound = LanScanner::ScanAdbMonitors();
        auto adbConnected = connectedFuture.get();

        std::vector<std::string> discoveredUtf8;
        std::unordered_set<std::string> seen;
        auto pushWide = [&](std::wstring const& raw) {
            auto norm = BleProtocol::NormalizeAdbAddress(Util::WideToUtf8(raw));
            if (norm && seen.insert(*norm).second)
            {
                discoveredUtf8.push_back(*norm);
            }
        };
        for (auto const& addr : adbConnected) pushWide(addr);
        for (auto const& addr : lanFound) pushWide(addr);

        dispatcher.TryEnqueue([this, alive, discoveredUtf8 = std::move(discoveredUtf8)] {
            if (!alive->load()) return;
            m_lanScanning = false;

            // 新一轮完整扫描完成后，清理上一轮残留的陈旧待分配 IP（仅保留用户本会话显式解绑的 IP）
            std::vector<std::string> retainedUnboundPool;
            for (auto const& oldIp : m_unassignedIps)
            {
                if (m_explicitlyUnboundIps.contains(oldIp))
                {
                    retainedUnboundPool.push_back(oldIp);
                }
            }

            // 记录扫描前各屏幕已绑定的 IP，以便对新增自动绑定发起探测
            auto beforeProfiles = m_bindableProfiles;
            auto result = ScreenIpBinding::ReconcileDiscoveredIps(
                discoveredUtf8,
                m_physicalDisplays,
                m_bindableProfiles,
                retainedUnboundPool,
                m_explicitlyUnboundIps,
                Config::GenerateId);
            bool poolCleared = (result.unassignedIps != m_unassignedIps);

            bool profilesChanged = (result.profiles != beforeProfiles);
            if (result.changed || poolCleared)
            {
                m_bindableProfiles = std::move(result.profiles);
                m_unassignedIps = std::move(result.unassignedIps);
                if (profilesChanged)
                {
                    SaveProfilesAndNotify();
                }
            }

            EnsureValidSelection();
            RebuildTopContextButton();
            RebuildMonitorsPane();

            // 对新自动填入外接屏的 IP 后台做一次静默连接验证
            if (profilesChanged)
            {
                auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
                    m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));
                for (auto const& p : m_bindableProfiles)
                {
                    if (!p.HasValidAdb()) continue;
                    bool existed = false;
                    for (auto const& oldP : beforeProfiles)
                    {
                        if (oldP.id == p.id && oldP.adbAddress == p.adbAddress && oldP.adbEnabled)
                        {
                            existed = true;
                            break;
                        }
                    }
                    if (!existed)
                    {
                        auto it = mapping.displayKeyByMonitorId.find(p.id);
                        std::wstring rtKey = (it != mapping.displayKeyByMonitorId.end())
                            ? it->second
                            : (L"offline:" + Util::Utf8ToWide(p.id));
                        ProbeAdbForKey(rtKey, Util::Utf8ToWide(p.adbAddress), false);
                    }
                }
            }
        });
    }).detach();
}

SystemDisplay::DisplayInfo const* SettingsWindow::FindSelectedPhysicalDisplay() const
{
    if (m_selectionKind != SidebarSelectionKind::PhysicalDisplay || m_selectedDisplayKey.empty())
    {
        return nullptr;
    }
    for (auto const& d : m_physicalDisplays)
    {
        if (d.IsExternalDisplay() && d.stableKey == m_selectedDisplayKey)
        {
            return &d;
        }
    }
    return nullptr;
}

TrayProtocol::PhysicalDisplaySlot const* SettingsWindow::FindSnapshotPhysicalSlot(std::wstring const& stableKey) const
{
    if (!m_hasSnapshot || stableKey.empty()) return nullptr;
    int count = std::clamp(m_snapshot.physicalDisplayCount, 0, TrayProtocol::MaxMonitors);
    for (int i = 0; i < count; ++i)
    {
        auto const& slot = m_snapshot.physicalDisplays[i];
        if (stableKey == slot.stableKey)
        {
            return &slot;
        }
    }
    return nullptr;
}

ScreenIpBinding::BindableProfile* SettingsWindow::FindSelectedProfile()
{
    if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay)
    {
        auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
            m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));
        auto it = mapping.monitorIdByDisplayKey.find(m_selectedDisplayKey);
        if (it == mapping.monitorIdByDisplayKey.end()) return nullptr;
        for (auto& p : m_bindableProfiles)
        {
            if (p.id == it->second) return &p;
        }
        return nullptr;
    }
    if (m_selectionKind == SidebarSelectionKind::OfflineProfile)
    {
        for (auto& p : m_bindableProfiles)
        {
            if (p.id == m_selectedOfflineProfileId) return &p;
        }
    }
    return nullptr;
}

ScreenIpBinding::BindableProfile const* SettingsWindow::FindSelectedProfile() const
{
    return const_cast<SettingsWindow*>(this)->FindSelectedProfile();
}

ScreenIpBinding::BindableProfile& SettingsWindow::EnsureProfileForCurrentSelection()
{
    if (auto* existing = FindSelectedProfile())
    {
        if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay)
        {
            existing->linkedDisplayKey = m_selectedDisplayKey;
        }
        return *existing;
    }

    ScreenIpBinding::BindableProfile created;
    created.id = Config::GenerateId();
    if (auto const* disp = FindSelectedPhysicalDisplay())
    {
        created.name = disp->friendlyName.empty() ? std::wstring(L"Redmi G Pro 27U") : disp->friendlyName;
        created.linkedDisplayKey = disp->stableKey;
    }
    else
    {
        created.name = L"显示器 " + std::to_wstring(m_bindableProfiles.size() + 1);
    }
    m_bindableProfiles.push_back(std::move(created));
    return m_bindableProfiles.back();
}

std::wstring SettingsWindow::CurrentSelectionRuntimeKey() const
{
    if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay)
    {
        return m_selectedDisplayKey;
    }
    if (m_selectionKind == SidebarSelectionKind::OfflineProfile)
    {
        return L"offline:" + Util::Utf8ToWide(m_selectedOfflineProfileId);
    }
    return {};
}

std::optional<int> SettingsWindow::FindProfileIndexById(std::string const& profileId) const
{
    for (size_t i = 0; i < m_bindableProfiles.size(); ++i)
    {
        if (m_bindableProfiles[i].id == profileId)
        {
            return static_cast<int>(i);
        }
    }
    return std::nullopt;
}

std::optional<int> SettingsWindow::FindSnapshotMonitorIndexById(std::string const& profileId) const
{
    if (!m_hasSnapshot || profileId.empty()) return std::nullopt;
    int count = std::clamp(m_snapshot.monitorCount, 0, TrayProtocol::MaxMonitors);
    bool anyHasId = false;
    for (int i = 0; i < count; ++i)
    {
        if (m_snapshot.monitors[i].id[0] != '\0')
        {
            anyHasId = true;
            if (profileId == m_snapshot.monitors[i].id)
            {
                return i;
            }
        }
    }
    if (!anyHasId)
    {
        if (auto idx = FindProfileIndexById(profileId); idx && *idx < count)
        {
            return idx;
        }
    }
    return std::nullopt;
}

bool SettingsWindow::IsProfileWirelessOnline(ScreenIpBinding::BindableProfile const& profile) const
{
    if (auto snapIdx = FindSnapshotMonitorIndexById(profile.id))
    {
        if (*snapIdx >= 0 && *snapIdx < m_snapshot.monitorCount && m_snapshot.monitors[*snapIdx].online)
        {
            return true;
        }
    }
    auto rtIt = m_runtimeByKey.find(L"offline:" + Util::Utf8ToWide(profile.id));
    if (rtIt != m_runtimeByKey.end() && profile.adbEnabled && rtIt->second.adbVisual == AdbVisualState::Connected)
    {
        return true;
    }
    return false;
}

bool SettingsWindow::IsProfileAutoSoftDisconnected(ScreenIpBinding::BindableProfile const& profile) const
{
    if (profile.isAutoSoftDisconnected)
    {
        return true;
    }
    if (auto snapIdx = FindSnapshotMonitorIndexById(profile.id))
    {
        if (*snapIdx >= 0 && *snapIdx < m_snapshot.monitorCount)
        {
            return m_snapshot.monitors[*snapIdx].isAutoSoftDisconnected;
        }
    }
    return false;
}

bool SettingsWindow::SaveProfilesAndNotify()
{
    std::vector<Config::MonitorProfile> toSave;
    toSave.reserve(m_bindableProfiles.size());
    for (auto const& b : m_bindableProfiles)
    {
        Config::MonitorProfile mp = FromBindable(b);
        if (auto normAdb = Config::Normalize(mp.adbAddress))
        {
            mp.adbAddress = *normAdb;
        }
        if (!mp.bleDeviceId.empty())
        {
            mp.bleDeviceId = BleProtocol::NormalizeDeviceId(mp.bleDeviceId).value_or(mp.bleDeviceId);
        }
        toSave.push_back(std::move(mp));
    }

    if (m_hasSavedProfilesSnapshot && toSave == m_lastSavedProfiles)
    {
        return true;
    }

    if (auto const* selected = FindSelectedProfile())
    {
        Config::SetSelectedMonitorId(selected->id);
    }

    bool ok = Config::SaveMonitors(toSave);
    if (ok)
    {
        m_lastSavedProfiles = toSave;
        m_hasSavedProfilesSnapshot = true;
        if (OnSaved)
        {
            OnSaved();
        }
    }
    return ok;
}

void SettingsWindow::CommitPendingEdits()
{
    if (m_rebuildingUi) return;

    bool dirty = false;

    if (m_nameField)
    {
        std::wstring nextName = Util::Trim(std::wstring(m_nameField.Text()));
        auto* prof = FindSelectedProfile();
        if (prof || !nextName.empty())
        {
            auto& ensured = EnsureProfileForCurrentSelection();
            if (ensured.name != nextName)
            {
                ensured.name = nextName;
                dirty = true;
            }
        }
    }

    if (m_adbIpField)
    {
        std::wstring trimmed = Util::Trim(std::wstring(m_adbIpField.Text()));
        auto* prof = FindSelectedProfile();
        if (trimmed.empty())
        {
            if (prof && !prof->adbAddress.empty())
            {
                prof->adbAddress.clear();
                dirty = true;
            }
        }
        else if (auto norm = Config::Normalize(trimmed))
        {
            auto& ensured = EnsureProfileForCurrentSelection();
            std::string normUtf8 = Util::WideToUtf8(*norm);
            if (ensured.adbAddress != normUtf8)
            {
                ensured.adbAddress = normUtf8;
            }
            dirty = true;
        }
    }

    if (m_bleTokenField && m_bleDeviceIdField)
    {
        auto* prof = FindSelectedProfile();
        std::string tokenUtf8 = Util::WideToUtf8(Util::Trim(std::wstring(m_bleTokenField.Text())));
        std::string rawDevId = Util::WideToUtf8(Util::Trim(std::wstring(m_bleDeviceIdField.Text())));
        if (BleProtocol::IsValidToken(tokenUtf8))
        {
            std::optional<std::string> normDevIdOpt;
            bool devIdValid = rawDevId.empty();
            if (!devIdValid)
            {
                normDevIdOpt = BleProtocol::NormalizeDeviceId(rawDevId);
                devIdValid = normDevIdOpt.has_value();
            }
            if (devIdValid)
            {
                std::string normDevId = normDevIdOpt.value_or(std::string{});
                std::string curToken = prof ? prof->bleToken : std::string(BleProtocol::kDefaultBleToken);
                std::string curDevId = prof ? prof->bleDeviceId : std::string{};
                if (tokenUtf8 != curToken || normDevId != curDevId)
                {
                    auto& ensured = EnsureProfileForCurrentSelection();
                    ensured.bleToken = tokenUtf8;
                    ensured.bleDeviceId = normDevId;
                    dirty = true;
                }
            }
        }
    }

    if (dirty)
    {
        SaveProfilesAndNotify();
    }
}

SettingsWindow::StatusBadgeInfo SettingsWindow::ComputeStatusBadge(
    ScreenIpBinding::BindableProfile const* profilePtr,
    ScreenRuntimeState const& rt) const
{
    bool adbEnabled = profilePtr && profilePtr->adbEnabled;
    bool bleEnabled = profilePtr && profilePtr->bleEnabled;
    bool blePaired = profilePtr && profilePtr->HasPairedBleCredentials();

    bool snapBleOnline = false;
    bool snapAdbOnline = false;
    bool snapBleAuthFailed = false;
    if (m_hasSnapshot && profilePtr)
    {
        if (auto profIdx = FindSnapshotMonitorIndexById(profilePtr->id))
        {
            if (*profIdx >= 0 && *profIdx < m_snapshot.monitorCount)
            {
                snapBleOnline = m_snapshot.monitors[*profIdx].bleOnline;
                snapAdbOnline = m_snapshot.monitors[*profIdx].adbOnline;
                if (*profIdx == m_snapshot.selectedMonitor)
                {
                    snapBleAuthFailed = m_snapshot.bleAuthFailed;
                }
            }
        }
    }

    bool adbConnected = adbEnabled && profilePtr && !profilePtr->adbAddress.empty()
        && (rt.adbVisual == AdbVisualState::Connected || snapAdbOnline);

    StatusBadgeInfo badge;
    if (blePaired && bleEnabled && snapBleAuthFailed)
    {
        badge.text = L"蓝牙鉴权失败";
        badge.online = false;
        badge.error = true;
    }
    else if (snapBleOnline && adbConnected)
    {
        badge.text = L"蓝牙 · Wi-Fi";
        badge.online = true;
    }
    else if (snapBleOnline)
    {
        badge.text = L"蓝牙已连接";
        badge.online = true;
    }
    else if (adbConnected)
    {
        badge.text = L"ADB 已连接";
        badge.online = true;
    }
    else if (blePaired && bleEnabled && !snapBleOnline)
    {
        badge.text = L"蓝牙未连接";
        badge.online = false;
    }
    else if (adbEnabled && rt.adbVisual == AdbVisualState::Failed)
    {
        badge.text = L"连接失败";
        badge.error = true;
    }
    return badge;
}

std::wstring SettingsWindow::BuildSidebarSignature() const
{
    auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
        m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));

    std::wstring sig;
    sig.reserve(512);
    sig += m_palette.IsDark ? L"D1|" : L"D0|";
    sig += m_lanScanning ? L"S1|" : L"S0|";
    sig += std::to_wstring(static_cast<int>(m_selectionKind)) + L"|";
    sig += m_selectedDisplayKey + L"|";
    sig += Util::Utf8ToWide(m_selectedOfflineProfileId) + L"|";
    sig += m_dropTargetDisplayKey + L"|";

    for (auto const& d : m_physicalDisplays)
    {
        sig += L"P:" + d.stableKey + L":" + d.friendlyName + L":";
        sig += d.isBuiltin ? L"1" : L"0";
        sig += d.isSmartMonitor ? L"1" : L"0";
        sig += d.isPrimary ? L"1" : L"0";
        if (!d.isBuiltin && !d.isSmartMonitor)
        {
            if (auto const* slot = FindSnapshotPhysicalSlot(d.stableKey))
            {
                sig += L"B" + std::to_wstring(static_cast<int>(slot->backend))
                    + (slot->ddcProbed ? L"P1" : L"P0")
                    + (slot->ddcVolumeSupported ? L"V1" : L"V0")
                    + L"A" + std::to_wstring(slot->anchoredLocalInputCode);
            }
        }
        auto mapIt = mapping.monitorIdByDisplayKey.find(d.stableKey);
        if (mapIt != mapping.monitorIdByDisplayKey.end())
        {
            for (auto const& bp : m_bindableProfiles)
            {
                if (bp.id == mapIt->second)
                {
                    auto rtIt = m_runtimeByKey.find(d.stableKey);
                    int adbVis = (rtIt != m_runtimeByKey.end()) ? static_cast<int>(rtIt->second.adbVisual) : 1;
                    sig += L"=" + Util::Utf8ToWide(bp.id) + L":" + bp.name + L":"
                        + (bp.adbEnabled ? L"1" : L"0") + L":"
                        + Util::Utf8ToWide(bp.adbAddress) + L":"
                        + std::to_wstring(adbVis);
                    break;
                }
            }
        }
        sig += L";";
    }

    for (auto const& bp : m_bindableProfiles)
    {
        if (!mapping.displayKeyByMonitorId.contains(bp.id))
        {
            sig += L"O:" + Util::Utf8ToWide(bp.id) + L":" + bp.name + L":"
                + (IsProfileWirelessOnline(bp) ? L"1" : L"0") + L":"
                + (IsProfileAutoSoftDisconnected(bp) ? L"1" : L"0") + L";";
        }
    }

    sig += L"U:";
    for (auto const& ip : m_unassignedIps)
    {
        sig += Util::Utf8ToWide(ip) + L",";
    }
    return sig;
}

uint8_t SettingsWindow::ComputeUnionSupportedInputsMask() const
{
    uint8_t mask = 0;
    if (m_hasSnapshot)
    {
        int count = std::clamp(m_snapshot.monitorCount, 0, TrayProtocol::MaxMonitors);
        for (int i = 0; i < count; ++i)
        {
            mask |= m_snapshot.monitors[i].supportedInputsMask;
        }
        if (mask == 0)
        {
            mask = m_snapshot.supportedInputsMask;
        }
    }
    return (mask != 0) ? mask : BleProtocol::kDefaultSupportedInputsMask;
}

void SettingsWindow::RebuildMonitorsPane()
{
    RebuildSidebar();
    RebuildMonitorDetail();
}

void SettingsWindow::RebuildSidebar()
{
    if (!m_sidebarCardHost) return;
    m_sidebarCardHost.Children().Clear();

    auto const& p = m_palette;
    auto mapping = SystemDisplay::DisplayIdentityMapper::Resolve(
        m_physicalDisplays, BuildIdentityEntries(m_bindableProfiles));

    int externalCount = 0;
    int smartCount = 0;
    for (auto const& d : m_physicalDisplays)
    {
        if (!d.isBuiltin) ++externalCount;
        if (d.IsConfigurableSmartMonitor()) ++smartCount;
    }

    // 卡片内部布局：顶部标题行 + 中部可滚屏幕列表 + 底部可独立滚轮浏览的「待分配 IP」池
    Grid cardLayout;
    cardLayout.RowSpacing(10.0);
    RowDefinition rTop;  rTop.Height(GridLength{ 0.0, GridUnitType::Auto });
    RowDefinition rList; rList.Height(GridLength{ 1.0, GridUnitType::Star }); rList.MinHeight(120.0);
    RowDefinition rPool; rPool.Height(GridLength{ 0.0, GridUnitType::Auto });
    cardLayout.RowDefinitions().Append(rTop);
    cardLayout.RowDefinitions().Append(rList);
    cardLayout.RowDefinitions().Append(rPool);

    // 顶部标题行：「屏幕 N 台外接」 + 「扫描 IP」胶囊
    Grid headerRow;
    ColumnDefinition hc0; hc0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition hc1; hc1.Width(GridLength{ 0.0, GridUnitType::Auto });
    headerRow.ColumnDefinitions().Append(hc0);
    headerRow.ColumnDefinitions().Append(hc1);

    StackPanel titleLeft;
    titleLeft.Orientation(Orientation::Horizontal);
    titleLeft.Spacing(7.0);
    titleLeft.VerticalAlignment(VerticalAlignment::Center);

    TextBlock screenTitle;
    screenTitle.Text(L"屏幕");
    screenTitle.FontSize(14.5);
    screenTitle.FontWeight(FontWeights::SemiBold());
    screenTitle.Foreground(Ui::Brush(p.Ink));
    titleLeft.Children().Append(screenTitle);

    if (externalCount > 0)
    {
        TextBlock countLabel;
        countLabel.Text(hstring(std::to_wstring(externalCount) + L" 台外接"));
        countLabel.FontSize(13.0);
        countLabel.FontWeight(FontWeights::Medium());
        countLabel.Foreground(Ui::Brush(p.Titanium));
        LiquidGlass::SetTabularDigits(countLabel);
        titleLeft.Children().Append(countLabel);
    }
    Grid::SetColumn(titleLeft, 0);
    headerRow.Children().Append(titleLeft);

    auto scanBtn = LiquidGlass::CreateInkCapsuleButton(
        m_lanScanning ? L"扫描中…" : L"扫描 IP",
        p,
        m_lanScanning ? std::function<void()>{} : std::function<void()>{ [this] { StartLanScan(); } },
        false,
        26.0);
    scanBtn.Padding(Thickness{ 11.0, 0.0, 11.0, 0.0 });
    if (m_lanScanning)
    {
        scanBtn.Opacity(0.55);
        scanBtn.IsHitTestVisible(false);
    }
    Grid::SetColumn(scanBtn, 1);
    headerRow.Children().Append(scanBtn);

    Grid::SetRow(headerRow, 0);
    cardLayout.Children().Append(headerRow);

    // 中部可滚屏幕列表
    ScrollViewer listScroll;
    listScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    listScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);

    StackPanel listPanel;
    listPanel.Spacing(8.0);

    for (auto const& d : m_physicalDisplays)
    {
        if (d.isBuiltin)
        {
            // 内置笔记本屏：始终渲染为虚线降权只读行（绝不劫持、不可点选、不接收拖放）
            Grid readonlyWrap;
            readonlyWrap.Opacity(0.65);

            XamlRectangle dashedOutline;
            dashedOutline.RadiusX(Ui::kInnerTileRadius);
            dashedOutline.RadiusY(Ui::kInnerTileRadius);
            dashedOutline.Stroke(Ui::Brush(Ui::WithAlpha(p.Titanium2, 0.42)));
            dashedOutline.StrokeThickness(1.0);
            DoubleCollection dashes;
            dashes.Append(4.0);
            dashes.Append(3.0);
            dashedOutline.StrokeDashArray(dashes);
            dashedOutline.IsHitTestVisible(false);
            readonlyWrap.Children().Append(dashedOutline);

            Grid row;
            row.Padding(Thickness{ 10.0, 10.0, 10.0, 10.0 });
            row.ColumnSpacing(10.0);
            ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
            ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
            row.ColumnDefinitions().Append(c0);
            row.ColumnDefinitions().Append(c1);
            row.ColumnDefinitions().Append(c2);

            Border iconWell;
            iconWell.Width(32.0);
            iconWell.Height(32.0);
            iconWell.CornerRadius(LiquidGlass::UniformRadius(Ui::kIconWellRadius));
            iconWell.Background(Ui::Brush(p.Surface));
            iconWell.BorderThickness(LiquidGlass::UniformThickness(0.75));
            iconWell.BorderBrush(Ui::Brush(p.Hairline));
            iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(
                d.isBuiltin, d.isBuiltin ? false : d.IsPortrait(), true, p, 22.0));
            Grid::SetColumn(iconWell, 0);
            row.Children().Append(iconWell);

            Grid nameAndBadge;
            nameAndBadge.ColumnSpacing(6.0);
            nameAndBadge.VerticalAlignment(VerticalAlignment::Center);
            ColumnDefinition nc0; nc0.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition nc1; nc1.Width(GridLength{ 0.0, GridUnitType::Auto });
            nameAndBadge.ColumnDefinitions().Append(nc0);
            nameAndBadge.ColumnDefinitions().Append(nc1);

            TextBlock nameTxt;
            std::wstring fallbackTitle = d.isBuiltin ? std::wstring(L"内置显示器") : d.gdiDeviceName;
            nameTxt.Text(hstring(d.friendlyName.empty() ? fallbackTitle : d.friendlyName));
            nameTxt.FontSize(13.5);
            nameTxt.FontWeight(FontWeights::SemiBold());
            nameTxt.Foreground(Ui::Brush(p.Ink));
            nameTxt.MaxLines(1);
            nameTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            nameTxt.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(nameTxt, 0);
            nameAndBadge.Children().Append(nameTxt);

            if (d.isPrimary)
            {
                auto mainBadge = CreateMainDisplayBadge(p);
                Grid::SetColumn(mainBadge, 1);
                nameAndBadge.Children().Append(mainBadge);
            }

            Grid::SetColumn(nameAndBadge, 1);
            row.Children().Append(nameAndBadge);

            TextBlock unavail;
            unavail.Text(L"不可设置");
            unavail.FontSize(12.0);
            unavail.FontWeight(FontWeights::Medium());
            unavail.Foreground(Ui::Brush(p.Titanium));
            unavail.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(unavail, 2);
            row.Children().Append(unavail);

            readonlyWrap.Children().Append(row);
            listPanel.Children().Append(readonlyWrap);
            continue;
        }

        if (!d.IsConfigurableSmartMonitor())
        {
            // 非智能外接显示器（Tier 2 DDC/CI 或 Tier 3 软件调光）：支持点选配置，但不接收智能屏 ADB IP 拖放
            bool isSelected = (m_selectionKind == SidebarSelectionKind::PhysicalDisplay
                && m_selectedDisplayKey == d.stableKey);
            auto const* snapSlot = FindSnapshotPhysicalSlot(d.stableKey);
            bool isDdc = snapSlot && (snapSlot->backend == TrayProtocol::DisplayBackend::Ddc);

            Border extRow;
            extRow.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
            extRow.Padding(Thickness{ 10.0, 10.0, 10.0, 10.0 });
            extRow.BorderThickness(LiquidGlass::UniformThickness(isSelected ? 1.5 : 1.0));
            extRow.Background(Ui::Brush(isSelected ? p.Surface : p.Tile));
            extRow.BorderBrush(Ui::Brush(isSelected ? p.InkCapsuleFill : Ui::Rgba(0, 0, 0, 0)));

            Grid topRow;
            topRow.ColumnSpacing(10.0);
            ColumnDefinition ec0; ec0.Width(GridLength{ 0.0, GridUnitType::Auto });
            ColumnDefinition ec1; ec1.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition ec2; ec2.Width(GridLength{ 0.0, GridUnitType::Auto });
            topRow.ColumnDefinitions().Append(ec0);
            topRow.ColumnDefinitions().Append(ec1);
            topRow.ColumnDefinitions().Append(ec2);

            Border iconWell;
            iconWell.Width(32.0);
            iconWell.Height(32.0);
            iconWell.CornerRadius(LiquidGlass::UniformRadius(Ui::kIconWellRadius));
            if (isSelected)
            {
                iconWell.Background(Ui::Brush(p.InkCapsuleFill));
                UiPalette inv = p;
                inv.Ink = p.InkCapsuleText;
                iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, d.IsPortrait(), true, inv, 22.0));
            }
            else
            {
                iconWell.Background(Ui::Brush(p.Surface));
                iconWell.BorderThickness(LiquidGlass::UniformThickness(0.75));
                iconWell.BorderBrush(Ui::Brush(p.Hairline));
                iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, d.IsPortrait(), true, p, 22.0));
            }
            Grid::SetColumn(iconWell, 0);
            topRow.Children().Append(iconWell);

            StackPanel nameCol;
            nameCol.Spacing(2.0);
            nameCol.VerticalAlignment(VerticalAlignment::Center);

            StackPanel nameAndBadge;
            nameAndBadge.Orientation(Orientation::Horizontal);
            nameAndBadge.Spacing(6.0);
            TextBlock titleTxt;
            titleTxt.Text(hstring(d.friendlyName.empty() ? d.gdiDeviceName : d.friendlyName));
            titleTxt.FontSize(13.5);
            titleTxt.FontWeight(FontWeights::SemiBold());
            titleTxt.Foreground(Ui::Brush(p.Ink));
            titleTxt.MaxLines(1);
            titleTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            nameAndBadge.Children().Append(titleTxt);
            if (d.isPrimary)
            {
                nameAndBadge.Children().Append(CreateMainDisplayBadge(p));
            }
            nameCol.Children().Append(nameAndBadge);

            TextBlock subTxt;
            subTxt.Text(hstring(d.Subtitle()));
            subTxt.FontSize(11.0);
            subTxt.Foreground(Ui::Brush(p.Titanium));
            subTxt.MaxLines(1);
            subTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            nameCol.Children().Append(subTxt);

            Grid::SetColumn(nameCol, 1);
            topRow.Children().Append(nameCol);

            Border modePill;
            modePill.CornerRadius(LiquidGlass::UniformRadius(9.0));
            modePill.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
            modePill.Background(Ui::Brush(isDdc ? p.JadeWash : p.Surface));
            modePill.BorderThickness(LiquidGlass::UniformThickness(1.0));
            modePill.BorderBrush(Ui::Brush(isDdc ? Ui::WithAlpha(p.Jade, 0.35) : p.Hairline));
            modePill.VerticalAlignment(VerticalAlignment::Center);

            TextBlock modeTxt;
            modeTxt.Text(isDdc ? L"DDC/CI" : L"软件调光");
            modeTxt.FontSize(10.5);
            modeTxt.FontWeight(FontWeights::SemiBold());
            modeTxt.Foreground(Ui::Brush(isDdc ? p.Jade : p.Titanium));
            modePill.Child(modeTxt);
            Grid::SetColumn(modePill, 2);
            topRow.Children().Append(modePill);

            extRow.Child(topRow);

            std::wstring keyCopy = d.stableKey;
            extRow.Tapped([this, keyCopy](auto const&, TappedRoutedEventArgs const&) {
                if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay && m_selectedDisplayKey == keyCopy)
                {
                    return;
                }
                CommitPendingEdits();
                StopBleDiscovery();
                m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
                m_selectedDisplayKey = keyCopy;
                m_selectedOfflineProfileId.clear();
                RebuildMonitorsPane();
            });

            listPanel.Children().Append(extRow);
            continue;
        }

        // 外接物理显示器卡片行
        bool isSelected = (m_selectionKind == SidebarSelectionKind::PhysicalDisplay
            && m_selectedDisplayKey == d.stableKey);
        bool isDropTarget = (!m_dropTargetDisplayKey.empty() && m_dropTargetDisplayKey == d.stableKey);

        ScreenIpBinding::BindableProfile const* boundProfile = nullptr;
        auto mapIt = mapping.monitorIdByDisplayKey.find(d.stableKey);
        if (mapIt != mapping.monitorIdByDisplayKey.end())
        {
            for (auto const& bp : m_bindableProfiles)
            {
                if (bp.id == mapIt->second)
                {
                    boundProfile = &bp;
                    break;
                }
            }
        }

        std::wstring rowTitle = d.friendlyName.empty() ? d.gdiDeviceName : d.friendlyName;
        if (boundProfile)
        {
            auto trimmedName = Util::Trim(boundProfile->name);
            if (!trimmedName.empty())
            {
                rowTitle = trimmedName;
            }
        }

        Border screenRow;
        screenRow.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        screenRow.Padding(Thickness{ 10.0, 10.0, 10.0, 10.0 });
        screenRow.BorderThickness(LiquidGlass::UniformThickness((isSelected || isDropTarget) ? 1.5 : 1.0));
        if (isDropTarget)
        {
            screenRow.Background(Ui::Brush(Ui::WithAlpha(p.Ink, p.IsDark ? 0.14 : 0.08)));
            screenRow.BorderBrush(Ui::Brush(p.Ink));
        }
        else if (isSelected)
        {
            screenRow.Background(Ui::Brush(p.Surface));
            screenRow.BorderBrush(Ui::Brush(p.InkCapsuleFill));
        }
        else
        {
            screenRow.Background(Ui::Brush(p.Tile));
            screenRow.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        }
        screenRow.AllowDrop(true);

        StackPanel inner;
        inner.Spacing(7.0);

        // 顶行：方向图标井 + 显示器名 + 可选「主屏」徽标
        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition tc0; tc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition tc1; tc1.Width(GridLength{ 1.0, GridUnitType::Star });
        topRow.ColumnDefinitions().Append(tc0);
        topRow.ColumnDefinitions().Append(tc1);

        Border iconWell;
        iconWell.Width(32.0);
        iconWell.Height(32.0);
        iconWell.CornerRadius(LiquidGlass::UniformRadius(Ui::kIconWellRadius));
        if (isSelected)
        {
            iconWell.Background(Ui::Brush(p.InkCapsuleFill));
            UiPalette invertedPal = p;
            invertedPal.Ink = p.InkCapsuleText;
            iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, d.IsPortrait(), true, invertedPal, 22.0));
        }
        else
        {
            iconWell.Background(Ui::Brush(p.Surface));
            iconWell.BorderThickness(LiquidGlass::UniformThickness(0.75));
            iconWell.BorderBrush(Ui::Brush(p.Hairline));
            iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, d.IsPortrait(), true, p, 22.0));
        }
        Grid::SetColumn(iconWell, 0);
        topRow.Children().Append(iconWell);

        StackPanel nameAndBadge;
        nameAndBadge.Orientation(Orientation::Horizontal);
        nameAndBadge.Spacing(6.0);
        nameAndBadge.VerticalAlignment(VerticalAlignment::Center);

        TextBlock titleTxt;
        titleTxt.Text(hstring(rowTitle));
        titleTxt.FontSize(13.5);
        titleTxt.FontWeight(FontWeights::SemiBold());
        titleTxt.Foreground(Ui::Brush(p.Ink));
        titleTxt.MaxLines(1);
        titleTxt.TextTrimming(TextTrimming::CharacterEllipsis);
        titleTxt.VerticalAlignment(VerticalAlignment::Center);
        nameAndBadge.Children().Append(titleTxt);

        if (d.isPrimary)
        {
            nameAndBadge.Children().Append(CreateMainDisplayBadge(p));
        }

        Grid::SetColumn(nameAndBadge, 1);
        topRow.Children().Append(nameAndBadge);
        inner.Children().Append(topRow);

        // 下方：已绑定 IP 胶囊（支持拖拽到其他屏幕互换/迁移，右侧 × 解绑）
        if (boundProfile && !boundProfile->adbAddress.empty())
        {
            auto rtIt = m_runtimeByKey.find(d.stableKey);
            AdbVisualState adbVis = (rtIt != m_runtimeByKey.end()) ? rtIt->second.adbVisual : AdbVisualState::Unverified;
            IpPillTone pillTone = IpPillTone::Neutral;
            if (!boundProfile->adbEnabled)
            {
                pillTone = IpPillTone::Neutral;
            }
            else if (adbVis == AdbVisualState::Connected)
            {
                pillTone = IpPillTone::Connected;
            }
            else if (adbVis == AdbVisualState::Failed)
            {
                pillTone = IpPillTone::Failed;
            }

            std::wstring keyCopy = d.stableKey;
            std::wstring wideIp = Util::Utf8ToWide(boundProfile->adbAddress);
            auto ipPill = CreateScreenIpPill(
                wideIp,
                pillTone,
                p,
                [this, keyCopy] { HandleUnbindScreenIp(keyCopy); },
                nullptr);

            std::wstring dragPayload = L"screen:" + keyCopy;
            ipPill.DragStarting([this, dragPayload](UIElement const&, DragStartingEventArgs const& args) {
                m_draggingPayload = dragPayload;
                args.Data().SetText(hstring(dragPayload));
                args.Data().RequestedOperation(DataPackageOperation::Move);
            });
            ToolTipService::SetToolTip(ipPill, box_value(L"拖动到其他外接屏幕可原子互换或迁移配置"));
            inner.Children().Append(ipPill);
        }

        screenRow.Child(inner);

        // 点击选中外接屏
        std::wstring keyCopy = d.stableKey;
        screenRow.Tapped([this, keyCopy](auto const&, TappedRoutedEventArgs const&) {
            if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay && m_selectedDisplayKey == keyCopy)
            {
                return;
            }
            CommitPendingEdits();
            StopBleDiscovery();
            m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
            m_selectedDisplayKey = keyCopy;
            m_selectedOfflineProfileId.clear();
            RebuildMonitorsPane();
        });

        // 拖放目标：接收来自其他屏幕或待分配池的 IP 胶囊
        auto weakRow = winrt::make_weak(screenRow);
        auto highlightBg = Ui::WithAlpha(p.Ink, p.IsDark ? 0.14 : 0.08);
        auto highlightBorder = p.Ink;
        auto normalBg = isSelected ? p.Surface : p.Tile;
        auto normalBorder = isSelected ? p.InkCapsuleFill : Ui::Rgba(0, 0, 0, 0);

        screenRow.DragOver([this, weakRow, keyCopy, highlightBg, highlightBorder](
            winrt::Windows::Foundation::IInspectable const&, DragEventArgs const& args) {
            args.AcceptedOperation(DataPackageOperation::Move);
            try
            {
                args.DragUIOverride().IsCaptionVisible(false);
                args.DragUIOverride().IsGlyphVisible(false);
            }
            catch (...) {}
            m_dropTargetDisplayKey = keyCopy;
            if (auto r = weakRow.get())
            {
                r.Background(Ui::Brush(highlightBg));
                r.BorderBrush(Ui::Brush(highlightBorder));
                r.BorderThickness(LiquidGlass::UniformThickness(1.5));
            }
        });

        screenRow.DragLeave([this, weakRow, keyCopy, isSelected, normalBg, normalBorder](
            winrt::Windows::Foundation::IInspectable const&, DragEventArgs const&) {
            if (m_dropTargetDisplayKey == keyCopy)
            {
                m_dropTargetDisplayKey.clear();
            }
            if (auto r = weakRow.get())
            {
                r.Background(Ui::Brush(normalBg));
                r.BorderBrush(Ui::Brush(normalBorder));
                r.BorderThickness(LiquidGlass::UniformThickness(isSelected ? 1.5 : 1.0));
            }
        });

        screenRow.Drop([this, keyCopy](winrt::Windows::Foundation::IInspectable const&, DragEventArgs const& args) {
            m_dropTargetDisplayKey.clear();
            std::wstring fallbackPayload = m_draggingPayload;
            m_draggingPayload.clear();

            auto deferral = args.GetDeferral();
            if (!args.DataView().Contains(StandardDataFormats::Text()))
            {
                if (!fallbackPayload.empty())
                {
                    HandleIpDropPayload(fallbackPayload, keyCopy);
                }
                deferral.Complete();
                return;
            }

            auto op = args.DataView().GetTextAsync();
            auto alive = m_alive;
            auto dispatcher = m_dispatcher;
            op.Completed([this, alive, dispatcher, deferral, keyCopy, fallbackPayload](
                winrt::Windows::Foundation::IAsyncOperation<winrt::hstring> const& asyncOp,
                winrt::Windows::Foundation::AsyncStatus status) {
                std::wstring payload = fallbackPayload;
                if (status == winrt::Windows::Foundation::AsyncStatus::Completed)
                {
                    try
                    {
                        auto text = std::wstring(asyncOp.GetResults());
                        if (!text.empty()) payload = std::move(text);
                    }
                    catch (...) {}
                }
                dispatcher.TryEnqueue([this, alive, deferral, keyCopy, payload = std::move(payload)] {
                    if (alive->load() && !payload.empty())
                    {
                        HandleIpDropPayload(payload, keyCopy);
                    }
                    try { deferral.Complete(); } catch (...) {}
                });
            });
        });

        listPanel.Children().Append(screenRow);
    }

    // 异机临时软断开配置 与 历史离线配置 分区展示（绝不将异机占用的已连线屏幕误标为「未连接的历史配置」）
    std::vector<ScreenIpBinding::BindableProfile const*> softDisconnectedProfiles;
    std::vector<ScreenIpBinding::BindableProfile const*> offlineProfiles;
    for (auto const& bp : m_bindableProfiles)
    {
        if (!mapping.displayKeyByMonitorId.contains(bp.id))
        {
            if (IsProfileAutoSoftDisconnected(bp))
            {
                softDisconnectedProfiles.push_back(&bp);
            }
            else
            {
                offlineProfiles.push_back(&bp);
            }
        }
    }

    auto appendUnmappedProfileRow = [&](ScreenIpBinding::BindableProfile const* op, bool isSoftDisc) {
        bool isSelected = (m_selectionKind == SidebarSelectionKind::OfflineProfile
            && m_selectedOfflineProfileId == op->id);

        Border offRow;
        offRow.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        offRow.Padding(Thickness{ 10.0, 10.0, 10.0, 10.0 });
        offRow.BorderThickness(LiquidGlass::UniformThickness(isSelected ? 1.5 : 1.0));
        offRow.Background(Ui::Brush(isSelected ? p.Surface : Ui::WithAlpha(p.Tile, isSoftDisc ? 0.92 : 0.78)));
        offRow.BorderBrush(Ui::Brush(isSelected ? p.InkCapsuleFill : Ui::Rgba(0, 0, 0, 0)));

        Grid row;
        row.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);
        row.ColumnDefinitions().Append(c2);

        Border iconWell;
        iconWell.Width(32.0);
        iconWell.Height(32.0);
        iconWell.CornerRadius(LiquidGlass::UniformRadius(Ui::kIconWellRadius));
        if (isSelected)
        {
            iconWell.Background(Ui::Brush(p.InkCapsuleFill));
            UiPalette inv = p;
            inv.Ink = p.InkCapsuleText;
            iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, false, isSoftDisc, inv, 22.0));
        }
        else
        {
            iconWell.Background(Ui::Brush(p.Surface));
            iconWell.BorderThickness(LiquidGlass::UniformThickness(0.75));
            iconWell.BorderBrush(Ui::Brush(p.Hairline));
            iconWell.Child(LiquidGlass::CreateMonitorOrientationIcon(false, false, isSoftDisc, p, 22.0));
        }
        Grid::SetColumn(iconWell, 0);
        row.Children().Append(iconWell);

        TextBlock titleTxt;
        auto displayName = Util::Trim(op->name).empty() ? std::wstring(L"Redmi G Pro 27U") : op->name;
        titleTxt.Text(hstring(displayName));
        titleTxt.FontSize(13.5);
        titleTxt.FontWeight(FontWeights::SemiBold());
        titleTxt.Foreground(Ui::Brush(p.Ink));
        titleTxt.MaxLines(1);
        titleTxt.TextTrimming(TextTrimming::CharacterEllipsis);
        titleTxt.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(titleTxt, 1);
        row.Children().Append(titleTxt);

        Border tag{ nullptr };
        if (isSoftDisc)
        {
            tag = CreateCompactTagPill(L"异机占用", p);
        }
        else
        {
            bool wirelessOnline = IsProfileWirelessOnline(*op);
            tag = wirelessOnline
                ? CreateJadeTagPill(L"无线在线", p)
                : CreateCompactTagPill(L"离线", p);
        }
        Grid::SetColumn(tag, 2);
        row.Children().Append(tag);

        offRow.Child(row);

        std::string profId = op->id;
        offRow.Tapped([this, profId](auto const&, TappedRoutedEventArgs const&) {
            if (m_selectionKind == SidebarSelectionKind::OfflineProfile && m_selectedOfflineProfileId == profId)
            {
                return;
            }
            CommitPendingEdits();
            StopBleDiscovery();
            m_selectionKind = SidebarSelectionKind::OfflineProfile;
            m_selectedOfflineProfileId = profId;
            m_selectedDisplayKey.clear();
            RebuildMonitorsPane();
        });
        listPanel.Children().Append(offRow);
    };

    if (!softDisconnectedProfiles.empty())
    {
        if (!m_physicalDisplays.empty())
        {
            listPanel.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));
        }

        TextBlock softTitle;
        softTitle.Text(L"已自动临时断开（异机占用中）");
        softTitle.FontSize(12.0);
        softTitle.FontWeight(FontWeights::SemiBold());
        softTitle.Foreground(Ui::Brush(p.Titanium));
        softTitle.VerticalAlignment(VerticalAlignment::Center);
        listPanel.Children().Append(softTitle);

        for (auto const* sp : softDisconnectedProfiles)
        {
            appendUnmappedProfileRow(sp, /*isSoftDisc=*/true);
        }
    }

    if (!offlineProfiles.empty() || (smartCount == 0 && softDisconnectedProfiles.empty()))
    {
        if (!m_physicalDisplays.empty() || !softDisconnectedProfiles.empty())
        {
            listPanel.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));
        }

        Grid offHeader;
        ColumnDefinition oc0; oc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition oc1; oc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        offHeader.ColumnDefinitions().Append(oc0);
        offHeader.ColumnDefinitions().Append(oc1);

        TextBlock offTitle;
        offTitle.Text(smartCount == 0 ? L"手动显示器配置" : L"未连接的历史配置");
        offTitle.FontSize(12.0);
        offTitle.FontWeight(FontWeights::SemiBold());
        offTitle.Foreground(Ui::Brush(p.Titanium));
        offTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(offTitle, 0);
        offHeader.Children().Append(offTitle);

        auto addManualBtn = LiquidGlass::CreateInkCapsuleButton(
            L"＋ 手动添加",
            p,
            [this] { AddManualMonitorProfile(); },
            false,
            24.0);
        addManualBtn.Padding(Thickness{ 9.0, 0.0, 9.0, 0.0 });
        Grid::SetColumn(addManualBtn, 1);
        offHeader.Children().Append(addManualBtn);

        listPanel.Children().Append(offHeader);

        for (auto const* op : offlineProfiles)
        {
            appendUnmappedProfileRow(op, /*isSoftDisc=*/false);
        }
    }

    listScroll.Content(listPanel);
    Grid::SetRow(listScroll, 1);
    cardLayout.Children().Append(listScroll);

    // 底部「待分配 IP」池（独立受限高度 ScrollViewer：IP 较多时支持鼠标滚轮上下滚动，绝不挤没上方物理屏幕）
    if (!m_unassignedIps.empty())
    {
        Grid poolSection;
        poolSection.RowSpacing(6.0);
        RowDefinition prDiv;  prDiv.Height(GridLength{ 0.0, GridUnitType::Auto });
        RowDefinition prHead; prHead.Height(GridLength{ 0.0, GridUnitType::Auto });
        RowDefinition prList; prList.Height(GridLength{ 0.0, GridUnitType::Auto });
        poolSection.RowDefinitions().Append(prDiv);
        poolSection.RowDefinitions().Append(prHead);
        poolSection.RowDefinitions().Append(prList);

        auto divider = CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 });
        Grid::SetRow(divider, 0);
        poolSection.Children().Append(divider);

        Grid poolHead;
        ColumnDefinition pc0; pc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition pc1; pc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        poolHead.ColumnDefinitions().Append(pc0);
        poolHead.ColumnDefinitions().Append(pc1);

        TextBlock poolTitle;
        poolTitle.Text(hstring(L"待分配 IP (" + std::to_wstring(m_unassignedIps.size()) + L")"));
        poolTitle.FontSize(12.0);
        poolTitle.FontWeight(FontWeights::SemiBold());
        poolTitle.Foreground(Ui::Brush(p.Titanium));
        LiquidGlass::SetTabularDigits(poolTitle);
        Grid::SetColumn(poolTitle, 0);
        poolHead.Children().Append(poolTitle);

        TextBlock poolHint;
        poolHint.Text(L"拖拽或点击绑定");
        poolHint.FontSize(11.0);
        poolHint.Foreground(Ui::Brush(p.Titanium2));
        Grid::SetColumn(poolHint, 1);
        poolHead.Children().Append(poolHint);
        Grid::SetRow(poolHead, 1);
        poolSection.Children().Append(poolHead);

        ScrollViewer poolScroll;
        poolScroll.MaxHeight(156.0);
        poolScroll.HorizontalScrollMode(ScrollMode::Disabled);
        poolScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        poolScroll.VerticalScrollMode(ScrollMode::Auto);
        poolScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);

        StackPanel poolList;
        poolList.Spacing(6.0);
        poolList.Padding(Thickness{ 0.0, 0.0, 2.0, 2.0 });

        for (auto const& ipUtf8 : m_unassignedIps)
        {
            std::wstring wideIp = Util::Utf8ToWide(ipUtf8);
            std::string ipCopy = ipUtf8;

            auto pill = CreateScreenIpPill(
                wideIp,
                IpPillTone::Neutral,
                p,
                nullptr,
                [this, ipCopy] {
                    // 一键绑定到当前选中的外接屏幕（若未选外接屏则绑定第一块外接屏）
                    std::wstring targetKey;
                    if (m_selectionKind == SidebarSelectionKind::PhysicalDisplay && !m_selectedDisplayKey.empty())
                    {
                        targetKey = m_selectedDisplayKey;
                    }
                    else
                    {
                        for (auto const& d : m_physicalDisplays)
                        {
                            if (d.IsConfigurableSmartMonitor())
                            {
                                targetKey = d.stableKey;
                                break;
                            }
                        }
                    }
                    if (!targetKey.empty())
                    {
                        BindPoolIpToDisplay(targetKey, ipCopy);
                    }
                });

            std::wstring payload = L"pool:" + wideIp;
            pill.DragStarting([this, payload](UIElement const&, DragStartingEventArgs const& args) {
                m_draggingPayload = payload;
                args.Data().SetText(hstring(payload));
                args.Data().RequestedOperation(DataPackageOperation::Move);
            });
            ToolTipService::SetToolTip(pill, box_value(L"拖动到上方外接屏幕，或点击直接绑定到当前选中屏幕"));
            poolList.Children().Append(pill);
        }

        poolScroll.Content(poolList);
        Grid::SetRow(poolScroll, 2);
        poolSection.Children().Append(poolScroll);

        Grid::SetRow(poolSection, 2);
        cardLayout.Children().Append(poolSection);
    }

    auto card = LiquidGlass::CreateAirCard(cardLayout, p, Ui::kCardRadius, Ui::kCardPadding);
    card.HorizontalAlignment(HorizontalAlignment::Stretch);
    card.VerticalAlignment(VerticalAlignment::Stretch);
    m_sidebarCardHost.Children().Append(card);
    m_lastSidebarSig = BuildSidebarSignature();
}

void SettingsWindow::RebuildMonitorDetail()
{
    if (!m_detailStack) return;
    m_rebuildingUi = true;
    m_detailStack.Children().Clear();
    m_nameField = nullptr;
    m_adbIpField = nullptr;
    m_bleDeviceIdField = nullptr;
    m_bleTokenField = nullptr;
    m_ddcPortCodeField = nullptr;
    m_ddcPortLabelField = nullptr;
    m_ddcPortErrorText = nullptr;
    m_statusPillHost = nullptr;
    m_bleScanStatusText = nullptr;
    m_bleScanListPanel = nullptr;
    m_bleScanButtonHost = nullptr;

    auto const& p = m_palette;

    if (m_selectionKind == SidebarSelectionKind::None)
    {
        // 空态卡片：未检测到外接显示器
        StackPanel emptyBox;
        emptyBox.Spacing(14.0);
        emptyBox.HorizontalAlignment(HorizontalAlignment::Center);
        emptyBox.VerticalAlignment(VerticalAlignment::Center);
        emptyBox.Padding(Thickness{ 20.0, 56.0, 20.0, 56.0 });

        Border circle;
        circle.Width(60.0);
        circle.Height(60.0);
        circle.CornerRadius(LiquidGlass::UniformRadius(30.0));
        circle.Background(Ui::Brush(p.Tile));
        circle.BorderThickness(LiquidGlass::UniformThickness(1.0));
        circle.BorderBrush(Ui::Brush(p.Hairline));
        circle.HorizontalAlignment(HorizontalAlignment::Center);
        FontIcon monIcon;
        monIcon.FontFamily(LiquidGlass::IconFontFamily());
        monIcon.Glyph(L"\uE7F4");
        monIcon.FontSize(24.0);
        monIcon.Foreground(Ui::Brush(p.Ink));
        monIcon.HorizontalAlignment(HorizontalAlignment::Center);
        monIcon.VerticalAlignment(VerticalAlignment::Center);
        circle.Child(monIcon);
        emptyBox.Children().Append(circle);

        TextBlock title;
        title.Text(L"未检测到外接显示器");
        title.FontSize(16.0);
        title.FontWeight(FontWeights::SemiBold());
        title.Foreground(Ui::Brush(p.Ink));
        title.HorizontalAlignment(HorizontalAlignment::Center);
        emptyBox.Children().Append(title);

        TextBlock desc;
        desc.Text(L"接上外接显示器后点击「刷新屏幕」，或点击「手动添加」直接按 IP / 蓝牙配置。");
        desc.FontSize(12.5);
        desc.Foreground(Ui::Brush(p.Titanium));
        desc.TextWrapping(TextWrapping::Wrap);
        desc.TextAlignment(TextAlignment::Center);
        emptyBox.Children().Append(desc);

        StackPanel btnRow;
        btnRow.Orientation(Orientation::Horizontal);
        btnRow.Spacing(10.0);
        btnRow.HorizontalAlignment(HorizontalAlignment::Center);
        btnRow.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"刷新屏幕", p, [this] { ReloadMonitorsAndDisplays(); StartLanScan(); }, true, 34.0));
        btnRow.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"＋ 手动添加", p, [this] { AddManualMonitorProfile(); }, false, 34.0));
        emptyBox.Children().Append(btnRow);

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(emptyBox, p, Ui::kCardRadius, Ui::kHeroCardPadding));
        m_rebuildingUi = false;
        return;
    }

    auto const* physDisp = FindSelectedPhysicalDisplay();
    if (physDisp && !physDisp->IsConfigurableSmartMonitor())
    {
        RebuildExternalMonitorDetail(*physDisp);
        m_rebuildingUi = false;
        return;
    }
    auto const* profilePtr = FindSelectedProfile();
    std::wstring rtKey = CurrentSelectionRuntimeKey();
    ScreenRuntimeState rt = m_runtimeByKey[rtKey];

    // 提取当前选中项配置值（若物理屏尚无 profile，则用干净默认值）
    std::wstring customName = profilePtr ? profilePtr->name : L"";
    if (physDisp && !customName.empty() && customName == physDisp->friendlyName)
    {
        // 与系统默认名完全一致时仍展示在输入框中，方便直观编辑
    }
    bool adbEnabled = profilePtr ? profilePtr->adbEnabled : false;
    std::wstring adbIp = profilePtr ? Util::Utf8ToWide(profilePtr->adbAddress) : L"";
    bool bleEnabled = profilePtr ? profilePtr->bleEnabled : false;
    bool blePaired = profilePtr ? profilePtr->HasPairedBleCredentials() : false;
    std::string bleDeviceId = profilePtr ? profilePtr->bleDeviceId : "";
    std::string bleToken = profilePtr ? profilePtr->bleToken : std::string(BleProtocol::kDefaultBleToken);

    // 检查快照中的实时状态（直接读取每屏真实 bleOnline / adbOnline，含 bleAuthFailed）
    bool snapIsSelected = false;
    bool snapAdbOnline = false;
    bool snapBleAuthFailed = false;
    if (m_hasSnapshot && profilePtr)
    {
        if (auto profIdx = FindSnapshotMonitorIndexById(profilePtr->id))
        {
            if (*profIdx >= 0 && *profIdx < m_snapshot.monitorCount)
            {
                snapIsSelected = (*profIdx == m_snapshot.selectedMonitor);
                snapAdbOnline = m_snapshot.monitors[*profIdx].adbOnline;
                if (snapIsSelected)
                {
                    snapBleAuthFailed = m_snapshot.bleAuthFailed;
                }
            }
        }
    }

    bool adbConnected = adbEnabled && !adbIp.empty()
        && (rt.adbVisual == AdbVisualState::Connected || snapAdbOnline);

    // ========================================================================
    // 卡片 1：显示器名称 + 状态胶囊 + 识别按钮
    // ========================================================================
    {
        StackPanel nameCard;
        nameCard.Spacing(12.0);

        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c3; c3.Width(GridLength{ 0.0, GridUnitType::Auto });
        topRow.ColumnDefinitions().Append(c0);
        topRow.ColumnDefinitions().Append(c1);
        topRow.ColumnDefinitions().Append(c2);
        topRow.ColumnDefinitions().Append(c3);

        auto iconWell = LiquidGlass::CreateAirIconWell(L"\uE7F4", p);
        Grid::SetColumn(iconWell, 0);
        topRow.Children().Append(iconWell);

        TextBlock cardTitle;
        cardTitle.Text(L"显示器名称");
        cardTitle.FontSize(15.0);
        cardTitle.FontWeight(FontWeights::SemiBold());
        cardTitle.Foreground(Ui::Brush(p.Ink));
        cardTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(cardTitle, 1);
        topRow.Children().Append(cardTitle);

        // 状态胶囊（真实读取 bleOnline / adbOnline，区分 蓝牙已连接 vs 蓝牙未连接）
        StatusBadgeInfo badge = ComputeStatusBadge(profilePtr, rt);
        m_lastStatusBadgeText = badge.text;
        m_lastStatusBadgeOnline = badge.online;
        m_lastStatusBadgeError = badge.error;
        m_statusBadgeInitialized = true;

        m_statusPillHost = Grid();
        m_statusPillHost.VerticalAlignment(VerticalAlignment::Center);
        m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(badge.text, badge.online, p, badge.error));
        Grid::SetColumn(m_statusPillHost, 2);
        topRow.Children().Append(m_statusPillHost);

        if (physDisp)
        {
            auto identifyBtn = LiquidGlass::CreateInkCapsuleButton(
                L"识别",
                p,
                [this] { IdentifySelectedDisplay(); },
                false,
                28.0);
            identifyBtn.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
            Grid::SetColumn(identifyBtn, 3);
            topRow.Children().Append(identifyBtn);
        }
        else if (m_selectionKind == SidebarSelectionKind::OfflineProfile
            && !(profilePtr && IsProfileAutoSoftDisconnected(*profilePtr)))
        {
            auto delBtn = CreateEmberCapsuleButton(
                L"删除配置",
                p,
                [this] { DeleteSelectedOfflineProfile(); },
                28.0);
            Grid::SetColumn(delBtn, 3);
            topRow.Children().Append(delBtn);
        }

        nameCard.Children().Append(topRow);

        m_nameField = TextBox();
        m_nameField.PlaceholderText(hstring(
            (physDisp && !physDisp->friendlyName.empty()) ? physDisp->friendlyName : L"例如 Redmi G Pro 27U / 横屏"));
        m_nameField.Text(hstring(customName));
        m_nameField.MaxLength(36);
        m_nameField.IsSpellCheckEnabled(false);
        StyleAirTextBox(m_nameField, p, false);

        auto commitName = [this] {
            if (m_rebuildingUi || !m_nameField) return;
            std::wstring nextName = Util::Trim(std::wstring(m_nameField.Text()));
            auto* prof = FindSelectedProfile();
            if (!prof && nextName.empty()) return;
            auto& ensured = EnsureProfileForCurrentSelection();
            if (ensured.name != nextName)
            {
                ensured.name = nextName;
                SaveProfilesAndNotify();
                RebuildSidebar();
            }
        };

        m_nameField.LostFocus([commitName](auto const&, auto const&) {
            commitName();
        });
        m_nameField.KeyDown([commitName](auto const&, KeyRoutedEventArgs const& args) {
            if (args.Key() == winrt::Windows::System::VirtualKey::Enter)
            {
                commitName();
                args.Handled(true);
            }
        });

        nameCard.Children().Append(m_nameField);

        if (physDisp)
        {
            std::wstring sub = physDisp->Subtitle();
            if (!sub.empty())
            {
                TextBlock meta;
                meta.Text(hstring(sub));
                meta.FontSize(12.0);
                meta.Foreground(Ui::Brush(p.Titanium));
                LiquidGlass::SetTabularDigits(meta);
                nameCard.Children().Append(meta);
            }
        }
        else if (profilePtr && IsProfileAutoSoftDisconnected(*profilePtr))
        {
            TextBlock meta;
            meta.Text(L"已自动临时断开（异机占用中） · 信号源切回本机时将自动恢复显示拓扑");
            meta.FontSize(12.0);
            meta.Foreground(Ui::Brush(p.Titanium));
            meta.TextWrapping(TextWrapping::Wrap);
            nameCard.Children().Append(meta);
        }

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(nameCard, p));
    }

    // ========================================================================
    // 卡片 2：无线 ADB（排在蓝牙上方，符合先开 ADB 再一键配蓝牙的直觉动线）
    // ========================================================================
    {
        StackPanel adbCard;
        adbCard.Spacing(0.0);

        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        topRow.ColumnDefinitions().Append(c0);
        topRow.ColumnDefinitions().Append(c1);
        topRow.ColumnDefinitions().Append(c2);

        auto wifiWell = LiquidGlass::CreateAirIconWell(L"\uE701", p);
        Grid::SetColumn(wifiWell, 0);
        topRow.Children().Append(wifiWell);

        TextBlock adbTitle;
        adbTitle.Text(L"无线 ADB");
        adbTitle.FontSize(15.0);
        adbTitle.FontWeight(FontWeights::SemiBold());
        adbTitle.Foreground(Ui::Brush(p.Ink));
        adbTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(adbTitle, 1);
        topRow.Children().Append(adbTitle);

        m_adbToggle = LiquidGlass::InkToggle(p, adbEnabled, false);
        m_adbToggle.SetAccessibleName(L"启用无线 ADB");
        m_adbToggle.OnToggled([this, rtKey](bool on) {
            auto& prof = EnsureProfileForCurrentSelection();
            prof.adbEnabled = on;
            auto& r = m_runtimeByKey[rtKey];
            if (!on)
            {
                r.adbVisual = AdbVisualState::Off;
                r.adbMessage.clear();
            }
            else if (!prof.adbAddress.empty() && r.adbVisual == AdbVisualState::Off)
            {
                r.adbVisual = AdbVisualState::Unverified;
            }
            SaveProfilesAndNotify();
            RebuildMonitorsPane();
        });
        Grid::SetColumn(m_adbToggle.Root(), 2);
        topRow.Children().Append(m_adbToggle.Root());

        adbCard.Children().Append(topRow);

        if (adbEnabled)
        {
            adbCard.Children().Append(CreateHairline(p, Thickness{ 0.0, 12.0, 0.0, 12.0 }));

            Grid ipRow;
            ipRow.ColumnSpacing(8.0);
            ColumnDefinition ic0; ic0.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition ic1; ic1.Width(GridLength{ 0.0, GridUnitType::Auto });
            ipRow.ColumnDefinitions().Append(ic0);
            ipRow.ColumnDefinitions().Append(ic1);

            m_adbIpField = TextBox();
            m_adbIpField.PlaceholderText(L"192.168.3.160:5555（端口可省略）");
            m_adbIpField.Text(hstring(adbIp));
            m_adbIpField.MaxLength(64);
            m_adbIpField.IsSpellCheckEnabled(false);
            m_adbIpField.IsTextPredictionEnabled(false);
            StyleAirTextBox(m_adbIpField, p, true);

            m_adbIpField.TextChanged([this, rtKey](auto const&, auto const&) {
                if (m_rebuildingUi || !m_adbIpField) return;
                std::wstring trimmed = Util::Trim(std::wstring(m_adbIpField.Text()));
                auto& prof = EnsureProfileForCurrentSelection();
                prof.adbAddress = Util::WideToUtf8(trimmed);
                auto& r = m_runtimeByKey[rtKey];
                r.adbVisual = trimmed.empty() ? AdbVisualState::Off : AdbVisualState::Unverified;
                r.adbMessage.clear();
                if (auto norm = BleProtocol::NormalizeAdbAddress(prof.adbAddress))
                {
                    m_explicitlyUnboundIps.erase(*norm);
                    m_unassignedIps.erase(
                        std::remove(m_unassignedIps.begin(), m_unassignedIps.end(), *norm),
                        m_unassignedIps.end());
                }
            });

            m_adbIpField.KeyDown([this, rtKey](auto const&, KeyRoutedEventArgs const& args) {
                if (args.Key() == winrt::Windows::System::VirtualKey::Enter && m_adbIpField)
                {
                    ProbeAdbForKey(rtKey, Util::Trim(std::wstring(m_adbIpField.Text())), true);
                    args.Handled(true);
                }
            });

            m_adbIpField.LostFocus([this](auto const&, auto const&) {
                if (m_rebuildingUi || !m_adbIpField) return;
                std::wstring trimmed = Util::Trim(std::wstring(m_adbIpField.Text()));
                if (trimmed.empty())
                {
                    if (auto* prof = FindSelectedProfile())
                    {
                        prof->adbAddress.clear();
                        SaveProfilesAndNotify();
                        if (BuildSidebarSignature() != m_lastSidebarSig)
                        {
                            RebuildSidebar();
                        }
                    }
                    return;
                }
                if (auto norm = Config::Normalize(trimmed))
                {
                    auto& prof = EnsureProfileForCurrentSelection();
                    prof.adbAddress = Util::WideToUtf8(*norm);
                    SaveProfilesAndNotify();
                    if (BuildSidebarSignature() != m_lastSidebarSig)
                    {
                        RebuildSidebar();
                    }
                }
            });

            Grid::SetColumn(m_adbIpField, 0);
            ipRow.Children().Append(m_adbIpField);

            bool isConnecting = (rt.adbVisual == AdbVisualState::Connecting);
            auto connectBtn = LiquidGlass::CreateInkCapsuleButton(
                isConnecting ? L"连接中…" : L"连接",
                p,
                isConnecting ? std::function<void()>{} : std::function<void()>{ [this, rtKey] {
                    if (!m_adbIpField) return;
                    ProbeAdbForKey(rtKey, Util::Trim(std::wstring(m_adbIpField.Text())), true);
                } },
                !adbConnected,
                34.0);
            if (isConnecting)
            {
                connectBtn.Opacity(0.55);
                connectBtn.IsHitTestVisible(false);
            }
            Grid::SetColumn(connectBtn, 1);
            ipRow.Children().Append(connectBtn);

            adbCard.Children().Append(ipRow);

            if (!rt.adbMessage.empty())
            {
                TextBlock statusTxt;
                statusTxt.Text(hstring(rt.adbMessage));
                statusTxt.FontSize(12.0);
                statusTxt.FontWeight(FontWeights::Medium());
                statusTxt.TextWrapping(TextWrapping::Wrap);
                statusTxt.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });
                if (rt.adbVisual == AdbVisualState::Connected)
                {
                    statusTxt.Foreground(Ui::Brush(p.Jade));
                }
                else if (rt.adbVisual == AdbVisualState::Connecting)
                {
                    statusTxt.Foreground(Ui::Brush(p.Titanium));
                }
                else
                {
                    statusTxt.Foreground(Ui::Brush(p.Ember));
                }
                adbCard.Children().Append(statusTxt);
            }
        }

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(adbCard, p));
    }

    // ========================================================================
    // 卡片 3：蓝牙（BLE）—— 二阶段解锁引导 + 双机无损一键配置 + 可折叠高级区
    // ========================================================================
    {
        bool cardUnlocked = ScreenIpBinding::IsBluetoothCardUnlocked(
            adbConnected, bleEnabled, bleDeviceId, bleToken) || rt.bleManualUnlocked;

        StackPanel bleCard;
        bleCard.Spacing(0.0);

        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        topRow.ColumnDefinitions().Append(c0);
        topRow.ColumnDefinitions().Append(c1);
        topRow.ColumnDefinitions().Append(c2);

        auto btWell = LiquidGlass::CreateAirIconWell(L"\uE702", p);
        Grid::SetColumn(btWell, 0);
        topRow.Children().Append(btWell);

        TextBlock btTitle;
        btTitle.Text(L"蓝牙（BLE）");
        btTitle.FontSize(15.0);
        btTitle.FontWeight(FontWeights::SemiBold());
        btTitle.Foreground(Ui::Brush(p.Ink));
        btTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(btTitle, 1);
        topRow.Children().Append(btTitle);

        m_bleToggle = LiquidGlass::InkToggle(p, bleEnabled, false);
        m_bleToggle.SetAccessibleName(L"启用蓝牙（BLE）");
        m_bleToggle.SetEnabled(cardUnlocked && !rt.bleProvisioning);
        m_bleToggle.OnToggled([this, rtKey](bool on) {
            auto& prof = EnsureProfileForCurrentSelection();
            if (on)
            {
                bool alreadyPaired = prof.HasPairedBleCredentials()
                    && (prof.bleToken != BleProtocol::kDefaultBleToken || !prof.bleDeviceId.empty());
                if (!alreadyPaired && Config::Normalize(Util::Utf8ToWide(prof.adbAddress)).has_value())
                {
                    StartBleProvisioningForCurrent();
                    return;
                }
                prof.bleEnabled = true;
                auto& r = m_runtimeByKey[rtKey];
                if (alreadyPaired)
                {
                    r.bleStatusIsError = false;
                    r.bleStatusMessage = prof.bleDeviceId.empty()
                        ? L"✓ 已完成"
                        : (L"✓ 已完成（设备 ID: " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(prof.bleDeviceId)) + L"）");
                }
                else
                {
                    r.bleAdvancedExpanded = true;
                }
                SaveProfilesAndNotify();
                RebuildMonitorsPane();
            }
            else
            {
                prof.bleEnabled = false;
                SaveProfilesAndNotify();
                RebuildMonitorsPane();
            }
        });
        Grid::SetColumn(m_bleToggle.Root(), 2);
        topRow.Children().Append(m_bleToggle.Root());

        bleCard.Children().Append(topRow);

        if (!cardUnlocked)
        {
            // 未解锁柔和提示条 + 断网手工填写小入口
            StackPanel lockBox;
            lockBox.Spacing(8.0);

            StackPanel lockRow;
            lockRow.Orientation(Orientation::Horizontal);
            lockRow.Spacing(8.0);

            FontIcon lockIcon;
            lockIcon.FontFamily(LiquidGlass::IconFontFamily());
            lockIcon.Glyph(L"\uE72E");
            lockIcon.FontSize(13.0);
            lockIcon.Foreground(Ui::Brush(p.Titanium));
            lockIcon.VerticalAlignment(VerticalAlignment::Top);
            lockIcon.Margin(Thickness{ 0.0, 2.0, 0.0, 0.0 });
            lockRow.Children().Append(lockIcon);

            TextBlock lockText;
            lockText.Text(L"请先启用并连接上方「无线 ADB」，即可一键自动部署并配对蓝牙（配对完成后可随时关闭无线 ADB 独立断网使用）。");
            lockText.FontSize(12.0);
            lockText.Foreground(Ui::Brush(p.Titanium));
            lockText.TextWrapping(TextWrapping::Wrap);
            lockRow.Children().Append(lockText);
            lockBox.Children().Append(lockRow);

            auto manualEntryBtn = LiquidGlass::CreateInkCapsuleButton(
                L"已有配对码？手动填写",
                p,
                [this, rtKey] {
                    auto& r = m_runtimeByKey[rtKey];
                    r.bleManualUnlocked = true;
                    r.bleAdvancedExpanded = true;
                    RebuildMonitorDetail();
                },
                false,
                26.0);
            manualEntryBtn.HorizontalAlignment(HorizontalAlignment::Left);
            manualEntryBtn.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
            lockBox.Children().Append(manualEntryBtn);

            auto lockTile = LiquidGlass::CreateAirInnerTile(lockBox, p, Ui::kInnerTileRadius, 10.0);
            lockTile.Margin(Thickness{ 0.0, 12.0, 0.0, 0.0 });
            bleCard.Children().Append(lockTile);
        }
        else
        {
            // 鉴权失败修复提示条
            if (snapBleAuthFailed)
            {
                Grid repairRow;
                repairRow.ColumnSpacing(8.0);
                ColumnDefinition rc0; rc0.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition rc1; rc1.Width(GridLength{ 0.0, GridUnitType::Auto });
                repairRow.ColumnDefinitions().Append(rc0);
                repairRow.ColumnDefinitions().Append(rc1);

                TextBlock authErr;
                authErr.Text(m_snapshot.bleRepairing
                    ? (m_snapshot.bleRepairMessage[0] ? hstring(m_snapshot.bleRepairMessage) : hstring(L"正在通过 ADB 同步修复蓝牙配对…"))
                    : hstring(L"蓝牙配对 Token 失效，可一键通过无线 ADB 重新同步"));
                authErr.FontSize(12.0);
                authErr.FontWeight(FontWeights::Medium());
                authErr.Foreground(Ui::Brush(p.Ember));
                authErr.TextWrapping(TextWrapping::Wrap);
                authErr.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(authErr, 0);
                repairRow.Children().Append(authErr);

                if (!m_snapshot.bleRepairing)
                {
                    auto repairBtn = LiquidGlass::CreateInkCapsuleButton(
                        L"通过 ADB 同步修复",
                        p,
                        [this] {
                            if (OnCommand && m_snapshot.canRepairBleViaAdb)
                            {
                                OnCommand(TrayProtocol::Command::RepairBleAuth, 0);
                            }
                            else
                            {
                                StartBleProvisioningForCurrent();
                            }
                        },
                        true,
                        28.0);
                    Grid::SetColumn(repairBtn, 1);
                    repairRow.Children().Append(repairBtn);
                }

                Border repairBanner;
                repairBanner.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
                repairBanner.Padding(LiquidGlass::UniformThickness(10.0));
                repairBanner.Background(Ui::Brush(p.EmberWash));
                repairBanner.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });
                repairBanner.Child(repairRow);
                bleCard.Children().Append(repairBanner);
            }

            // 当前蓝牙状态文案
            std::wstring statusMsg = rt.bleStatusMessage;
            bool statusErr = rt.bleStatusIsError;
            if (!rt.bleProvisioning && statusMsg.empty() && blePaired && bleEnabled)
            {
                statusMsg = bleDeviceId.empty()
                    ? L"✓ 已完成"
                    : (L"✓ 已完成（设备 ID: " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(bleDeviceId)) + L"）");
                statusErr = false;
            }
            if (rt.bleProvisioning || !statusMsg.empty())
            {
                TextBlock bleStatus;
                bleStatus.Text(hstring(rt.bleProvisioning
                    ? (statusMsg.empty() ? L"正在通过 ADB 一键配置蓝牙…" : statusMsg)
                    : statusMsg));
                bleStatus.FontSize(12.0);
                bleStatus.FontWeight(FontWeights::Medium());
                bleStatus.TextWrapping(TextWrapping::Wrap);
                bleStatus.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });
                bleStatus.Foreground(Ui::Brush(
                    rt.bleProvisioning ? p.Titanium : (statusErr ? p.Ember : p.Jade)));
                bleCard.Children().Append(bleStatus);
            }

            // 操作按钮行：「通过 ADB 一键配置（推荐）」+ 可折叠「高级 / 手动扫描配置」
            StackPanel actionRow;
            actionRow.Orientation(Orientation::Horizontal);
            actionRow.Spacing(8.0);
            actionRow.Margin(Thickness{ 0.0, 12.0, 0.0, 0.0 });

            bool hasValidAdbAddr = Config::Normalize(adbIp).has_value();
            if (hasValidAdbAddr)
            {
                auto provisionBtn = LiquidGlass::CreateInkCapsuleButton(
                    rt.bleProvisioning ? L"正在配置…" : L"通过 ADB 一键配置（推荐）",
                    p,
                    rt.bleProvisioning ? std::function<void()>{} : std::function<void()>{ [this] { StartBleProvisioningForCurrent(); } },
                    !blePaired && !snapBleAuthFailed,
                    30.0);
                if (rt.bleProvisioning)
                {
                    provisionBtn.Opacity(0.55);
                    provisionBtn.IsHitTestVisible(false);
                }
                actionRow.Children().Append(provisionBtn);
            }

            auto advToggleBtn = LiquidGlass::CreateInkCapsuleButton(
                rt.bleAdvancedExpanded ? L"收起高级配置" : L"高级 / 手动扫描配置",
                p,
                [this, rtKey] {
                    auto& r = m_runtimeByKey[rtKey];
                    r.bleAdvancedExpanded = !r.bleAdvancedExpanded;
                    if (!r.bleAdvancedExpanded)
                    {
                        StopBleDiscovery();
                    }
                    RebuildMonitorDetail();
                },
                false,
                30.0,
                rt.bleAdvancedExpanded ? L"\uE70E" : L"\uE70D");
            actionRow.Children().Append(advToggleBtn);

            bleCard.Children().Append(actionRow);

            // 可折叠高级 / 手动扫描与凭据编辑区
            if (rt.bleAdvancedExpanded)
            {
                bleCard.Children().Append(CreateHairline(p, Thickness{ 0.0, 12.0, 0.0, 10.0 }));

                StackPanel advPanel;
                advPanel.Spacing(10.0);

                // 附近 BLE 广播实时扫描行
                Grid scanRow;
                scanRow.ColumnSpacing(8.0);
                ColumnDefinition sc0; sc0.Width(GridLength{ 0.0, GridUnitType::Auto });
                ColumnDefinition sc1; sc1.Width(GridLength{ 1.0, GridUnitType::Star });
                scanRow.ColumnDefinitions().Append(sc0);
                scanRow.ColumnDefinitions().Append(sc1);

                m_bleScanButtonHost = Grid();
                m_bleScanButtonHost.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                    m_bleScanning ? L"停止扫描" : L"扫描附近蓝牙",
                    p,
                    [this] { ToggleBleDiscovery(); },
                    false,
                    28.0));
                Grid::SetColumn(m_bleScanButtonHost, 0);
                scanRow.Children().Append(m_bleScanButtonHost);

                m_bleScanStatusText = TextBlock();
                m_bleScanStatusText.Text(m_bleScanning
                    ? L"正在搜索附近开启 MiDisplay BLE 的显示器…"
                    : L"点选扫描到的显示器可自动填入短 ID 与蓝牙地址");
                m_bleScanStatusText.FontSize(12.0);
                m_bleScanStatusText.Foreground(Ui::Brush(p.Titanium));
                m_bleScanStatusText.TextWrapping(TextWrapping::Wrap);
                m_bleScanStatusText.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(m_bleScanStatusText, 1);
                scanRow.Children().Append(m_bleScanStatusText);
                advPanel.Children().Append(scanRow);

                m_bleScanListPanel = StackPanel();
                m_bleScanListPanel.Spacing(6.0);
                m_bleScanListPanel.Visibility(Visibility::Collapsed);
                advPanel.Children().Append(m_bleScanListPanel);

                // 手动设备短 ID + 配对 Token 输入框
                m_bleDeviceIdField = TextBox();
                m_bleDeviceIdField.PlaceholderText(L"设备短 ID（如 A3F9-1C02，留空自动匹配）");
                m_bleDeviceIdField.Text(hstring(Util::Utf8ToWide(
                    bleDeviceId.empty() ? "" : BleProtocol::FormatDeviceId(bleDeviceId))));
                m_bleDeviceIdField.MaxLength(16);
                m_bleDeviceIdField.IsSpellCheckEnabled(false);
                m_bleDeviceIdField.IsTextPredictionEnabled(false);
                StyleAirTextBox(m_bleDeviceIdField, p, true);
                advPanel.Children().Append(m_bleDeviceIdField);

                Grid tokenRow;
                tokenRow.ColumnSpacing(8.0);
                ColumnDefinition tk0; tk0.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition tk1; tk1.Width(GridLength{ 0.0, GridUnitType::Auto });
                tokenRow.ColumnDefinitions().Append(tk0);
                tokenRow.ColumnDefinitions().Append(tk1);

                m_bleTokenField = TextBox();
                m_bleTokenField.PlaceholderText(L"配对 Token（显示器 MiDisplay BLE 页面显示）");
                bool hideDefaultPlaceholder = (bleToken == BleProtocol::kDefaultBleToken && !blePaired);
                m_bleTokenField.Text(hstring(hideDefaultPlaceholder ? L"" : Util::Utf8ToWide(bleToken)));
                m_bleTokenField.MaxLength(113);
                m_bleTokenField.IsSpellCheckEnabled(false);
                m_bleTokenField.IsTextPredictionEnabled(false);
                StyleAirTextBox(m_bleTokenField, p, true);
                m_bleTokenField.KeyDown([this](auto const&, KeyRoutedEventArgs const& args) {
                    if (args.Key() == winrt::Windows::System::VirtualKey::Enter)
                    {
                        SaveManualBleConfigForCurrent();
                        args.Handled(true);
                    }
                });
                Grid::SetColumn(m_bleTokenField, 0);
                tokenRow.Children().Append(m_bleTokenField);

                auto saveBleBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"保存配对",
                    p,
                    [this] { SaveManualBleConfigForCurrent(); },
                    true,
                    34.0);
                Grid::SetColumn(saveBleBtn, 1);
                tokenRow.Children().Append(saveBleBtn);
                advPanel.Children().Append(tokenRow);

                bleCard.Children().Append(advPanel);

                if (!m_lastBleDevices.empty())
                {
                    RenderDiscoveredBleDevices(m_lastBleDevices);
                }
            }
        }

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(bleCard, p));
    }

    m_rebuildingUi = false;
}

void SettingsWindow::RebuildExternalMonitorDetail(SystemDisplay::DisplayInfo const& disp)
{
    auto const& p = m_palette;
    std::wstring const keyCopy = disp.stableKey;
    std::wstring const edidHwId = disp.EdidHardwareId();
    auto pref = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
    auto const* snapSlot = FindSnapshotPhysicalSlot(keyCopy);

    bool const ddcHwSupported = snapSlot ? snapSlot->ddcHardwareSupported : false;
    bool const ddcVolSupported = snapSlot ? snapSlot->ddcVolumeSupported : false;
    bool const isDdcActive = snapSlot
        ? (snapSlot->backend == TrayProtocol::DisplayBackend::Ddc)
        : (!pref.forceSoftwareGamma && ddcHwSupported);
    uint8_t const anchoredCode = (snapSlot && snapSlot->anchoredLocalInputCode != 0)
        ? snapSlot->anchoredLocalInputCode
        : pref.anchoredLocalInputCode.value_or(0);

    // ========================================================================
    // 卡片 1：外接显示器信息 + 后端探测与控制模式（DDC/CI 硬件控制 / 软件调光模式）
    // ========================================================================
    {
        StackPanel card;
        card.Spacing(14.0);

        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c3; c3.Width(GridLength{ 0.0, GridUnitType::Auto });
        topRow.ColumnDefinitions().Append(c0);
        topRow.ColumnDefinitions().Append(c1);
        topRow.ColumnDefinitions().Append(c2);
        topRow.ColumnDefinitions().Append(c3);

        auto iconWell = LiquidGlass::CreateAirIconWell(L"\uE7F4", p);
        Grid::SetColumn(iconWell, 0);
        topRow.Children().Append(iconWell);

        StackPanel titleCol;
        titleCol.Spacing(2.0);
        titleCol.VerticalAlignment(VerticalAlignment::Center);

        TextBlock titleTxt;
        titleTxt.Text(hstring(disp.friendlyName.empty() ? disp.gdiDeviceName : disp.friendlyName));
        titleTxt.FontSize(15.0);
        titleTxt.FontWeight(FontWeights::SemiBold());
        titleTxt.Foreground(Ui::Brush(p.Ink));
        titleTxt.MaxLines(1);
        titleTxt.TextTrimming(TextTrimming::CharacterEllipsis);
        titleCol.Children().Append(titleTxt);

        std::wstring metaLine = disp.Subtitle();
        if (!edidHwId.empty())
        {
            metaLine = metaLine.empty() ? (L"EDID " + edidHwId) : (metaLine + L" · EDID " + edidHwId);
        }
        TextBlock subTxt;
        subTxt.Text(hstring(metaLine));
        subTxt.FontSize(11.5);
        subTxt.Foreground(Ui::Brush(p.Titanium));
        titleCol.Children().Append(subTxt);

        Grid::SetColumn(titleCol, 1);
        topRow.Children().Append(titleCol);

        std::wstring badgeText = isDdcActive ? L"DDC/CI 硬件控制" : L"软件调光模式";
        m_lastStatusBadgeText = badgeText;
        m_lastStatusBadgeOnline = isDdcActive;
        m_lastStatusBadgeError = false;
        m_statusBadgeInitialized = true;

        m_statusPillHost = Grid();
        m_statusPillHost.VerticalAlignment(VerticalAlignment::Center);
        m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(badgeText, isDdcActive, p, false));
        Grid::SetColumn(m_statusPillHost, 2);
        topRow.Children().Append(m_statusPillHost);

        auto identifyBtn = LiquidGlass::CreateInkCapsuleButton(
            L"识别",
            p,
            [this] { IdentifySelectedDisplay(); },
            false,
            28.0);
        identifyBtn.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        Grid::SetColumn(identifyBtn, 3);
        topRow.Children().Append(identifyBtn);

        card.Children().Append(topRow);
        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 操作行：重新探测 DDC/CI
        Grid probeRow;
        probeRow.ColumnSpacing(12.0);
        ColumnDefinition pc0; pc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition pc1; pc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        probeRow.ColumnDefinitions().Append(pc0);
        probeRow.ColumnDefinitions().Append(pc1);

        StackPanel probeTextCol;
        probeTextCol.Spacing(2.0);
        TextBlock probeTitle;
        probeTitle.Text(L"控制通道探测");
        probeTitle.FontSize(13.5);
        probeTitle.FontWeight(FontWeights::SemiBold());
        probeTitle.Foreground(Ui::Brush(p.Ink));
        probeTextCol.Children().Append(probeTitle);

        TextBlock probeDesc;
        std::wstring probeSummary = isDdcActive
            ? (ddcVolSupported ? L"已通过 DXVA2 硬件总线连接（支持亮度、音量与单向切源）。"
                               : L"已通过 DXVA2 硬件总线连接（支持亮度与单向切源，未检测到内置扬声器）。")
            : (pref.forceSoftwareGamma
                ? L"当前已手动强制使用软件 Gamma 调光模式。"
                : L"未检测到 DDC/CI 亮度支持，已自动降级为软件 Gamma 调光模式。");
        probeDesc.Text(hstring(probeSummary));
        probeDesc.FontSize(12.0);
        probeDesc.Foreground(Ui::Brush(p.Titanium));
        probeDesc.TextWrapping(TextWrapping::Wrap);
        probeTextCol.Children().Append(probeDesc);
        Grid::SetColumn(probeTextCol, 0);
        probeRow.Children().Append(probeTextCol);

        auto reprobeBtn = LiquidGlass::CreateInkCapsuleButton(
            L"重新探测",
            p,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::ReprobeDdc, -1);
            },
            false,
            30.0);
        reprobeBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(reprobeBtn, 1);
        probeRow.Children().Append(reprobeBtn);
        card.Children().Append(probeRow);

        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 开关 1：强制软件调光模式
        Grid gammaRow;
        gammaRow.ColumnSpacing(12.0);
        ColumnDefinition gc0; gc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition gc1; gc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        gammaRow.ColumnDefinitions().Append(gc0);
        gammaRow.ColumnDefinitions().Append(gc1);

        StackPanel gammaTextCol;
        gammaTextCol.Spacing(2.0);
        TextBlock gammaTitle;
        gammaTitle.Text(L"强制软件调光模式");
        gammaTitle.FontSize(13.5);
        gammaTitle.FontWeight(FontWeights::SemiBold());
        gammaTitle.Foreground(Ui::Brush(p.Ink));
        gammaTextCol.Children().Append(gammaTitle);

        TextBlock gammaDesc;
        gammaDesc.Text(L"跳过 DDC/CI 硬件亮度，改用系统 Gamma 曲线调节 0–100% 亮度（退出时自动无损还原）。");
        gammaDesc.FontSize(12.0);
        gammaDesc.Foreground(Ui::Brush(p.Titanium));
        gammaDesc.TextWrapping(TextWrapping::Wrap);
        gammaTextCol.Children().Append(gammaDesc);
        Grid::SetColumn(gammaTextCol, 0);
        gammaRow.Children().Append(gammaTextCol);

        m_extForceGammaToggle = LiquidGlass::InkToggle(p, pref.forceSoftwareGamma, false);
        m_extForceGammaToggle.SetAccessibleName(L"强制软件调光模式");
        m_extForceGammaToggle.OnToggled([this, keyCopy, edidHwId](bool on) {
            auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
            updated.forceSoftwareGamma = on;
            Config::UpsertExternalDisplayPref(updated);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadExternalDisplayPrefs, 0);
            RebuildMonitorsPane();
        });
        Grid::SetColumn(m_extForceGammaToggle.Root(), 1);
        gammaRow.Children().Append(m_extForceGammaToggle.Root());
        card.Children().Append(gammaRow);

        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 开关 2：接管键盘音量键
        Grid volRow;
        volRow.ColumnSpacing(12.0);
        ColumnDefinition vc0; vc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition vc1; vc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        volRow.ColumnDefinitions().Append(vc0);
        volRow.ColumnDefinitions().Append(vc1);

        StackPanel volTextCol;
        volTextCol.Spacing(2.0);
        TextBlock volTitle;
        volTitle.Text(L"接管键盘音量键");
        volTitle.FontSize(13.5);
        volTitle.FontWeight(FontWeights::SemiBold());
        volTitle.Foreground(Ui::Brush(p.Ink));
        volTextCol.Children().Append(volTitle);

        TextBlock volDesc;
        volDesc.Text(ddcVolSupported
            ? L"光标停在此屏幕时，键盘音量键将通过 DDC/CI（VCP 0x62/0x8D）控制显示器扬声器。"
            : L"开启后若显示器支持 DDC/CI 音频控制，光标停在此屏幕时接管音量键；否则放行给系统。");
        volDesc.FontSize(12.0);
        volDesc.Foreground(Ui::Brush(p.Titanium));
        volDesc.TextWrapping(TextWrapping::Wrap);
        volTextCol.Children().Append(volDesc);
        Grid::SetColumn(volTextCol, 0);
        volRow.Children().Append(volTextCol);

        m_extCaptureVolumeToggle = LiquidGlass::InkToggle(p, pref.captureVolumeKeys, false);
        m_extCaptureVolumeToggle.SetAccessibleName(L"接管键盘音量键");
        m_extCaptureVolumeToggle.OnToggled([this, keyCopy, edidHwId](bool on) {
            auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
            updated.captureVolumeKeys = on;
            Config::UpsertExternalDisplayPref(updated);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadExternalDisplayPrefs, 0);
        });
        Grid::SetColumn(m_extCaptureVolumeToggle.Root(), 1);
        volRow.Children().Append(m_extCaptureVolumeToggle.Root());
        card.Children().Append(volRow);

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(card, p, Ui::kCardRadius, Ui::kHeroCardPadding));
    }

    // ========================================================================
    // 卡片 2：自定义 VCP 0x60 输入源端口编辑器（覆写名称 / 追加非标厂商码）
    // ========================================================================
    {
        StackPanel portCard;
        portCard.Spacing(12.0);

        Grid headRow;
        headRow.ColumnSpacing(10.0);
        ColumnDefinition hc0; hc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition hc1; hc1.Width(GridLength{ 1.0, GridUnitType::Star });
        headRow.ColumnDefinitions().Append(hc0);
        headRow.ColumnDefinitions().Append(hc1);

        auto portIcon = LiquidGlass::CreateAirIconWell(L"\uE839", p);
        Grid::SetColumn(portIcon, 0);
        headRow.Children().Append(portIcon);

        StackPanel headTextCol;
        headTextCol.Spacing(2.0);
        headTextCol.VerticalAlignment(VerticalAlignment::Center);
        TextBlock portTitle;
        portTitle.Text(L"自定义输入源端口（VCP 0x60）");
        portTitle.FontSize(15.0);
        portTitle.FontWeight(FontWeights::SemiBold());
        portTitle.Foreground(Ui::Brush(p.Ink));
        headTextCol.Children().Append(portTitle);

        std::wstring anchorLine = L"未配对 Peer Link 时为单向切出；可自定义厂商非标端口码或覆盖端口名称。";
        if (anchoredCode != 0)
        {
            anchorLine = L"本机当前锚定端口："
                + DdcProtocol::StandardMccsInputLabel(anchoredCode, edidHwId)
                + L" (" + DdcProtocol::Detail::FormatHexByteWide(anchoredCode) + L") · "
                + anchorLine;
        }
        TextBlock portSub;
        portSub.Text(hstring(anchorLine));
        portSub.FontSize(11.5);
        portSub.Foreground(Ui::Brush(p.Titanium));
        portSub.TextWrapping(TextWrapping::Wrap);
        headTextCol.Children().Append(portSub);

        Grid::SetColumn(headTextCol, 1);
        headRow.Children().Append(headTextCol);
        portCard.Children().Append(headRow);

        // 已配置的自定义端口列表
        if (!pref.customInputPorts.empty())
        {
            StackPanel listBox;
            listBox.Spacing(6.0);
            for (auto const& cp : pref.customInputPorts)
            {
                Grid itemRow;
                itemRow.ColumnSpacing(10.0);
                ColumnDefinition ic0; ic0.Width(GridLength{ 0.0, GridUnitType::Auto });
                ColumnDefinition ic1; ic1.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition ic2; ic2.Width(GridLength{ 0.0, GridUnitType::Auto });
                itemRow.ColumnDefinitions().Append(ic0);
                itemRow.ColumnDefinitions().Append(ic1);
                itemRow.ColumnDefinitions().Append(ic2);

                Border codePill;
                codePill.CornerRadius(LiquidGlass::UniformRadius(8.0));
                codePill.Padding(Thickness{ 8.0, 3.0, 8.0, 3.0 });
                codePill.Background(Ui::Brush(p.Surface));
                codePill.BorderThickness(LiquidGlass::UniformThickness(1.0));
                codePill.BorderBrush(Ui::Brush(p.Hairline));
                codePill.VerticalAlignment(VerticalAlignment::Center);
                TextBlock codeTxt;
                codeTxt.Text(hstring(DdcProtocol::Detail::FormatHexByteWide(cp.code)));
                codeTxt.FontSize(12.0);
                codeTxt.FontWeight(FontWeights::SemiBold());
                codeTxt.Foreground(Ui::Brush(p.Ink));
                LiquidGlass::SetTabularDigits(codeTxt);
                codePill.Child(codeTxt);
                Grid::SetColumn(codePill, 0);
                itemRow.Children().Append(codePill);

                TextBlock labelTxt;
                labelTxt.Text(hstring(Util::Utf8ToWide(cp.labelUtf8)));
                labelTxt.FontSize(13.0);
                labelTxt.FontWeight(FontWeights::Medium());
                labelTxt.Foreground(Ui::Brush(p.Ink));
                labelTxt.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(labelTxt, 1);
                itemRow.Children().Append(labelTxt);

                uint8_t removeCode = cp.code;
                auto removeBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"移除",
                    p,
                    [this, keyCopy, edidHwId, removeCode] {
                        auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
                        auto& vec = updated.customInputPorts;
                        vec.erase(std::remove_if(vec.begin(), vec.end(),
                            [removeCode](DdcProtocol::CustomInputPort const& item) {
                                return item.code == removeCode;
                            }), vec.end());
                        Config::UpsertExternalDisplayPref(updated);
                        if (OnCommand) OnCommand(TrayProtocol::Command::ReloadExternalDisplayPrefs, 0);
                        RebuildMonitorDetail();
                    },
                    false,
                    26.0);
                removeBtn.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
                Grid::SetColumn(removeBtn, 2);
                itemRow.Children().Append(removeBtn);

                listBox.Children().Append(LiquidGlass::CreateAirInnerTile(itemRow, p, Ui::kInnerTileRadius, 8.0, false, false));
            }
            portCard.Children().Append(listBox);
        }

        // 新增自定义端口行
        Grid addRow;
        addRow.ColumnSpacing(8.0);
        ColumnDefinition ac0; ac0.Width(GridLength{ 96.0, GridUnitType::Pixel });
        ColumnDefinition ac1; ac1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition ac2; ac2.Width(GridLength{ 0.0, GridUnitType::Auto });
        addRow.ColumnDefinitions().Append(ac0);
        addRow.ColumnDefinitions().Append(ac1);
        addRow.ColumnDefinitions().Append(ac2);

        m_ddcPortCodeField = TextBox();
        m_ddcPortCodeField.PlaceholderText(L"0x1B");
        m_ddcPortCodeField.MaxLength(6);
        m_ddcPortCodeField.IsSpellCheckEnabled(false);
        StyleAirTextBox(m_ddcPortCodeField, p, true);
        Grid::SetColumn(m_ddcPortCodeField, 0);
        addRow.Children().Append(m_ddcPortCodeField);

        m_ddcPortLabelField = TextBox();
        m_ddcPortLabelField.PlaceholderText(L"端口名称（如 MacBook / USB-C）");
        m_ddcPortLabelField.MaxLength(20);
        m_ddcPortLabelField.IsSpellCheckEnabled(false);
        StyleAirTextBox(m_ddcPortLabelField, p, false);
        Grid::SetColumn(m_ddcPortLabelField, 1);
        addRow.Children().Append(m_ddcPortLabelField);

        auto addBtn = LiquidGlass::CreateInkCapsuleButton(
            L"添加端口",
            p,
            [this, keyCopy, edidHwId] {
                if (!m_ddcPortCodeField || !m_ddcPortLabelField) return;
                std::string rawCode = Util::WideToUtf8(std::wstring(m_ddcPortCodeField.Text()));
                auto parsed = DdcProtocol::ParseInputCodeString(rawCode);
                if (!parsed)
                {
                    if (m_ddcPortErrorText)
                    {
                        m_ddcPortErrorText.Text(L"请输入有效的十六进制 VCP 0x60 端口码（0x01–0xFE，如 0x1B）。");
                        m_ddcPortErrorText.Visibility(Visibility::Visible);
                    }
                    return;
                }
                std::wstring trimmedLabel = Util::Trim(std::wstring(m_ddcPortLabelField.Text()));
                if (trimmedLabel.empty())
                {
                    trimmedLabel = DdcProtocol::StandardMccsInputLabel(*parsed, edidHwId);
                }
                auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
                bool replaced = false;
                for (auto& existing : updated.customInputPorts)
                {
                    if (existing.code == *parsed)
                    {
                        existing.labelUtf8 = Util::WideToUtf8(trimmedLabel);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced)
                {
                    updated.customInputPorts.push_back(DdcProtocol::CustomInputPort{
                        *parsed,
                        Util::WideToUtf8(trimmedLabel),
                    });
                }
                Config::UpsertExternalDisplayPref(updated);
                if (OnCommand) OnCommand(TrayProtocol::Command::ReloadExternalDisplayPrefs, 0);
                RebuildMonitorDetail();
            },
            true,
            34.0);
        addBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(addBtn, 2);
        addRow.Children().Append(addBtn);
        portCard.Children().Append(addRow);

        m_ddcPortErrorText = TextBlock();
        m_ddcPortErrorText.FontSize(11.5);
        m_ddcPortErrorText.Foreground(Ui::Brush(p.Ember));
        m_ddcPortErrorText.Visibility(Visibility::Collapsed);
        portCard.Children().Append(m_ddcPortErrorText);

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(portCard, p, Ui::kCardRadius, Ui::kHeroCardPadding));
    }
}

void SettingsWindow::RefreshLiveIndicatorsFromSnapshot()
{
    if (!m_statusPillHost) return;
    if (auto const* physDisp = FindSelectedPhysicalDisplay(); physDisp && !physDisp->IsConfigurableSmartMonitor())
    {
        auto const* snapSlot = FindSnapshotPhysicalSlot(physDisp->stableKey);
        bool isDdc = snapSlot && (snapSlot->backend == TrayProtocol::DisplayBackend::Ddc);
        std::wstring text = isDdc ? L"DDC/CI 硬件控制" : L"软件调光模式";
        if (!m_statusBadgeInitialized || text != m_lastStatusBadgeText || isDdc != m_lastStatusBadgeOnline)
        {
            m_lastStatusBadgeText = text;
            m_lastStatusBadgeOnline = isDdc;
            m_lastStatusBadgeError = false;
            m_statusBadgeInitialized = true;
            m_statusPillHost.Children().Clear();
            m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(text, isDdc, m_palette, false));
        }
        if (m_draggingPayload.empty())
        {
            std::wstring sig = BuildSidebarSignature();
            if (sig != m_lastSidebarSig)
            {
                RebuildSidebar();
            }
        }
        return;
    }

    auto const* profilePtr = FindSelectedProfile();
    std::wstring rtKey = CurrentSelectionRuntimeKey();
    ScreenRuntimeState const& rt = m_runtimeByKey[rtKey];

    StatusBadgeInfo badge = ComputeStatusBadge(profilePtr, rt);
    if (!m_statusBadgeInitialized ||
        badge.text != m_lastStatusBadgeText ||
        badge.online != m_lastStatusBadgeOnline ||
        badge.error != m_lastStatusBadgeError)
    {
        m_lastStatusBadgeText = badge.text;
        m_lastStatusBadgeOnline = badge.online;
        m_lastStatusBadgeError = badge.error;
        m_statusBadgeInitialized = true;
        m_statusPillHost.Children().Clear();
        m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(badge.text, badge.online, m_palette, badge.error));
    }

    if (m_draggingPayload.empty())
    {
        std::wstring sig = BuildSidebarSignature();
        if (sig != m_lastSidebarSig)
        {
            RebuildSidebar();
        }
    }
}

void SettingsWindow::HandleIpDropPayload(std::wstring const& payload, std::wstring const& targetDisplayKey)
{
    constexpr std::wstring_view kScreenPrefix = L"screen:";
    constexpr std::wstring_view kPoolPrefix = L"pool:";

    if (payload.rfind(kScreenPrefix, 0) == 0)
    {
        std::wstring fromKey = payload.substr(kScreenPrefix.size());
        auto result = ScreenIpBinding::MoveOrSwapScreenBinding(
            fromKey,
            targetDisplayKey,
            m_physicalDisplays,
            m_bindableProfiles,
            m_unassignedIps);
        if (!result.changed) return;

        m_bindableProfiles = std::move(result.profiles);
        m_unassignedIps = std::move(result.unassignedIps);

        // 同步交换/迁移两块屏幕对应的运行时探测状态
        ScreenRuntimeState fromRt = m_runtimeByKey[fromKey];
        ScreenRuntimeState toRt = m_runtimeByKey[targetDisplayKey];
        m_runtimeByKey[targetDisplayKey] = fromRt;
        auto stillHasFrom = ScreenIpBinding::FindProfileForScreen(fromKey, m_physicalDisplays, m_bindableProfiles);
        if (stillHasFrom.has_value())
        {
            m_runtimeByKey[fromKey] = toRt;
        }
        else
        {
            m_runtimeByKey.erase(fromKey);
        }

        m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
        m_selectedDisplayKey = targetDisplayKey;
        m_selectedOfflineProfileId.clear();
        SaveProfilesAndNotify();
        RebuildMonitorsPane();
        return;
    }

    if (payload.rfind(kPoolPrefix, 0) == 0)
    {
        std::string utf8Ip = Util::WideToUtf8(payload.substr(kPoolPrefix.size()));
        BindPoolIpToDisplay(targetDisplayKey, utf8Ip);
    }
}

void SettingsWindow::BindPoolIpToDisplay(std::wstring const& targetDisplayKey, std::string const& utf8Ip)
{
    auto result = ScreenIpBinding::BindIpToScreen(
        targetDisplayKey,
        utf8Ip,
        m_physicalDisplays,
        m_bindableProfiles,
        m_unassignedIps,
        Config::GenerateId);
    if (!result.changed) return;

    m_bindableProfiles = std::move(result.profiles);
    m_unassignedIps = std::move(result.unassignedIps);
    if (auto norm = BleProtocol::NormalizeAdbAddress(utf8Ip))
    {
        m_explicitlyUnboundIps.erase(*norm);
    }

    m_selectionKind = SidebarSelectionKind::PhysicalDisplay;
    m_selectedDisplayKey = targetDisplayKey;
    m_selectedOfflineProfileId.clear();

    auto& rt = m_runtimeByKey[targetDisplayKey];
    rt.adbVisual = AdbVisualState::Unverified;
    rt.adbMessage.clear();

    SaveProfilesAndNotify();
    RebuildMonitorsPane();

    // 绑定后立即发起后台连接验证
    ProbeAdbForKey(targetDisplayKey, Util::Utf8ToWide(utf8Ip), false);
}

void SettingsWindow::HandleUnbindScreenIp(std::wstring const& displayKey)
{
    auto unbind = ScreenIpBinding::UnbindScreenIp(
        displayKey,
        m_physicalDisplays,
        m_bindableProfiles,
        m_unassignedIps);
    if (!unbind.state.changed) return;

    m_bindableProfiles = std::move(unbind.state.profiles);
    m_unassignedIps = std::move(unbind.state.unassignedIps);
    if (unbind.unboundIp && !unbind.unboundIp->empty())
    {
        m_explicitlyUnboundIps.insert(*unbind.unboundIp);
    }

    auto& rt = m_runtimeByKey[displayKey];
    rt.adbVisual = AdbVisualState::Off;
    rt.adbMessage.clear();
    rt.adbLatencyMs = -1;

    SaveProfilesAndNotify();
    RebuildMonitorsPane();
}

void SettingsWindow::IdentifySelectedDisplay()
{
    if (!OnCommand) return;
    auto const* physDisp = FindSelectedPhysicalDisplay();
    if (!physDisp) return;

    // 优先在快照的 physicalDisplays 中按 stableKey 精确匹配（传入 100 + index）
    if (m_hasSnapshot)
    {
        for (int i = 0; i < m_snapshot.physicalDisplayCount && i < TrayProtocol::MaxMonitors; ++i)
        {
            if (physDisp->stableKey == m_snapshot.physicalDisplays[i].stableKey)
            {
                OnCommand(TrayProtocol::Command::IdentifyMonitor, 100 + i);
                return;
            }
        }
    }

    // 回退按本地有序物理屏索引
    for (size_t i = 0; i < m_physicalDisplays.size(); ++i)
    {
        if (m_physicalDisplays[i].stableKey == physDisp->stableKey)
        {
            OnCommand(TrayProtocol::Command::IdentifyMonitor, 100 + static_cast<int>(i));
            return;
        }
    }

    if (auto const* prof = FindSelectedProfile())
    {
        if (auto idx = FindProfileIndexById(prof->id))
        {
            OnCommand(TrayProtocol::Command::IdentifyMonitor, *idx);
        }
    }
}

void SettingsWindow::AddManualMonitorProfile()
{
    ScreenIpBinding::BindableProfile created;
    created.id = Config::GenerateId();
    created.name = L"显示器 " + std::to_wstring(m_bindableProfiles.size() + 1);
    created.adbEnabled = true;
    created.bleEnabled = false;
    created.bleToken = std::string(BleProtocol::kDefaultBleToken);
    std::string newId = created.id;
    m_bindableProfiles.push_back(std::move(created));

    m_selectionKind = SidebarSelectionKind::OfflineProfile;
    m_selectedOfflineProfileId = newId;
    m_selectedDisplayKey.clear();

    SaveProfilesAndNotify();
    RebuildMonitorsPane();
}

void SettingsWindow::DeleteSelectedOfflineProfile()
{
    if (m_selectionKind != SidebarSelectionKind::OfflineProfile || m_selectedOfflineProfileId.empty())
    {
        return;
    }
    std::string targetId = m_selectedOfflineProfileId;
    m_bindableProfiles.erase(
        std::remove_if(m_bindableProfiles.begin(), m_bindableProfiles.end(),
            [&targetId](ScreenIpBinding::BindableProfile const& p) { return p.id == targetId; }),
        m_bindableProfiles.end());
    m_runtimeByKey.erase(L"offline:" + Util::Utf8ToWide(targetId));

    m_selectionKind = SidebarSelectionKind::None;
    m_selectedOfflineProfileId.clear();
    EnsureValidSelection();
    SaveProfilesAndNotify();
    RebuildMonitorsPane();
}

void SettingsWindow::ProbeAdbForKey(std::wstring const& runtimeKey, std::wstring const& rawAddress, bool saveOnValid)
{
    auto normalized = Config::Normalize(rawAddress);
    if (!normalized)
    {
        auto& rt = m_runtimeByKey[runtimeKey];
        rt.adbVisual = AdbVisualState::Failed;
        rt.adbMessage = L"请输入有效的显示器 IPv4 地址（例如 192.168.3.160:5555）";
        RebuildMonitorsPane();
        return;
    }

    std::wstring normAddr = *normalized;
    std::string normUtf8 = Util::WideToUtf8(normAddr);

    if (saveOnValid && runtimeKey == CurrentSelectionRuntimeKey())
    {
        auto& prof = EnsureProfileForCurrentSelection();
        prof.adbEnabled = true;
        prof.adbAddress = normUtf8;
        m_explicitlyUnboundIps.erase(normUtf8);
        m_unassignedIps.erase(
            std::remove(m_unassignedIps.begin(), m_unassignedIps.end(), normUtf8),
            m_unassignedIps.end());
        SaveProfilesAndNotify();
    }

    auto& rt = m_runtimeByKey[runtimeKey];
    rt.adbVisual = AdbVisualState::Connecting;
    rt.adbMessage = L"正在连接并测速…";
    RebuildMonitorsPane();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;
    std::thread([this, alive, dispatcher, runtimeKey, normAddr] {
        auto probe = Adb::Probe(normAddr);
        dispatcher.TryEnqueue([this, alive, runtimeKey, probe] {
            if (!alive->load()) return;
            auto& r = m_runtimeByKey[runtimeKey];
            if (probe.online)
            {
                r.adbVisual = AdbVisualState::Connected;
                r.adbLatencyMs = probe.latencyMs.value_or(0);
                r.adbMessage = (r.adbLatencyMs > 0)
                    ? (L"✓ 已连接 (" + std::to_wstring(r.adbLatencyMs) + L"ms)")
                    : L"✓ 已连接";
            }
            else
            {
                r.adbVisual = AdbVisualState::Failed;
                r.adbLatencyMs = -1;
                r.adbMessage = probe.errorDetail.empty()
                    ? L"无法连接到显示器无线 ADB，请确认网络与端口 5555"
                    : probe.errorDetail;
            }
            RebuildMonitorsPane();
        });
    }).detach();
}

void SettingsWindow::StartBleProvisioningForCurrent()
{
    std::wstring rtKey = CurrentSelectionRuntimeKey();
    if (rtKey.empty()) return;

    auto& rt = m_runtimeByKey[rtKey];
    if (rt.bleProvisioning) return;

    auto& prof = EnsureProfileForCurrentSelection();
    std::wstring rawAddr = m_adbIpField
        ? Util::Trim(std::wstring(m_adbIpField.Text()))
        : Util::Utf8ToWide(prof.adbAddress);
    auto normalized = Config::Normalize(rawAddr);
    if (!normalized)
    {
        rt.bleStatusIsError = true;
        rt.bleStatusMessage = L"请先在上方「无线 ADB」中填写有效的显示器 IP 地址";
        RebuildMonitorDetail();
        return;
    }

    std::string existingToken = prof.bleToken;
    if (m_bleTokenField)
    {
        std::string fieldTok = Util::WideToUtf8(Util::Trim(std::wstring(m_bleTokenField.Text())));
        if (!fieldTok.empty()) existingToken = fieldTok;
    }
    std::string targetProfileId = prof.id;

    rt.bleProvisioning = true;
    rt.bleStatusIsError = false;
    rt.bleStatusMessage = L"正在通过 ADB 连接显示器并自动配置蓝牙…";
    RebuildMonitorDetail();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;
    std::wstring adbAddr = *normalized;

    std::thread([this, alive, dispatcher, rtKey, targetProfileId, adbAddr, existingToken] {
        auto outcome = BleProvisioner::ProvisionViaAdb(
            adbAddr,
            existingToken,
            [this, alive, dispatcher, rtKey](std::wstring const& stepText) {
                dispatcher.TryEnqueue([this, alive, rtKey, stepText] {
                    if (!alive->load()) return;
                    auto& r = m_runtimeByKey[rtKey];
                    if (!r.bleProvisioning) return;
                    r.bleStatusIsError = false;
                    r.bleStatusMessage = stepText;
                    if (rtKey == CurrentSelectionRuntimeKey())
                    {
                        RebuildMonitorDetail();
                    }
                });
            });

        dispatcher.TryEnqueue([this, alive, rtKey, targetProfileId, adbAddr, outcome] {
            if (!alive->load()) return;
            auto& r = m_runtimeByKey[rtKey];
            r.bleProvisioning = false;

            if (!outcome.ok)
            {
                r.bleStatusIsError = true;
                r.bleStatusMessage = outcome.errorMessage.empty()
                    ? L"蓝牙一键配置失败，请检查无线 ADB 连接后重试"
                    : outcome.errorMessage;
                if (rtKey == CurrentSelectionRuntimeKey())
                {
                    RebuildMonitorDetail();
                }
                return;
            }

            // 写回对应显示器配置并立即落盘生效（绝不踢掉局域网其他已配对 Mac）
            for (auto& bp : m_bindableProfiles)
            {
                if (bp.id == targetProfileId)
                {
                    bp.bleEnabled = true;
                    bp.bleToken = outcome.token;
                    if (!outcome.deviceId.empty())
                    {
                        bp.bleDeviceId = outcome.deviceId;
                    }
                    bp.adbAddress = Util::WideToUtf8(adbAddr);
                    break;
                }
            }

            r.bleStatusIsError = false;
            r.bleStatusMessage = outcome.deviceId.empty()
                ? L"✓ 已完成（现可随时关闭无线 ADB 独立断网使用）"
                : (L"✓ 已完成（设备 ID: " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(outcome.deviceId)) + L"）");

            SaveProfilesAndNotify();
            RebuildMonitorsPane();
        });
    }).detach();
}

void SettingsWindow::ToggleBleDiscovery()
{
    if (m_bleScanning)
    {
        StopBleDiscovery();
        if (m_bleScanStatusText)
        {
            m_bleScanStatusText.Text(L"蓝牙扫描已停止");
        }
        return;
    }

    if (!m_bleScanner)
    {
        m_bleScanner = std::make_unique<BleManager>();
        auto alive = m_alive;
        auto dispatcher = m_dispatcher;

        m_bleScanner->OnDiscoveryUpdate = [this, alive, dispatcher](
            std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
            auto copy = devices;
            dispatcher.TryEnqueue([this, alive, copy = std::move(copy)] {
                if (!alive->load()) return;
                m_lastBleDevices = copy;
                RenderDiscoveredBleDevices(m_lastBleDevices);
            });
        };

        m_bleScanner->OnCentralStateChange = [this, alive, dispatcher](BleStatus status) {
            dispatcher.TryEnqueue([this, alive, status] {
                if (!alive->load() || !m_bleScanStatusText) return;
                if (status == BleStatus::Scanning)
                {
                    m_bleScanStatusText.Text(L"正在搜索附近开启 MiDisplay BLE 的显示器…");
                }
                else
                {
                    m_bleScanStatusText.Text(hstring(BleStatusLabel(status)));
                }
            });
        };
    }

    m_bleScanning = true;
    if (m_bleScanButtonHost)
    {
        m_bleScanButtonHost.Children().Clear();
        m_bleScanButtonHost.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"停止扫描", m_palette, [this] { ToggleBleDiscovery(); }, false, 28.0));
    }
    if (m_bleScanStatusText)
    {
        m_bleScanStatusText.Text(L"正在搜索附近开启 MiDisplay BLE 的显示器…");
    }
    m_bleScanner->StartDiscovery();
}

void SettingsWindow::StopBleDiscovery()
{
    m_bleScanning = false;
    if (m_bleScanner)
    {
        m_bleScanner->StopDiscovery();
    }
    if (m_bleScanButtonHost)
    {
        m_bleScanButtonHost.Children().Clear();
        m_bleScanButtonHost.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"扫描附近蓝牙", m_palette, [this] { ToggleBleDiscovery(); }, false, 28.0));
    }
}

void SettingsWindow::RenderDiscoveredBleDevices(std::vector<BleProtocol::DiscoveredBleDevice> const& devices)
{
    if (!m_bleScanListPanel) return;
    m_bleScanListPanel.Children().Clear();

    if (devices.empty())
    {
        m_bleScanListPanel.Visibility(Visibility::Collapsed);
        return;
    }

    if (m_bleScanStatusText)
    {
        m_bleScanStatusText.Text(hstring(L"发现 " + std::to_wstring(devices.size()) + L" 台设备，点击填入："));
    }
    m_bleScanListPanel.Visibility(Visibility::Visible);

    auto const& p = m_palette;
    for (auto const& dev : devices)
    {
        std::wstring label = Util::Utf8ToWide(dev.DisplayName());
        if (dev.deviceId)
        {
            label += L" · ID " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(*dev.deviceId));
        }
        else
        {
            label += L" · " + Util::Utf8ToWide(dev.AddressString());
        }
        label += L" · " + std::to_wstring(dev.rssi) + L" dBm";

        TextBlock txt;
        txt.Text(hstring(label));
        txt.FontSize(12.5);
        txt.FontWeight(FontWeights::Medium());
        txt.Foreground(Ui::Brush(p.Ink));
        LiquidGlass::SetTabularDigits(txt);

        auto tile = LiquidGlass::CreateAirInnerTile(txt, p, Ui::kInnerTileRadius, 8.0, false, true);
        auto chosenId = dev.deviceId;
        auto chosenAddr = dev.AddressString();
        tile.Tapped([this, chosenId, chosenAddr](auto const&, TappedRoutedEventArgs const&) {
            auto& prof = EnsureProfileForCurrentSelection();
            prof.bleAddress = chosenAddr;
            if (m_bleDeviceIdField)
            {
                m_bleDeviceIdField.Text(chosenId
                    ? hstring(Util::Utf8ToWide(BleProtocol::FormatDeviceId(*chosenId)))
                    : hstring(L""));
            }
            if (m_bleScanStatusText)
            {
                m_bleScanStatusText.Text(hstring(L"已选择 " + Util::Utf8ToWide(chosenAddr) + L"，请核对配对 Token 后点击「保存配对」"));
            }
        });
        m_bleScanListPanel.Children().Append(tile);
    }
}

void SettingsWindow::SaveManualBleConfigForCurrent()
{
    std::wstring rtKey = CurrentSelectionRuntimeKey();
    if (rtKey.empty() || !m_bleTokenField || !m_bleDeviceIdField) return;

    auto& rt = m_runtimeByKey[rtKey];
    std::string tokenUtf8 = Util::WideToUtf8(Util::Trim(std::wstring(m_bleTokenField.Text())));
    if (!BleProtocol::IsValidToken(tokenUtf8))
    {
        rt.bleStatusIsError = true;
        rt.bleStatusMessage = L"请输入有效的配对 Token（非空、不超过 113 字节且无控制字符）";
        RebuildMonitorDetail();
        return;
    }

    std::string rawDevId = Util::WideToUtf8(Util::Trim(std::wstring(m_bleDeviceIdField.Text())));
    std::string normalizedDevId;
    if (!rawDevId.empty())
    {
        auto parsed = BleProtocol::NormalizeDeviceId(rawDevId);
        if (!parsed)
        {
            rt.bleStatusIsError = true;
            rt.bleStatusMessage = L"设备短 ID 需为 8 位十六进制（如 A3F9-1C02），或留空自动匹配";
            RebuildMonitorDetail();
            return;
        }
        normalizedDevId = *parsed;
    }

    StopBleDiscovery();

    auto& prof = EnsureProfileForCurrentSelection();
    prof.bleEnabled = true;
    prof.bleToken = tokenUtf8;
    prof.bleDeviceId = normalizedDevId;

    rt.bleStatusIsError = false;
    rt.bleStatusMessage = normalizedDevId.empty()
        ? L"✓ 已保存手动蓝牙配置"
        : (L"✓ 已保存（设备 ID: " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(normalizedDevId)) + L"）");

    SaveProfilesAndNotify();
    RebuildMonitorsPane();
}

// ============================================================================
// 页签 2：通用与快捷键（4 张独立 AirCard，即时生效）
// ============================================================================

void SettingsWindow::RebuildGeneralPane()
{
    if (!m_generalStack) return;
    m_generalStack.Children().Clear();
    m_hotkeyRows.clear();

    auto const& p = m_palette;
    m_hotkeyConfig = Config::LoadHotkeys();

    auto makeSectionRow = [&](wchar_t const* glyph, std::wstring const& title, std::wstring const& sub, FrameworkElement const& rightControl) {
        Grid row;
        row.ColumnSpacing(12.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);
        row.ColumnDefinitions().Append(c2);

        auto well = LiquidGlass::CreateAirIconWell(glyph, p);
        well.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(well, 0);
        row.Children().Append(well);

        StackPanel textCol;
        textCol.Spacing(2.0);
        textCol.VerticalAlignment(VerticalAlignment::Center);

        TextBlock titleTb;
        titleTb.Text(hstring(title));
        titleTb.FontSize(14.0);
        titleTb.FontWeight(FontWeights::Medium());
        titleTb.Foreground(Ui::Brush(p.Ink));
        textCol.Children().Append(titleTb);

        if (!sub.empty())
        {
            TextBlock subTb;
            subTb.Text(hstring(sub));
            subTb.FontSize(12.0);
            subTb.Foreground(Ui::Brush(p.Titanium));
            subTb.TextWrapping(TextWrapping::Wrap);
            textCol.Children().Append(subTb);
        }

        Grid::SetColumn(textCol, 1);
        row.Children().Append(textCol);

        Grid::SetColumn(rightControl, 2);
        row.Children().Append(rightControl);
        return row;
    };

    auto makeHotkeyRecorderRow = [&](Hotkeys::HotkeyAction action, wchar_t const* glyph, std::wstring const& labelText) {
        Grid row;
        row.ColumnSpacing(10.0);
        ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);
        row.ColumnDefinitions().Append(c2);

        auto well = LiquidGlass::CreateAirIconWell(glyph, p, 28.0, 13.0, 8.0);
        Grid::SetColumn(well, 0);
        row.Children().Append(well);

        TextBlock nameTb;
        nameTb.Text(hstring(labelText));
        nameTb.FontSize(13.5);
        nameTb.FontWeight(FontWeights::Medium());
        nameTb.Foreground(Ui::Brush(p.Ink));
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(nameTb, 1);
        row.Children().Append(nameTb);

        StackPanel rightBox;
        rightBox.Orientation(Orientation::Horizontal);
        rightBox.Spacing(6.0);
        rightBox.VerticalAlignment(VerticalAlignment::Center);

        Border recPill;
        recPill.MinWidth(124.0);
        recPill.Height(28.0);
        recPill.CornerRadius(LiquidGlass::UniformRadius(14.0));
        recPill.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        recPill.BorderThickness(LiquidGlass::UniformThickness(0.75));
        recPill.VerticalAlignment(VerticalAlignment::Center);
        recPill.IsTabStop(true);
        recPill.UseSystemFocusVisuals(false);

        TextBlock recLabel;
        recLabel.FontSize(12.0);
        recLabel.HorizontalAlignment(HorizontalAlignment::Center);
        recLabel.VerticalAlignment(VerticalAlignment::Center);
        recLabel.IsHitTestVisible(false);
        recPill.Child(recLabel);

        recPill.Tapped([this, action](auto const&, TappedRoutedEventArgs const& args) {
            args.Handled(true);
            if (m_recordingAction.has_value() && *m_recordingAction == action)
            {
                CancelHotkeyRecording();
            }
            else
            {
                StartHotkeyRecording(action);
            }
        });
        rightBox.Children().Append(recPill);

        Border clearBtn;
        clearBtn.Width(24.0);
        clearBtn.Height(24.0);
        clearBtn.CornerRadius(LiquidGlass::UniformRadius(12.0));
        clearBtn.Background(Ui::Brush(p.Surface));
        clearBtn.BorderThickness(LiquidGlass::UniformThickness(0.75));
        clearBtn.BorderBrush(Ui::Brush(p.Hairline));
        clearBtn.VerticalAlignment(VerticalAlignment::Center);
        ToolTipService::SetToolTip(clearBtn, box_value(L"清除该快捷键"));
        Automation::AutomationProperties::SetName(clearBtn, hstring(L"清除" + labelText + L"快捷键"));

        FontIcon xIcon;
        xIcon.FontFamily(LiquidGlass::IconFontFamily());
        xIcon.Glyph(L"\uE711");
        xIcon.FontSize(9.5);
        xIcon.Foreground(Ui::Brush(p.Titanium));
        xIcon.HorizontalAlignment(HorizontalAlignment::Center);
        xIcon.VerticalAlignment(VerticalAlignment::Center);
        xIcon.IsHitTestVisible(false);
        clearBtn.Child(xIcon);

        clearBtn.Tapped([this, action](auto const&, TappedRoutedEventArgs const& args) {
            args.Handled(true);
            ClearHotkeyBinding(action);
        });
        rightBox.Children().Append(clearBtn);

        Grid::SetColumn(rightBox, 2);
        row.Children().Append(rightBox);

        m_hotkeyRows[Hotkeys::HotkeyActionIndex(action)] = HotkeyRowWidgets{ recPill, recLabel, clearBtn };
        return LiquidGlass::CreateAirInnerTile(row, p, Ui::kInnerTileRadius, 8.0);
    };

    // ========================================================================
    // 卡片 1：启动与系统集成
    // ========================================================================
    {
        StackPanel card1;
        card1.Spacing(8.0);

        m_startupToggle = LiquidGlass::InkToggle(p, false, false);
        m_startupToggle.SetAccessibleName(L"开机自启");
        m_startupToggle.OnToggled([this](bool on) {
            if (Startup::SetEnabled(on))
            {
                if (m_startupErrorText) m_startupErrorText.Visibility(Visibility::Collapsed);
            }
            else
            {
                m_startupToggle.SetIsOn(!on, false);
                if (m_startupErrorText)
                {
                    m_startupErrorText.Text(L"无法更改开机自启设置，请检查启动项权限后重试。");
                    m_startupErrorText.Visibility(Visibility::Visible);
                }
            }
        });

        card1.Children().Append(makeSectionRow(
            L"\uE7E8",
            L"开机自启",
            L"登录 Windows 后自动静默驻留托盘并连接显示器，切换立即生效",
            m_startupToggle.Root()));

        m_startupErrorText = TextBlock();
        m_startupErrorText.FontSize(12.0);
        m_startupErrorText.Foreground(Ui::Brush(p.Ember));
        m_startupErrorText.TextWrapping(TextWrapping::Wrap);
        m_startupErrorText.Margin(Thickness{ 44.0, 0.0, 0.0, 0.0 });
        m_startupErrorText.Visibility(Visibility::Collapsed);
        card1.Children().Append(m_startupErrorText);

        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card1, p));
    }

    // ========================================================================
    // 卡片 2：键盘音量与亮度接管
    // ========================================================================
    {
        StackPanel card2;
        card2.Spacing(4.0);

        // 2.1 接管键盘音量键
        m_volumeKeyToggle = LiquidGlass::InkToggle(p, Config::EffectiveCaptureVolumeKeys(), false);
        m_volumeKeyToggle.SetAccessibleName(L"接管键盘音量键");
        m_volumeKeyToggle.OnToggled([this](bool on) {
            bool applied = !OnCaptureChanged || OnCaptureChanged(on);
            if (applied && Config::SetCaptureVolumeKeys(on))
            {
                if (m_volumeKeyErrorText) m_volumeKeyErrorText.Visibility(Visibility::Collapsed);
            }
            else
            {
                if (applied && OnCaptureChanged) OnCaptureChanged(!on);
                m_volumeKeyToggle.SetIsOn(!on, false);
                if (m_volumeKeyErrorText)
                {
                    m_volumeKeyErrorText.Text(L"无法启用或保存音量键接管，请稍后重试。");
                    m_volumeKeyErrorText.Visibility(Visibility::Visible);
                }
            }
        });

        card2.Children().Append(makeSectionRow(
            L"\uE767",
            L"接管键盘音量键（静音 / 音量 ±）",
            L"在线时控制外接显示器音量，按住 Alt 可临时调节系统音量；慢按 ±1，连按或长按加速",
            m_volumeKeyToggle.Root()));

        m_volumeKeyErrorText = TextBlock();
        m_volumeKeyErrorText.FontSize(12.0);
        m_volumeKeyErrorText.Foreground(Ui::Brush(p.Ember));
        m_volumeKeyErrorText.TextWrapping(TextWrapping::Wrap);
        m_volumeKeyErrorText.Margin(Thickness{ 44.0, 4.0, 0.0, 0.0 });
        m_volumeKeyErrorText.Visibility(Visibility::Collapsed);
        card2.Children().Append(m_volumeKeyErrorText);

        card2.Children().Append(CreateHairline(p, Thickness{ 44.0, 10.0, 0.0, 10.0 }));

        // 2.2 显示显示器自带音量条
        m_monitorOsdToggle = LiquidGlass::InkToggle(p, Config::ShowMonitorVolumeOsd().value_or(false), false);
        m_monitorOsdToggle.SetAccessibleName(L"显示显示器自带音量条");
        m_monitorOsdToggle.OnToggled([this](bool on) {
            if (Config::SetShowMonitorVolumeOsd(on))
            {
                if (m_monitorOsdErrorText) m_monitorOsdErrorText.Visibility(Visibility::Collapsed);
            }
            else
            {
                m_monitorOsdToggle.SetIsOn(!on, false);
                if (m_monitorOsdErrorText)
                {
                    m_monitorOsdErrorText.Text(L"无法保存显示器音量条设置，请稍后重试。");
                    m_monitorOsdErrorText.Visibility(Visibility::Visible);
                }
            }
        });

        card2.Children().Append(makeSectionRow(
            L"\uE7F4",
            L"显示显示器自带音量条",
            L"默认关闭，仅显示桌面 Liquid Glass 胶囊 HUD；开启后调节音量或静音时同步弹出显示器 OSD",
            m_monitorOsdToggle.Root()));

        m_monitorOsdErrorText = TextBlock();
        m_monitorOsdErrorText.FontSize(12.0);
        m_monitorOsdErrorText.Foreground(Ui::Brush(p.Ember));
        m_monitorOsdErrorText.TextWrapping(TextWrapping::Wrap);
        m_monitorOsdErrorText.Margin(Thickness{ 44.0, 4.0, 0.0, 0.0 });
        m_monitorOsdErrorText.Visibility(Visibility::Collapsed);
        card2.Children().Append(m_monitorOsdErrorText);

        card2.Children().Append(CreateHairline(p, Thickness{ 44.0, 10.0, 0.0, 10.0 }));

        // 2.3 音量与亮度控制目标（单色分段胶囊）
        StackPanel mediaTargetBlock;
        mediaTargetBlock.Spacing(8.0);

        TextBlock mediaTargetTitle;
        mediaTargetTitle.Text(L"音量与亮度控制目标");
        mediaTargetTitle.FontSize(14.0);
        mediaTargetTitle.FontWeight(FontWeights::Medium());
        mediaTargetTitle.Foreground(Ui::Brush(p.Ink));
        mediaTargetBlock.Children().Append(mediaTargetTitle);

        m_mediaTargetSegment = LiquidGlass::SegmentedCapsule(p, 34.0, true);
        m_mediaTargetSegment.SetLabels(
            { L"跟随鼠标所在屏幕", L"跟随面板当前选中", L"全部同步" },
            MediaTargetModeToSegmentIndex(m_hotkeyConfig.volumeTarget.mode));
        m_mediaTargetSegment.OnSelectionChanged([this](int idx) {
            auto mode = SegmentIndexToMediaTargetMode(idx);
            m_hotkeyConfig.volumeTarget.mode = mode;
            m_hotkeyConfig.brightnessTarget.mode = mode;
            Config::SaveHotkeys(m_hotkeyConfig);
            if (m_mediaTargetDescText)
            {
                m_mediaTargetDescText.Text(hstring(MediaTargetModeDescription(mode)));
            }
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadHotkeys, 0);
        });
        mediaTargetBlock.Children().Append(m_mediaTargetSegment.Root());

        m_mediaTargetDescText = TextBlock();
        m_mediaTargetDescText.Text(hstring(MediaTargetModeDescription(m_hotkeyConfig.volumeTarget.mode)));
        m_mediaTargetDescText.FontSize(12.0);
        m_mediaTargetDescText.Foreground(Ui::Brush(p.Titanium));
        m_mediaTargetDescText.TextWrapping(TextWrapping::Wrap);
        mediaTargetBlock.Children().Append(m_mediaTargetDescText);

        card2.Children().Append(mediaTargetBlock);

        card2.Children().Append(CreateHairline(p, Thickness{ 0.0, 12.0, 0.0, 10.0 }));

        // 2.4 自定义亮度快捷键录制（亮度增加 / 亮度减少）
        StackPanel brightRows;
        brightRows.Spacing(8.0);
        brightRows.Children().Append(makeHotkeyRecorderRow(Hotkeys::HotkeyAction::BrightnessUp, L"\uE706", L"亮度增加"));
        brightRows.Children().Append(makeHotkeyRecorderRow(Hotkeys::HotkeyAction::BrightnessDown, L"\uE706", L"亮度减少"));

        m_brightnessRecordHintText = TextBlock();
        m_brightnessRecordHintText.Text(L"亮度减到 1% 松手后再按住 3 秒可触发 0% 软熄屏（不断开桌面拓扑，按亮度加或任意唤醒）。");
        m_brightnessRecordHintText.FontSize(12.0);
        m_brightnessRecordHintText.Foreground(Ui::Brush(p.Titanium));
        m_brightnessRecordHintText.TextWrapping(TextWrapping::Wrap);
        m_brightnessRecordHintText.Margin(Thickness{ 2.0, 2.0, 0.0, 0.0 });
        brightRows.Children().Append(m_brightnessRecordHintText);

        card2.Children().Append(brightRows);
        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card2, p));
    }

    // ========================================================================
    // 卡片 3：全局切源快捷键 · 软 KVM
    // ========================================================================
    {
        StackPanel card3;
        card3.Spacing(10.0);

        StackPanel titleRow;
        titleRow.Orientation(Orientation::Horizontal);
        titleRow.Spacing(8.0);
        titleRow.VerticalAlignment(VerticalAlignment::Center);

        titleRow.Children().Append(LiquidGlass::CreateAirIconWell(L"\uE8AB", p));

        StackPanel titleTexts;
        titleTexts.Spacing(1.0);
        TextBlock t3;
        t3.Text(L"全局切源快捷键 · 软 KVM");
        t3.FontSize(15.0);
        t3.FontWeight(FontWeights::SemiBold());
        t3.Foreground(Ui::Brush(p.Ink));
        titleTexts.Children().Append(t3);

        m_inputTargetDescText = TextBlock();
        m_inputTargetDescText.Text(hstring(InputTargetModeDescription(m_hotkeyConfig.inputSwitchTarget.mode)));
        m_inputTargetDescText.FontSize(12.0);
        m_inputTargetDescText.Foreground(Ui::Brush(p.Titanium));
        m_inputTargetDescText.TextWrapping(TextWrapping::Wrap);
        titleTexts.Children().Append(m_inputTargetDescText);
        titleRow.Children().Append(titleTexts);
        card3.Children().Append(titleRow);

        m_inputTargetSegment = LiquidGlass::SegmentedCapsule(p, 34.0, true);
        m_inputTargetSegment.SetLabels(
            { L"全部显示器同步切源", L"跟随鼠标所在屏幕", L"跟随面板当前选中" },
            InputTargetModeToSegmentIndex(m_hotkeyConfig.inputSwitchTarget.mode));
        m_inputTargetSegment.OnSelectionChanged([this](int idx) {
            auto mode = SegmentIndexToInputTargetMode(idx);
            m_hotkeyConfig.inputSwitchTarget.mode = mode;
            Config::SaveHotkeys(m_hotkeyConfig);
            if (m_inputTargetDescText)
            {
                m_inputTargetDescText.Text(hstring(InputTargetModeDescription(mode)));
            }
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadHotkeys, 0);
        });
        card3.Children().Append(m_inputTargetSegment.Root());

        uint8_t unionMask = ComputeUnionSupportedInputsMask();
        m_lastRenderedHotkeyInputsMask = unionMask;

        StackPanel sourceRows;
        sourceRows.Spacing(8.0);
        struct InputHotkeySpec
        {
            Hotkeys::HotkeyAction action;
            wchar_t const* glyph;
            wchar_t const* label;
        };
        constexpr InputHotkeySpec kInputHotkeySpecs[] = {
            { Hotkeys::HotkeyAction::SwitchDp, L"\uE7F4", L"DP" },
            { Hotkeys::HotkeyAction::SwitchHdmi1, L"\uE7F4", L"HDMI 1" },
            { Hotkeys::HotkeyAction::SwitchHdmi2, L"\uE7F4", L"HDMI 2" },
            { Hotkeys::HotkeyAction::SwitchUsbc, L"\uE88E", L"USB-C" },
        };
        for (auto const& spec : kInputHotkeySpecs)
        {
            if (Hotkeys::IsHotkeyActionSupported(spec.action, unionMask))
            {
                sourceRows.Children().Append(makeHotkeyRecorderRow(spec.action, spec.glyph, spec.label));
            }
        }
        card3.Children().Append(sourceRows);

        m_inputRecordHintText = TextBlock();
        m_inputRecordHintText.Text(L"点击右侧胶囊后按下带 Ctrl、Alt 或 Win 的组合键（如 Ctrl + Alt + 1）即可保存，冲突快捷键自动解绑。");
        m_inputRecordHintText.FontSize(12.0);
        m_inputRecordHintText.Foreground(Ui::Brush(p.Titanium));
        m_inputRecordHintText.TextWrapping(TextWrapping::Wrap);
        card3.Children().Append(m_inputRecordHintText);

        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card3, p));
    }

    // ========================================================================
    // 卡片 3.5：异机分屏自动软断开拓扑
    // ========================================================================
    {
        StackPanel cardOffHost;
        cardOffHost.Spacing(8.0);

        m_offHostDisconnectToggle = LiquidGlass::InkToggle(p, Config::OffHostAutoDisconnectEnabled(), false);
        m_offHostDisconnectToggle.SetAccessibleName(L"异机分屏自动软断开拓扑");
        m_offHostDisconnectToggle.OnToggled([this](bool on) {
            Config::SetOffHostAutoDisconnectEnabled(on);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadOffHostAutoDisconnect, 0);
        });

        cardOffHost.Children().Append(makeSectionRow(
            L"\uE7F4",
            L"异机分屏自动软断开拓扑",
            L"显示器切至其他电脑且本机仍有可见屏时，自动从系统显示拓扑临时断开该屏幕，彻底消除鼠标越界与隐身窗口，切回本机时自动重连恢复",
            m_offHostDisconnectToggle.Root()));

        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(cardOffHost, p));
    }

    // ========================================================================
    // 卡片 4：软件更新与诊断日志（关于 MiDisplay vX.Y.Z）
    // ========================================================================
    {
        StackPanel card4;
        card4.Spacing(10.0);

        // 4.1 软件更新区
        m_updateCheckButtonHost = Grid();
        m_updateCheckButtonHost.VerticalAlignment(VerticalAlignment::Center);

        card4.Children().Append(makeSectionRow(
            L"\uE896",
            std::wstring(L"软件更新 · MiDisplay v") + MIDISPLAY_VERSION_WSTR,
            L"从 GitHub Releases 检查最新 Windows 安装包，支持 SHA-256 校验与免卸载静默覆盖升级",
            m_updateCheckButtonHost));

        m_updateStatusContainer = StackPanel();
        m_updateStatusContainer.Spacing(8.0);
        card4.Children().Append(m_updateStatusContainer);

        card4.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));

        // 4.2 诊断日志区
        Grid logHeader;
        logHeader.ColumnSpacing(12.0);
        ColumnDefinition lc0; lc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition lc1; lc1.Width(GridLength{ 1.0, GridUnitType::Star });
        logHeader.ColumnDefinitions().Append(lc0);
        logHeader.ColumnDefinitions().Append(lc1);

        auto logWell = LiquidGlass::CreateAirIconWell(L"\uE9F9", p);
        Grid::SetColumn(logWell, 0);
        logHeader.Children().Append(logWell);

        StackPanel logTexts;
        logTexts.Spacing(2.0);
        TextBlock logTitle;
        logTitle.Text(L"诊断日志");
        logTitle.FontSize(14.0);
        logTitle.FontWeight(FontWeights::Medium());
        logTitle.Foreground(Ui::Brush(p.Ink));
        logTexts.Children().Append(logTitle);

        m_logSizeText = TextBlock();
        m_logSizeText.FontSize(12.0);
        m_logSizeText.Foreground(Ui::Brush(p.Titanium));
        LiquidGlass::SetTabularDigits(m_logSizeText);
        logTexts.Children().Append(m_logSizeText);

        Grid::SetColumn(logTexts, 1);
        logHeader.Children().Append(logTexts);
        card4.Children().Append(logHeader);

        // 详细调试日志开关
        Grid debugRow;
        debugRow.Margin(Thickness{ 44.0, 2.0, 0.0, 0.0 });
        debugRow.ColumnSpacing(12.0);
        ColumnDefinition dc0; dc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition dc1; dc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        debugRow.ColumnDefinitions().Append(dc0);
        debugRow.ColumnDefinitions().Append(dc1);

        StackPanel debugTextCol;
        debugTextCol.Spacing(2.0);
        TextBlock debugTitle;
        debugTitle.Text(L"详细调试日志");
        debugTitle.FontSize(13.5);
        debugTitle.FontWeight(FontWeights::Medium());
        debugTitle.Foreground(Ui::Brush(p.Ink));
        debugTextCol.Children().Append(debugTitle);

        TextBlock debugSub;
        debugSub.Text(L"记录物理屏幕拓扑变更与高频通道细节，排障时按需开启");
        debugSub.FontSize(12.0);
        debugSub.Foreground(Ui::Brush(p.Titanium));
        debugSub.TextWrapping(TextWrapping::Wrap);
        debugTextCol.Children().Append(debugSub);
        Grid::SetColumn(debugTextCol, 0);
        debugRow.Children().Append(debugTextCol);

        m_debugLogToggle = LiquidGlass::InkToggle(p, Config::DebugLoggingEnabled(), false);
        m_debugLogToggle.SetAccessibleName(L"详细调试日志");
        m_debugLogToggle.OnToggled([this](bool on) {
            Config::SetDebugLoggingEnabled(on);
            if (OnCommand) OnCommand(TrayProtocol::Command::SetDebugLogging, on ? 1 : 0);
            RefreshLogSizeLabel();
        });
        Grid::SetColumn(m_debugLogToggle.Root(), 1);
        debugRow.Children().Append(m_debugLogToggle.Root());
        card4.Children().Append(debugRow);

        // 3 个次级诊断胶囊按钮
        StackPanel logButtons;
        logButtons.Orientation(Orientation::Horizontal);
        logButtons.Spacing(8.0);
        logButtons.Margin(Thickness{ 44.0, 4.0, 0.0, 0.0 });
        logButtons.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"打开日志目录", p, [this] { OpenLogDirectory(); }, false, 28.0));
        logButtons.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"导出诊断日志", p, [this] { ExportDiagnosticLog(); }, false, 28.0));
        logButtons.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"清空日志", p, [this] { ClearDiagnosticLogs(); }, false, 28.0));
        card4.Children().Append(logButtons);

        m_logNoticeText = TextBlock();
        m_logNoticeText.FontSize(12.0);
        m_logNoticeText.FontWeight(FontWeights::Medium());
        m_logNoticeText.Foreground(Ui::Brush(p.Titanium));
        m_logNoticeText.TextWrapping(TextWrapping::Wrap);
        m_logNoticeText.Margin(Thickness{ 44.0, 2.0, 0.0, 0.0 });
        m_logNoticeText.Visibility(Visibility::Collapsed);
        card4.Children().Append(m_logNoticeText);

        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card4, p));
    }

    // 底部版本注脚
    TextBlock footer;
    footer.Text(hstring(std::wstring(L"MiDisplay · v") + MIDISPLAY_VERSION_WSTR));
    footer.FontSize(12.0);
    footer.FontWeight(FontWeights::Medium());
    footer.Foreground(Ui::Brush(p.Titanium2));
    footer.HorizontalAlignment(HorizontalAlignment::Center);
    LiquidGlass::SetTabularDigits(footer);
    m_generalStack.Children().Append(footer);

    SyncGeneralControlsFromConfig();
    RefreshHotkeyRecorderVisuals();
    RebuildUpdateStatusSection();
    RefreshLogSizeLabel();
}

void SettingsWindow::SyncGeneralControlsFromConfig()
{
    auto startup = Startup::IsEnabled();
    m_startupToggle.SetIsOn(startup.value_or(false), false);
    m_startupToggle.SetEnabled(startup.has_value());
    if (m_startupErrorText)
    {
        if (!startup.has_value())
        {
            m_startupErrorText.Text(L"无法读取 Windows 启动项，请检查权限后重试。");
            m_startupErrorText.Visibility(Visibility::Visible);
        }
        else
        {
            m_startupErrorText.Visibility(Visibility::Collapsed);
        }
    }

    bool captureOn = Config::EffectiveCaptureVolumeKeys();
    m_volumeKeyToggle.SetIsOn(captureOn, false);
    if (m_volumeKeyErrorText)
    {
        m_volumeKeyErrorText.Visibility(Visibility::Collapsed);
    }

    auto osdOpt = Config::ShowMonitorVolumeOsd();
    m_monitorOsdToggle.SetIsOn(osdOpt.value_or(false), false);
    m_monitorOsdToggle.SetEnabled(osdOpt.has_value());

    m_hotkeyConfig = Config::LoadHotkeys();
    m_mediaTargetSegment.SetSelectedIndex(MediaTargetModeToSegmentIndex(m_hotkeyConfig.volumeTarget.mode), false);
    if (m_mediaTargetDescText)
    {
        m_mediaTargetDescText.Text(hstring(MediaTargetModeDescription(m_hotkeyConfig.volumeTarget.mode)));
    }
    m_inputTargetSegment.SetSelectedIndex(InputTargetModeToSegmentIndex(m_hotkeyConfig.inputSwitchTarget.mode), false);
    if (m_inputTargetDescText)
    {
        m_inputTargetDescText.Text(hstring(InputTargetModeDescription(m_hotkeyConfig.inputSwitchTarget.mode)));
    }

    m_offHostDisconnectToggle.SetIsOn(Config::OffHostAutoDisconnectEnabled(), false);
    m_debugLogToggle.SetIsOn(Config::DebugLoggingEnabled(), false);
    RefreshHotkeyRecorderVisuals();
}

void SettingsWindow::RefreshHotkeyRecorderVisuals()
{
    auto const& p = m_palette;
    for (auto action : Hotkeys::kAllHotkeyActions)
    {
        auto it = m_hotkeyRows.find(Hotkeys::HotkeyActionIndex(action));
        if (it == m_hotkeyRows.end()) continue;
        auto const& w = it->second;
        bool isRecording = (m_recordingAction.has_value() && *m_recordingAction == action);
        auto binding = m_hotkeyConfig.Binding(action);

        if (isRecording)
        {
            w.recordPill.Background(Ui::Brush(p.InkCapsuleFill));
            w.recordPill.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            w.recordLabel.Text(L"按下 F1–F24 或组合键（Esc 取消）…");
            w.recordLabel.Foreground(Ui::Brush(p.InkCapsuleText));
            w.recordLabel.FontWeight(FontWeights::SemiBold());
        }
        else if (binding.has_value())
        {
            w.recordPill.Background(Ui::Brush(p.Surface));
            w.recordPill.BorderBrush(Ui::Brush(p.Hairline));
            w.recordLabel.Text(hstring(binding->DisplayStringW()));
            w.recordLabel.Foreground(Ui::Brush(p.Ink));
            w.recordLabel.FontWeight(FontWeights::SemiBold());
        }
        else
        {
            w.recordPill.Background(Ui::Brush(p.Surface));
            w.recordPill.BorderBrush(Ui::Brush(p.Hairline));
            w.recordLabel.Text(L"点击录制…");
            w.recordLabel.Foreground(Ui::Brush(p.Titanium));
            w.recordLabel.FontWeight(FontWeights::Medium());
        }

        w.clearButton.Visibility(binding.has_value() ? Visibility::Visible : Visibility::Collapsed);
    }

    bool recBright = m_recordingAction.has_value() && Hotkeys::IsBrightnessAction(*m_recordingAction);
    bool recInput = m_recordingAction.has_value() && Hotkeys::IsInputSwitchAction(*m_recordingAction);

    if (m_brightnessRecordHintText)
    {
        if (recBright && !m_recordingHint.empty())
        {
            m_brightnessRecordHintText.Text(hstring(m_recordingHint));
            m_brightnessRecordHintText.Foreground(Ui::Brush(p.Ember));
        }
        else
        {
            m_brightnessRecordHintText.Text(L"支持 F1–F24 单键（如 F1/F2，注意单键 F2 会全局接管文件重命名）或组合键；减至 1% 松手后再按住 3 秒可 0% 软熄屏。");
            m_brightnessRecordHintText.Foreground(Ui::Brush(p.Titanium));
        }
    }

    if (m_inputRecordHintText)
    {
        if (recInput && !m_recordingHint.empty())
        {
            m_inputRecordHintText.Text(hstring(m_recordingHint));
            m_inputRecordHintText.Foreground(Ui::Brush(p.Ember));
        }
        else
        {
            m_inputRecordHintText.Text(L"支持 F1–F24 单键直绑（除系统保留的 F12）或搭配 Ctrl / Alt / Win 组合键，冲突快捷键自动解绑。");
            m_inputRecordHintText.Foreground(Ui::Brush(p.Titanium));
        }
    }
}

void SettingsWindow::InstallRecordingKeyboardHook()
{
    g_activeHotkeyRecorder.store(this, std::memory_order_release);
    if (m_recordingHook == nullptr)
    {
        m_recordingHook = SetWindowsHookExW(
            WH_KEYBOARD_LL,
            &SettingsWindow::RecordingKeyboardHookProc,
            GetModuleHandleW(nullptr),
            0);
    }
}

void SettingsWindow::UninstallRecordingKeyboardHook()
{
    if (m_recordingHook != nullptr)
    {
        UnhookWindowsHookEx(m_recordingHook);
        m_recordingHook = nullptr;
    }
    SettingsWindow* expected = this;
    g_activeHotkeyRecorder.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

LRESULT CALLBACK SettingsWindow::RecordingKeyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN || wParam == WM_KEYUP || wParam == WM_SYSKEYUP))
    {
        auto* self = g_activeHotkeyRecorder.load(std::memory_order_acquire);
        if (self != nullptr && self->m_hwnd != nullptr)
        {
            HWND fg = GetForegroundWindow();
            if (fg == self->m_hwnd || (fg != nullptr && IsChild(self->m_hwnd, fg)))
            {
                auto const* kb = reinterpret_cast<KBDLLHOOKSTRUCT const*>(lParam);
                uint32_t vk = kb->vkCode;
                bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                bool isModifier = (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT
                    || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL
                    || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU
                    || vk == VK_LWIN || vk == VK_RWIN);

                // 分支 A：Soft KVM 自定义按住跨屏触发键录制（支持纯修饰键组合或修饰键+主键）
                if (self->m_recordingKvmTrigger)
                {
                    auto isKeyDown = [](int key) noexcept { return (GetAsyncKeyState(key) & 0x8000) != 0; };
                    uint32_t kvmMods = 0;
                    if (isKeyDown(VK_CONTROL) || isKeyDown(VK_LCONTROL) || isKeyDown(VK_RCONTROL)
                        || (isDown && (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)))
                    {
                        kvmMods |= SoftKvm::kTriggerModCtrl;
                    }
                    if ((kb->flags & LLKHF_ALTDOWN) != 0 || isKeyDown(VK_MENU) || isKeyDown(VK_LMENU) || isKeyDown(VK_RMENU)
                        || (isDown && (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU)))
                    {
                        kvmMods |= SoftKvm::kTriggerModAlt;
                    }
                    if (isKeyDown(VK_SHIFT) || isKeyDown(VK_LSHIFT) || isKeyDown(VK_RSHIFT)
                        || (isDown && (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)))
                    {
                        kvmMods |= SoftKvm::kTriggerModShift;
                    }
                    if (isKeyDown(VK_LWIN) || isKeyDown(VK_RWIN)
                        || (isDown && (vk == VK_LWIN || vk == VK_RWIN)))
                    {
                        kvmMods |= SoftKvm::kTriggerModWin;
                    }

                    if (isDown)
                    {
                        if (vk == VK_ESCAPE)
                        {
                            auto alive = self->m_alive;
                            self->m_dispatcher.TryEnqueue([self, alive] {
                                if (alive->load()) self->CancelKvmTriggerRecording();
                            });
                            return 1;
                        }
                        self->m_kvmRecordingSeenMods |= kvmMods;
                        if (isModifier)
                        {
                            return CallNextHookEx(nullptr, code, wParam, lParam);
                        }
                        uint32_t commitMods = self->m_kvmRecordingSeenMods;
                        auto alive = self->m_alive;
                        self->m_dispatcher.TryEnqueue([self, alive, commitMods, vk] {
                            if (alive->load()) self->CommitKvmCustomTrigger(commitMods, vk);
                        });
                        return 1;
                    }
                    else if (isModifier && self->m_kvmRecordingSeenMods != 0)
                    {
                        uint32_t commitMods = self->m_kvmRecordingSeenMods;
                        self->m_kvmRecordingSeenMods = 0;
                        auto alive = self->m_alive;
                        self->m_dispatcher.TryEnqueue([self, alive, commitMods] {
                            if (alive->load()) self->CommitKvmCustomTrigger(commitMods, 0);
                        });
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                // 分支 B：常规全局快捷键录制（仅响应 KeyDown）
                if (!isDown || !self->m_recordingAction.has_value())
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                // 纯修饰键按下时放行给系统更新状态，等待主键按下
                if (isModifier)
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                uint32_t mods = 0;
                auto isDownKey = [](int key) noexcept { return (GetAsyncKeyState(key) & 0x8000) != 0; };
                if (isDownKey(VK_CONTROL) || isDownKey(VK_LCONTROL) || isDownKey(VK_RCONTROL)) mods |= Hotkeys::kModControl;
                if ((kb->flags & LLKHF_ALTDOWN) != 0 || isDownKey(VK_MENU) || isDownKey(VK_LMENU) || isDownKey(VK_RMENU))
                {
                    mods |= Hotkeys::kModAlt;
                }
                if (isDownKey(VK_SHIFT) || isDownKey(VK_LSHIFT) || isDownKey(VK_RSHIFT)) mods |= Hotkeys::kModShift;
                if (isDownKey(VK_LWIN) || isDownKey(VK_RWIN)) mods |= Hotkeys::kModWin;

                auto alive = self->m_alive;
                auto dispatcher = self->m_dispatcher;
                dispatcher.TryEnqueue([self, alive, vk, mods] {
                    if (!alive->load()) return;
                    self->ProcessRecordedKeystroke(vk, mods);
                });
                // 吞掉录制期这一下原始击键，彻底绕过中文输入法 VK_PROCESSKEY 改写、XAML 焦点丢失以及 F1 弹出浏览器帮助
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

void SettingsWindow::StartHotkeyRecording(Hotkeys::HotkeyAction action)
{
    bool alreadyRecording = m_recordingAction.has_value();
    m_recordingAction = action;
    m_recordingHint.clear();
    if (!alreadyRecording)
    {
        if (OnSyncCommand)
        {
            OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 1);
        }
        else if (OnCommand)
        {
            OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 1);
        }
    }
    InstallRecordingKeyboardHook();
    if (auto it = m_hotkeyRows.find(Hotkeys::HotkeyActionIndex(action));
        it != m_hotkeyRows.end() && it->second.recordPill)
    {
        it->second.recordPill.Focus(FocusState::Programmatic);
    }
    RefreshHotkeyRecorderVisuals();
}

void SettingsWindow::CancelHotkeyRecording()
{
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    if (!m_recordingAction.has_value())
    {
        return;
    }
    m_recordingAction.reset();
    m_recordingHint.clear();
    if (OnSyncCommand)
    {
        OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
    }
    else if (OnCommand)
    {
        OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
    }
    RefreshHotkeyRecorderVisuals();
}

void SettingsWindow::ClearHotkeyBinding(Hotkeys::HotkeyAction action)
{
    if (m_recordingAction.has_value() && *m_recordingAction == action)
    {
        CancelHotkeyRecording();
    }
    m_hotkeyConfig.ClearBinding(action);
    Config::SaveHotkeys(m_hotkeyConfig);
    if (OnSyncCommand)
    {
        OnSyncCommand(TrayProtocol::Command::ReloadHotkeys, 0);
    }
    else if (OnCommand)
    {
        OnCommand(TrayProtocol::Command::ReloadHotkeys, 0);
    }
    RefreshHotkeyRecorderVisuals();
}

void SettingsWindow::ProcessRecordedKeystroke(uint32_t vk, uint32_t mods)
{
    if (!m_recordingAction.has_value())
    {
        return;
    }

    if (vk == Hotkeys::kVkEscape)
    {
        CancelHotkeyRecording();
        return;
    }

    if (vk == 0xADu || vk == 0xAEu || vk == 0xAFu)
    {
        m_recordingHint = L"检测到媒体音量键：笔记本或紧凑键盘请按 Fn + F1/F2（或切换 Fn 锁），音量键由上方开关独立接管";
        RefreshHotkeyRecorderVisuals();
        return;
    }

    // 忽略纯修饰键、OEM Fn 前缀键或输入法伪键，继续等待主键
    if (!Hotkeys::HotkeyBinding::IsBindableVk(vk))
    {
        return;
    }

    auto valid = Hotkeys::HotkeyBinding::MakeValid(vk, mods);
    if (!valid)
    {
        m_recordingHint = L"检测到 " + Hotkeys::HotkeyBinding::KeyNameW(vk) +
            L"：仅 F1–F24 支持单键直绑，其他按键需搭配 Ctrl、Alt 或 Win（Esc 取消）";
        RefreshHotkeyRecorderVisuals();
        return;
    }

    auto targetAction = *m_recordingAction;

    // 录制期间托盘已同步暂停自身热键：按与 GlobalHotkeys::RegisterAll 完全一致的标志试探系统可用性
    if (m_hwnd != nullptr)
    {
        constexpr int kProbeHotkeyId = 0x7FFE;
        UINT probeMods = static_cast<UINT>(valid->modifiers & Hotkeys::kAllowedModifiersMask);
        if (Hotkeys::ShouldUseNoRepeat(targetAction))
        {
            probeMods |= MOD_NOREPEAT;
        }
        SetLastError(0);
        if (RegisterHotKey(m_hwnd, kProbeHotkeyId, probeMods, static_cast<UINT>(valid->vk)) == FALSE)
        {
            DWORD err = GetLastError();
            bool isBareF12 = (valid->vk == (Hotkeys::kVkF1 + 11) && valid->modifiers == 0);
            if (isBareF12)
            {
                m_recordingHint = L"单键 F12 被 Windows 系统调试器保留，请改用 F1–F11 / F13–F24 或搭配修饰键（Esc 取消）";
            }
            else if (err == ERROR_HOTKEY_ALREADY_REGISTERED)
            {
                m_recordingHint = L"快捷键 " + valid->DisplayStringW() +
                    L" 已被系统或其他后台软件（如截图/效率工具）占用，请关闭冲突热键或换键（Esc 取消）";
            }
            else
            {
                m_recordingHint = L"Windows 无法注册快捷键 " + valid->DisplayStringW() +
                    L"（错误码 " + std::to_wstring(err) + L"，按 Esc 取消）";
            }
            RefreshHotkeyRecorderVisuals();
            return;
        }
        UnregisterHotKey(m_hwnd, kProbeHotkeyId);
    }

    UninstallRecordingKeyboardHook();
    m_hotkeyConfig.SetBinding(targetAction, *valid);
    Config::SaveHotkeys(m_hotkeyConfig);

    m_recordingAction.reset();
    m_recordingHint.clear();
    if (OnSyncCommand)
    {
        OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
        OnSyncCommand(TrayProtocol::Command::ReloadHotkeys, 0);
    }
    else if (OnCommand)
    {
        OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
        OnCommand(TrayProtocol::Command::ReloadHotkeys, 0);
    }
    RefreshHotkeyRecorderVisuals();
}

bool SettingsWindow::HandleHotkeyRecordingKeyDown(KeyRoutedEventArgs const& args)
{
    if (!m_recordingAction.has_value())
    {
        return false;
    }

    // 低级键盘钩子已激活时由钩子直接采集原始硬件键码，此处仅兜底消费 XAML 路由事件避免重复触发
    if (m_recordingHook != nullptr)
    {
        args.Handled(true);
        return true;
    }

    uint32_t vk = static_cast<uint32_t>(args.Key());
    if (vk == 0 || vk == 0xE5u || vk == Hotkeys::kVkMenu)
    {
        uint32_t orig = static_cast<uint32_t>(args.OriginalKey());
        if (orig != 0) vk = orig;
    }

    uint32_t mods = 0;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= Hotkeys::kModControl;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0)    mods |= Hotkeys::kModAlt;
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0)   mods |= Hotkeys::kModShift;
    if ((GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0)
    {
        mods |= Hotkeys::kModWin;
    }

    ProcessRecordedKeystroke(vk, mods);
    args.Handled(true);
    return true;
}

// ============================================================================
// 软件更新与诊断日志
// ============================================================================

void SettingsWindow::StartCheckForUpdates()
{
    if (m_updateStage == UpdateStage::Checking
        || m_updateStage == UpdateStage::Downloading
        || m_updateStage == UpdateStage::Verifying
        || m_updateStage == UpdateStage::Installing)
    {
        return;
    }

    m_updateStage = UpdateStage::Checking;
    m_updateErrorMessage.clear();
    RebuildTopContextButton();
    RebuildUpdateStatusSection();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;
    std::string currentVer = MIDISPLAY_VERSION_STR;

    std::thread([this, alive, dispatcher, currentVer] {
        auto outcome = MiDisplay::Updater::CheckForUpdates(currentVer);
        dispatcher.TryEnqueue([this, alive, outcome = std::move(outcome)] {
            if (!alive->load()) return;

            if (!outcome.error.ok())
            {
                m_updateStage = UpdateStage::Failed;
                m_updateErrorMessage = outcome.error.message.empty()
                    ? L"检查更新失败，请检查网络连接或稍后重试"
                    : Util::Utf8ToWide(outcome.error.message);
            }
            else if (outcome.result.status == MiDisplay::Updater::UpdateStatus::Available)
            {
                m_updateStage = UpdateStage::Available;
                m_availableRelease = outcome.result.release;
            }
            else
            {
                m_updateStage = UpdateStage::UpToDate;
            }

            RebuildTopContextButton();
            RebuildUpdateStatusSection();
        });
    }).detach();
}

void SettingsWindow::StartDownloadAndInstallUpdate()
{
    if (m_updateStage != UpdateStage::Available) return;

    m_updateCancelFlag = std::make_shared<std::atomic<bool>>(false);
    m_updateStage = UpdateStage::Downloading;
    m_downloadPercent = 0;
    m_downloadedBytes = 0;
    m_downloadTotalBytes = m_availableRelease.installerSize;
    m_updateErrorMessage.clear();
    RebuildUpdateStatusSection();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;
    auto cancelFlag = m_updateCancelFlag;
    auto releaseInfo = m_availableRelease;
    auto lastReportedPercent = std::make_shared<std::atomic<int>>(-1);

    std::thread([this, alive, dispatcher, cancelFlag, releaseInfo, lastReportedPercent] {
        auto outcome = MiDisplay::Updater::DownloadAndVerifyUpdate(
            releaseInfo,
            *cancelFlag,
            [this, alive, dispatcher, lastReportedPercent](
                std::uint64_t downloaded, std::uint64_t total, int percent) {
                int clamped = (percent < 0) ? 0 : std::clamp(percent, 0, 100);
                int prev = lastReportedPercent->exchange(clamped);
                if (prev == clamped && clamped < 100) return;

                dispatcher.TryEnqueue([this, alive, downloaded, total, clamped] {
                    if (!alive->load()) return;
                    if (m_updateStage != UpdateStage::Downloading && m_updateStage != UpdateStage::Verifying)
                    {
                        return;
                    }
                    m_downloadedBytes = downloaded;
                    m_downloadTotalBytes = total;
                    m_downloadPercent = clamped;
                    if (clamped >= 100)
                    {
                        m_updateStage = UpdateStage::Verifying;
                    }
                    RebuildUpdateStatusSection();
                });
            });

        dispatcher.TryEnqueue([this, alive, outcome = std::move(outcome)] {
            if (!alive->load()) return;
            m_updateCancelFlag.reset();

            if (!outcome.ok())
            {
                if (outcome.error.code == MiDisplay::Updater::UpdateErrorCode::Cancelled)
                {
                    m_updateStage = UpdateStage::Available;
                }
                else
                {
                    m_updateStage = UpdateStage::Failed;
                    m_updateErrorMessage = outcome.error.message.empty()
                        ? L"更新包下载或 SHA-256 校验失败"
                        : Util::Utf8ToWide(outcome.error.message);
                }
                RebuildUpdateStatusSection();
                return;
            }

            m_updateStage = UpdateStage::Installing;
            RebuildUpdateStatusSection();

            auto launchErr = MiDisplay::Updater::LaunchSilentUpgradeAndExit(
                outcome.installerPath,
                [this] {
                    if (OnExitForUpgrade)
                    {
                        OnExitForUpgrade();
                    }
                });

            if (!launchErr.ok())
            {
                m_updateStage = UpdateStage::Failed;
                m_updateErrorMessage = launchErr.message.empty()
                    ? L"无法启动静默覆盖安装程序，请前往 GitHub Releases 手动下载"
                    : Util::Utf8ToWide(launchErr.message);
                RebuildUpdateStatusSection();
            }
        });
    }).detach();
}

void SettingsWindow::CancelUpdateDownload()
{
    if (m_updateCancelFlag)
    {
        m_updateCancelFlag->store(true);
    }
}

void SettingsWindow::RebuildUpdateStatusSection()
{
    auto const& p = m_palette;

    if (m_updateCheckButtonHost)
    {
        m_updateCheckButtonHost.Children().Clear();
        bool busy = (m_updateStage == UpdateStage::Checking
            || m_updateStage == UpdateStage::Downloading
            || m_updateStage == UpdateStage::Verifying
            || m_updateStage == UpdateStage::Installing);
        auto checkBtn = LiquidGlass::CreateInkCapsuleButton(
            m_updateStage == UpdateStage::Checking ? L"检查中…" : L"检查更新",
            p,
            busy ? std::function<void()>{} : std::function<void()>{ [this] { StartCheckForUpdates(); } },
            false,
            30.0);
        if (busy)
        {
            checkBtn.Opacity(0.55);
            checkBtn.IsHitTestVisible(false);
        }
        m_updateCheckButtonHost.Children().Append(checkBtn);
    }

    if (!m_updateStatusContainer) return;
    m_updateStatusContainer.Children().Clear();

    switch (m_updateStage)
    {
    case UpdateStage::Idle:
    case UpdateStage::Checking:
        break;

    case UpdateStage::UpToDate:
    {
        TextBlock okText;
        okText.Text(hstring(std::wstring(L"✓ 当前已是最新版本（v") + MIDISPLAY_VERSION_WSTR + L"）"));
        okText.FontSize(12.5);
        okText.FontWeight(FontWeights::Medium());
        okText.Foreground(Ui::Brush(p.Jade));
        okText.Margin(Thickness{ 44.0, 0.0, 0.0, 0.0 });
        LiquidGlass::SetTabularDigits(okText);
        m_updateStatusContainer.Children().Append(okText);
        break;
    }

    case UpdateStage::Available:
    {
        std::wstring verStr = Util::Utf8ToWide(m_availableRelease.version.ToString());
        StackPanel box;
        box.Spacing(8.0);

        Grid headRow;
        headRow.ColumnSpacing(10.0);
        ColumnDefinition hc0; hc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition hc1; hc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        headRow.ColumnDefinitions().Append(hc0);
        headRow.ColumnDefinitions().Append(hc1);

        StackPanel leftInfo;
        leftInfo.Spacing(3.0);

        TextBlock title;
        title.Text(hstring(L"发现新版本 v" + verStr));
        title.FontSize(14.0);
        title.FontWeight(FontWeights::SemiBold());
        title.Foreground(Ui::Brush(p.Ink));
        LiquidGlass::SetTabularDigits(title);
        leftInfo.Children().Append(title);

        std::wstring summary = TruncateReleaseNotes(m_availableRelease.releaseNotes);
        TextBlock note;
        note.Text(hstring(summary.empty()
            ? L"免卸载覆盖升级：自动下载、SHA-256 强校验并在安装完成后自动重启"
            : summary));
        note.FontSize(12.0);
        note.Foreground(Ui::Brush(p.Titanium));
        note.TextWrapping(TextWrapping::Wrap);
        note.MaxLines(3);
        note.TextTrimming(TextTrimming::CharacterEllipsis);
        leftInfo.Children().Append(note);

        Grid::SetColumn(leftInfo, 0);
        headRow.Children().Append(leftInfo);

        StackPanel btns;
        btns.Orientation(Orientation::Horizontal);
        btns.Spacing(8.0);
        btns.VerticalAlignment(VerticalAlignment::Center);

        std::string pageUrl = m_availableRelease.releasePageUrl.empty()
            ? std::string(MiDisplay::Updater::kFallbackReleasePage)
            : m_availableRelease.releasePageUrl;
        btns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"更新日志",
            p,
            [pageUrl] { OpenUrlInBrowser(pageUrl); },
            false,
            28.0));

        btns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"一键更新 v" + verStr,
            p,
            [this] { StartDownloadAndInstallUpdate(); },
            true,
            28.0));

        Grid::SetColumn(btns, 1);
        headRow.Children().Append(btns);
        box.Children().Append(headRow);

        auto tile = LiquidGlass::CreateAirInnerTile(box, p, Ui::kInnerTileRadius, 12.0);
        tile.BorderBrush(Ui::Brush(p.Hairline));
        m_updateStatusContainer.Children().Append(tile);
        break;
    }

    case UpdateStage::Downloading:
    {
        std::wstring verStr = Util::Utf8ToWide(m_availableRelease.version.ToString());
        StackPanel box;
        box.Spacing(8.0);

        Grid topRow;
        topRow.ColumnSpacing(10.0);
        ColumnDefinition tc0; tc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition tc1; tc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition tc2; tc2.Width(GridLength{ 0.0, GridUnitType::Auto });
        topRow.ColumnDefinitions().Append(tc0);
        topRow.ColumnDefinitions().Append(tc1);
        topRow.ColumnDefinitions().Append(tc2);

        TextBlock title;
        title.Text(hstring(L"正在下载 v" + verStr + L"…"));
        title.FontSize(13.5);
        title.FontWeight(FontWeights::SemiBold());
        title.Foreground(Ui::Brush(p.Ink));
        title.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(title, 0);
        topRow.Children().Append(title);

        TextBlock pct;
        if (m_downloadTotalBytes > 0)
        {
            pct.Text(hstring(std::to_wstring(m_downloadPercent) + L"%"));
        }
        else
        {
            pct.Text(hstring(Util::Utf8ToWide(MiDisplay::AppLogger::FormatByteSize(m_downloadedBytes))));
        }
        pct.FontSize(12.5);
        pct.FontWeight(FontWeights::SemiBold());
        pct.Foreground(Ui::Brush(p.Titanium));
        pct.VerticalAlignment(VerticalAlignment::Center);
        LiquidGlass::SetTabularDigits(pct);
        Grid::SetColumn(pct, 1);
        topRow.Children().Append(pct);

        auto cancelBtn = LiquidGlass::CreateInkCapsuleButton(
            L"取消", p, [this] { CancelUpdateDownload(); }, false, 26.0);
        Grid::SetColumn(cancelBtn, 2);
        topRow.Children().Append(cancelBtn);
        box.Children().Append(topRow);

        // 单色胶囊进度条（按百分比列宽自适应，零系统蓝）
        Grid barGrid;
        barGrid.Height(5.0);
        double frac = std::clamp(static_cast<double>(m_downloadPercent) / 100.0, 0.02, 1.0);
        ColumnDefinition b0; b0.Width(GridLength{ frac, GridUnitType::Star });
        ColumnDefinition b1; b1.Width(GridLength{ std::max(0.0, 1.0 - frac), GridUnitType::Star });
        barGrid.ColumnDefinitions().Append(b0);
        barGrid.ColumnDefinitions().Append(b1);

        Border trackBg;
        trackBg.Height(5.0);
        trackBg.CornerRadius(LiquidGlass::UniformRadius(2.5));
        trackBg.Background(Ui::Brush(p.Hairline));
        Grid::SetColumnSpan(trackBg, 2);
        barGrid.Children().Append(trackBg);

        Border trackFill;
        trackFill.Height(5.0);
        trackFill.CornerRadius(LiquidGlass::UniformRadius(2.5));
        trackFill.Background(Ui::Brush(p.Ink));
        Grid::SetColumn(trackFill, 0);
        barGrid.Children().Append(trackFill);

        box.Children().Append(barGrid);

        auto tile = LiquidGlass::CreateAirInnerTile(box, p, Ui::kInnerTileRadius, 12.0);
        tile.BorderBrush(Ui::Brush(p.Hairline));
        m_updateStatusContainer.Children().Append(tile);
        break;
    }

    case UpdateStage::Verifying:
    case UpdateStage::Installing:
    {
        std::wstring verStr = Util::Utf8ToWide(m_availableRelease.version.ToString());
        TextBlock txt;
        txt.Text(hstring(m_updateStage == UpdateStage::Verifying
            ? (L"正在校验 v" + verStr + L" 安装包 SHA-256 完整性…")
            : (L"校验通过，正在启动 v" + verStr + L" 静默覆盖升级并自动重启…")));
        txt.FontSize(13.0);
        txt.FontWeight(FontWeights::Medium());
        txt.Foreground(Ui::Brush(p.Ink));
        auto tile = LiquidGlass::CreateAirInnerTile(txt, p, Ui::kInnerTileRadius, 12.0);
        tile.BorderBrush(Ui::Brush(p.Hairline));
        m_updateStatusContainer.Children().Append(tile);
        break;
    }

    case UpdateStage::Failed:
    {
        Grid errRow;
        errRow.Margin(Thickness{ 44.0, 0.0, 0.0, 0.0 });
        errRow.ColumnSpacing(10.0);
        ColumnDefinition ec0; ec0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition ec1; ec1.Width(GridLength{ 0.0, GridUnitType::Auto });
        errRow.ColumnDefinitions().Append(ec0);
        errRow.ColumnDefinitions().Append(ec1);

        TextBlock errTxt;
        errTxt.Text(hstring(m_updateErrorMessage.empty() ? L"检查或下载更新失败" : m_updateErrorMessage));
        errTxt.FontSize(12.0);
        errTxt.Foreground(Ui::Brush(p.Ember));
        errTxt.TextWrapping(TextWrapping::Wrap);
        errTxt.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(errTxt, 0);
        errRow.Children().Append(errTxt);

        auto manualBtn = LiquidGlass::CreateInkCapsuleButton(
            L"前往 GitHub Releases 手动下载",
            p,
            [] { OpenUrlInBrowser(MiDisplay::Updater::kFallbackReleasePage); },
            false,
            26.0);
        Grid::SetColumn(manualBtn, 1);
        errRow.Children().Append(manualBtn);

        m_updateStatusContainer.Children().Append(errRow);
        break;
    }
    }
}

void SettingsWindow::RefreshLogSizeLabel()
{
    if (!m_logSizeText) return;
    auto bytes = MiDisplay::AppLogger::Shared().TotalLogSizeBytes();
    std::wstring sizeStr = Util::Utf8ToWide(MiDisplay::AppLogger::FormatByteSize(bytes));
    m_logSizeText.Text(hstring(L"已记录 " + sizeStr + L" · 最多保留 10.0 MB（自动轮转脱敏）"));
}

void SettingsWindow::OpenLogDirectory()
{
    auto dir = MiDisplay::AppLogger::Shared().LogDirectory();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ShellExecuteW(nullptr, L"open", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void SettingsWindow::ExportDiagnosticLog()
{
    wchar_t fileBuf[MAX_PATH * 2] = L"MiDisplay-Diagnostics.log";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = L"诊断日志文件 (*.log)\0*.log\0文本文件 (*.txt)\0*.txt\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.lpstrTitle = L"导出 MiDisplay 诊断日志";
    ofn.lpstrDefExt = L"log";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn))
    {
        return;
    }

    std::ostringstream header;
    header << "App: MiDisplay Windows v" << MIDISPLAY_VERSION_STR << "\n";
    header << "DebugLogging: " << (Config::DebugLoggingEnabled() ? "on" : "off") << "\n";
    header << "PhysicalDisplays: " << m_physicalDisplays.size() << "\n";
    header << "ConfiguredMonitors: " << m_bindableProfiles.size() << "\n";
    header << "BoundHotkeys: " << m_hotkeyConfig.BoundCount() << "\n";

    bool ok = MiDisplay::AppLogger::Shared().ExportCombinedLog(
        std::filesystem::path(fileBuf),
        header.str());

    if (m_logNoticeText)
    {
        m_logNoticeText.Text(ok
            ? hstring(L"✓ 已导出脱敏诊断日志至 " + std::wstring(fileBuf))
            : hstring(L"导出诊断日志失败，请确认目标路径可写。"));
        m_logNoticeText.Foreground(Ui::Brush(ok ? m_palette.Jade : m_palette.Ember));
        m_logNoticeText.Visibility(Visibility::Visible);
    }
    RefreshLogSizeLabel();
}

void SettingsWindow::ClearDiagnosticLogs()
{
    MiDisplay::AppLogger::Shared().ClearLogs();
    Log::Clear();
    RefreshLogSizeLabel();
    if (m_logNoticeText)
    {
        m_logNoticeText.Text(L"✓ 诊断日志已清空");
        m_logNoticeText.Foreground(Ui::Brush(m_palette.Titanium));
        m_logNoticeText.Visibility(Visibility::Visible);
    }
}

// ============================================================================
// 页签 2：双机协同（配对状态卡 + 物理毫米多主机布局画布）
// ============================================================================

std::wstring SettingsWindow::BuildSynergySignature() const
{
    std::wstring sig;
    sig += std::to_wstring(static_cast<int>(m_snapshot.peerStatus)) + L"|";
    sig += (m_snapshot.peerPaired ? L"P1|" : L"P0|");
    sig += (m_snapshot.peerControlConnected ? L"C1|" : L"C0|");
    sig += (m_snapshot.peerBulkConnected ? L"B1|" : L"B0|");
    sig += (m_snapshot.peerIsLinkLocal ? L"L1|" : L"L0|");
    sig += (m_snapshot.peerIsWired ? L"W1|" : L"W0|");
    sig += std::to_wstring(m_snapshot.peerRttMs) + L"|";
    sig += std::wstring(m_snapshot.peerHostName) + L"|";
    sig += (m_snapshot.peerPairingCodeActive ? L"A1:" : L"A0:");
    sig += Util::Utf8ToWide(m_snapshot.peerPairingCode) + L"|";
    sig += std::wstring(m_snapshot.peerErrorMessage) + L"|";
    sig += std::to_wstring(m_snapshot.peerDiscoveredCount) + L"|";
    for (int i = 0; i < std::clamp(m_snapshot.peerDiscoveredCount, 0, TrayProtocol::MaxPeerDiscoveredHosts); ++i)
    {
        auto const& d = m_snapshot.peerDiscovered[i];
        sig += Util::Utf8ToWide(d.hostId) + L":" + std::wstring(d.hostName)
            + (d.pairingOpen ? L":O" : L":C") + L":" + std::to_wstring(d.rttMs) + L";";
    }
    sig += L"|RD:" + std::to_wstring(m_snapshot.peerRemoteDisplayCount);
    for (int i = 0; i < std::clamp(m_snapshot.peerRemoteDisplayCount, 0, TrayProtocol::MaxPeerRemoteDisplays); ++i)
    {
        auto const& rd = m_snapshot.peerRemoteDisplays[i];
        sig += std::wstring(rd.name) + L":" + std::to_wstring(static_cast<int>(std::lround(rd.orientedWidthMm)))
            + L"x" + std::to_wstring(static_cast<int>(std::lround(rd.orientedHeightMm))) + L";";
    }
    auto kvmCfg = Config::LoadSoftKvmConfig();
    sig += L"|LY:" + std::to_wstring(m_snapshot.peerLayoutRevision)
        + L":" + std::to_wstring(static_cast<int>(m_snapshot.peerLayoutEdge))
        + L":" + std::to_wstring(static_cast<int>(std::lround(m_snapshot.peerLayoutOffsetMm)))
        + L"|RL:" + (m_snapshot.canRelayPullBackToLocal ? L"1:" : L"0:")
        + std::wstring(m_snapshot.relayStatusMessage)
        + L"|CB:" + (Config::ClipboardSyncEnabled() ? L"1:" : L"0:")
        + Config::DefaultPasteDirectory()
        + L"|KVM:" + (kvmCfg.enabled ? L"1:" : L"0:")
        + std::to_wstring(static_cast<int>(kvmCfg.triggerPreset)) + L":"
        + std::to_wstring(kvmCfg.customModMask) + L":"
        + std::to_wstring(kvmCfg.customVk) + L":"
        + (kvmCfg.swapCmdCtrl ? L"1:" : L"0:")
        + (kvmCfg.followFocusOnInputSwitch ? L"1:" : L"0:")
        + (m_recordingKvmTrigger ? L"R1:" : L"R0:")
        + (m_snapshot.kvmProcessElevated ? L"E1:" : L"E0:")
        + (m_snapshot.kvmElevatedTaskInstalled ? L"T1" : L"T0");
    return sig;
}

void SettingsWindow::RebuildSynergyPane()
{
    if (!m_synergyStack) return;
    m_lastSynergySig = BuildSynergySignature();
    m_synergyStack.Children().Clear();
    m_peerCodeInputField = nullptr;
    m_synergyCanvas = nullptr;
    m_synergyAnchorBox = nullptr;
    m_synergyPeerBox = nullptr;
    m_synergySeamBar = nullptr;
    m_synergyOffsetReadout = nullptr;
    m_defaultPasteDirText = nullptr;

    // ------------------------------------------------------------------------
    // 卡片 1：双机配对与链路状态
    // ------------------------------------------------------------------------
    StackPanel linkCardBody;
    linkCardBody.Spacing(12.0);

    Grid headerRow;
    ColumnDefinition hc0; hc0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition hc1; hc1.Width(GridLength{ 0.0, GridUnitType::Auto });
    headerRow.ColumnDefinitions().Append(hc0);
    headerRow.ColumnDefinitions().Append(hc1);

    StackPanel titleCol;
    titleCol.Spacing(2.0);
    TextBlock cardTitle;
    cardTitle.Text(L"MiDisplay Peer Link 双机协同");
    cardTitle.FontSize(15.0);
    cardTitle.FontWeight(FontWeights::SemiBold());
    cardTitle.Foreground(Ui::Brush(m_palette.Ink));
    titleCol.Children().Append(cardTitle);

    std::wstring localName = m_snapshot.peerLocalHostName[0] != L'\0'
        ? std::wstring(m_snapshot.peerLocalHostName)
        : Util::Utf8ToWide(Config::LocalComputerNameUtf8());
    TextBlock localSub;
    localSub.Text(hstring(L"本机名称：" + localName + L" · 加密直连通道（UDP 49527 / TCP 49528-49529）"));
    localSub.FontSize(12.0);
    localSub.Foreground(Ui::Brush(m_palette.Titanium));
    titleCol.Children().Append(localSub);
    Grid::SetColumn(titleCol, 0);
    headerRow.Children().Append(titleCol);

    std::wstring badgeText = L"未配对";
    bool badgeOnline = false;
    bool badgeError = false;
    if (m_snapshot.peerPaired)
    {
        if (m_snapshot.peerControlConnected)
        {
            badgeOnline = true;
            badgeText = m_snapshot.peerIsLinkLocal ? L"在线 · 网线直连" : L"在线 · 局域网";
            if (m_snapshot.peerRttMs >= 0)
            {
                badgeText += L" · " + std::to_wstring(m_snapshot.peerRttMs) + L"ms";
            }
        }
        else if (m_snapshot.peerStatus == TrayProtocol::PeerLinkStatus::Connecting)
        {
            badgeText = L"正在重连";
        }
        else
        {
            badgeText = L"已配对 · 对端离线";
        }
    }
    auto statusPill = LiquidGlass::CreateStatusPill(badgeText, badgeOnline, m_palette, badgeError);
    Grid::SetColumn(statusPill, 1);
    headerRow.Children().Append(statusPill);
    linkCardBody.Children().Append(headerRow);
    linkCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    if (m_snapshot.peerPaired)
    {
        std::wstring peerName = m_snapshot.peerHostName[0] != L'\0'
            ? std::wstring(m_snapshot.peerHostName)
            : L"已配对主机";
        std::wstring peerOsLabel = (std::string(m_snapshot.peerOs) == "macos") ? L"macOS" : L"Windows";
        std::wstring detailLine = peerName + L"（" + peerOsLabel + L"）";
        if (m_snapshot.peerControlConnected && m_snapshot.peerActiveIp[0] != '\0')
        {
            detailLine += L" · " + Util::Utf8ToWide(m_snapshot.peerActiveIp);
            if (m_snapshot.peerBulkConnected) detailLine += L" · Bulk 通道就绪";
        }

        Grid pairedRow;
        ColumnDefinition pc0; pc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition pc1; pc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        pairedRow.ColumnDefinitions().Append(pc0);
        pairedRow.ColumnDefinitions().Append(pc1);

        TextBlock peerInfoTxt;
        peerInfoTxt.Text(hstring(detailLine));
        peerInfoTxt.FontSize(13.0);
        peerInfoTxt.FontWeight(FontWeights::Medium());
        peerInfoTxt.Foreground(Ui::Brush(m_palette.Ink));
        peerInfoTxt.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(peerInfoTxt, 0);
        pairedRow.Children().Append(peerInfoTxt);

        StackPanel actionRow;
        actionRow.Orientation(Orientation::Horizontal);
        actionRow.Spacing(8.0);
        if (m_snapshot.canRelayPullBackToLocal)
        {
            auto relayBtn = LiquidGlass::CreateInkCapsuleButton(
                L"切回本机",
                m_palette,
                [this] {
                    if (OnCommand) OnCommand(TrayProtocol::Command::PeerDdcRelayBack, -1);
                },
                /*prominent=*/true,
                32.0);
            actionRow.Children().Append(relayBtn);
        }
        auto unpairBtn = LiquidGlass::CreateInkCapsuleButton(
            L"解除配对",
            m_palette,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::PeerUnpair, 0);
            },
            /*prominent=*/false,
            32.0);
        actionRow.Children().Append(unpairBtn);
        Grid::SetColumn(actionRow, 1);
        pairedRow.Children().Append(actionRow);
        linkCardBody.Children().Append(pairedRow);

        if (m_snapshot.relayStatusMessage[0] != L'\0')
        {
            TextBlock relayMsg;
            relayMsg.Text(hstring(m_snapshot.relayStatusMessage));
            relayMsg.FontSize(12.0);
            relayMsg.Foreground(Ui::Brush(m_palette.Titanium));
            linkCardBody.Children().Append(relayMsg);
        }
    }
    else
    {
        // 未配对：展示本机 6 位配对码 + 附近主机列表 + 输入对端 6 位码
        StackPanel showCodeRow;
        showCodeRow.Orientation(Orientation::Horizontal);
        showCodeRow.Spacing(10.0);

        auto toggleCodeBtn = LiquidGlass::CreateInkCapsuleButton(
            m_snapshot.peerPairingCodeActive ? L"关闭配对码" : L"展示 6 位配对码",
            m_palette,
            [this, active = m_snapshot.peerPairingCodeActive] {
                int nextVal = active ? 0 : 1;
                if (OnSyncCommand) OnSyncCommand(TrayProtocol::Command::PeerOpenPairing, nextVal);
                else if (OnCommand) OnCommand(TrayProtocol::Command::PeerOpenPairing, nextVal);
            },
            /*prominent=*/!m_snapshot.peerPairingCodeActive,
            34.0);
        showCodeRow.Children().Append(toggleCodeBtn);

        if (m_snapshot.peerPairingCodeActive && m_snapshot.peerPairingCode[0] != '\0')
        {
            std::wstring rawCode = Util::Utf8ToWide(m_snapshot.peerPairingCode);
            std::wstring spacedCode;
            for (size_t i = 0; i < rawCode.size(); ++i)
            {
                if (i == 3) spacedCode += L" ";
                spacedCode.push_back(rawCode[i]);
            }
            TextBlock codeTxt;
            codeTxt.Text(hstring(spacedCode));
            codeTxt.FontFamily(MonospaceFontFamily());
            codeTxt.FontSize(20.0);
            codeTxt.FontWeight(FontWeights::Bold());
            codeTxt.Foreground(Ui::Brush(m_palette.Ink));
            codeTxt.VerticalAlignment(VerticalAlignment::Center);
            auto codeWell = LiquidGlass::CreateAirInnerTile(codeTxt, m_palette, Ui::kInnerTileRadius, 8.0, true, false);
            showCodeRow.Children().Append(codeWell);
        }
        linkCardBody.Children().Append(showCodeRow);

        // 附近发现主机列表
        TextBlock nearbyLabel;
        nearbyLabel.Text(L"附近发现的 MiDisplay 主机");
        nearbyLabel.FontSize(12.5);
        nearbyLabel.FontWeight(FontWeights::SemiBold());
        nearbyLabel.Foreground(Ui::Brush(m_palette.Titanium));
        linkCardBody.Children().Append(nearbyLabel);

        int discCount = std::clamp(m_snapshot.peerDiscoveredCount, 0, TrayProtocol::MaxPeerDiscoveredHosts);
        if (m_selectedDiscoveredPeerIndex >= discCount) m_selectedDiscoveredPeerIndex = 0;

        if (discCount == 0)
        {
            TextBlock emptyNearby;
            emptyNearby.Text(L"正在通过局域网与网线直连（169.254.x.x）自动搜寻对端主机…");
            emptyNearby.FontSize(12.0);
            emptyNearby.Foreground(Ui::Brush(m_palette.Titanium2));
            linkCardBody.Children().Append(emptyNearby);
        }
        else
        {
            StackPanel hostList;
            hostList.Spacing(6.0);
            for (int i = 0; i < discCount; ++i)
            {
                auto const& host = m_snapshot.peerDiscovered[i];
                bool selected = (i == m_selectedDiscoveredPeerIndex);
                Grid row;
                ColumnDefinition rc0; rc0.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition rc1; rc1.Width(GridLength{ 0.0, GridUnitType::Auto });
                row.ColumnDefinitions().Append(rc0);
                row.ColumnDefinitions().Append(rc1);

                std::wstring hTitle = host.hostName[0] != L'\0' ? std::wstring(host.hostName) : L"未命名主机";
                std::wstring hSub = (std::string(host.os) == "macos" ? L"macOS" : L"Windows");
                hSub += host.isLinkLocal ? L" · 网线直连" : L" · 局域网";
                hSub += L" · " + Util::Utf8ToWide(host.ip);
                if (host.rttMs >= 0) hSub += L" · " + std::to_wstring(host.rttMs) + L"ms";

                StackPanel left;
                left.Spacing(2.0);
                TextBlock t1;
                t1.Text(hstring(hTitle));
                t1.FontSize(13.0);
                t1.FontWeight(FontWeights::SemiBold());
                t1.Foreground(Ui::Brush(m_palette.Ink));
                TextBlock t2;
                t2.Text(hstring(hSub));
                t2.FontSize(11.5);
                t2.Foreground(Ui::Brush(m_palette.Titanium));
                left.Children().Append(t1);
                left.Children().Append(t2);
                Grid::SetColumn(left, 0);
                row.Children().Append(left);

                if (host.pairingOpen)
                {
                    auto openTag = CreateJadeTagPill(L"可配对", m_palette);
                    Grid::SetColumn(openTag, 1);
                    row.Children().Append(openTag);
                }
                else if (selected)
                {
                    auto selTag = CreateCompactTagPill(L"已选中", m_palette);
                    Grid::SetColumn(selTag, 1);
                    row.Children().Append(selTag);
                }

                auto itemTile = LiquidGlass::CreateAirInnerTile(row, m_palette, Ui::kInnerTileRadius, 10.0, selected, true);
                itemTile.PointerPressed([this, i](auto const&, auto const&) {
                    m_selectedDiscoveredPeerIndex = i;
                    m_lastSynergySig.clear();
                    RebuildSynergyPane();
                });
                hostList.Children().Append(itemTile);
            }
            linkCardBody.Children().Append(hostList);
        }

        // 输入对端 6 位配对码
        Grid enterCodeRow;
        enterCodeRow.ColumnSpacing(10.0);
        ColumnDefinition ec0; ec0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition ec1; ec1.Width(GridLength{ 0.0, GridUnitType::Auto });
        enterCodeRow.ColumnDefinitions().Append(ec0);
        enterCodeRow.ColumnDefinitions().Append(ec1);

        m_peerCodeInputField = TextBox();
        m_peerCodeInputField.PlaceholderText(L"输入对端展示的 6 位配对码");
        m_peerCodeInputField.MaxLength(6);
        StyleAirTextBox(m_peerCodeInputField, m_palette, true);
        Grid::SetColumn(m_peerCodeInputField, 0);
        enterCodeRow.Children().Append(m_peerCodeInputField);

        auto pairBtn = LiquidGlass::CreateInkCapsuleButton(
            L"输入对端配对码并连接",
            m_palette,
            [this] {
                if (!m_peerCodeInputField) return;
                std::wstring raw = std::wstring(m_peerCodeInputField.Text());
                std::string digits;
                for (wchar_t ch : raw)
                {
                    if (ch >= L'0' && ch <= L'9') digits.push_back(static_cast<char>(ch));
                }
                if (digits.size() == 6 && OnCommand)
                {
                    int codeInt = std::atoi(digits.c_str());
                    int idx = std::clamp(m_selectedDiscoveredPeerIndex, 0, TrayProtocol::MaxPeerDiscoveredHosts - 1);
                    int packed = (idx << 20) | (codeInt & 0xFFFFF);
                    OnCommand(TrayProtocol::Command::PeerSubmitPairCode, packed);
                }
            },
            /*prominent=*/true,
            34.0);
        Grid::SetColumn(pairBtn, 1);
        enterCodeRow.Children().Append(pairBtn);
        linkCardBody.Children().Append(enterCodeRow);
    }

    if (m_snapshot.peerErrorMessage[0] != L'\0')
    {
        TextBlock errTxt;
        errTxt.Text(hstring(m_snapshot.peerErrorMessage));
        errTxt.FontSize(12.0);
        errTxt.Foreground(Ui::Brush(m_palette.Ember));
        linkCardBody.Children().Append(errTxt);
    }

    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(linkCardBody, m_palette));

    // ------------------------------------------------------------------------
    // 卡片 2：物理毫米多主机显示布局画布（等比渲染 + 拖拽吸附 + Jade 公共边缝）
    // ------------------------------------------------------------------------
    StackPanel layoutCardBody;
    layoutCardBody.Spacing(10.0);

    Grid layoutHeader;
    ColumnDefinition lc0; lc0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition lc1; lc1.Width(GridLength{ 0.0, GridUnitType::Auto });
    layoutHeader.ColumnDefinitions().Append(lc0);
    layoutHeader.ColumnDefinitions().Append(lc1);

    StackPanel layoutTitleCol;
    layoutTitleCol.Spacing(2.0);
    TextBlock layoutTitle;
    layoutTitle.Text(L"多主机物理显示布局（毫米等比）");
    layoutTitle.FontSize(15.0);
    layoutTitle.FontWeight(FontWeights::SemiBold());
    layoutTitle.Foreground(Ui::Brush(m_palette.Ink));
    layoutTitleCol.Children().Append(layoutTitle);

    TextBlock layoutSub;
    layoutSub.Text(L"拖动对端屏幕沿左/右/上/下边缘吸附并微调对齐，绿色导轨表示两机物理重叠跨屏边缝。");
    layoutSub.FontSize(12.0);
    layoutSub.Foreground(Ui::Brush(m_palette.Titanium));
    layoutTitleCol.Children().Append(layoutSub);
    Grid::SetColumn(layoutTitleCol, 0);
    layoutHeader.Children().Append(layoutTitleCol);

    m_synergyOffsetReadout = TextBlock();
    m_synergyOffsetReadout.FontFamily(MonospaceFontFamily());
    m_synergyOffsetReadout.FontSize(11.5);
    m_synergyOffsetReadout.Foreground(Ui::Brush(m_palette.Titanium));
    m_synergyOffsetReadout.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_synergyOffsetReadout, 1);
    layoutHeader.Children().Append(m_synergyOffsetReadout);
    layoutCardBody.Children().Append(layoutHeader);

    // 确定本机主屏与对端主屏的物理毫米尺寸（忠实体现竖屏 Windows 336×597mm 与横屏 Mac 597×336mm！）
    m_canvasLocalWMm = 597.0;
    m_canvasLocalHMm = 336.0;
    std::wstring localScreenTitle = L"本机屏幕";
    if (!m_physicalDisplays.empty())
    {
        auto const* primary = &m_physicalDisplays.front();
        for (auto const& d : m_physicalDisplays)
        {
            if (d.isPrimary) { primary = &d; break; }
        }
        auto [ow, oh] = primary->EffectiveOrientedSizeMm();
        m_canvasLocalWMm = ow;
        m_canvasLocalHMm = oh;
        localScreenTitle = primary->friendlyName.empty() ? primary->gdiDeviceName : primary->friendlyName;
    }
    else if (m_snapshot.physicalDisplayCount > 0)
    {
        auto const& slot = m_snapshot.physicalDisplays[0];
        if (slot.orientedWidthMm > 50.0 && slot.orientedHeightMm > 50.0)
        {
            m_canvasLocalWMm = slot.orientedWidthMm;
            m_canvasLocalHMm = slot.orientedHeightMm;
        }
        if (slot.title[0] != L'\0')
        {
            localScreenTitle = std::wstring(slot.title);
        }
    }

    m_canvasPeerWMm = 597.0;
    m_canvasPeerHMm = 336.0;
    std::wstring peerScreenTitle = m_snapshot.peerHostName[0] != L'\0'
        ? std::wstring(m_snapshot.peerHostName)
        : L"对端主机屏幕";
    if (m_snapshot.peerRemoteDisplayCount > 0)
    {
        auto const& rd = m_snapshot.peerRemoteDisplays[0];
        if (rd.orientedWidthMm > 50.0 && rd.orientedHeightMm > 50.0)
        {
            m_canvasPeerWMm = rd.orientedWidthMm;
            m_canvasPeerHMm = rd.orientedHeightMm;
        }
        if (rd.name[0] != L'\0')
        {
            peerScreenTitle = std::wstring(rd.name);
        }
    }

    m_canvasEdge = static_cast<PeerLayout::AdjacencyEdge>(static_cast<int>(m_snapshot.peerLayoutEdge));
    m_canvasOffsetMm = m_snapshot.peerLayoutOffsetMm;

    constexpr double kCanvasW = 680.0;
    constexpr double kCanvasH = 264.0;
    double maxTotalW = m_canvasLocalWMm + m_canvasPeerWMm + 180.0;
    double maxTotalH = m_canvasLocalHMm + m_canvasPeerHMm + 140.0;
    m_canvasScaleDipPerMm = std::min(
        (kCanvasW - 48.0) / std::max(300.0, maxTotalW),
        (kCanvasH - 36.0) / std::max(300.0, maxTotalH));
    m_canvasScaleDipPerMm = std::clamp(m_canvasScaleDipPerMm, 0.08, 0.32);

    double localBoxW = m_canvasLocalWMm * m_canvasScaleDipPerMm;
    double localBoxH = m_canvasLocalHMm * m_canvasScaleDipPerMm;
    double peerBoxW = m_canvasPeerWMm * m_canvasScaleDipPerMm;
    double peerBoxH = m_canvasPeerHMm * m_canvasScaleDipPerMm;
    m_canvasAnchorLeft = (kCanvasW - localBoxW) * 0.5;
    m_canvasAnchorTop = (kCanvasH - localBoxH) * 0.5;

    Border canvasFrame;
    canvasFrame.Height(kCanvasH);
    canvasFrame.HorizontalAlignment(HorizontalAlignment::Stretch);
    canvasFrame.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
    canvasFrame.Background(Ui::Brush(m_palette.Tile));
    canvasFrame.BorderThickness(LiquidGlass::UniformThickness(1.0));
    canvasFrame.BorderBrush(Ui::Brush(m_palette.Hairline));

    m_synergyCanvas = Canvas();
    m_synergyCanvas.Width(kCanvasW);
    m_synergyCanvas.Height(kCanvasH);
    m_synergyCanvas.HorizontalAlignment(HorizontalAlignment::Center);

    auto makeScreenBlock = [&](std::wstring const& title, double wMm, double hMm, double wDip, double hDip, bool isPeer) -> Border {
        Border box;
        box.Width(wDip);
        box.Height(hDip);
        box.CornerRadius(LiquidGlass::UniformRadius(10.0));
        box.BorderThickness(LiquidGlass::UniformThickness(isPeer ? 1.5 : 1.0));
        box.Background(Ui::Brush(isPeer ? m_palette.Surface : m_palette.InkCapsuleFill));
        box.BorderBrush(Ui::Brush(isPeer ? m_palette.Ink : m_palette.InkCapsuleFill));
        box.Padding(Thickness{ 6.0, 4.0, 6.0, 4.0 });

        StackPanel sp;
        sp.VerticalAlignment(VerticalAlignment::Center);
        sp.HorizontalAlignment(HorizontalAlignment::Center);
        sp.Spacing(2.0);
        sp.IsHitTestVisible(false);

        TextBlock t;
        t.Text(hstring(title));
        t.FontSize(11.5);
        t.FontWeight(FontWeights::SemiBold());
        t.Foreground(Ui::Brush(isPeer ? m_palette.Ink : m_palette.InkCapsuleText));
        t.HorizontalAlignment(HorizontalAlignment::Center);
        t.MaxLines(1);
        t.TextTrimming(TextTrimming::CharacterEllipsis);
        sp.Children().Append(t);

        TextBlock dim;
        dim.Text(hstring(
            std::to_wstring(static_cast<int>(std::lround(wMm))) + L"×"
            + std::to_wstring(static_cast<int>(std::lround(hMm))) + L" mm"));
        dim.FontFamily(MonospaceFontFamily());
        dim.FontSize(10.0);
        dim.Foreground(Ui::Brush(isPeer ? m_palette.Titanium : Ui::WithAlpha(m_palette.InkCapsuleText, 0.72)));
        dim.HorizontalAlignment(HorizontalAlignment::Center);
        sp.Children().Append(dim);

        box.Child(sp);
        return box;
    };

    m_synergyAnchorBox = makeScreenBlock(localScreenTitle, m_canvasLocalWMm, m_canvasLocalHMm, localBoxW, localBoxH, false);
    Canvas::SetLeft(m_synergyAnchorBox, m_canvasAnchorLeft);
    Canvas::SetTop(m_synergyAnchorBox, m_canvasAnchorTop);
    m_synergyCanvas.Children().Append(m_synergyAnchorBox);

    m_synergyPeerBox = makeScreenBlock(peerScreenTitle, m_canvasPeerWMm, m_canvasPeerHMm, peerBoxW, peerBoxH, true);
    m_synergyCanvas.Children().Append(m_synergyPeerBox);

    m_synergySeamBar = Border();
    m_synergySeamBar.CornerRadius(LiquidGlass::UniformRadius(2.0));
    m_synergySeamBar.Background(Ui::Brush(m_palette.Jade));
    m_synergySeamBar.IsHitTestVisible(false);
    m_synergyCanvas.Children().Append(m_synergySeamBar);

    // 指针拖拽吸附交互（按物理毫米实时计算 edge + offsetMm + Jade 重叠边缝）
    m_synergyPeerBox.PointerPressed([this](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
        if (!m_synergyCanvas || !m_synergyPeerBox) return;
        auto pt = e.GetCurrentPoint(m_synergyCanvas).Position();
        m_canvasDragging = true;
        m_canvasDragStartX = pt.X;
        m_canvasDragStartY = pt.Y;
        m_canvasPeerStartLeft = Canvas::GetLeft(m_synergyPeerBox);
        m_canvasPeerStartTop = Canvas::GetTop(m_synergyPeerBox);
        m_synergyPeerBox.CapturePointer(e.Pointer());
        e.Handled(true);
    });

    m_synergyPeerBox.PointerMoved([this](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
        if (!m_canvasDragging || !m_synergyCanvas) return;
        auto pt = e.GetCurrentPoint(m_synergyCanvas).Position();
        double peerW = m_canvasPeerWMm * m_canvasScaleDipPerMm;
        double peerH = m_canvasPeerHMm * m_canvasScaleDipPerMm;
        double localW = m_canvasLocalWMm * m_canvasScaleDipPerMm;
        double localH = m_canvasLocalHMm * m_canvasScaleDipPerMm;

        double candLeft = m_canvasPeerStartLeft + (pt.X - m_canvasDragStartX);
        double candTop = m_canvasPeerStartTop + (pt.Y - m_canvasDragStartY);
        double candCx = candLeft + peerW * 0.5;
        double candCy = candTop + peerH * 0.5;
        double ancCx = m_canvasAnchorLeft + localW * 0.5;
        double ancCy = m_canvasAnchorTop + localH * 0.5;

        double dx = (candCx - ancCx) / std::max(1.0, (localW + peerW) * 0.5);
        double dy = (candCy - ancCy) / std::max(1.0, (localH + peerH) * 0.5);

        if (std::fabs(dx) >= std::fabs(dy))
        {
            m_canvasEdge = (dx >= 0.0) ? PeerLayout::AdjacencyEdge::Right : PeerLayout::AdjacencyEdge::Left;
            double rawOffMm = (candTop - m_canvasAnchorTop) / m_canvasScaleDipPerMm;
            m_canvasOffsetMm = std::clamp(rawOffMm, -m_canvasPeerHMm + 30.0, m_canvasLocalHMm - 30.0);
        }
        else
        {
            m_canvasEdge = (dy >= 0.0) ? PeerLayout::AdjacencyEdge::Bottom : PeerLayout::AdjacencyEdge::Top;
            double rawOffMm = (candLeft - m_canvasAnchorLeft) / m_canvasScaleDipPerMm;
            m_canvasOffsetMm = std::clamp(rawOffMm, -m_canvasPeerWMm + 30.0, m_canvasLocalWMm - 30.0);
        }
        UpdateSynergyCanvasVisuals();
        e.Handled(true);
    });

    auto finishDrag = [this](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
        if (!m_canvasDragging) return;
        m_canvasDragging = false;
        if (m_synergyPeerBox) m_synergyPeerBox.ReleasePointerCapture(e.Pointer());
        CommitSynergyLayoutEdit(m_canvasEdge, m_canvasOffsetMm);
        e.Handled(true);
    };
    m_synergyPeerBox.PointerReleased(finishDrag);
    m_synergyPeerBox.PointerCaptureLost(finishDrag);

    canvasFrame.Child(m_synergyCanvas);
    layoutCardBody.Children().Append(canvasFrame);

    // 快捷边缘吸附与居中按钮栏
    StackPanel quickEdgeBar;
    quickEdgeBar.Orientation(Orientation::Horizontal);
    quickEdgeBar.Spacing(8.0);
    auto addEdgeBtn = [&](std::wstring const& label, PeerLayout::AdjacencyEdge edge) {
        auto btn = LiquidGlass::CreateInkCapsuleButton(
            label,
            m_palette,
            [this, edge] {
                double centered = (edge == PeerLayout::AdjacencyEdge::Left || edge == PeerLayout::AdjacencyEdge::Right)
                    ? (m_canvasLocalHMm - m_canvasPeerHMm) * 0.5
                    : (m_canvasLocalWMm - m_canvasPeerWMm) * 0.5;
                m_canvasEdge = edge;
                m_canvasOffsetMm = centered;
                UpdateSynergyCanvasVisuals();
                CommitSynergyLayoutEdit(edge, centered);
            },
            /*prominent=*/(m_canvasEdge == edge),
            30.0);
        quickEdgeBar.Children().Append(btn);
    };
    addEdgeBtn(L"左侧", PeerLayout::AdjacencyEdge::Left);
    addEdgeBtn(L"右侧", PeerLayout::AdjacencyEdge::Right);
    addEdgeBtn(L"上方", PeerLayout::AdjacencyEdge::Top);
    addEdgeBtn(L"下方", PeerLayout::AdjacencyEdge::Bottom);
    layoutCardBody.Children().Append(quickEdgeBar);

    UpdateSynergyCanvasVisuals();
    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(layoutCardBody, m_palette));

    // ------------------------------------------------------------------------
    // 卡片 3：剪贴板与跨机文件粘贴同步
    // ------------------------------------------------------------------------
    StackPanel clipCardBody;
    clipCardBody.Spacing(12.0);

    Grid clipToggleRow;
    clipToggleRow.ColumnSpacing(12.0);
    ColumnDefinition cc0; cc0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition cc1; cc1.Width(GridLength{ 0.0, GridUnitType::Auto });
    clipToggleRow.ColumnDefinitions().Append(cc0);
    clipToggleRow.ColumnDefinitions().Append(cc1);

    StackPanel clipTitleCol;
    clipTitleCol.Spacing(2.0);
    TextBlock clipTitle;
    clipTitle.Text(L"剪贴板与跨机文件粘贴同步");
    clipTitle.FontSize(14.5);
    clipTitle.FontWeight(FontWeights::SemiBold());
    clipTitle.Foreground(Ui::Brush(m_palette.Ink));
    clipTitleCol.Children().Append(clipTitle);

    TextBlock clipDesc;
    clipDesc.Text(L"实时同步文本与无损图片；复制任意大小文件或文件夹后，在对端桌面、资源管理器或聊天窗口按 Ctrl+V 即自动直连流式粘贴");
    clipDesc.FontSize(12.0);
    clipDesc.Foreground(Ui::Brush(m_palette.Titanium));
    clipDesc.TextWrapping(TextWrapping::Wrap);
    clipTitleCol.Children().Append(clipDesc);
    Grid::SetColumn(clipTitleCol, 0);
    clipToggleRow.Children().Append(clipTitleCol);

    m_clipboardSyncToggle = LiquidGlass::InkToggle(m_palette, Config::ClipboardSyncEnabled(), false);
    m_clipboardSyncToggle.SetAccessibleName(L"剪贴板与跨机文件粘贴同步");
    m_clipboardSyncToggle.OnToggled([this](bool on) {
        Config::SetClipboardSyncEnabled(on);
        if (OnCommand) OnCommand(TrayProtocol::Command::SetClipboardSyncEnabled, on ? 1 : 0);
    });
    auto toggleRoot = m_clipboardSyncToggle.Root();
    Grid::SetColumn(toggleRoot, 1);
    clipToggleRow.Children().Append(toggleRoot);
    clipCardBody.Children().Append(clipToggleRow);

    clipCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    TextBlock dirLabel;
    dirLabel.Text(L"默认粘贴接收目录");
    dirLabel.FontSize(13.0);
    dirLabel.FontWeight(FontWeights::SemiBold());
    dirLabel.Foreground(Ui::Brush(m_palette.Ink));
    clipCardBody.Children().Append(dirLabel);

    TextBlock dirSub;
    dirSub.Text(L"当前台窗口不是桌面或文件资源管理器（如微信、飞书、浏览器、IDE）时，接收文件将保存至该目录；耗时小于 250ms 的小文件将自动一步直贴到聊天窗口");
    dirSub.FontSize(11.5);
    dirSub.Foreground(Ui::Brush(m_palette.Titanium));
    dirSub.TextWrapping(TextWrapping::Wrap);
    clipCardBody.Children().Append(dirSub);

    Grid dirRow;
    dirRow.ColumnSpacing(8.0);
    ColumnDefinition dc0; dc0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition dc1; dc1.Width(GridLength{ 0.0, GridUnitType::Auto });
    ColumnDefinition dc2; dc2.Width(GridLength{ 0.0, GridUnitType::Auto });
    dirRow.ColumnDefinitions().Append(dc0);
    dirRow.ColumnDefinitions().Append(dc1);
    dirRow.ColumnDefinitions().Append(dc2);

    std::wstring currentDir = Config::DefaultPasteDirectory();
    m_defaultPasteDirText = TextBlock();
    m_defaultPasteDirText.Text(hstring(currentDir));
    m_defaultPasteDirText.FontFamily(MonospaceFontFamily());
    m_defaultPasteDirText.FontSize(12.0);
    m_defaultPasteDirText.Foreground(Ui::Brush(m_palette.Ink));
    m_defaultPasteDirText.TextTrimming(TextTrimming::CharacterEllipsis);
    m_defaultPasteDirText.VerticalAlignment(VerticalAlignment::Center);
    auto dirTile = LiquidGlass::CreateAirInnerTile(m_defaultPasteDirText, m_palette, Ui::kInnerTileRadius, 8.0, false, false);
    Grid::SetColumn(dirTile, 0);
    dirRow.Children().Append(dirTile);

    auto pickDirBtn = LiquidGlass::CreateInkCapsuleButton(
        L"更改目录",
        m_palette,
        [this] {
            std::wstring cur = Config::DefaultPasteDirectory();
            if (auto chosen = ClipboardAndFileSync::PickFolderDialog(m_hwnd, cur))
            {
                Config::SetDefaultPasteDirectory(*chosen);
                if (m_defaultPasteDirText) m_defaultPasteDirText.Text(hstring(*chosen));
                m_lastSynergySig = BuildSynergySignature();
                if (OnCommand) OnCommand(TrayProtocol::Command::ReloadClipboardSyncPrefs, 0);
            }
        },
        /*prominent=*/false,
        32.0);
    Grid::SetColumn(pickDirBtn, 1);
    dirRow.Children().Append(pickDirBtn);

    auto openDirBtn = LiquidGlass::CreateInkCapsuleButton(
        L"打开目录",
        m_palette,
        [] {
            ClipboardAndFileSync::OpenFolderAndSelectPath(L"", Config::DefaultPasteDirectory());
        },
        /*prominent=*/false,
        32.0);
    Grid::SetColumn(openDirBtn, 2);
    dirRow.Children().Append(openDirBtn);

    clipCardBody.Children().Append(dirRow);
    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(clipCardBody, m_palette));

    // ------------------------------------------------------------------------
    // 卡片 4：跨屏键鼠共享 (Soft KVM Hold-to-Cross)
    // ------------------------------------------------------------------------
    auto kvmCfg = Config::LoadSoftKvmConfig();
    StackPanel kvmCardBody;
    kvmCardBody.Spacing(12.0);

    auto makeToggleRow = [&](std::wstring const& title, std::wstring const& subtitle,
                             LiquidGlass::InkToggle& toggleSlot, bool initialOn,
                             std::function<void(bool)> onChanged) {
        Grid row;
        row.ColumnSpacing(12.0);
        ColumnDefinition c0; c0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c1; c1.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);

        StackPanel textCol;
        textCol.Spacing(2.0);
        TextBlock t;
        t.Text(hstring(title));
        t.FontSize(13.5);
        t.FontWeight(FontWeights::SemiBold());
        t.Foreground(Ui::Brush(m_palette.Ink));
        textCol.Children().Append(t);

        if (!subtitle.empty())
        {
            TextBlock s;
            s.Text(hstring(subtitle));
            s.FontSize(11.5);
            s.Foreground(Ui::Brush(m_palette.Titanium));
            s.TextWrapping(TextWrapping::Wrap);
            textCol.Children().Append(s);
        }
        Grid::SetColumn(textCol, 0);
        row.Children().Append(textCol);

        toggleSlot = LiquidGlass::InkToggle(m_palette, initialOn, false);
        toggleSlot.SetAccessibleName(title);
        toggleSlot.OnToggled(std::move(onChanged));
        auto root = toggleSlot.Root();
        Grid::SetColumn(root, 1);
        row.Children().Append(root);
        return row;
    };

    // 标题 + 主开关
    {
        Grid kvmHeaderRow;
        kvmHeaderRow.ColumnSpacing(12.0);
        ColumnDefinition kc0; kc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition kc1; kc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        kvmHeaderRow.ColumnDefinitions().Append(kc0);
        kvmHeaderRow.ColumnDefinitions().Append(kc1);

        StackPanel kvmTitleCol;
        kvmTitleCol.Spacing(2.0);
        TextBlock kvmTitle;
        kvmTitle.Text(L"跨屏键鼠共享 (Soft KVM)");
        kvmTitle.FontSize(14.5);
        kvmTitle.FontWeight(FontWeights::SemiBold());
        kvmTitle.Foreground(Ui::Brush(m_palette.Ink));
        kvmTitleCol.Children().Append(kvmTitle);

        TextBlock kvmDesc;
        kvmDesc.Text(L"启用一套键鼠跨屏操作 · 按住跨屏键点亮光标光环与 2pt 绿玉引导边缝后滑入对端主机");
        kvmDesc.FontSize(12.0);
        kvmDesc.Foreground(Ui::Brush(m_palette.Titanium));
        kvmDesc.TextWrapping(TextWrapping::Wrap);
        kvmTitleCol.Children().Append(kvmDesc);
        Grid::SetColumn(kvmTitleCol, 0);
        kvmHeaderRow.Children().Append(kvmTitleCol);

        m_kvmEnabledToggle = LiquidGlass::InkToggle(m_palette, kvmCfg.enabled, false);
        m_kvmEnabledToggle.SetAccessibleName(L"启用一套键鼠跨屏操作");
        m_kvmEnabledToggle.OnToggled([this](bool on) {
            auto cfg = Config::LoadSoftKvmConfig();
            cfg.enabled = on;
            Config::SaveSoftKvmConfig(cfg);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
            m_lastSynergySig = BuildSynergySignature();
        });
        auto root = m_kvmEnabledToggle.Root();
        Grid::SetColumn(root, 1);
        kvmHeaderRow.Children().Append(root);
        kvmCardBody.Children().Append(kvmHeaderRow);
    }

    kvmCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 按住解锁跨屏快捷键预设胶囊 + 自定义录制
    TextBlock triggerLabel;
    triggerLabel.Text(L"按住解锁跨屏快捷键");
    triggerLabel.FontSize(13.0);
    triggerLabel.FontWeight(FontWeights::SemiBold());
    triggerLabel.Foreground(Ui::Brush(m_palette.Ink));
    kvmCardBody.Children().Append(triggerLabel);

    StackPanel triggerPillsRow;
    triggerPillsRow.Orientation(Orientation::Horizontal);
    triggerPillsRow.Spacing(8.0);

    auto addPresetPill = [&](std::wstring const& label, SoftKvm::TriggerPreset preset) {
        bool selected = (!m_recordingKvmTrigger && kvmCfg.triggerPreset == preset);
        auto btn = LiquidGlass::CreateInkCapsuleButton(
            label,
            m_palette,
            [this, preset] {
                CancelKvmTriggerRecording();
                auto cfg = Config::LoadSoftKvmConfig();
                cfg.triggerPreset = preset;
                Config::SaveSoftKvmConfig(cfg);
                if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
                RebuildSynergyPane();
            },
            /*prominent=*/selected,
            30.0);
        triggerPillsRow.Children().Append(btn);
    };

    addPresetPill(L"Ctrl + Alt", SoftKvm::TriggerPreset::CtrlAlt);
    addPresetPill(L"右侧 Alt", SoftKvm::TriggerPreset::RightAlt);
    addPresetPill(L"Ctrl + Win", SoftKvm::TriggerPreset::CtrlWin);
    addPresetPill(L"鼠标侧键", SoftKvm::TriggerPreset::MouseSideButton);

    std::wstring customLabel = m_recordingKvmTrigger
        ? L"按下修饰组合键（Esc 取消）…"
        : (kvmCfg.triggerPreset == SoftKvm::TriggerPreset::Custom
            ? (L"自定义：" + Util::Utf8ToWide(SoftKvm::FormatTriggerSummaryUtf8(kvmCfg)))
            : L"自定义");
    auto customBtn = LiquidGlass::CreateInkCapsuleButton(
        customLabel,
        m_palette,
        [this] {
            if (m_recordingKvmTrigger) CancelKvmTriggerRecording();
            else StartKvmTriggerRecording();
        },
        /*prominent=*/(m_recordingKvmTrigger || kvmCfg.triggerPreset == SoftKvm::TriggerPreset::Custom),
        30.0);
    triggerPillsRow.Children().Append(customBtn);
    kvmCardBody.Children().Append(triggerPillsRow);

    kvmCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 互换 Command 与 Ctrl 开关（默认开）
    kvmCardBody.Children().Append(makeToggleRow(
        L"Mac 控 Windows 时互换 ⌘ Command 与 Ctrl",
        L"统一复制粘贴、撤回、搜索等高频快捷习惯（默认开启）",
        m_kvmSwapCmdCtrlToggle,
        kvmCfg.swapCmdCtrl,
        [this](bool on) {
            auto cfg = Config::LoadSoftKvmConfig();
            cfg.swapCmdCtrl = on;
            Config::SaveSoftKvmConfig(cfg);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
            m_lastSynergySig = BuildSynergySignature();
        }));

    // 切源自动跟随移交焦点开关（默认关）
    kvmCardBody.Children().Append(makeToggleRow(
        L"切源时自动跟随移交键鼠焦点",
        L"当显示器信号源切换至协同主机时，自动将键鼠控制权移交至对端屏幕（默认关闭）",
        m_kvmFollowSwitchToggle,
        kvmCfg.followFocusOnInputSwitch,
        [this](bool on) {
            auto cfg = Config::LoadSoftKvmConfig();
            cfg.followFocusOnInputSwitch = on;
            Config::SaveSoftKvmConfig(cfg);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
            m_lastSynergySig = BuildSynergySignature();
        }));

    kvmCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 管理员窗口操控增强（免 UAC 计划任务自启）+ 权限徽章
    {
        Grid elevRow;
        elevRow.ColumnSpacing(12.0);
        ColumnDefinition ec0; ec0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition ec1; ec1.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition ec2; ec2.Width(GridLength{ 0.0, GridUnitType::Auto });
        elevRow.ColumnDefinitions().Append(ec0);
        elevRow.ColumnDefinitions().Append(ec1);
        elevRow.ColumnDefinitions().Append(ec2);

        StackPanel elevCol;
        elevCol.Spacing(2.0);
        TextBlock elevTitle;
        elevTitle.Text(L"管理员窗口操控增强（免 UAC 计划任务自启）");
        elevTitle.FontSize(13.5);
        elevTitle.FontWeight(FontWeights::SemiBold());
        elevTitle.Foreground(Ui::Brush(m_palette.Ink));
        elevCol.Children().Append(elevTitle);

        TextBlock elevDesc;
        elevDesc.Text(L"以 HighestAvailable 计划任务登录自启，使跨屏键鼠可正常操作任务管理器与管理员终端窗口");
        elevDesc.FontSize(11.5);
        elevDesc.Foreground(Ui::Brush(m_palette.Titanium));
        elevDesc.TextWrapping(TextWrapping::Wrap);
        elevCol.Children().Append(elevDesc);
        Grid::SetColumn(elevCol, 0);
        elevRow.Children().Append(elevCol);

        bool isElevated = m_snapshot.kvmProcessElevated || SoftKvm::IsCurrentProcessElevated();
        auto elevBadge = LiquidGlass::CreateStatusPill(
            isElevated ? L"已提权" : L"标准权限",
            isElevated,
            m_palette,
            false);
        elevBadge.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(elevBadge, 1);
        elevRow.Children().Append(elevBadge);

        m_kvmElevatedTaskToggle = LiquidGlass::InkToggle(m_palette, m_snapshot.kvmElevatedTaskInstalled, false);
        m_kvmElevatedTaskToggle.SetAccessibleName(L"管理员窗口操控增强（免 UAC 计划任务自启）");
        m_kvmElevatedTaskToggle.OnToggled([this](bool on) {
            if (OnCommand) OnCommand(TrayProtocol::Command::SetElevatedStartupTask, on ? 1 : 0);
        });
        auto elevToggleRoot = m_kvmElevatedTaskToggle.Root();
        Grid::SetColumn(elevToggleRoot, 2);
        elevRow.Children().Append(elevToggleRoot);
        kvmCardBody.Children().Append(elevRow);
    }

    // 单色底部说明
    TextBlock kvmHint;
    kvmHint.Text(L"未按住跨屏键时屏幕边缘默认锁死防误触 · 连按 3 次 Esc 随时强制收回本机键鼠");
    kvmHint.FontSize(11.5);
    kvmHint.Foreground(Ui::Brush(m_palette.Titanium));
    kvmHint.TextWrapping(TextWrapping::Wrap);
    kvmCardBody.Children().Append(kvmHint);

    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(kvmCardBody, m_palette));
}

void SettingsWindow::StartKvmTriggerRecording()
{
    CancelHotkeyRecording();
    m_recordingKvmTrigger = true;
    m_kvmRecordingSeenMods = 0;
    InstallRecordingKeyboardHook();
    RebuildSynergyPane();
}

void SettingsWindow::CancelKvmTriggerRecording()
{
    if (!m_recordingKvmTrigger) return;
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    RebuildSynergyPane();
}

void SettingsWindow::CommitKvmCustomTrigger(uint32_t modMask, uint32_t vk)
{
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    if (modMask != 0 || vk != 0)
    {
        auto cfg = Config::LoadSoftKvmConfig();
        cfg.triggerPreset = SoftKvm::TriggerPreset::Custom;
        cfg.customModMask = modMask;
        cfg.customVk = vk;
        Config::SaveSoftKvmConfig(cfg);
        if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
    }
    RebuildSynergyPane();
}

void SettingsWindow::UpdateSynergyCanvasVisuals()
{
    if (!m_synergyPeerBox || !m_synergySeamBar) return;

    double localW = m_canvasLocalWMm * m_canvasScaleDipPerMm;
    double localH = m_canvasLocalHMm * m_canvasScaleDipPerMm;
    double peerW = m_canvasPeerWMm * m_canvasScaleDipPerMm;
    double peerH = m_canvasPeerHMm * m_canvasScaleDipPerMm;
    double offDip = m_canvasOffsetMm * m_canvasScaleDipPerMm;

    double peerLeft = m_canvasAnchorLeft;
    double peerTop = m_canvasAnchorTop;
    switch (m_canvasEdge)
    {
    case PeerLayout::AdjacencyEdge::Right:
        peerLeft = m_canvasAnchorLeft + localW;
        peerTop = m_canvasAnchorTop + offDip;
        break;
    case PeerLayout::AdjacencyEdge::Left:
        peerLeft = m_canvasAnchorLeft - peerW;
        peerTop = m_canvasAnchorTop + offDip;
        break;
    case PeerLayout::AdjacencyEdge::Bottom:
        peerLeft = m_canvasAnchorLeft + offDip;
        peerTop = m_canvasAnchorTop + localH;
        break;
    case PeerLayout::AdjacencyEdge::Top:
        peerLeft = m_canvasAnchorLeft + offDip;
        peerTop = m_canvasAnchorTop - peerH;
        break;
    }

    Canvas::SetLeft(m_synergyPeerBox, peerLeft);
    Canvas::SetTop(m_synergyPeerBox, peerTop);

    // 计算并绘制 Jade #1A9E6F 有效物理重叠边缝指示条
    PeerProtocol::PeerDisplayDescriptor anc{};
    anc.boundsW = 1000.0; anc.boundsH = 1000.0;
    anc.orientedWidthMm = m_canvasLocalWMm; anc.orientedHeightMm = m_canvasLocalHMm;
    PeerProtocol::PeerDisplayDescriptor pr{};
    pr.boundsW = 1000.0; pr.boundsH = 1000.0;
    pr.orientedWidthMm = m_canvasPeerWMm; pr.orientedHeightMm = m_canvasPeerHMm;
    auto seam = PeerLayout::ComputeOverlapSeam(anc, pr, m_canvasEdge, m_canvasOffsetMm);

    if (seam.hasOverlap)
    {
        m_synergySeamBar.Visibility(Visibility::Visible);
        bool vertical = (m_canvasEdge == PeerLayout::AdjacencyEdge::Right || m_canvasEdge == PeerLayout::AdjacencyEdge::Left);
        if (vertical)
        {
            double x = (m_canvasEdge == PeerLayout::AdjacencyEdge::Right)
                ? (m_canvasAnchorLeft + localW - 1.5)
                : (m_canvasAnchorLeft - 1.5);
            double y = m_canvasAnchorTop + seam.anchorStartMm * m_canvasScaleDipPerMm;
            double h = std::max(4.0, seam.overlapMm * m_canvasScaleDipPerMm);
            m_synergySeamBar.Width(3.0);
            m_synergySeamBar.Height(h);
            Canvas::SetLeft(m_synergySeamBar, x);
            Canvas::SetTop(m_synergySeamBar, y);
        }
        else
        {
            double x = m_canvasAnchorLeft + seam.anchorStartMm * m_canvasScaleDipPerMm;
            double y = (m_canvasEdge == PeerLayout::AdjacencyEdge::Bottom)
                ? (m_canvasAnchorTop + localH - 1.5)
                : (m_canvasAnchorTop - 1.5);
            double w = std::max(4.0, seam.overlapMm * m_canvasScaleDipPerMm);
            m_synergySeamBar.Width(w);
            m_synergySeamBar.Height(3.0);
            Canvas::SetLeft(m_synergySeamBar, x);
            Canvas::SetTop(m_synergySeamBar, y);
        }
    }
    else
    {
        m_synergySeamBar.Visibility(Visibility::Collapsed);
    }

    if (m_synergyOffsetReadout)
    {
        wchar_t const* edgeName = L"右侧";
        if (m_canvasEdge == PeerLayout::AdjacencyEdge::Left) edgeName = L"左侧";
        else if (m_canvasEdge == PeerLayout::AdjacencyEdge::Top) edgeName = L"上方";
        else if (m_canvasEdge == PeerLayout::AdjacencyEdge::Bottom) edgeName = L"下方";
        m_synergyOffsetReadout.Text(hstring(
            std::wstring(edgeName) + L" · offset "
            + std::to_wstring(static_cast<int>(std::lround(m_canvasOffsetMm))) + L" mm"
            + L" · 重叠 " + std::to_wstring(static_cast<int>(std::lround(seam.overlapMm))) + L" mm"));
    }
}

void SettingsWindow::CommitSynergyLayoutEdit(PeerLayout::AdjacencyEdge edge, double offsetMm)
{
    auto cfg = Config::LoadPeerLinkConfig();
    int64_t nextRev = std::max<int64_t>(cfg.sharedLayout.revision, m_snapshot.peerLayoutRevision) + 1;
    cfg.sharedLayout.revision = nextRev;
    cfg.sharedLayout.updatedByHostId = cfg.localHostId.empty()
        ? std::string(m_snapshot.peerLocalHostId)
        : cfg.localHostId;
    cfg.sharedLayout.updatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    cfg.sharedLayout.adjacency.anchorHostId = cfg.sharedLayout.updatedByHostId;
    if (!m_physicalDisplays.empty())
    {
        auto const* primary = &m_physicalDisplays.front();
        for (auto const& d : m_physicalDisplays) { if (d.isPrimary) { primary = &d; break; } }
        cfg.sharedLayout.adjacency.anchorDisplayKey = Util::WideToUtf8(primary->stableKey);
    }
    cfg.sharedLayout.adjacency.peerHostId = m_snapshot.peerHostId;
    if (m_snapshot.peerRemoteDisplayCount > 0)
    {
        cfg.sharedLayout.adjacency.peerDisplayKey = m_snapshot.peerRemoteDisplays[0].displayKey;
    }
    cfg.sharedLayout.adjacency.edgeOnAnchor = PeerLayout::EdgeToString(edge);
    cfg.sharedLayout.adjacency.offsetMm = std::round(offsetMm * 10.0) / 10.0;

    Config::SavePeerSharedLayout(cfg.sharedLayout);
    if (OnCommand)
    {
        OnCommand(TrayProtocol::Command::PeerSyncLayout, 0);
    }
}
