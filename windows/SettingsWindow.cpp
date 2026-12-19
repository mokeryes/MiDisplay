#include "pch.h"
#include "SettingsWindow.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <commdlg.h>
#include <filesystem>
#include <future>
#include <microsoft.ui.xaml.window.h>
#include <shellapi.h>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <winrt/Windows.ApplicationModel.DataTransfer.h>

#include "Adb.h"
#include "AppLogger.h"
#include "AudioRouterThumbnails.h"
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
    // 严格隔离 wingdi.h 的 Rectangle / Ellipse 宏与全局函数，统一使用显式类型别名
    using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;
    using XamlRectangle = winrt::Microsoft::UI::Xaml::Shapes::Rectangle;

    std::wstring ExtractShortFolderName(std::wstring const& fullPath)
    {
        if (fullPath.empty()) return L"MiDisplay";
        std::filesystem::path p(fullPath);
        auto name = p.filename().wstring();
        if (name.empty() && p.has_parent_path()) name = p.parent_path().filename().wstring();
        return name.empty() ? fullPath : name;
    }

    constexpr double kWindowWidthDip = 780.0;
    constexpr double kWindowHeightDip = 680.0;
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

    // 连接介质文案 + 图标（与 macOS 端统一）：
    //   本机有线/对端无线、本机无线/对端有线、有线直连/有线连接、无线连接、局域网连接
    struct PeerTransportLabel
    {
        std::wstring text;
        wchar_t const* glyph;
    };

    PeerTransportLabel DescribePeerTransport(
        TrayProtocol::PeerTransportKind local,
        TrayProtocol::PeerTransportKind remote,
        bool isLinkLocal)
    {
        using Kind = TrayProtocol::PeerTransportKind;
        constexpr wchar_t const* kWiredGlyph = L"\uE839";   // Ethernet
        constexpr wchar_t const* kWifiGlyph = L"\uE701";    // Wi-Fi
        constexpr wchar_t const* kNetworkGlyph = L"\uE774"; // Globe / Network

        if (local == Kind::Wired && remote == Kind::Wifi)
        {
            return { L"本机有线/对端无线", kWiredGlyph };
        }
        if (local == Kind::Wifi && remote == Kind::Wired)
        {
            return { L"本机无线/对端有线", kWifiGlyph };
        }
        if (local == Kind::Wired)
        {
            return { isLinkLocal ? L"有线直连" : L"有线连接", kWiredGlyph };
        }
        if (local == Kind::Wifi)
        {
            return { L"无线连接", kWifiGlyph };
        }
        if (remote == Kind::Wired)
        {
            return { L"有线连接", kWiredGlyph };
        }
        if (remote == Kind::Wifi)
        {
            return { L"无线连接", kWifiGlyph };
        }
        return { L"局域网连接", kNetworkGlyph };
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
    Ui::ApplyAppWindowIcon(m_hwnd);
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

    // Level 2 · 顶部悬浮玻璃导航栏（居中分段胶囊，无重复纯文字标题）
    Grid topHeaderBar;
    topHeaderBar.Padding(Thickness{ 20.0, 4.0, 20.0, 12.0 });

    m_paneSegment = LiquidGlass::SegmentedCapsule(m_palette, 36.0, true);
    m_paneSegment.Root().Width(496.0);
    m_paneSegment.Root().HorizontalAlignment(HorizontalAlignment::Center);
    m_paneSegment.Root().VerticalAlignment(VerticalAlignment::Center);
    m_paneSegment.SetLabels({ L"显示器与排列", L"多机协同", L"音频输入输出", L"通用与快捷键" }, 0);
    m_paneSegment.OnSelectionChanged([this](int idx) {
        if (idx == 0) SwitchPane(Pane::Monitors);
        else if (idx == 1) SwitchPane(Pane::Synergy);
        else if (idx == 2) SwitchPane(Pane::Audio);
        else SwitchPane(Pane::General);
    });
    topHeaderBar.Children().Append(m_paneSegment.Root());

    Grid::SetRow(topHeaderBar, 1);
    m_root.Children().Append(topHeaderBar);

    // 页签 1：显示器与排列（顶部常态承接 4A 融合式屏幕排列画布 + 下方左栏 268 DIP / 右栏 * 详情）
    m_monitorsPaneHost = Grid();

    ScrollViewer monitorsScroll;
    monitorsScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    monitorsScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);

    StackPanel monitorsBodyStack;
    monitorsBodyStack.Spacing(14.0);
    monitorsBodyStack.Padding(Thickness{ 20.0, 0.0, 20.0, 24.0 });

    m_monitorsCanvasCardHost = Grid();
    m_monitorsCanvasCardHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    monitorsBodyStack.Children().Append(m_monitorsCanvasCardHost);

    m_localSeamWarpCardHost = Grid();
    m_localSeamWarpCardHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    monitorsBodyStack.Children().Append(m_localSeamWarpCardHost);

    Grid splitGrid;
    splitGrid.ColumnSpacing(16.0);
    ColumnDefinition mCol0; mCol0.Width(GridLength{ kSidebarWidthDip, GridUnitType::Pixel });
    ColumnDefinition mCol1; mCol1.Width(GridLength{ 1.0, GridUnitType::Star });
    splitGrid.ColumnDefinitions().Append(mCol0);
    splitGrid.ColumnDefinitions().Append(mCol1);

    m_sidebarCardHost = Grid();
    m_sidebarCardHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_sidebarCardHost.VerticalAlignment(VerticalAlignment::Top);
    Grid::SetColumn(m_sidebarCardHost, 0);
    splitGrid.Children().Append(m_sidebarCardHost);

    m_detailStack = StackPanel();
    m_detailStack.Spacing(12.0);
    m_detailStack.Padding(Thickness{ 0.0, 0.0, 2.0, 6.0 });
    Grid::SetColumn(m_detailStack, 1);
    splitGrid.Children().Append(m_detailStack);

    monitorsBodyStack.Children().Append(splitGrid);
    monitorsScroll.Content(monitorsBodyStack);
    m_monitorsPaneHost.Children().Append(monitorsScroll);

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

    // 页签 3：音频输入输出滚动宿主
    m_audioPaneHost = ScrollViewer();
    m_audioPaneHost.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    m_audioPaneHost.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    m_audioPaneHost.Visibility(Visibility::Collapsed);

    m_audioStack = StackPanel();
    m_audioStack.Spacing(16.0);
    m_audioStack.Padding(Thickness{ 24.0, 4.0, 24.0, 28.0 });
    m_audioPaneHost.Content(m_audioStack);

    Grid::SetRow(m_audioPaneHost, 2);
    m_root.Children().Append(m_audioPaneHost);

    // 页签 4：通用与快捷键滚动宿主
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

    RebuildLocalSeamWarpCard();
    RebuildSynergyPane();
    RebuildAudioPane();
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
    m_paneSegment.ApplyPalette(m_palette);
    m_lastArrangeCanvasSig.clear();
    RebuildMonitorsPane();
    m_lastSynergySig.clear();
    RebuildSynergyPane();
    RebuildAudioPane();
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
    wchar_t const* winTitle = L"MiDisplay — 显示器与排列";
    int segIdx = 0;
    if (pane == Pane::Synergy)
    {
        winTitle = L"MiDisplay — 多机协同";
        segIdx = 1;
    }
    else if (pane == Pane::Audio)
    {
        winTitle = L"MiDisplay — 音频输入输出";
        segIdx = 2;
    }
    else if (pane == Pane::General)
    {
        winTitle = L"MiDisplay — 通用与快捷键";
        segIdx = 3;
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
    if (m_audioPaneHost)
    {
        m_audioPaneHost.Visibility(pane == Pane::Audio ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_generalPaneHost)
    {
        m_generalPaneHost.Visibility(pane == Pane::General ? Visibility::Visible : Visibility::Collapsed);
    }
    if (pane == Pane::Monitors)
    {
        if (!m_canvasDragging && BuildArrangeCanvasSignature() != m_lastArrangeCanvasSig)
        {
            RebuildMonitorsArrangeCard();
        }
    }
    else if (pane == Pane::Synergy)
    {
        m_lastSynergySig.clear();
        RebuildSynergyPane();
        if (OnCommand)
        {
            OnCommand(TrayProtocol::Command::PeerScanNow, 0);
        }
    }
    else if (pane == Pane::Audio)
    {
        SyncAudioControlsFromSnapshot();
    }
    else if (pane == Pane::General)
    {
        SyncGeneralControlsFromConfig();
        RefreshLogSizeLabel();
    }
}

void SettingsWindow::Show()
{
    bool wasHidden = !m_appWindow.IsVisible();
    if (wasHidden)
    {
        ReloadMonitorsAndDisplays();
        SyncAudioControlsFromSnapshot();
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
        if (m_activePane == Pane::Monitors && !m_canvasDragging && BuildArrangeCanvasSignature() != m_lastArrangeCanvasSig)
        {
            RebuildMonitorsArrangeCard();
        }
        if (m_activePane == Pane::Synergy && BuildSynergySignature() != m_lastSynergySig)
        {
            RebuildSynergyPane();
        }
        SyncAudioControlsFromSnapshot();
        SyncGeneralControlsFromConfig();
        RefreshLogSizeLabel();
    }

    m_appWindow.Show();
    m_window.Activate();
    SetForegroundWindow(m_hwnd);
    ConfigureWindowSize(false);

    // 仅当存在已保存智能屏配置或已连接智能屏时，才按需自动扫描局域网 :5555 ADB IP
    bool hasSavedSmartProfile = !m_bindableProfiles.empty();
    bool hasConnectedSmartDisplay = false;
    for (auto const& d : m_physicalDisplays)
    {
        if (d.IsConfigurableSmartMonitor())
        {
            hasConnectedSmartDisplay = true;
            break;
        }
    }
    bool hasConfiguredTransport = false;
    for (auto const& p : m_bindableProfiles)
    {
        if (p.HasValidAdb() || p.HasValidBle())
        {
            hasConfiguredTransport = true;
            break;
        }
    }
    if (m_activePane == Pane::Synergy && OnCommand)
    {
        OnCommand(TrayProtocol::Command::PeerScanNow, 0);
    }
    if ((hasSavedSmartProfile || hasConnectedSmartDisplay) && (!hasConfiguredTransport || !m_hasAutoScanned))
    {
        m_hasAutoScanned = true;
        StartLanScan();
    }
}

void SettingsWindow::ShowOnSynergyPane()
{
    SwitchPane(Pane::Synergy);
    Show();
}

void SettingsWindow::ShowOnAudioPane()
{
    SwitchPane(Pane::Audio);
    Show();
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

    if (!m_snapshot.screenCalibrationActive && m_canvasDragging)
    {
        m_canvasDragging = false;
        m_canvasDragIndex = -1;
        m_canvasDirty = false;
    }

    if (IsVisible() && m_activePane == Pane::Monitors)
    {
        bool anyFieldFocused =
            (m_nameField && m_nameField.FocusState() != FocusState::Unfocused) ||
            (m_adbIpField && m_adbIpField.FocusState() != FocusState::Unfocused) ||
            (m_bleDeviceIdField && m_bleDeviceIdField.FocusState() != FocusState::Unfocused) ||
            (m_bleTokenField && m_bleTokenField.FocusState() != FocusState::Unfocused) ||
            (m_manualDiagField && m_manualDiagField.FocusState() != FocusState::Unfocused) ||
            (m_ddcPortCodeField && m_ddcPortCodeField.FocusState() != FocusState::Unfocused) ||
            (m_ddcPortLabelField && m_ddcPortLabelField.FocusState() != FocusState::Unfocused);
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
        if (!m_canvasDragging && BuildArrangeCanvasSignature() != m_lastArrangeCanvasSig)
        {
            RebuildMonitorsArrangeCard();
        }
        if (m_localSeamWarpRecBadge)
        {
            m_localSeamWarpRecBadge.Visibility(
                m_snapshot.localSeamWarpRecommended ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_diagFeedbackText && m_snapshot.diagnosticFeedback[0] != L'\0')
        {
            m_diagFeedbackText.Text(hstring(m_snapshot.diagnosticFeedback));
            m_diagFeedbackText.Visibility(Visibility::Visible);
        }
        RefreshLiveIndicatorsFromSnapshot();
    }
    else if (m_activePane == Pane::Synergy)
    {
        bool manualIpFocused = (m_peerManualIpField && m_peerManualIpField.FocusState() != FocusState::Unfocused);
        if (!manualIpFocused)
        {
            std::wstring sig = BuildSynergySignature();
            if (sig != m_lastSynergySig)
            {
                RebuildSynergyPane();
            }
        }
    }
    else if (IsVisible() && m_activePane == Pane::Audio)
    {
        SyncAudioControlsFromSnapshot();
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
    sig += m_xiaomiWirelessAddExpanded ? L"X1|" : L"X0|";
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

std::wstring SettingsWindow::BuildArrangeCanvasSignature() const
{
    std::wstring sig;
    sig.reserve(512);
    sig += m_palette.IsDark ? L"D1|" : L"D0|";
    sig += m_canvasDirty ? L"CD1|" : L"CD0|";
    sig += m_snapshot.screenCalibrationActive ? L"CAL1:" : L"CAL0:";
    sig += m_snapshot.screenCalibrationIsInitiator ? L"I1|" : L"I0|";
    sig += L"P" + std::to_wstring(m_physicalDisplays.size()) + L"|";
    sig += L"UL:" + std::to_wstring(m_snapshot.unifiedLayoutUpdatedAtMs)
        + L":" + std::to_wstring(m_snapshot.unifiedDisplayCount) + L"|";
    for (int i = 0; i < std::clamp(m_snapshot.unifiedDisplayCount, 0, TrayProtocol::MaxUnifiedDisplays); ++i)
    {
        auto const& u = m_snapshot.unifiedDisplays[i];
        sig += Util::Utf8ToWide(u.hostId) + L":" + std::wstring(u.hostName)
            + L":" + Util::Utf8ToWide(u.displayKey)
            + L":" + (u.isBuiltin ? L"B" : L"E")
            + L":" + std::to_wstring(static_cast<int>(std::lround(u.xMm)))
            + L"," + std::to_wstring(static_cast<int>(std::lround(u.yMm)))
            + L":" + std::to_wstring(static_cast<int>(std::lround(u.widthMm)))
            + L"x" + std::to_wstring(static_cast<int>(std::lround(u.heightMm))) + L";";
    }
    return sig;
}

void SettingsWindow::RebuildMonitorsArrangeCard()
{
    if (!m_monitorsCanvasCardHost) return;
    m_lastArrangeCanvasSig = BuildArrangeCanvasSignature();
    m_monitorsCanvasCardHost.Children().Clear();
    m_synergyCanvas = nullptr;
    m_canvasHeaderActions = nullptr;
    m_canvasTileRoots.clear();
    m_canvasSeamBars.clear();

    SyncCanvasDisplaysFromSnapshot();

    StackPanel arrangeCardBody;
    arrangeCardBody.Spacing(10.0);

    Grid arrangeHeader;
    ColumnDefinition ah0; ah0.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition ah1; ah1.Width(GridLength{ 0.0, GridUnitType::Auto });
    arrangeHeader.ColumnDefinitions().Append(ah0);
    arrangeHeader.ColumnDefinitions().Append(ah1);

    StackPanel titleCol;
    titleCol.Spacing(2.0);
    titleCol.VerticalAlignment(VerticalAlignment::Center);

    TextBlock arrangeTitle;
    arrangeTitle.Text(L"屏幕排列画布");
    arrangeTitle.FontSize(15.0);
    arrangeTitle.FontWeight(FontWeights::SemiBold());
    arrangeTitle.Foreground(Ui::Brush(m_palette.Ink));
    titleCol.Children().Append(arrangeTitle);

    TextBlock arrangeSub;
    arrangeSub.Text(m_snapshot.peerControlConnected
        ? L"拖动可调整本机与协同主机的物理毫米相对位置，自动吸附接缝"
        : L"按物理毫米比例呈现当前所有活跃显示器；支持多屏同时识别与实屏校准");
    arrangeSub.FontSize(11.5);
    arrangeSub.Foreground(Ui::Brush(m_palette.Titanium));
    titleCol.Children().Append(arrangeSub);

    Grid::SetColumn(titleCol, 0);
    arrangeHeader.Children().Append(titleCol);

    m_canvasHeaderActions = StackPanel();
    m_canvasHeaderActions.Orientation(Orientation::Horizontal);
    m_canvasHeaderActions.Spacing(8.0);
    m_canvasHeaderActions.VerticalAlignment(VerticalAlignment::Center);

    if (!m_physicalDisplays.empty())
    {
        m_canvasHeaderActions.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"全部识别",
            m_palette,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::IdentifyMonitor, -1);
            },
            /*prominent=*/false,
            28.0));
    }

    if (m_snapshot.screenCalibrationActive)
    {
        if (m_snapshot.screenCalibrationIsInitiator)
        {
            m_canvasHeaderActions.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                L"完成校准",
                m_palette,
                [this] {
                    m_canvasDirty = false;
                    if (OnCommand) OnCommand(TrayProtocol::Command::SetScreenCalibration, 0);
                },
                /*prominent=*/true,
                28.0));
        }
        else
        {
            m_canvasHeaderActions.Children().Append(LiquidGlass::CreateStatusPill(
                L"对端校准中",
                /*isOnline=*/true,
                m_palette,
                /*isError=*/false));
        }
    }
    else
    {
        bool const canCalibrate = (m_canvasDisplays.size() >= 2);
        auto calBtn = LiquidGlass::CreateInkCapsuleButton(
            L"校准屏幕",
            m_palette,
            [this, canCalibrate] {
                if (!canCalibrate) return;
                if (OnCommand) OnCommand(TrayProtocol::Command::SetScreenCalibration, 1);
            },
            /*prominent=*/false,
            28.0);
        if (!canCalibrate)
        {
            calBtn.Opacity(0.45);
            calBtn.IsHitTestVisible(false);
        }
        m_canvasHeaderActions.Children().Append(calBtn);
    }
    Grid::SetColumn(m_canvasHeaderActions, 1);
    arrangeHeader.Children().Append(m_canvasHeaderActions);
    arrangeCardBody.Children().Append(arrangeHeader);

    constexpr double kCanvasW = 680.0;
    constexpr double kCanvasH = 268.0;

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
    canvasFrame.Child(m_synergyCanvas);
    arrangeCardBody.Children().Append(canvasFrame);

    RenderUnifiedCanvas();
    m_monitorsCanvasCardHost.Children().Append(LiquidGlass::CreateAirCard(arrangeCardBody, m_palette));
}

void SettingsWindow::RebuildMonitorsPane()
{
    RebuildMonitorsArrangeCard();
    RebuildLocalSeamWarpCard();
    RebuildSidebar();
    RebuildMonitorDetail();
}

void SettingsWindow::RebuildLocalSeamWarpCard()
{
    if (!m_localSeamWarpCardHost) return;
    m_localSeamWarpCardHost.Children().Clear();

    auto const& p = m_palette;

    Grid row;
    row.ColumnSpacing(12.0);
    ColumnDefinition c0; c0.Width(GridLength{ 0.0, GridUnitType::Auto });
    ColumnDefinition c1; c1.Width(GridLength{ 1.0, GridUnitType::Star });
    ColumnDefinition c2; c2.Width(GridLength{ 0.0, GridUnitType::Auto });
    row.ColumnDefinitions().Append(c0);
    row.ColumnDefinitions().Append(c1);
    row.ColumnDefinitions().Append(c2);

    auto iconWell = LiquidGlass::CreateAirIconWell(L"\uE962", p, 30.0, 13.5, 9.0);
    iconWell.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(iconWell, 0);
    row.Children().Append(iconWell);

    StackPanel textCol;
    textCol.Spacing(2.0);
    textCol.VerticalAlignment(VerticalAlignment::Center);

    StackPanel titleRow;
    titleRow.Orientation(Orientation::Horizontal);
    titleRow.Spacing(8.0);
    titleRow.VerticalAlignment(VerticalAlignment::Center);

    TextBlock titleTb;
    titleTb.Text(L"按物理尺寸跨屏");
    titleTb.FontSize(13.5);
    titleTb.FontWeight(FontWeights::SemiBold());
    titleTb.Foreground(Ui::Brush(p.Ink));
    titleTb.VerticalAlignment(VerticalAlignment::Center);
    titleRow.Children().Append(titleTb);

    m_localSeamWarpRecBadge = Border();
    m_localSeamWarpRecBadge.CornerRadius(LiquidGlass::UniformRadius(10.0));
    m_localSeamWarpRecBadge.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
    m_localSeamWarpRecBadge.Background(Ui::Brush(p.JadeWash));
    m_localSeamWarpRecBadge.VerticalAlignment(VerticalAlignment::Center);
    m_localSeamWarpRecBadge.Visibility(
        m_snapshot.localSeamWarpRecommended ? Visibility::Visible : Visibility::Collapsed);

    TextBlock recText;
    recText.Text(L"推荐开启 \u00B7 PPI 差 > 5%");
    recText.FontSize(11.0);
    recText.FontWeight(FontWeights::SemiBold());
    recText.Foreground(Ui::Brush(p.Jade));
    m_localSeamWarpRecBadge.Child(recText);
    titleRow.Children().Append(m_localSeamWarpRecBadge);

    textCol.Children().Append(titleRow);

    TextBlock subTb;
    subTb.Text(L"异构分辨率与尺寸拼接时按真实毫米对齐光标轨迹");
    subTb.FontSize(11.5);
    subTb.Foreground(Ui::Brush(p.Titanium));
    subTb.MaxLines(1);
    subTb.TextTrimming(TextTrimming::CharacterEllipsis);
    textCol.Children().Append(subTb);

    Grid::SetColumn(textCol, 1);
    row.Children().Append(textCol);

    m_localSeamWarpToggle = LiquidGlass::InkToggle(p, Config::LocalSeamWarpEnabled(), false);
    m_localSeamWarpToggle.SetAccessibleName(L"按物理尺寸跨屏");
    m_localSeamWarpToggle.OnToggled([this](bool on) {
        Config::SetLocalSeamWarpEnabled(on);
        if (OnCommand) OnCommand(TrayProtocol::Command::SetLocalSeamWarpEnabled, on ? 1 : 0);
    });
    auto toggleRoot = m_localSeamWarpToggle.Root();
    toggleRoot.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(toggleRoot, 2);
    row.Children().Append(toggleRoot);

    m_localSeamWarpCardHost.Children().Append(
        LiquidGlass::CreateAirCard(row, p, Ui::kCardRadius, 12.0));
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

    bool const showSmartIpScan = (smartCount > 0 || !m_bindableProfiles.empty() || m_lanScanning || !m_unassignedIps.empty());
    if (showSmartIpScan)
    {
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
    }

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

            bool isAlpha = snapSlot && (snapSlot->controlTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
            bool badgePositive = isDdc || isAlpha;

            Border modePill;
            modePill.CornerRadius(LiquidGlass::UniformRadius(9.0));
            modePill.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
            modePill.Background(Ui::Brush(badgePositive ? p.JadeWash : p.Surface));
            modePill.BorderThickness(LiquidGlass::UniformThickness(1.0));
            modePill.BorderBrush(Ui::Brush(badgePositive ? Ui::WithAlpha(p.Jade, 0.35) : p.Hairline));
            modePill.VerticalAlignment(VerticalAlignment::Center);

            TextBlock modeTxt;
            modeTxt.Text(isAlpha ? L"Alpha" : (isDdc ? L"DDC/CI" : L"软件调光"));
            modeTxt.FontSize(10.5);
            modeTxt.FontWeight(FontWeights::SemiBold());
            modeTxt.Foreground(Ui::Brush(badgePositive ? p.Jade : p.Titanium));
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
                m_pendingConfirmPortSpec.reset();
                m_pendingConfirmPortLabel.clear();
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

    if (!offlineProfiles.empty())
    {
        if (!m_physicalDisplays.empty() || !softDisconnectedProfiles.empty())
        {
            listPanel.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));
        }

        TextBlock offTitle;
        offTitle.Text(smartCount == 0 ? L"手动显示器配置" : L"未连接的历史配置");
        offTitle.FontSize(12.0);
        offTitle.FontWeight(FontWeights::SemiBold());
        offTitle.Foreground(Ui::Brush(p.Titanium));
        offTitle.VerticalAlignment(VerticalAlignment::Center);
        listPanel.Children().Append(offTitle);

        for (auto const* op : offlineProfiles)
        {
            appendUnmappedProfileRow(op, /*isSoftDisc=*/false);
        }
    }

    // 底部折叠入口：小米 / 红米无线显示器添加（默认收起，保持全品牌通用界面的克制留白）
    {
        listPanel.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));

        Border wirelessDisclosure;
        wirelessDisclosure.CornerRadius(LiquidGlass::UniformRadius(Ui::kInnerTileRadius));
        wirelessDisclosure.Padding(Thickness{ 10.0, 8.0, 10.0, 8.0 });
        wirelessDisclosure.Background(Ui::Brush(Ui::WithAlpha(p.Tile, 0.72)));

        Grid discRow;
        discRow.ColumnSpacing(6.0);
        ColumnDefinition dc0; dc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition dc1; dc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        discRow.ColumnDefinitions().Append(dc0);
        discRow.ColumnDefinitions().Append(dc1);

        TextBlock discTitle;
        discTitle.Text(L"小米 / 红米无线添加");
        discTitle.FontSize(12.0);
        discTitle.FontWeight(FontWeights::Medium());
        discTitle.Foreground(Ui::Brush(p.Titanium));
        discTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(discTitle, 0);
        discRow.Children().Append(discTitle);

        FontIcon chev;
        chev.FontFamily(LiquidGlass::IconFontFamily());
        chev.Glyph(m_xiaomiWirelessAddExpanded ? L"\uE70E" : L"\uE70D");
        chev.FontSize(10.5);
        chev.Foreground(Ui::Brush(p.Titanium2));
        chev.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(chev, 1);
        discRow.Children().Append(chev);

        wirelessDisclosure.Child(discRow);
        wirelessDisclosure.Tapped([this](auto const&, TappedRoutedEventArgs const&) {
            m_xiaomiWirelessAddExpanded = !m_xiaomiWirelessAddExpanded;
            RebuildSidebar();
        });
        listPanel.Children().Append(wirelessDisclosure);

        if (m_xiaomiWirelessAddExpanded)
        {
            StackPanel wirelessBox;
            wirelessBox.Spacing(8.0);

            TextBlock wHint;
            wHint.Text(L"用于手动添加智能屏 IP / 蓝牙配置，或扫描局域网无线 ADB 设备。");
            wHint.FontSize(11.0);
            wHint.Foreground(Ui::Brush(p.Titanium2));
            wHint.TextWrapping(TextWrapping::Wrap);
            wirelessBox.Children().Append(wHint);

            StackPanel wBtns;
            wBtns.Orientation(Orientation::Horizontal);
            wBtns.Spacing(6.0);
            wBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                L"＋ 手动添加",
                p,
                [this] { AddManualMonitorProfile(); },
                false,
                26.0));
            wBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                m_lanScanning ? L"扫描中…" : L"扫局域网",
                p,
                [this] {
                    if (!m_lanScanning) StartLanScan();
                },
                false,
                26.0));
            wirelessBox.Children().Append(wBtns);

            listPanel.Children().Append(LiquidGlass::CreateAirInnerTile(wirelessBox, p, Ui::kInnerTileRadius, 9.0, false, false));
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
    m_manualDiagField = nullptr;
    m_manualDiagStatusText = nullptr;
    m_ddcPortCodeField = nullptr;
    m_ddcPortLabelField = nullptr;
    m_ddcPortErrorText = nullptr;
    m_diagFeedbackText = nullptr;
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
    bool const isAlphaActive = snapSlot && (snapSlot->controlTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
    bool const isDdcActive = snapSlot
        ? (snapSlot->backend == TrayProtocol::DisplayBackend::Ddc && !isAlphaActive)
        : (!pref.forceSoftwareGamma && ddcHwSupported);
    uint16_t const anchoredCode = (snapSlot && snapSlot->anchoredLocalInputCode != 0)
        ? snapSlot->anchoredLocalInputCode
        : pref.anchoredLocalInputCode.value_or(0);
    bool const forceAlpha = Config::GetForceAlphaOverlay(keyCopy);
    double const savedManualDiag = Config::GetManualDiagonalInches(keyCopy);
    auto const [edidWmm, edidHmm] = disp.EffectiveOrientedSizeMm();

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

        std::wstring badgeText = isAlphaActive
            ? L"Alpha 遮罩模式"
            : (isDdcActive ? L"DDC/CI 硬件控制" : L"软件调光模式");
        bool const badgeOnline = isDdcActive || isAlphaActive;
        m_lastStatusBadgeText = badgeText;
        m_lastStatusBadgeOnline = badgeOnline;
        m_lastStatusBadgeError = false;
        m_statusBadgeInitialized = true;

        StackPanel statusBadges;
        statusBadges.Orientation(Orientation::Horizontal);
        statusBadges.Spacing(6.0);
        statusBadges.VerticalAlignment(VerticalAlignment::Center);

        m_statusPillHost = Grid();
        m_statusPillHost.VerticalAlignment(VerticalAlignment::Center);
        m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(badgeText, badgeOnline, p, false));
        statusBadges.Children().Append(m_statusPillHost);

        if (snapSlot && snapSlot->isHdrActive)
        {
            statusBadges.Children().Append(CreateCompactTagPill(L"HDR", p));
        }

        Grid::SetColumn(statusBadges, 2);
        topRow.Children().Append(statusBadges);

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

        TextBlock probeTitle;
        probeTitle.Text(isDdcActive ? L"硬件控制 (DDC/CI)" : L"软件调光");
        probeTitle.FontSize(13.5);
        probeTitle.FontWeight(FontWeights::Medium());
        probeTitle.Foreground(Ui::Brush(p.Ink));
        probeTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(probeTitle, 0);
        probeRow.Children().Append(probeTitle);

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

        // 开关 1：强制软件调光
        Grid gammaRow;
        gammaRow.ColumnSpacing(12.0);
        ColumnDefinition gc0; gc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition gc1; gc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        gammaRow.ColumnDefinitions().Append(gc0);
        gammaRow.ColumnDefinitions().Append(gc1);

        TextBlock gammaTitle;
        gammaTitle.Text(L"强制软件调光");
        gammaTitle.FontSize(13.5);
        gammaTitle.FontWeight(FontWeights::Medium());
        gammaTitle.Foreground(Ui::Brush(p.Ink));
        gammaTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(gammaTitle, 0);
        gammaRow.Children().Append(gammaTitle);

        m_extForceGammaToggle = LiquidGlass::InkToggle(p, pref.forceSoftwareGamma, false);
        m_extForceGammaToggle.SetAccessibleName(L"强制软件调光");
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

        // 开关 2：强制 Tier 4 点击穿透 Alpha 遮罩（HDR / DisplayLink 兼容模式）
        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        Grid alphaRow;
        alphaRow.ColumnSpacing(12.0);
        ColumnDefinition alc0; alc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition alc1; alc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        alphaRow.ColumnDefinitions().Append(alc0);
        alphaRow.ColumnDefinitions().Append(alc1);

        StackPanel alphaTextCol;
        alphaTextCol.Spacing(2.0);
        alphaTextCol.VerticalAlignment(VerticalAlignment::Center);
        TextBlock alphaTitle;
        alphaTitle.Text(L"强制 Alpha 遮罩调光（Tier 4）");
        alphaTitle.FontSize(13.5);
        alphaTitle.FontWeight(FontWeights::Medium());
        alphaTitle.Foreground(Ui::Brush(p.Ink));
        alphaTextCol.Children().Append(alphaTitle);
        TextBlock alphaSub;
        alphaSub.Text(L"HDR 激活或 DisplayLink 扩展坞无法使用硬件/Gamma 调光时，启用零闪烁点击穿透黑色遮罩");
        alphaSub.FontSize(11.5);
        alphaSub.Foreground(Ui::Brush(p.Titanium));
        alphaSub.TextWrapping(TextWrapping::Wrap);
        alphaTextCol.Children().Append(alphaSub);
        Grid::SetColumn(alphaTextCol, 0);
        alphaRow.Children().Append(alphaTextCol);

        m_extForceAlphaToggle = LiquidGlass::InkToggle(p, forceAlpha, false);
        m_extForceAlphaToggle.SetAccessibleName(L"强制 Alpha 遮罩调光");
        m_extForceAlphaToggle.OnToggled([this, keyCopy](bool on) {
            Config::SetForceAlphaOverlay(keyCopy, on);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
            RebuildMonitorsPane();
        });
        Grid::SetColumn(m_extForceAlphaToggle.Root(), 1);
        alphaRow.Children().Append(m_extForceAlphaToggle.Root());
        card.Children().Append(alphaRow);

        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 退役外接屏逐屏「接管键盘音量键」开关：由三栏音频混合器第 3 栏统一管理
        card.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 手动对角线英寸校准（修正 EDID 物理尺寸缺失或缩放偏差，影响排列画布与接缝重映射）
        StackPanel diagBlock;
        diagBlock.Spacing(6.0);

        Grid diagRow;
        diagRow.ColumnSpacing(8.0);
        ColumnDefinition dg0; dg0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition dg1; dg1.Width(GridLength{ 104.0, GridUnitType::Pixel });
        ColumnDefinition dg2; dg2.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition dg3; dg3.Width(GridLength{ 0.0, GridUnitType::Auto });
        diagRow.ColumnDefinitions().Append(dg0);
        diagRow.ColumnDefinitions().Append(dg1);
        diagRow.ColumnDefinitions().Append(dg2);
        diagRow.ColumnDefinitions().Append(dg3);

        StackPanel diagTextCol;
        diagTextCol.Spacing(2.0);
        diagTextCol.VerticalAlignment(VerticalAlignment::Center);
        TextBlock diagTitle;
        diagTitle.Text(L"物理对角线尺寸校准（英寸）");
        diagTitle.FontSize(13.5);
        diagTitle.FontWeight(FontWeights::Medium());
        diagTitle.Foreground(Ui::Brush(p.Ink));
        diagTextCol.Children().Append(diagTitle);

        std::wostringstream edidOss;
        edidOss << L"当前估算尺寸 " << static_cast<int>(std::lround(edidWmm)) << L" × "
                << static_cast<int>(std::lround(edidHmm)) << L" mm";
        if (savedManualDiag > 0.0)
        {
            edidOss << L"（已手动锁定 " << savedManualDiag << L"\"）";
        }
        TextBlock diagSub;
        diagSub.Text(hstring(edidOss.str()));
        diagSub.FontSize(11.5);
        diagSub.Foreground(Ui::Brush(p.Titanium));
        diagTextCol.Children().Append(diagSub);
        Grid::SetColumn(diagTextCol, 0);
        diagRow.Children().Append(diagTextCol);

        m_manualDiagField = TextBox();
        m_manualDiagField.PlaceholderText(L"如 27.0");
        if (savedManualDiag > 0.0)
        {
            std::wostringstream valOss;
            valOss << savedManualDiag;
            m_manualDiagField.Text(hstring(valOss.str()));
        }
        m_manualDiagField.MaxLength(6);
        m_manualDiagField.IsSpellCheckEnabled(false);
        StyleAirTextBox(m_manualDiagField, p, true);
        Grid::SetColumn(m_manualDiagField, 1);
        diagRow.Children().Append(m_manualDiagField);

        auto applyDiagBtn = LiquidGlass::CreateInkCapsuleButton(
            L"应用",
            p,
            [this, keyCopy] {
                if (!m_manualDiagField) return;
                std::wstring raw = Util::Trim(std::wstring(m_manualDiagField.Text()));
                if (raw.empty())
                {
                    Config::SetManualDiagonalInches(keyCopy, 0.0);
                    if (OnCommand) OnCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
                    RebuildMonitorsPane();
                    return;
                }
                bool validDiag = false;
                double inches = 0.0;
                try
                {
                    size_t idx = 0;
                    inches = std::stod(raw, &idx);
                    validDiag = (idx == raw.size() && std::isfinite(inches) && inches >= 5.0 && inches <= 200.0);
                }
                catch (...)
                {
                    validDiag = false;
                }
                if (validDiag)
                {
                    Config::SetManualDiagonalInches(keyCopy, inches);
                    if (OnCommand) OnCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
                    RebuildMonitorsPane();
                }
                else
                {
                    if (m_manualDiagStatusText)
                    {
                        m_manualDiagStatusText.Text(L"请输入 5.0–200.0 之间的有效对角线英寸数值（如 27.0 或 31.5）。");
                        m_manualDiagStatusText.Foreground(Ui::Brush(m_palette.Ember));
                        m_manualDiagStatusText.Visibility(Visibility::Visible);
                    }
                }
            },
            true,
            32.0);
        applyDiagBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(applyDiagBtn, 2);
        diagRow.Children().Append(applyDiagBtn);

        auto resetDiagBtn = LiquidGlass::CreateInkCapsuleButton(
            L"恢复 EDID",
            p,
            [this, keyCopy] {
                Config::SetManualDiagonalInches(keyCopy, 0.0);
                if (OnCommand) OnCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
                RebuildMonitorsPane();
            },
            false,
            32.0);
        resetDiagBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(resetDiagBtn, 3);
        diagRow.Children().Append(resetDiagBtn);

        diagBlock.Children().Append(diagRow);

        m_manualDiagStatusText = TextBlock();
        m_manualDiagStatusText.FontSize(11.5);
        m_manualDiagStatusText.Foreground(Ui::Brush(p.Titanium));
        m_manualDiagStatusText.Visibility(Visibility::Collapsed);
        diagBlock.Children().Append(m_manualDiagStatusText);

        card.Children().Append(diagBlock);

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(card, p, Ui::kCardRadius, Ui::kHeroCardPadding));
    }

    // ========================================================================
    // 卡片 2：自定义输入源端口（16-bit / 0xF4）+ 安全端口学习向导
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
        portTitle.Text(L"自定义输入源端口（16-bit / 0xF4）");
        portTitle.FontSize(15.0);
        portTitle.FontWeight(FontWeights::SemiBold());
        portTitle.Foreground(Ui::Brush(p.Ink));
        headTextCol.Children().Append(portTitle);

        std::wstring anchorLine = L"支持十六进制（0x1B / 0x0F01）、十进制（27）及专有指令（0xF4:0x0090）；未配对协同主机时为单向切出。";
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
                auto cpSpec = cp.Spec();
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
                codeTxt.Text(hstring(cpSpec.FormatCodeWide()));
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

                auto removeBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"移除",
                    p,
                    [this, keyCopy, edidHwId, cpSpec] {
                        auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
                        auto& vec = updated.customInputPorts;
                        vec.erase(std::remove_if(vec.begin(), vec.end(),
                            [cpSpec](DdcProtocol::CustomInputPort const& item) {
                                return item.Spec() == cpSpec;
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

        // 新增自定义端口行（支持 "0x1B" / "27" / "0x0F01" / "0xF4:0x0090"）
        Grid addRow;
        addRow.ColumnSpacing(8.0);
        ColumnDefinition ac0; ac0.Width(GridLength{ 126.0, GridUnitType::Pixel });
        ColumnDefinition ac1; ac1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition ac2; ac2.Width(GridLength{ 0.0, GridUnitType::Auto });
        addRow.ColumnDefinitions().Append(ac0);
        addRow.ColumnDefinitions().Append(ac1);
        addRow.ColumnDefinitions().Append(ac2);

        m_ddcPortCodeField = TextBox();
        m_ddcPortCodeField.PlaceholderText(L"0x1B 或 0xF4:0x0090");
        m_ddcPortCodeField.MaxLength(16);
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
                auto parsed = DdcProtocol::ParseInputPortSpecString(rawCode);
                if (!parsed)
                {
                    if (m_ddcPortErrorText)
                    {
                        m_ddcPortErrorText.Text(L"请输入有效的端口码（如 0x1B、27、0x0F01 或 0xF4:0x0090）。");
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
                    if (existing.Spec() == *parsed)
                    {
                        existing.labelUtf8 = Util::WideToUtf8(trimmedLabel);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced)
                {
                    updated.customInputPorts.push_back(DdcProtocol::CustomInputPort::FromSpec(
                        *parsed,
                        Util::WideToUtf8(trimmedLabel)));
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

        // 安全端口学习向导（基于 BuildInputLearningCandidates；单机未验证端口切换前强制二次确认）
        portCard.Children().Append(CreateHairline(p, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        Grid wizHeader;
        wizHeader.ColumnSpacing(8.0);
        ColumnDefinition wc0; wc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition wc1; wc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        wizHeader.ColumnDefinitions().Append(wc0);
        wizHeader.ColumnDefinitions().Append(wc1);

        StackPanel wizHeadText;
        wizHeadText.Spacing(2.0);
        TextBlock wizTitle;
        wizTitle.Text(L"安全端口学习向导");
        wizTitle.FontSize(13.5);
        wizTitle.FontWeight(FontWeights::SemiBold());
        wizTitle.Foreground(Ui::Brush(p.Ink));
        wizHeadText.Children().Append(wizTitle);

        TextBlock wizSub;
        wizSub.Text(L"按 EDID 厂商预设与标准 MCCS 端口生成候选码，支持安全试切并一键加入自定义列表");
        wizSub.FontSize(11.5);
        wizSub.Foreground(Ui::Brush(p.Titanium));
        wizSub.TextWrapping(TextWrapping::Wrap);
        wizHeadText.Children().Append(wizSub);
        Grid::SetColumn(wizHeadText, 0);
        wizHeader.Children().Append(wizHeadText);

        auto wizToggleBtn = LiquidGlass::CreateInkCapsuleButton(
            m_portWizardExpanded ? L"收起向导" : L"展开候选端口",
            p,
            [this] {
                m_portWizardExpanded = !m_portWizardExpanded;
                if (!m_portWizardExpanded)
                {
                    m_pendingConfirmPortSpec.reset();
                    m_pendingConfirmPortLabel.clear();
                }
                RebuildMonitorDetail();
            },
            false,
            28.0);
        wizToggleBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(wizToggleBtn, 1);
        wizHeader.Children().Append(wizToggleBtn);
        portCard.Children().Append(wizHeader);

        if (m_portWizardExpanded)
        {
            // 单机未验证端口二次确认横幅（防盲切黑屏）
            if (m_pendingConfirmPortSpec.has_value())
            {
                auto pendingSpec = *m_pendingConfirmPortSpec;
                StackPanel confirmBox;
                confirmBox.Spacing(8.0);

                TextBlock warnTitle;
                warnTitle.Text(L"单机未验证端口切换确认");
                warnTitle.FontSize(13.0);
                warnTitle.FontWeight(FontWeights::SemiBold());
                warnTitle.Foreground(Ui::Brush(p.Ink));
                confirmBox.Children().Append(warnTitle);

                TextBlock warnBody;
                warnBody.Text(hstring(
                    L"即将发送切源指令：" + m_pendingConfirmPortLabel
                    + L" (" + pendingSpec.FormatCodeWide() + L")。"
                    + L"当前未连接对端协同中继，若目标端口无信号需通过显示器物理按键切回本机。"));
                warnBody.FontSize(11.5);
                warnBody.Foreground(Ui::Brush(p.Titanium));
                warnBody.TextWrapping(TextWrapping::Wrap);
                confirmBox.Children().Append(warnBody);

                StackPanel confirmBtns;
                confirmBtns.Orientation(Orientation::Horizontal);
                confirmBtns.Spacing(8.0);
                confirmBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                    L"取消",
                    p,
                    [this] {
                        m_pendingConfirmPortSpec.reset();
                        m_pendingConfirmPortLabel.clear();
                        RebuildMonitorDetail();
                    },
                    false,
                    26.0));
                confirmBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                    L"确认测试切换",
                    p,
                    [this, keyCopy, pendingSpec] {
                        m_pendingConfirmPortSpec.reset();
                        m_pendingConfirmPortLabel.clear();
                        if (OnCommand)
                        {
                            int cnt = std::clamp(m_snapshot.monitorCount, 0, TrayProtocol::MaxMonitors);
                            for (int mi = 0; mi < cnt; ++mi)
                            {
                                if (std::wstring_view(m_snapshot.monitors[mi].stableKey) == keyCopy)
                                {
                                    if (mi != m_snapshot.selectedMonitor)
                                    {
                                        OnCommand(TrayProtocol::Command::SelectMonitor, mi);
                                    }
                                    break;
                                }
                            }
                            OnCommand(
                                TrayProtocol::Command::SwitchDdcInput,
                                TrayProtocol::EncodeDdcInputCommandParam(pendingSpec.vcpOpcode, pendingSpec.value));
                        }
                        RebuildMonitorDetail();
                    },
                    true,
                    26.0));
                confirmBox.Children().Append(confirmBtns);

                portCard.Children().Append(LiquidGlass::CreateAirInnerTile(confirmBox, p, Ui::kInnerTileRadius, 10.0, true, false));
            }

            std::vector<uint16_t> caps16;
            if (m_snapshot.ddcInputCount > 0)
            {
                int cnt = std::clamp(m_snapshot.ddcInputCount, 0, TrayProtocol::MaxDdcInputs);
                for (int i = 0; i < cnt; ++i)
                {
                    if (m_snapshot.ddcInputs[i].vcpOpcode == DdcProtocol::kVcpInputSource
                        && m_snapshot.ddcInputs[i].code != 0)
                    {
                        caps16.push_back(m_snapshot.ddcInputs[i].code);
                    }
                }
            }
            std::optional<DdcProtocol::DdcInputPortSpec> anchoredSpec;
            if (anchoredCode != 0)
            {
                anchoredSpec = DdcProtocol::DdcInputPortSpec::Standard(anchoredCode);
            }
            auto candidates = DdcProtocol::BuildInputLearningCandidates(
                edidHwId,
                caps16,
                pref.customInputPorts,
                anchoredSpec,
                /*excludeAnchoredLocal=*/true);

            StackPanel candList;
            candList.Spacing(6.0);
            size_t shown = 0;
            for (auto const& cand : candidates)
            {
                if (shown >= 10) break;
                ++shown;

                Grid crow;
                crow.ColumnSpacing(8.0);
                ColumnDefinition cc0; cc0.Width(GridLength{ 0.0, GridUnitType::Auto });
                ColumnDefinition cc1; cc1.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition cc2; cc2.Width(GridLength{ 0.0, GridUnitType::Auto });
                ColumnDefinition cc3; cc3.Width(GridLength{ 0.0, GridUnitType::Auto });
                crow.ColumnDefinitions().Append(cc0);
                crow.ColumnDefinitions().Append(cc1);
                crow.ColumnDefinitions().Append(cc2);
                crow.ColumnDefinitions().Append(cc3);

                Border cPill;
                cPill.CornerRadius(LiquidGlass::UniformRadius(7.0));
                cPill.Padding(Thickness{ 7.0, 2.0, 7.0, 2.0 });
                cPill.Background(Ui::Brush(p.Surface));
                cPill.BorderThickness(LiquidGlass::UniformThickness(1.0));
                cPill.BorderBrush(Ui::Brush(p.Hairline));
                cPill.VerticalAlignment(VerticalAlignment::Center);
                TextBlock cTxt;
                cTxt.Text(hstring(cand.spec.FormatCodeWide()));
                cTxt.FontSize(11.5);
                cTxt.FontWeight(FontWeights::SemiBold());
                cTxt.Foreground(Ui::Brush(p.Ink));
                LiquidGlass::SetTabularDigits(cTxt);
                cPill.Child(cTxt);
                Grid::SetColumn(cPill, 0);
                crow.Children().Append(cPill);

                StackPanel lblRow;
                lblRow.Orientation(Orientation::Horizontal);
                lblRow.Spacing(6.0);
                lblRow.VerticalAlignment(VerticalAlignment::Center);
                TextBlock lblT;
                lblT.Text(hstring(cand.label));
                lblT.FontSize(12.5);
                lblT.FontWeight(FontWeights::Medium());
                lblT.Foreground(Ui::Brush(p.Ink));
                lblRow.Children().Append(lblT);
                if (cand.isProprietary)
                {
                    lblRow.Children().Append(CreateCompactTagPill(L"专有", p));
                }
                Grid::SetColumn(lblRow, 1);
                crow.Children().Append(lblRow);

                auto candSpec = cand.spec;
                auto candLabel = cand.label;
                auto testBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"测试切换",
                    p,
                    [this, keyCopy, candSpec, candLabel] {
                        if (!m_snapshot.peerControlConnected)
                        {
                            // 单机模式：未连接对端中继时必须先二次确认，避免盲切失联
                            m_pendingConfirmPortSpec = candSpec;
                            m_pendingConfirmPortLabel = candLabel;
                            RebuildMonitorDetail();
                            return;
                        }
                        if (OnCommand)
                        {
                            int cnt = std::clamp(m_snapshot.monitorCount, 0, TrayProtocol::MaxMonitors);
                            for (int mi = 0; mi < cnt; ++mi)
                            {
                                if (std::wstring_view(m_snapshot.monitors[mi].stableKey) == keyCopy)
                                {
                                    if (mi != m_snapshot.selectedMonitor)
                                    {
                                        OnCommand(TrayProtocol::Command::SelectMonitor, mi);
                                    }
                                    break;
                                }
                            }
                            OnCommand(
                                TrayProtocol::Command::SwitchDdcInput,
                                TrayProtocol::EncodeDdcInputCommandParam(candSpec.vcpOpcode, candSpec.value));
                        }
                    },
                    false,
                    24.0);
                testBtn.Padding(Thickness{ 9.0, 0.0, 9.0, 0.0 });
                Grid::SetColumn(testBtn, 2);
                crow.Children().Append(testBtn);

                auto addCandBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"加入",
                    p,
                    [this, keyCopy, edidHwId, candSpec, candLabel] {
                        auto updated = Config::LoadExternalDisplayPref(keyCopy, edidHwId);
                        bool exists = false;
                        for (auto& existing : updated.customInputPorts)
                        {
                            if (existing.Spec() == candSpec)
                            {
                                existing.labelUtf8 = Util::WideToUtf8(candLabel);
                                exists = true;
                                break;
                            }
                        }
                        if (!exists)
                        {
                            updated.customInputPorts.push_back(DdcProtocol::CustomInputPort::FromSpec(
                                candSpec, Util::WideToUtf8(candLabel)));
                        }
                        Config::UpsertExternalDisplayPref(updated);
                        if (OnCommand) OnCommand(TrayProtocol::Command::ReloadExternalDisplayPrefs, 0);
                        RebuildMonitorDetail();
                    },
                    false,
                    24.0);
                addCandBtn.Padding(Thickness{ 9.0, 0.0, 9.0, 0.0 });
                Grid::SetColumn(addCandBtn, 3);
                crow.Children().Append(addCandBtn);

                candList.Children().Append(LiquidGlass::CreateAirInnerTile(crow, p, Ui::kInnerTileRadius, 7.0, false, false));
            }
            portCard.Children().Append(candList);
        }

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(portCard, p, Ui::kCardRadius, Ui::kHeroCardPadding));
    }

    // ========================================================================
    // 卡片 3：脱敏兼容诊断报告（一键复制 / 导出 Markdown）
    // ========================================================================
    {
        StackPanel diagCard;
        diagCard.Spacing(10.0);

        Grid headRow;
        headRow.ColumnSpacing(10.0);
        ColumnDefinition hc0; hc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition hc1; hc1.Width(GridLength{ 1.0, GridUnitType::Star });
        headRow.ColumnDefinitions().Append(hc0);
        headRow.ColumnDefinitions().Append(hc1);

        auto diagIcon = LiquidGlass::CreateAirIconWell(L"\uE9D9", p);
        Grid::SetColumn(diagIcon, 0);
        headRow.Children().Append(diagIcon);

        StackPanel diagTextCol;
        diagTextCol.Spacing(2.0);
        diagTextCol.VerticalAlignment(VerticalAlignment::Center);

        TextBlock diagTitle;
        diagTitle.Text(L"兼容性诊断报告（已自动脱敏）");
        diagTitle.FontSize(14.5);
        diagTitle.FontWeight(FontWeights::SemiBold());
        diagTitle.Foreground(Ui::Brush(p.Ink));
        diagTextCol.Children().Append(diagTitle);

        TextBlock diagSub;
        diagSub.Text(L"汇总当前显示器 5-Tier 分级、EDID 厂商码、DDC/CI VCP 探测与音频路由状态；自动剔除序列号、局域网 IP 与配对令牌。");
        diagSub.FontSize(11.5);
        diagSub.Foreground(Ui::Brush(p.Titanium));
        diagSub.TextWrapping(TextWrapping::Wrap);
        diagTextCol.Children().Append(diagSub);

        Grid::SetColumn(diagTextCol, 1);
        headRow.Children().Append(diagTextCol);
        diagCard.Children().Append(headRow);

        StackPanel btnRow;
        btnRow.Orientation(Orientation::Horizontal);
        btnRow.Spacing(8.0);
        btnRow.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"复制脱敏诊断报告",
            p,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::CopyDiagnosticReport, 0);
            },
            true,
            30.0));
        btnRow.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"导出 Markdown 报告",
            p,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::CopyDiagnosticReport, 1);
            },
            false,
            30.0));
        diagCard.Children().Append(btnRow);

        m_diagFeedbackText = TextBlock();
        m_diagFeedbackText.FontSize(11.5);
        m_diagFeedbackText.Foreground(Ui::Brush(p.Jade));
        m_diagFeedbackText.TextWrapping(TextWrapping::Wrap);
        if (m_snapshot.diagnosticFeedback[0] != L'\0')
        {
            m_diagFeedbackText.Text(hstring(m_snapshot.diagnosticFeedback));
            m_diagFeedbackText.Visibility(Visibility::Visible);
        }
        else
        {
            m_diagFeedbackText.Visibility(Visibility::Collapsed);
        }
        diagCard.Children().Append(m_diagFeedbackText);

        m_detailStack.Children().Append(LiquidGlass::CreateAirCard(diagCard, p, Ui::kCardRadius, Ui::kHeroCardPadding));
    }
}

void SettingsWindow::RefreshLiveIndicatorsFromSnapshot()
{
    if (!m_statusPillHost) return;
    if (auto const* physDisp = FindSelectedPhysicalDisplay(); physDisp && !physDisp->IsConfigurableSmartMonitor())
    {
        auto const* snapSlot = FindSnapshotPhysicalSlot(physDisp->stableKey);
        bool isAlpha = snapSlot && (snapSlot->controlTier == TrayProtocol::DisplayControlTier::Tier4AlphaOverlay);
        bool isDdc = snapSlot && (snapSlot->backend == TrayProtocol::DisplayBackend::Ddc) && !isAlpha;
        std::wstring text = isAlpha
            ? L"Alpha 遮罩模式"
            : (isDdc ? L"DDC/CI 硬件控制" : L"软件调光模式");
        bool badgeOnline = isDdc || isAlpha;
        if (!m_statusBadgeInitialized || text != m_lastStatusBadgeText || badgeOnline != m_lastStatusBadgeOnline)
        {
            m_lastStatusBadgeText = text;
            m_lastStatusBadgeOnline = badgeOnline;
            m_lastStatusBadgeError = false;
            m_statusBadgeInitialized = true;
            m_statusPillHost.Children().Clear();
            m_statusPillHost.Children().Append(LiquidGlass::CreateStatusPill(text, badgeOnline, m_palette, false));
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
// 页签 3：音频输入输出（方案 A，极简 Apple 风格）
// ============================================================================

void SettingsWindow::RebuildAudioPane()
{
    if (!m_audioStack) return;
    m_audioStack.Children().Clear();
    m_audioSchemeCards = { nullptr, nullptr, nullptr };
    m_audioSchemeChecks = { nullptr, nullptr, nullptr };
    m_audioAecSubHost = nullptr;
    m_audioVmicSubHost = nullptr;
    m_audioVmicGetBtn = nullptr;

    auto const& p = m_palette;
    auto const surfaceSolid = p.IsDark ? Ui::Rgb(0x20, 0x21, 0x27) : Ui::Rgb(0xFF, 0xFF, 0xFF);

    auto makeSectionTitle = [&](std::wstring const& title, double topMargin) {
        TextBlock hdr;
        hdr.Text(hstring(title));
        hdr.FontSize(17.0);
        hdr.FontWeight(FontWeights::Bold());
        hdr.Foreground(Ui::Brush(p.Ink));
        hdr.Margin(Thickness{ 4.0, topMargin, 0.0, -6.0 });
        return hdr;
    };

    auto makeAudioRow = [&](wchar_t const* glyph, std::wstring const& title, UIElement const& subElement, FrameworkElement const& rightControl) {
        Grid row;
        row.ColumnSpacing(12.0);
        row.MinHeight(36.0);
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
        titleTb.FontWeight(FontWeights::SemiBold());
        titleTb.Foreground(Ui::Brush(p.Ink));
        textCol.Children().Append(titleTb);

        if (subElement)
        {
            textCol.Children().Append(subElement);
        }

        Grid::SetColumn(textCol, 1);
        row.Children().Append(textCol);

        rightControl.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(rightControl, 2);
        row.Children().Append(rightControl);
        return row;
    };

    // ------------------------------------------------------------------------
    // 分组 1：托盘视图（3 套可视化方案卡片 + 托盘显示开关）
    // ------------------------------------------------------------------------
    m_audioStack.Children().Append(makeSectionTitle(L"托盘视图", 0.0));
    {
        StackPanel card1;
        card1.Spacing(0.0);

        struct SchemeMeta
        {
            TrayProtocol::AudioRouterViewMode mode;
            wchar_t const* name;
            wchar_t const* desc;
        };
        static constexpr std::array<SchemeMeta, 3> kSchemes = {{
            { TrayProtocol::AudioRouterViewMode::Tape, L"场景磁带", L"翻面连线，直观调音" },
            { TrayProtocol::AudioRouterViewMode::Matrix, L"触点矩阵", L"交点直连，全局一览" },
            { TrayProtocol::AudioRouterViewMode::Dial, L"监听转盘", L"单台聚焦，旋钮微调" },
        }};

        Grid schemeGrid;
        schemeGrid.ColumnSpacing(12.0);
        for (size_t i = 0; i < kSchemes.size(); ++i)
        {
            ColumnDefinition col;
            col.Width(GridLength{ 1.0, GridUnitType::Star });
            schemeGrid.ColumnDefinitions().Append(col);

            auto const& meta = kSchemes[i];
            int const modeVal = static_cast<int>(meta.mode);

            Border card;
            card.CornerRadius(LiquidGlass::UniformRadius(16.0));
            card.Padding(Thickness{ 11.0, 11.0, 11.0, 11.0 });
            card.BorderThickness(LiquidGlass::UniformThickness(1.5));
            card.Background(Ui::Brush(p.Tile));
            card.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            Automation::AutomationProperties::SetName(card, hstring(meta.name));

            StackPanel cardBody;
            cardBody.Orientation(Orientation::Vertical);
            cardBody.Spacing(10.0);
            cardBody.IsHitTestVisible(false);

            Border previewBox;
            previewBox.Height(112.0);
            previewBox.CornerRadius(LiquidGlass::UniformRadius(11.0));
            previewBox.Background(Ui::Brush(p.AirBase));
            previewBox.BorderThickness(LiquidGlass::UniformThickness(0.75));
            previewBox.BorderBrush(Ui::Brush(p.Hairline));
            previewBox.Padding(Thickness{ 8.0, 8.0, 8.0, 8.0 });

            Grid previewGrid;
            previewGrid.Children().Append(AudioRouterThumbnails::BuildSchemeThumbnail(meta.mode, p));

            Border checkBadge;
            checkBadge.Width(20.0);
            checkBadge.Height(20.0);
            checkBadge.CornerRadius(LiquidGlass::UniformRadius(10.0));
            checkBadge.Background(Ui::Brush(p.InkCapsuleFill));
            checkBadge.HorizontalAlignment(HorizontalAlignment::Right);
            checkBadge.VerticalAlignment(VerticalAlignment::Top);
            checkBadge.Visibility(Visibility::Collapsed);

            FontIcon checkIcon;
            checkIcon.FontFamily(LiquidGlass::IconFontFamily());
            checkIcon.Glyph(L"\uE73E");
            checkIcon.FontSize(10.5);
            checkIcon.Foreground(Ui::Brush(p.InkCapsuleText));
            checkIcon.HorizontalAlignment(HorizontalAlignment::Center);
            checkIcon.VerticalAlignment(VerticalAlignment::Center);
            checkBadge.Child(checkIcon);
            previewGrid.Children().Append(checkBadge);

            previewBox.Child(previewGrid);
            cardBody.Children().Append(previewBox);

            StackPanel metaBox;
            metaBox.Spacing(2.0);
            metaBox.Padding(Thickness{ 2.0, 0.0, 2.0, 0.0 });

            TextBlock nameTb;
            nameTb.Text(hstring(meta.name));
            nameTb.FontSize(14.0);
            nameTb.FontWeight(FontWeights::SemiBold());
            nameTb.Foreground(Ui::Brush(p.Ink));
            metaBox.Children().Append(nameTb);

            TextBlock descTb;
            descTb.Text(hstring(meta.desc));
            descTb.FontSize(12.0);
            descTb.Foreground(Ui::Brush(p.Titanium));
            descTb.TextWrapping(TextWrapping::Wrap);
            metaBox.Children().Append(descTb);

            cardBody.Children().Append(metaBox);
            card.Child(cardBody);

            auto pressed = std::make_shared<bool>(false);
            auto weakCard = winrt::make_weak(card);
            auto alive = m_alive;
            auto const normalBg = p.Tile;
            auto const hoverBg = p.TileHover;

            card.PointerEntered([this, alive, weakCard, modeVal, hoverBg](auto const&, auto const&) {
                if (!alive->load()) return;
                if (static_cast<int>(m_selectedAudioViewMode) == modeVal) return;
                if (auto strong = weakCard.get()) strong.Background(Ui::Brush(hoverBg));
            });
            card.PointerExited([this, alive, weakCard, modeVal, normalBg, surfaceSolid](auto const&, auto const&) {
                if (!alive->load()) return;
                if (auto strong = weakCard.get())
                {
                    bool const selected = (static_cast<int>(m_selectedAudioViewMode) == modeVal);
                    strong.Background(Ui::Brush(selected ? surfaceSolid : normalBg));
                }
            });
            card.PointerPressed([alive, pressed, weakCard](auto const&, PointerRoutedEventArgs const& args) {
                if (!alive->load()) return;
                auto strong = weakCard.get();
                if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
                *pressed = true;
                strong.CapturePointer(args.Pointer());
                args.Handled(true);
            });
            card.PointerReleased([this, alive, pressed, weakCard, modeVal](auto const&, PointerRoutedEventArgs const& args) {
                if (!alive->load() || !*pressed) return;
                *pressed = false;
                auto strong = weakCard.get();
                if (!strong) return;
                strong.ReleasePointerCapture(args.Pointer());
                bool const inside = LiquidGlass::Detail::IsPointerInside(args, strong);
                args.Handled(true);
                if (inside)
                {
                    m_selectedAudioViewMode = static_cast<TrayProtocol::AudioRouterViewMode>(modeVal);
                    m_snapshot.audioViewMode = m_selectedAudioViewMode;
                    Config::SetAudioRouterViewMode(modeVal);
                    if (OnCommand) OnCommand(TrayProtocol::Command::SetAudioRouterViewMode, modeVal);
                    SyncAudioControlsFromSnapshot();
                }
            });
            auto cancelCard = [alive, pressed](auto const&, auto const&) {
                if (!alive->load()) return;
                *pressed = false;
            };
            card.PointerCanceled(cancelCard);
            card.PointerCaptureLost(cancelCard);

            m_audioSchemeCards[i] = card;
            m_audioSchemeChecks[i] = checkBadge;
            Grid::SetColumn(card, static_cast<int>(i));
            schemeGrid.Children().Append(card);
        }
        card1.Children().Append(schemeGrid);

        card1.Children().Append(CreateHairline(p, Thickness{ 0.0, 12.0, 0.0, 12.0 }));

        m_showAudioInTrayToggle = LiquidGlass::InkToggle(p, Config::ShowAudioMixerInPanel(), false);
        m_showAudioInTrayToggle.SetAccessibleName(L"在托盘显示音频路由");
        m_showAudioInTrayToggle.OnToggled([this](bool on) {
            m_snapshot.showAudioMixerInPanel = on;
            Config::SetShowAudioMixerInPanel(on);
            if (OnCommand) OnCommand(TrayProtocol::Command::SetShowAudioMixer, on ? 1 : 0);
        });

        TextBlock showSub;
        showSub.Text(L"关闭后恢复显示器音量滑块");
        showSub.FontSize(12.0);
        showSub.Foreground(Ui::Brush(p.Titanium));
        showSub.TextWrapping(TextWrapping::Wrap);

        card1.Children().Append(makeAudioRow(
            L"\uE9E9",
            L"在托盘显示音频路由",
            showSub,
            m_showAudioInTrayToggle.Root()));

        m_audioStack.Children().Append(LiquidGlass::CreateAirCard(card1, p, Ui::kCardRadius, 16.0));
    }

    // ------------------------------------------------------------------------
    // 分组 2：音频与输入（自动回声消除 + 虚拟麦克风 + 接管键盘音量键）
    // ------------------------------------------------------------------------
    m_audioStack.Children().Append(makeSectionTitle(L"音频与输入", 4.0));
    {
        StackPanel card2;
        card2.Spacing(0.0);

        // 2.1 自动回声消除
        m_audioAecSubHost = StackPanel();
        m_audioAecSubHost.Orientation(Orientation::Horizontal);
        m_audioAecSubHost.Spacing(6.0);

        m_autoSpeakerAecToggle = LiquidGlass::InkToggle(p, Config::AutoSpeakerAecEnabled(), false);
        m_autoSpeakerAecToggle.SetAccessibleName(L"自动回声消除");
        m_autoSpeakerAecToggle.OnToggled([this](bool on) {
            m_snapshot.autoSpeakerAecEnabled = on;
            Config::SetAutoSpeakerAecEnabled(on);
            if (OnCommand) OnCommand(TrayProtocol::Command::SetAutoSpeakerAec, on ? 1 : 0);
        });

        card2.Children().Append(makeAudioRow(
            L"\uE995",
            L"自动回声消除",
            m_audioAecSubHost,
            m_autoSpeakerAecToggle.Root()));

        card2.Children().Append(CreateHairline(p, Thickness{ 44.0, 12.0, 0.0, 12.0 }));

        // 2.2 虚拟麦克风
        m_audioVmicSubHost = StackPanel();
        m_audioVmicSubHost.Orientation(Orientation::Horizontal);
        m_audioVmicSubHost.Spacing(6.0);

        StackPanel vmicActions;
        vmicActions.Orientation(Orientation::Horizontal);
        vmicActions.Spacing(7.0);

        m_audioVmicGetBtn = LiquidGlass::CreateInkCapsuleButton(
            L"获取",
            p,
            []() {
                ShellExecuteW(nullptr, L"open", L"https://vb-audio.com/Cable/", nullptr, nullptr, SW_SHOWNORMAL);
            },
            false,
            28.0);
        vmicActions.Children().Append(m_audioVmicGetBtn);

        auto rescanBtn = LiquidGlass::CreateInkCapsuleButton(
            L"重新检测",
            p,
            [this]() {
                if (OnCommand) OnCommand(TrayProtocol::Command::RescanVirtualMic, 0);
            },
            false,
            28.0);
        vmicActions.Children().Append(rescanBtn);

        card2.Children().Append(makeAudioRow(
            L"\uE720",
            L"虚拟麦克风",
            m_audioVmicSubHost,
            vmicActions));

        card2.Children().Append(CreateHairline(p, Thickness{ 44.0, 12.0, 0.0, 12.0 }));

        // 2.3 接管键盘音量键（迁入自原通用页签）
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

        TextBlock volKeySub;
        volKeySub.Text(L"统一调节已接入音源的输出设备");
        volKeySub.FontSize(12.0);
        volKeySub.Foreground(Ui::Brush(p.Titanium));
        volKeySub.TextWrapping(TextWrapping::Wrap);

        card2.Children().Append(makeAudioRow(
            L"\uE767",
            L"接管键盘音量键",
            volKeySub,
            m_volumeKeyToggle.Root()));

        m_volumeKeyErrorText = TextBlock();
        m_volumeKeyErrorText.FontSize(12.0);
        m_volumeKeyErrorText.Foreground(Ui::Brush(p.Ember));
        m_volumeKeyErrorText.TextWrapping(TextWrapping::Wrap);
        m_volumeKeyErrorText.Margin(Thickness{ 44.0, 4.0, 0.0, 0.0 });
        m_volumeKeyErrorText.Visibility(Visibility::Collapsed);
        card2.Children().Append(m_volumeKeyErrorText);

        m_audioStack.Children().Append(LiquidGlass::CreateAirCard(card2, p, Ui::kCardRadius, 16.0));
    }

    SyncAudioControlsFromSnapshot();
}

void SettingsWindow::SyncAudioControlsFromSnapshot()
{
    auto const& p = m_palette;
    auto const surfaceSolid = p.IsDark ? Ui::Rgb(0x20, 0x21, 0x27) : Ui::Rgb(0xFF, 0xFF, 0xFF);

    TrayProtocol::AudioRouterViewMode const viewMode = m_hasSnapshot
        ? m_snapshot.audioViewMode
        : static_cast<TrayProtocol::AudioRouterViewMode>(Config::GetAudioRouterViewMode());
    m_selectedAudioViewMode = viewMode;
    int const activeIdx = std::clamp(static_cast<int>(viewMode), 0, 2);

    for (size_t i = 0; i < m_audioSchemeCards.size(); ++i)
    {
        bool const selected = (static_cast<int>(i) == activeIdx);
        if (m_audioSchemeCards[i])
        {
            m_audioSchemeCards[i].Background(Ui::Brush(selected ? surfaceSolid : p.Tile));
            m_audioSchemeCards[i].BorderBrush(Ui::Brush(selected ? p.Ink : Ui::Rgba(0, 0, 0, 0)));
        }
        if (m_audioSchemeChecks[i])
        {
            m_audioSchemeChecks[i].Visibility(selected ? Visibility::Visible : Visibility::Collapsed);
        }
    }

    if (m_showAudioInTrayToggle.Root())
    {
        bool const showInTray = m_hasSnapshot ? m_snapshot.showAudioMixerInPanel : Config::ShowAudioMixerInPanel();
        m_showAudioInTrayToggle.SetIsOn(showInTray, false);
    }

    if (m_autoSpeakerAecToggle.Root())
    {
        bool const aecOn = m_hasSnapshot ? m_snapshot.autoSpeakerAecEnabled : Config::AutoSpeakerAecEnabled();
        m_autoSpeakerAecToggle.SetIsOn(aecOn, false);
    }

    if (m_audioAecSubHost)
    {
        m_audioAecSubHost.Children().Clear();
        bool const aecLive = m_hasSnapshot && m_snapshot.aecCurrentlyActive;
        if (aecLive)
        {
            XamlEllipse dot;
            dot.Width(6.0);
            dot.Height(6.0);
            dot.Fill(Ui::Brush(p.Jade));
            dot.VerticalAlignment(VerticalAlignment::Center);
            m_audioAecSubHost.Children().Append(dot);

            TextBlock tb;
            tb.Text(L"运行中");
            tb.FontSize(12.0);
            tb.FontWeight(FontWeights::Medium());
            tb.Foreground(Ui::Brush(p.JadeText));
            m_audioAecSubHost.Children().Append(tb);
        }
        else
        {
            TextBlock tb;
            tb.Text(L"外放扬声器时自动开启");
            tb.FontSize(12.0);
            tb.Foreground(Ui::Brush(p.Titanium));
            tb.TextWrapping(TextWrapping::Wrap);
            m_audioAecSubHost.Children().Append(tb);
        }
    }

    bool const hasVmicName = m_hasSnapshot && (m_snapshot.localVirtualMicName[0] != '\0');
    if (m_audioVmicSubHost)
    {
        m_audioVmicSubHost.Children().Clear();
        if (hasVmicName)
        {
            XamlEllipse dot;
            dot.Width(6.0);
            dot.Height(6.0);
            dot.Fill(Ui::Brush(p.Jade));
            dot.VerticalAlignment(VerticalAlignment::Center);
            m_audioVmicSubHost.Children().Append(dot);

            TextBlock tb;
            tb.Text(hstring(Util::Utf8ToWide(m_snapshot.localVirtualMicName) + L" 已就绪"));
            tb.FontSize(12.0);
            tb.FontWeight(FontWeights::Medium());
            tb.Foreground(Ui::Brush(p.JadeText));
            m_audioVmicSubHost.Children().Append(tb);
        }
        else
        {
            TextBlock tb;
            tb.Text(L"未检测到驱动");
            tb.FontSize(12.0);
            tb.Foreground(Ui::Brush(p.Titanium));
            m_audioVmicSubHost.Children().Append(tb);
        }
    }
    if (m_audioVmicGetBtn)
    {
        m_audioVmicGetBtn.Visibility(hasVmicName ? Visibility::Collapsed : Visibility::Visible);
    }

    if (m_volumeKeyToggle.Root())
    {
        m_volumeKeyToggle.SetIsOn(Config::EffectiveCaptureVolumeKeys(), false);
    }
    if (m_volumeKeyErrorText)
    {
        m_volumeKeyErrorText.Visibility(Visibility::Collapsed);
    }
}

// ============================================================================
// 页签 4：通用与快捷键（3 张独立 AirCard，即时生效）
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

    auto makeGroupHeader = [&](std::wstring const& title) {
        TextBlock hdr;
        hdr.Text(hstring(title));
        hdr.FontSize(12.5);
        hdr.FontWeight(FontWeights::SemiBold());
        hdr.Foreground(Ui::Brush(p.Titanium));
        hdr.Margin(Thickness{ 4.0, 2.0, 0.0, -4.0 });
        return hdr;
    };

    // ========================================================================
    // 分组 1：启动与外观
    // ========================================================================
    m_generalStack.Children().Append(makeGroupHeader(L"启动与外观"));
    {
        StackPanel card1;
        card1.Spacing(4.0);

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
            L"",
            m_startupToggle.Root()));

        m_startupErrorText = TextBlock();
        m_startupErrorText.FontSize(12.0);
        m_startupErrorText.Foreground(Ui::Brush(p.Ember));
        m_startupErrorText.TextWrapping(TextWrapping::Wrap);
        m_startupErrorText.Margin(Thickness{ 44.0, 2.0, 0.0, 0.0 });
        m_startupErrorText.Visibility(Visibility::Collapsed);
        card1.Children().Append(m_startupErrorText);

        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card1, p));
    }

    // ========================================================================
    // 分组 2：亮度快捷键
    // ========================================================================
    m_generalStack.Children().Append(makeGroupHeader(L"亮度快捷键"));
    {
        StackPanel card2;
        card2.Spacing(4.0);

        // 2.1 亮度控制目标（单色分段胶囊）
        StackPanel mediaTargetBlock;
        mediaTargetBlock.Spacing(8.0);

        TextBlock mediaTargetTitle;
        mediaTargetTitle.Text(L"亮度控制目标");
        mediaTargetTitle.FontSize(13.5);
        mediaTargetTitle.FontWeight(FontWeights::Medium());
        mediaTargetTitle.Foreground(Ui::Brush(p.Ink));
        mediaTargetBlock.Children().Append(mediaTargetTitle);

        m_mediaTargetSegment = LiquidGlass::SegmentedCapsule(p, 34.0, true);
        m_mediaTargetSegment.SetLabels(
            { L"跟随鼠标所在屏幕", L"跟随面板当前选中", L"全部同步" },
            MediaTargetModeToSegmentIndex(m_hotkeyConfig.brightnessTarget.mode));
        m_mediaTargetSegment.OnSelectionChanged([this](int idx) {
            auto mode = SegmentIndexToMediaTargetMode(idx);
            m_hotkeyConfig.brightnessTarget.mode = mode;
            m_hotkeyConfig.volumeTarget.mode = mode;
            Config::SaveHotkeys(m_hotkeyConfig);
            if (OnCommand) OnCommand(TrayProtocol::Command::ReloadHotkeys, 0);
        });
        mediaTargetBlock.Children().Append(m_mediaTargetSegment.Root());

        card2.Children().Append(mediaTargetBlock);

        card2.Children().Append(CreateHairline(p, Thickness{ 0.0, 12.0, 0.0, 10.0 }));

        // 2.2 亮度快捷键录制（亮度增加 / 亮度减少）
        StackPanel brightRows;
        brightRows.Spacing(8.0);
        brightRows.Children().Append(makeHotkeyRecorderRow(Hotkeys::HotkeyAction::BrightnessUp, L"\uE706", L"亮度增加"));
        brightRows.Children().Append(makeHotkeyRecorderRow(Hotkeys::HotkeyAction::BrightnessDown, L"\uE706", L"亮度减少"));

        m_brightnessRecordHintText = TextBlock();
        m_brightnessRecordHintText.FontSize(12.0);
        m_brightnessRecordHintText.Foreground(Ui::Brush(p.Ember));
        m_brightnessRecordHintText.TextWrapping(TextWrapping::Wrap);
        m_brightnessRecordHintText.Margin(Thickness{ 2.0, 2.0, 0.0, 0.0 });
        m_brightnessRecordHintText.Visibility(Visibility::Collapsed);
        brightRows.Children().Append(m_brightnessRecordHintText);

        card2.Children().Append(brightRows);
        m_generalStack.Children().Append(LiquidGlass::CreateAirCard(card2, p));
    }

    // ========================================================================
    // 分组 3：软件更新
    // ========================================================================
    m_generalStack.Children().Append(makeGroupHeader(L"软件更新"));
    {
        StackPanel card4;
        card4.Spacing(10.0);

        // 3.1 软件更新区
        m_updateCheckButtonHost = Grid();
        m_updateCheckButtonHost.VerticalAlignment(VerticalAlignment::Center);

        card4.Children().Append(makeSectionRow(
            L"\uE896",
            L"检查更新",
            std::wstring(L"当前版本 v") + MIDISPLAY_VERSION_WSTR,
            m_updateCheckButtonHost));

        m_updateStatusContainer = StackPanel();
        m_updateStatusContainer.Spacing(8.0);
        card4.Children().Append(m_updateStatusContainer);

        card4.Children().Append(CreateHairline(p, Thickness{ 0.0, 4.0, 0.0, 4.0 }));

        // 3.2 诊断日志区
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

        // 详细调试日志开关（单行极简）
        Grid debugRow;
        debugRow.Margin(Thickness{ 44.0, 2.0, 0.0, 0.0 });
        debugRow.ColumnSpacing(12.0);
        ColumnDefinition dc0; dc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition dc1; dc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        debugRow.ColumnDefinitions().Append(dc0);
        debugRow.ColumnDefinitions().Append(dc1);

        TextBlock debugTitle;
        debugTitle.Text(L"详细调试日志");
        debugTitle.FontSize(13.5);
        debugTitle.FontWeight(FontWeights::Medium());
        debugTitle.Foreground(Ui::Brush(p.Ink));
        debugTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(debugTitle, 0);
        debugRow.Children().Append(debugTitle);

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

    m_hotkeyConfig = Config::LoadHotkeys();
    m_mediaTargetSegment.SetSelectedIndex(MediaTargetModeToSegmentIndex(m_hotkeyConfig.brightnessTarget.mode), false);

    if (m_localSeamWarpToggle.Root())
    {
        m_localSeamWarpToggle.SetIsOn(Config::LocalSeamWarpEnabled(), false);
    }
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

    if (m_brightnessRecordHintText)
    {
        if (recBright && !m_recordingHint.empty())
        {
            m_brightnessRecordHintText.Text(hstring(m_recordingHint));
            m_brightnessRecordHintText.Foreground(Ui::Brush(p.Ember));
            m_brightnessRecordHintText.Visibility(Visibility::Visible);
        }
        else
        {
            m_brightnessRecordHintText.Visibility(Visibility::Collapsed);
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

                // 分支 A：Soft KVM 自定义 Toggle 跨屏快捷键录制（严格要求非修饰主键；支持 F1–F12 或 修饰键+主键；禁纯修饰键/裸 Esc）
                if (self->m_recordingKvmTrigger)
                {
                    if (!isDown)
                    {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    auto isKeyDown = [](int key) noexcept { return (GetAsyncKeyState(key) & 0x8000) != 0; };
                    uint32_t kvmMods = 0;
                    if (isKeyDown(VK_CONTROL) || isKeyDown(VK_LCONTROL) || isKeyDown(VK_RCONTROL)
                        || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)
                    {
                        kvmMods |= SoftKvm::kTriggerModCtrl;
                    }
                    if ((kb->flags & LLKHF_ALTDOWN) != 0 || isKeyDown(VK_MENU) || isKeyDown(VK_LMENU) || isKeyDown(VK_RMENU)
                        || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU)
                    {
                        kvmMods |= SoftKvm::kTriggerModAlt;
                    }
                    if (isKeyDown(VK_SHIFT) || isKeyDown(VK_LSHIFT) || isKeyDown(VK_RSHIFT)
                        || vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)
                    {
                        kvmMods |= SoftKvm::kTriggerModShift;
                    }
                    if (isKeyDown(VK_LWIN) || isKeyDown(VK_RWIN)
                        || vk == VK_LWIN || vk == VK_RWIN)
                    {
                        kvmMods |= SoftKvm::kTriggerModWin;
                    }

                    if (vk == VK_ESCAPE && kvmMods == 0)
                    {
                        auto alive = self->m_alive;
                        self->m_dispatcher.TryEnqueue([self, alive] {
                            if (alive->load()) self->CancelKvmTriggerRecording();
                        });
                        return 1;
                    }
                    if (isModifier || vk == VK_CAPITAL)
                    {
                        // 放行修饰键本身让系统更新按键状态，等待主键按下
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }

                    auto alive = self->m_alive;
                    self->m_dispatcher.TryEnqueue([self, alive, kvmMods, vk] {
                        if (alive->load()) self->CommitKvmCustomTrigger(kvmMods, vk);
                    });
                    return 1;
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
    bool const wasRecordingKvm = m_recordingKvmTrigger;
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    if (!m_recordingAction.has_value())
    {
        if (wasRecordingKvm)
        {
            if (OnSyncCommand) OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
            else if (OnCommand) OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
        }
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

    auto transportTag = [](SystemDisplay::DisplayTransportFamily family) -> char const*
    {
        switch (family)
        {
        case SystemDisplay::DisplayTransportFamily::Dp:
            return "dp";
        case SystemDisplay::DisplayTransportFamily::Hdmi:
            return "hdmi";
        case SystemDisplay::DisplayTransportFamily::Unknown:
        default:
            return "unknown";
        }
    };

    auto formatShortUid = [](std::wstring_view stableKey) -> std::string
    {
        std::string utf8 = Util::WideToUtf8(stableKey);
        if (utf8.empty())
        {
            return "<none>";
        }
        for (size_t i = 0; i + 3 <= utf8.size(); ++i)
        {
            char c0 = utf8[i];
            char c1 = utf8[i + 1];
            char c2 = utf8[i + 2];
            if ((c0 == 'U' || c0 == 'u')
                && (c1 == 'I' || c1 == 'i')
                && (c2 == 'D' || c2 == 'd'))
            {
                size_t end = i + 3;
                while (end < utf8.size()
                    && utf8[end] != '#'
                    && utf8[end] != '\\'
                    && utf8[end] != '/'
                    && utf8[end] != '&'
                    && utf8[end] != ' ')
                {
                    ++end;
                }
                if (end > i + 3)
                {
                    return utf8.substr(i, end - i);
                }
            }
        }
        constexpr size_t kMaxKeyLen = 48;
        if (utf8.size() > kMaxKeyLen)
        {
            size_t cut = kMaxKeyLen;
            while (cut > 0 && (static_cast<unsigned char>(utf8[cut]) & 0xC0u) == 0x80u)
            {
                --cut;
            }
            return utf8.substr(0, cut) + "...";
        }
        return utf8;
    };

    auto formatName = [](std::wstring_view primary, std::wstring_view fallback = {}) -> std::string
    {
        std::string name = Util::WideToUtf8(primary);
        if (name.empty() && !fallback.empty())
        {
            name = Util::WideToUtf8(fallback);
        }
        if (name.empty())
        {
            return "<unnamed>";
        }
        for (char& ch : name)
        {
            if (ch == '\r' || ch == '\n')
            {
                ch = ' ';
            }
        }
        return name;
    };

    auto activeDisplays = SystemDisplay::EnumerateActiveDisplays();
    auto const& effectiveActiveDisplays = activeDisplays.empty() ? m_physicalDisplays : activeDisplays;
    header << "ActiveDisplays: " << effectiveActiveDisplays.size() << "\n";
    for (size_t i = 0; i < effectiveActiveDisplays.size(); ++i)
    {
        auto const& d = effectiveActiveDisplays[i];
        header << "  - #" << i
               << " name=" << formatName(d.friendlyName, d.gdiDeviceName)
               << " uid=" << formatShortUid(d.stableKey)
               << " transport=" << transportTag(d.transportFamily)
               << " smart=" << (d.isSmartMonitor ? 1 : 0)
               << " builtin=" << (d.isBuiltin ? 1 : 0)
               << " primary=" << (d.isPrimary ? 1 : 0)
               << " rect=(" << d.bounds.left << "," << d.bounds.top
               << "," << d.bounds.Width() << "x" << d.bounds.Height() << ")"
               << " rot=" << d.rotationDegrees
               << "\n";
    }

    bool inactiveQueryOk = false;
    int32_t inactiveQueryStatus = 0;
    auto inactiveDisplays = SystemDisplay::QueryInactiveAvailableDisplays(
        &inactiveQueryOk, &inactiveQueryStatus);
    header << "InactiveAvailableDisplays: " << inactiveDisplays.size()
           << " (queryOk=" << (inactiveQueryOk ? 1 : 0)
           << ", status=" << inactiveQueryStatus << ")\n";
    for (auto const& d : inactiveDisplays)
    {
        header << "  - name=" << formatName(d.friendlyName)
               << " uid=" << formatShortUid(d.stableKey)
               << " transport=" << transportTag(d.transportFamily)
               << " smart=" << (d.isSmartMonitor ? 1 : 0)
               << " builtin=" << (d.isBuiltin ? 1 : 0)
               << " dbActive=" << (d.activeInDatabase ? 1 : 0)
               << "\n";
    }

    std::string runtimeSummary = MiDisplay::AppLogger::Shared().ReadRuntimeDiagnosticSummary();
    if (!runtimeSummary.empty())
    {
        header << "--- TrayRuntimeState ---\n";
        header << runtimeSummary;
        if (runtimeSummary.back() != '\n')
        {
            header << "\n";
        }
    }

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
// 页签 2：双机协同（零配对码附近设备 + 首次信任确认 + 全屏物理毫米画布 + 极简控制）
// ============================================================================

std::wstring SettingsWindow::BuildSynergySignature() const
{
    std::wstring sig;
    sig += std::to_wstring(static_cast<int>(m_snapshot.peerStatus)) + L"|";
    sig += (m_snapshot.peerPaired ? L"P1|" : L"P0|");
    sig += (m_snapshot.peerControlConnected ? L"C1|" : L"C0|");
    sig += (m_snapshot.peerIsScanning ? L"S1|" : L"S0|");
    sig += Util::Utf8ToWide(m_snapshot.peerHostId) + L"|";
    sig += std::wstring(m_snapshot.peerHostName) + L"|";
    sig += Util::Utf8ToWide(m_snapshot.peerOs) + L"|";
    sig += L"LK:" + Util::Utf8ToWide(m_snapshot.peerActiveIp)
        + L":" + Util::Utf8ToWide(m_snapshot.peerLocalIp)
        + L":" + std::to_wstring(static_cast<int>(m_snapshot.peerLocalTransport))
        + L":" + std::to_wstring(static_cast<int>(m_snapshot.peerRemoteTransport))
        + (m_snapshot.peerIsLinkLocal ? L":L1" : L":L0")
        + (m_snapshot.peerRemoteIsLinkLocal ? L":R1|" : L":R0|");
    sig += std::wstring(m_snapshot.peerErrorMessage) + L"|";
    sig += (m_snapshot.hasPendingTrust ? L"TR1:" : L"TR0:");
    if (m_snapshot.hasPendingTrust)
    {
        sig += std::wstring(m_snapshot.pendingTrustHostName) + L":"
            + Util::Utf8ToWide(m_snapshot.pendingTrustOs) + L":"
            + Util::Utf8ToWide(m_snapshot.pendingTrustIp) + L"|";
    }
    sig += (m_manualIpExpanded ? L"MI1|" : L"MI0|");
    sig += (m_snapshot.peerIsWired ? L"W1|" : L"W0|");
    sig += (m_snapshot.peerRttMs >= 20 ? L"RTTW1|" : L"RTTW0|");
    sig += (m_snapshot.kvmFirewallAllowed ? L"FWA1:" : L"FWA0:");
    sig += (m_snapshot.kvmFirewallBusy ? L"FWB1|" : L"FWB0|");
    sig += std::to_wstring(m_snapshot.peerDiscoveredCount) + L"|";
    for (int i = 0; i < std::clamp(m_snapshot.peerDiscoveredCount, 0, TrayProtocol::MaxPeerDiscoveredHosts); ++i)
    {
        auto const& d = m_snapshot.peerDiscovered[i];
        sig += Util::Utf8ToWide(d.hostId) + L":" + std::wstring(d.hostName)
            + L":" + Util::Utf8ToWide(d.os) + L":" + Util::Utf8ToWide(d.ip) + L";";
    }
    sig += L"|TP:" + std::to_wstring(m_snapshot.trustedPeerCount) + L":";
    for (int i = 0; i < std::clamp(m_snapshot.trustedPeerCount, 0, TrayProtocol::MaxTrustedPeers); ++i)
    {
        auto const& tp = m_snapshot.trustedPeers[i];
        sig += Util::Utf8ToWide(tp.hostId) + L":" + std::wstring(tp.hostName)
            + L":" + Util::Utf8ToWide(tp.lastIp)
            + (tp.isActive ? L":A1" : L":A0")
            + (tp.isConnected ? L":C1;" : L":C0;");
    }
    auto kvmCfg = Config::LoadSoftKvmConfig();
    sig += std::wstring(L"|RL:") + (m_snapshot.canRelayPullBackToLocal ? L"1" : L"0")
        + L"|CB:" + (Config::ClipboardSyncEnabled() ? L"1:" : L"0:")
        + Config::DefaultPasteDirectory()
        + L"|KVM:" + (kvmCfg.enabled ? L"1:" : L"0:")
        + std::to_wstring(kvmCfg.toggleModMask) + L":"
        + std::to_wstring(kvmCfg.toggleVk) + L":"
        + (kvmCfg.swapCmdCtrl ? L"1:" : L"0:")
        + (kvmCfg.followFocusOnInputSwitch ? L"1:" : L"0:")
        + (m_recordingKvmTrigger ? L"R1:" : L"R0:")
        + m_kvmTriggerHint + L":"
        + (m_snapshot.kvmProcessElevated ? L"E1:" : L"E0:")
        + (m_snapshot.kvmElevatedTaskInstalled ? L"T1" : L"T0")
        + L":HZ" + std::to_wstring(m_snapshot.kvmPollingRateHz)
        + L"|SVC:"
        + (m_snapshot.kvmInputServiceInstalled ? L"I1:" : L"I0:")
        + (m_snapshot.kvmInputServiceRunning ? L"R1:" : L"R0:")
        + (m_snapshot.kvmInputServiceConnected ? L"C1:" : L"C0:")
        + (m_snapshot.kvmInputServiceUiAccess ? L"U1:" : L"U0:")
        + std::to_wstring(m_snapshot.kvmInputServiceUpdateState) + L":"
        + (m_snapshot.kvmInputServiceBusy ? L"B1:" : L"B0:")
        + (m_snapshot.kvmUipiBlockedHint ? L"H1" : L"H0")
        + L"|CAL:" + (m_snapshot.screenCalibrationActive ? L"1:" : L"0:")
        + (m_snapshot.screenCalibrationIsInitiator ? L"1" : L"0");
    return sig;
}

void SettingsWindow::SyncCanvasDisplaysFromSnapshot()
{
    if (m_canvasDirty || m_canvasDragging)
    {
        return;
    }

    int count = std::clamp(m_snapshot.unifiedDisplayCount, 0, TrayProtocol::MaxUnifiedDisplays);
    if (count > 0)
    {
        m_canvasDisplays.clear();
        m_canvasDisplays.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            m_canvasDisplays.push_back(m_snapshot.unifiedDisplays[i]);
        }
        m_canvasLoadedUpdatedAtMs = m_snapshot.unifiedLayoutUpdatedAtMs;
        return;
    }

    // 托盘尚未推送多屏快照时的安全本地回退：仅展示本机活跃物理屏
    m_canvasDisplays.clear();
    double curX = 0.0;
    for (auto const& disp : m_physicalDisplays)
    {
        if (static_cast<int>(m_canvasDisplays.size()) >= TrayProtocol::MaxUnifiedDisplays) break;
        TrayProtocol::UnifiedDisplayItem item{};
        std::string hostId = m_snapshot.peerLocalHostId[0] != '\0'
            ? std::string(m_snapshot.peerLocalHostId)
            : std::string("local-win");
        size_t hn = std::min(hostId.size(), std::size(item.hostId) - 1);
        std::memcpy(item.hostId, hostId.data(), hn);
        std::memcpy(item.hostOs, "windows", 7);
        std::wstring localHostName = m_snapshot.peerLocalHostName[0] != L'\0'
            ? std::wstring(m_snapshot.peerLocalHostName)
            : Util::Utf8ToWide(Config::LocalComputerNameUtf8());
        size_t hnn = std::min(localHostName.size(), std::size(item.hostName) - 1);
        std::memcpy(item.hostName, localHostName.data(), hnn * sizeof(wchar_t));
        item.hostName[hnn] = L'\0';
        std::string keyUtf8 = Util::WideToUtf8(disp.stableKey);
        size_t kn = std::min(keyUtf8.size(), std::size(item.displayKey) - 1);
        std::memcpy(item.displayKey, keyUtf8.data(), kn);
        std::wstring title = disp.friendlyName.empty() ? disp.gdiDeviceName : disp.friendlyName;
        size_t tn = std::min(title.size(), std::size(item.title) - 1);
        std::memcpy(item.title, title.data(), tn * sizeof(wchar_t));
        item.isBuiltin = disp.isBuiltin;
        item.isPrimary = disp.isPrimary;
        item.isLocal = true;
        item.rotationDegrees = SystemDisplay::NormalizeRotation(disp.rotationDegrees);
        auto [ow, oh] = disp.EffectiveOrientedSizeMm();
        item.widthMm = ow;
        item.heightMm = oh;
        item.logicalW = static_cast<double>(std::max(1, disp.bounds.Width()));
        item.logicalH = static_cast<double>(std::max(1, disp.bounds.Height()));
        item.xMm = curX;
        item.yMm = 0.0;
        curX += ow;
        m_canvasDisplays.push_back(item);
    }
}

void SettingsWindow::RebuildSynergyPane()
{
    if (!m_synergyStack) return;
    m_lastSynergySig = BuildSynergySignature();
    m_synergyStack.Children().Clear();
    m_peerManualIpField = nullptr;
    m_defaultPasteDirText = nullptr;

    // ------------------------------------------------------------------------
    // 卡片 1：连接状态 / 首次来连信任确认 / 附近设备（Apple 极简风）
    // ------------------------------------------------------------------------
    StackPanel connCardBody;
    connCardBody.Spacing(12.0);

    // 首次来连信任确认横幅（置顶展示："<HostName> (macOS / Windows) 请求连接" -> [拒绝] [允许]）
    if (m_snapshot.hasPendingTrust)
    {
        Grid trustRow;
        trustRow.ColumnSpacing(10.0);
        ColumnDefinition tc0; tc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition tc1; tc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        trustRow.ColumnDefinitions().Append(tc0);
        trustRow.ColumnDefinitions().Append(tc1);

        std::wstring reqName = m_snapshot.pendingTrustHostName[0] != L'\0'
            ? std::wstring(m_snapshot.pendingTrustHostName)
            : Util::Utf8ToWide(m_snapshot.pendingTrustIp);
        std::wstring reqOs = (std::string(m_snapshot.pendingTrustOs) == "macos") ? L"macOS" : L"Windows";

        TextBlock trustPrompt;
        trustPrompt.Text(hstring(reqName + L" (" + reqOs + L") 请求连接"));
        trustPrompt.FontSize(13.5);
        trustPrompt.FontWeight(FontWeights::SemiBold());
        trustPrompt.Foreground(Ui::Brush(m_palette.Ink));
        trustPrompt.VerticalAlignment(VerticalAlignment::Center);
        trustPrompt.TextWrapping(TextWrapping::Wrap);
        Grid::SetColumn(trustPrompt, 0);
        trustRow.Children().Append(trustPrompt);

        StackPanel trustBtns;
        trustBtns.Orientation(Orientation::Horizontal);
        trustBtns.Spacing(8.0);
        trustBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"拒绝",
            m_palette,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::PeerRespondTrust, 0);
            },
            /*prominent=*/false,
            30.0));
        trustBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"允许",
            m_palette,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::PeerRespondTrust, 1);
            },
            /*prominent=*/true,
            30.0));
        Grid::SetColumn(trustBtns, 1);
        trustRow.Children().Append(trustBtns);

        connCardBody.Children().Append(
            LiquidGlass::CreateAirInnerTile(trustRow, m_palette, Ui::kInnerTileRadius, 12.0, true, false));
    }

    if (m_snapshot.peerPaired)
    {
        // 已配对 / 已连接行：设备图标井 + 两行信息（主机名 + OS 标签 / 连接介质 + 双端 IP）+ [状态] [切回本机] [断开]
        Grid pairedRow;
        pairedRow.ColumnSpacing(12.0);
        ColumnDefinition pc0; pc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition pc1; pc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        pairedRow.ColumnDefinitions().Append(pc0);
        pairedRow.ColumnDefinitions().Append(pc1);

        StackPanel leftInfo;
        leftInfo.Orientation(Orientation::Horizontal);
        leftInfo.Spacing(12.0);
        leftInfo.VerticalAlignment(VerticalAlignment::Center);

        bool const peerIsMac = (std::string(m_snapshot.peerOs) == "macos");
        auto devWell = LiquidGlass::CreateDesktopSilhouetteWell(
            peerIsMac, m_palette, 38.0, 24.0, 11.0, false);
        leftInfo.Children().Append(devWell);

        StackPanel infoStack;
        infoStack.Orientation(Orientation::Vertical);
        infoStack.Spacing(4.0);
        infoStack.VerticalAlignment(VerticalAlignment::Center);

        // 第一行：主机名 + OS 标签
        StackPanel titleRow;
        titleRow.Orientation(Orientation::Horizontal);
        titleRow.Spacing(8.0);

        std::wstring peerName = m_snapshot.peerHostName[0] != L'\0'
            ? std::wstring(m_snapshot.peerHostName)
            : L"协同主机";
        TextBlock nameTxt;
        nameTxt.Text(hstring(peerName));
        nameTxt.FontSize(14.5);
        nameTxt.FontWeight(FontWeights::SemiBold());
        nameTxt.Foreground(Ui::Brush(m_palette.Ink));
        nameTxt.VerticalAlignment(VerticalAlignment::Center);
        titleRow.Children().Append(nameTxt);

        std::wstring peerOsLabel = peerIsMac ? L"macOS" : L"Windows";
        titleRow.Children().Append(CreateCompactTagPill(peerOsLabel, m_palette));
        infoStack.Children().Append(titleRow);

        bool online = m_snapshot.peerControlConnected;

        // 第二行（仅已连接且有介质 / IP 信息时）：介质图标 + "<介质文案> · 对端 <IP> · 本机 <IP>"
        // 紧凑展示地址（剥离 ::ffff: / %scope，长 IPv6 缩略为 fe80::...xxxx），保证副标题单行不撑破卡片
        std::wstring const remoteIpW = Util::Utf8ToWide(
            LanScanner::FormatCompactDisplayAddress(m_snapshot.peerActiveIp));
        std::wstring const localIpW = Util::Utf8ToWide(
            LanScanner::FormatCompactDisplayAddress(m_snapshot.peerLocalIp));
        if (online && (!remoteIpW.empty() || !localIpW.empty()))
        {
            auto const label = DescribePeerTransport(
                m_snapshot.peerLocalTransport,
                m_snapshot.peerRemoteTransport,
                m_snapshot.peerIsLinkLocal || m_snapshot.peerRemoteIsLinkLocal);
            std::wstring mediumLine = label.text;
            std::wstring mediumTooltip = label.text;
            if (m_snapshot.kvmPollingRateHz > 0)
            {
                std::wstring const hzStr = std::to_wstring(m_snapshot.kvmPollingRateHz);
                mediumLine += L" \u00B7 " + hzStr + L" Hz";
                mediumTooltip += L" \u00B7 鼠标回报率 " + hzStr + L" Hz";
            }
            if (!remoteIpW.empty())
            {
                mediumLine += L" \u00B7 对端 " + remoteIpW;
                mediumTooltip += L" \u00B7 对端 " + remoteIpW;
            }
            if (!localIpW.empty())
            {
                mediumLine += L" \u00B7 本机 " + localIpW;
                mediumTooltip += L" \u00B7 本机 " + localIpW;
            }

            StackPanel mediumRow;
            mediumRow.Orientation(Orientation::Horizontal);
            mediumRow.Spacing(6.0);

            FontIcon mediumIcon;
            mediumIcon.FontFamily(LiquidGlass::IconFontFamily());
            mediumIcon.Glyph(label.glyph);
            mediumIcon.FontSize(11.5);
            mediumIcon.Foreground(Ui::Brush(m_palette.Titanium));
            mediumIcon.VerticalAlignment(VerticalAlignment::Center);
            mediumRow.Children().Append(mediumIcon);

            TextBlock mediumTxt;
            mediumTxt.Text(hstring(mediumLine));
            mediumTxt.FontSize(12.0);
            mediumTxt.FontWeight(FontWeights::Medium());
            mediumTxt.Foreground(Ui::Brush(m_palette.Titanium));
            mediumTxt.VerticalAlignment(VerticalAlignment::Center);
            mediumTxt.MaxLines(1);
            mediumTxt.MaxWidth(440.0);
            mediumTxt.TextTrimming(TextTrimming::CharacterEllipsis);
            LiquidGlass::SetTabularDigits(mediumTxt);
            ToolTipService::SetToolTip(mediumTxt, box_value(hstring(mediumTooltip)));
            mediumRow.Children().Append(mediumTxt);
            infoStack.Children().Append(mediumRow);
        }

        leftInfo.Children().Append(infoStack);
        Grid::SetColumn(leftInfo, 0);
        pairedRow.Children().Append(leftInfo);

        // 右侧操作区：状态胶囊 + [切回本机] + [断开]
        std::wstring statusText = L"离线";
        if (online) statusText = L"已连接";
        else if (m_snapshot.peerStatus == TrayProtocol::PeerLinkStatus::Connecting) statusText = L"连接中";

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(8.0);
        actions.VerticalAlignment(VerticalAlignment::Center);
        actions.Children().Append(LiquidGlass::CreateStatusPill(statusText, online, m_palette, false));
        if (m_snapshot.canRelayPullBackToLocal)
        {
            actions.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                L"切回本机",
                m_palette,
                [this] {
                    if (OnCommand) OnCommand(TrayProtocol::Command::PeerDdcRelayBack, -1);
                },
                /*prominent=*/true,
                30.0));
        }
        actions.Children().Append(LiquidGlass::CreateInkCapsuleButton(
            L"断开",
            m_palette,
            [this] {
                m_canvasDirty = false;
                if (OnCommand) OnCommand(TrayProtocol::Command::PeerUnpair, 0);
            },
            /*prominent=*/false,
            30.0));
        Grid::SetColumn(actions, 1);
        pairedRow.Children().Append(actions);
        connCardBody.Children().Append(pairedRow);
    }
    else
    {
        // 未连接：标题「附近设备」+ [扫描] 胶囊按钮
        Grid nearbyHeader;
        ColumnDefinition nh0; nh0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition nh1; nh1.Width(GridLength{ 0.0, GridUnitType::Auto });
        nearbyHeader.ColumnDefinitions().Append(nh0);
        nearbyHeader.ColumnDefinitions().Append(nh1);

        TextBlock nearbyTitle;
        nearbyTitle.Text(L"附近设备");
        nearbyTitle.FontSize(15.0);
        nearbyTitle.FontWeight(FontWeights::SemiBold());
        nearbyTitle.Foreground(Ui::Brush(m_palette.Ink));
        nearbyTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(nearbyTitle, 0);
        nearbyHeader.Children().Append(nearbyTitle);

        auto scanBtn = LiquidGlass::CreateInkCapsuleButton(
            m_snapshot.peerIsScanning ? L"扫描中…" : L"扫描",
            m_palette,
            [this] {
                if (OnCommand) OnCommand(TrayProtocol::Command::PeerScanNow, 0);
            },
            /*prominent=*/false,
            30.0);
        Grid::SetColumn(scanBtn, 1);
        nearbyHeader.Children().Append(scanBtn);
        connCardBody.Children().Append(nearbyHeader);

        int discCount = std::clamp(m_snapshot.peerDiscoveredCount, 0, TrayProtocol::MaxPeerDiscoveredHosts);
        if (discCount == 0)
        {
            TextBlock emptyTxt;
            emptyTxt.Text(m_snapshot.peerIsScanning ? L"正在搜索附近设备…" : L"未发现附近设备");
            emptyTxt.FontSize(12.5);
            emptyTxt.Foreground(Ui::Brush(m_palette.Titanium));
            connCardBody.Children().Append(emptyTxt);
        }
        else
        {
            StackPanel hostList;
            hostList.Spacing(6.0);
            for (int i = 0; i < discCount; ++i)
            {
                auto const& host = m_snapshot.peerDiscovered[i];
                Grid row;
                row.ColumnSpacing(10.0);
                ColumnDefinition rc0; rc0.Width(GridLength{ 1.0, GridUnitType::Star });
                ColumnDefinition rc1; rc1.Width(GridLength{ 0.0, GridUnitType::Auto });
                row.ColumnDefinitions().Append(rc0);
                row.ColumnDefinitions().Append(rc1);

                StackPanel left;
                left.Orientation(Orientation::Horizontal);
                left.Spacing(10.0);
                left.VerticalAlignment(VerticalAlignment::Center);

                bool isMac = (std::string(host.os) == "macos");
                auto hostWell = LiquidGlass::CreateDesktopSilhouetteWell(
                    isMac, m_palette, 32.0, 20.0, 9.0, true);
                left.Children().Append(hostWell);

                std::wstring hName = host.hostName[0] != L'\0'
                    ? std::wstring(host.hostName)
                    : Util::Utf8ToWide(host.ip);
                TextBlock nameT;
                nameT.Text(hstring(hName));
                nameT.FontSize(13.5);
                nameT.FontWeight(FontWeights::SemiBold());
                nameT.Foreground(Ui::Brush(m_palette.Ink));
                nameT.VerticalAlignment(VerticalAlignment::Center);
                left.Children().Append(nameT);

                left.Children().Append(CreateCompactTagPill(isMac ? L"macOS" : L"Windows", m_palette));
                if (host.ip[0] != '\0')
                {
                    TextBlock ipT;
                    ipT.Text(hstring(Util::Utf8ToWide(LanScanner::FormatCompactDisplayAddress(host.ip))));
                    ipT.FontFamily(MonospaceFontFamily());
                    ipT.FontSize(12.0);
                    ipT.Foreground(Ui::Brush(m_palette.Titanium));
                    ipT.VerticalAlignment(VerticalAlignment::Center);
                    ipT.MaxLines(1);
                    ipT.TextTrimming(TextTrimming::CharacterEllipsis);
                    LiquidGlass::SetTabularDigits(ipT);
                    left.Children().Append(ipT);
                }
                Grid::SetColumn(left, 0);
                row.Children().Append(left);

                auto connectBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"连接",
                    m_palette,
                    [this, i] {
                        if (OnCommand) OnCommand(TrayProtocol::Command::PeerConnectDiscovered, i);
                    },
                    /*prominent=*/true,
                    28.0);
                Grid::SetColumn(connectBtn, 1);
                row.Children().Append(connectBtn);

                hostList.Children().Append(
                    LiquidGlass::CreateAirInnerTile(row, m_palette, Ui::kInnerTileRadius, 10.0, false, false));
            }
            connCardBody.Children().Append(hostList);
        }

        // 折叠式「手动输入 IP」入口（默认收起，保持页面克制留白）
        Border disclosureLink;
        disclosureLink.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        disclosureLink.HorizontalAlignment(HorizontalAlignment::Left);
        disclosureLink.Padding(Thickness{ 2.0, 2.0, 6.0, 2.0 });
        TextBlock discTxt;
        discTxt.Text(m_manualIpExpanded ? L"收起手动输入 IP" : L"手动输入 IP");
        discTxt.FontSize(12.0);
        discTxt.Foreground(Ui::Brush(m_palette.Titanium));
        disclosureLink.Child(discTxt);
        disclosureLink.PointerPressed([this](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const&) {
            m_manualIpExpanded = !m_manualIpExpanded;
            m_lastSynergySig.clear();
            RebuildSynergyPane();
        });
        connCardBody.Children().Append(disclosureLink);

        if (m_manualIpExpanded)
        {
            Grid manualRow;
            manualRow.ColumnSpacing(8.0);
            ColumnDefinition mc0; mc0.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition mc1; mc1.Width(GridLength{ 0.0, GridUnitType::Auto });
            manualRow.ColumnDefinitions().Append(mc0);
            manualRow.ColumnDefinitions().Append(mc1);

            m_peerManualIpField = TextBox();
            m_peerManualIpField.PlaceholderText(L"输入对端 IPv4 / IPv6 地址");
            StyleAirTextBox(m_peerManualIpField, m_palette, true);
            Grid::SetColumn(m_peerManualIpField, 0);
            manualRow.Children().Append(m_peerManualIpField);

            auto manualConnectBtn = LiquidGlass::CreateInkCapsuleButton(
                L"连接",
                m_palette,
                [this] {
                    if (!m_peerManualIpField) return;
                    std::wstring trimmed = Util::Trim(std::wstring(m_peerManualIpField.Text()));
                    // 兼容粘贴 "[fe80::1%12]" 形式的 IPv6 字面量
                    if (trimmed.size() >= 2 && trimmed.front() == L'[' && trimmed.back() == L']')
                    {
                        trimmed = trimmed.substr(1, trimmed.size() - 2);
                    }
                    std::string ipUtf8 = Util::WideToUtf8(trimmed);
                    if (ipUtf8.empty() || !OnConnectPeerIp)
                    {
                        return;
                    }
                    // 校验放宽为合法 IPv4 或 IPv6（可带 %scope，如有线直连 fe80::...%12）
                    if (!LanScanner::IsValidHostAddress(ipUtf8))
                    {
                        m_peerManualIpField.Text(L"");
                        m_peerManualIpField.PlaceholderText(L"地址无效：请输入 IPv4 或 IPv6 地址");
                        return;
                    }
                    OnConnectPeerIp(ipUtf8);
                },
                /*prominent=*/true,
                32.0);
            Grid::SetColumn(manualConnectBtn, 1);
            manualRow.Children().Append(manualConnectBtn);
            connCardBody.Children().Append(manualRow);
        }
    }

    if (m_snapshot.peerErrorMessage[0] != L'\0')
    {
        TextBlock errTxt;
        errTxt.Text(hstring(m_snapshot.peerErrorMessage));
        errTxt.FontSize(12.0);
        errTxt.Foreground(Ui::Brush(m_palette.Ember));
        connCardBody.Children().Append(errTxt);
    }

    // 多信任设备列表：已连接时自动过滤当前已连设备，无其他设备则隐藏整个区块；未连接时展示全部已信任设备
    int const trustedCount = std::clamp(m_snapshot.trustedPeerCount, 0, TrayProtocol::MaxTrustedPeers);
    bool const peerIsConnected =
        (m_snapshot.peerStatus == TrayProtocol::PeerLinkStatus::Connected) || m_snapshot.peerControlConnected;
    std::string const activePeerId(m_snapshot.peerHostId);

    std::vector<int> visibleTrustedIndices;
    visibleTrustedIndices.reserve(static_cast<size_t>(trustedCount));
    for (int i = 0; i < trustedCount; ++i)
    {
        auto const& tp = m_snapshot.trustedPeers[i];
        if (peerIsConnected)
        {
            bool const matchesCurrentPeer =
                tp.isConnected ||
                tp.isActive ||
                (!activePeerId.empty() && std::string(tp.hostId) == activePeerId);
            if (matchesCurrentPeer)
            {
                continue;
            }
        }
        visibleTrustedIndices.push_back(i);
    }

    if (!visibleTrustedIndices.empty())
    {
        connCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        TextBlock slotsTitle;
        std::wstring const titlePrefix = peerIsConnected ? L"其他已信任设备（" : L"已信任设备（";
        slotsTitle.Text(hstring(titlePrefix + std::to_wstring(visibleTrustedIndices.size()) + L"）"));
        slotsTitle.FontSize(13.0);
        slotsTitle.FontWeight(FontWeights::SemiBold());
        slotsTitle.Foreground(Ui::Brush(m_palette.Titanium));
        connCardBody.Children().Append(slotsTitle);

        StackPanel slotList;
        slotList.Spacing(6.0);
        for (int i : visibleTrustedIndices)
        {
            auto const& tp = m_snapshot.trustedPeers[i];
            Grid sRow;
            sRow.ColumnSpacing(10.0);
            ColumnDefinition sc0; sc0.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition sc1; sc1.Width(GridLength{ 0.0, GridUnitType::Auto });
            sRow.ColumnDefinitions().Append(sc0);
            sRow.ColumnDefinitions().Append(sc1);

            StackPanel left;
            left.Orientation(Orientation::Horizontal);
            left.Spacing(8.0);
            left.VerticalAlignment(VerticalAlignment::Center);

            bool tpIsMac = (std::string(tp.os) == "macos");
            left.Children().Append(LiquidGlass::CreateDesktopSilhouetteWell(
                tpIsMac, m_palette, 28.0, 18.0, 8.0, true));

            std::wstring tpName = tp.hostName[0] != L'\0'
                ? std::wstring(tp.hostName)
                : Util::Utf8ToWide(tp.hostId);
            TextBlock nameT;
            nameT.Text(hstring(tpName));
            nameT.FontSize(13.0);
            nameT.FontWeight(FontWeights::SemiBold());
            nameT.Foreground(Ui::Brush(m_palette.Ink));
            nameT.VerticalAlignment(VerticalAlignment::Center);
            left.Children().Append(nameT);

            left.Children().Append(CreateCompactTagPill(tpIsMac ? L"macOS" : L"Windows", m_palette));
            if (tp.lastIp[0] != '\0')
            {
                TextBlock ipT;
                ipT.Text(hstring(Util::Utf8ToWide(LanScanner::FormatCompactDisplayAddress(tp.lastIp))));
                ipT.FontFamily(MonospaceFontFamily());
                ipT.FontSize(11.5);
                ipT.Foreground(Ui::Brush(m_palette.Titanium));
                ipT.VerticalAlignment(VerticalAlignment::Center);
                LiquidGlass::SetTabularDigits(ipT);
                left.Children().Append(ipT);
            }
            Grid::SetColumn(left, 0);
            sRow.Children().Append(left);

            StackPanel rightBtns;
            rightBtns.Orientation(Orientation::Horizontal);
            rightBtns.Spacing(6.0);
            rightBtns.VerticalAlignment(VerticalAlignment::Center);

            if (tp.isActive)
            {
                rightBtns.Children().Append(LiquidGlass::CreateStatusPill(
                    tp.isConnected ? L"当前已连" : L"当前槽位",
                    tp.isConnected,
                    m_palette,
                    false));
            }
            else
            {
                rightBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                    L"切换连接",
                    m_palette,
                    [this, i] {
                        if (OnCommand) OnCommand(TrayProtocol::Command::PeerSwitchTrustedSlot, i);
                    },
                    /*prominent=*/true,
                    26.0));
            }

            rightBtns.Children().Append(LiquidGlass::CreateInkCapsuleButton(
                L"移除",
                m_palette,
                [this, i] {
                    if (OnCommand) OnCommand(TrayProtocol::Command::PeerRemoveTrustedSlot, i);
                },
                /*prominent=*/false,
                26.0));

            Grid::SetColumn(rightBtns, 1);
            sRow.Children().Append(rightBtns);

            slotList.Children().Append(LiquidGlass::CreateAirInnerTile(
                sRow, m_palette, Ui::kInnerTileRadius, 8.0, tp.isActive, false));
        }
        connCardBody.Children().Append(slotList);
    }

    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(connCardBody, m_palette));

    // ------------------------------------------------------------------------
    // 卡片 2：屏幕排列与防火墙协同端口（Apple 极简风）
    // ------------------------------------------------------------------------
    {
        StackPanel netCardBody;
        netCardBody.Spacing(10.0);

        // 2.1 屏幕排列与物理校准（单行快捷入口）
        Grid arrangeLinkRow;
        arrangeLinkRow.ColumnSpacing(10.0);
        ColumnDefinition al0; al0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition al1; al1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition al2; al2.Width(GridLength{ 0.0, GridUnitType::Auto });
        arrangeLinkRow.ColumnDefinitions().Append(al0);
        arrangeLinkRow.ColumnDefinitions().Append(al1);
        arrangeLinkRow.ColumnDefinitions().Append(al2);

        auto arrangeIcon = LiquidGlass::CreateAirIconWell(L"\uE7F4", m_palette, 28.0, 13.0, 8.0);
        arrangeIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(arrangeIcon, 0);
        arrangeLinkRow.Children().Append(arrangeIcon);

        TextBlock alTitle;
        alTitle.Text(L"屏幕排列与物理校准");
        alTitle.FontSize(13.5);
        alTitle.FontWeight(FontWeights::Medium());
        alTitle.Foreground(Ui::Brush(m_palette.Ink));
        alTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(alTitle, 1);
        arrangeLinkRow.Children().Append(alTitle);

        auto goArrangeBtn = LiquidGlass::CreateInkCapsuleButton(
            L"前往排列",
            m_palette,
            [this] { SwitchPane(Pane::Monitors); },
            false,
            28.0);
        goArrangeBtn.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(goArrangeBtn, 2);
        arrangeLinkRow.Children().Append(goArrangeBtn);
        netCardBody.Children().Append(arrangeLinkRow);

        // 2.2 链路诊断异常告警（仅在实际存在混合介质或无线高延迟异常时紧凑展示 1 行）
        if (m_snapshot.peerControlConnected)
        {
            bool const mixedTransport =
                (m_snapshot.peerLocalTransport == TrayProtocol::PeerTransportKind::Wired &&
                 m_snapshot.peerRemoteTransport == TrayProtocol::PeerTransportKind::Wifi) ||
                (m_snapshot.peerLocalTransport == TrayProtocol::PeerTransportKind::Wifi &&
                 m_snapshot.peerRemoteTransport == TrayProtocol::PeerTransportKind::Wired);
            bool const highLatency = (m_snapshot.peerRttMs >= 20);
            if (mixedTransport || highLatency)
            {
                StackPanel warnRow;
                warnRow.Orientation(Orientation::Horizontal);
                warnRow.Spacing(8.0);
                warnRow.VerticalAlignment(VerticalAlignment::Center);

                FontIcon warnIcon;
                warnIcon.FontFamily(LiquidGlass::IconFontFamily());
                warnIcon.Glyph(L"\uE7BA");
                warnIcon.FontSize(12.5);
                warnIcon.Foreground(Ui::Brush(m_palette.Ember));
                warnIcon.VerticalAlignment(VerticalAlignment::Center);
                warnRow.Children().Append(warnIcon);

                std::wstring warnMsg = highLatency
                    ? (L"当前链路延迟较高（" + std::to_wstring(m_snapshot.peerRttMs) + L" ms），建议双端有线直连")
                    : L"当前为有线/无线混合链路，双端有线直连可降低延迟";
                TextBlock warnTxt;
                warnTxt.Text(hstring(warnMsg));
                warnTxt.FontSize(12.0);
                warnTxt.FontWeight(FontWeights::Medium());
                warnTxt.Foreground(Ui::Brush(m_palette.Ink));
                warnTxt.MaxLines(1);
                warnTxt.TextTrimming(TextTrimming::CharacterEllipsis);
                warnTxt.VerticalAlignment(VerticalAlignment::Center);
                warnRow.Children().Append(warnTxt);

                netCardBody.Children().Append(LiquidGlass::CreateAirInnerTile(
                    warnRow, m_palette, Ui::kInnerTileRadius, 8.0, false, false));
            }
        }

        netCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

        // 2.3 防火墙协同端口（单行状态胶囊 / 一键放行）
        Grid fwRow;
        fwRow.ColumnSpacing(10.0);
        ColumnDefinition fc0; fc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition fc1; fc1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition fc2; fc2.Width(GridLength{ 0.0, GridUnitType::Auto });
        fwRow.ColumnDefinitions().Append(fc0);
        fwRow.ColumnDefinitions().Append(fc1);
        fwRow.ColumnDefinitions().Append(fc2);

        auto fwIcon = LiquidGlass::CreateAirIconWell(L"\uE83D", m_palette, 28.0, 13.0, 8.0);
        fwIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(fwIcon, 0);
        fwRow.Children().Append(fwIcon);

        TextBlock fwTitle;
        fwTitle.Text(L"防火墙协同端口");
        fwTitle.FontSize(13.5);
        fwTitle.FontWeight(FontWeights::Medium());
        fwTitle.Foreground(Ui::Brush(m_palette.Ink));
        fwTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(fwTitle, 1);
        fwRow.Children().Append(fwTitle);

        if (m_snapshot.kvmFirewallBusy)
        {
            auto busyPill = LiquidGlass::CreateStatusPill(L"处理中…", false, m_palette, false);
            busyPill.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(busyPill, 2);
            fwRow.Children().Append(busyPill);
        }
        else if (m_snapshot.kvmFirewallAllowed)
        {
            auto okPill = LiquidGlass::CreateStatusPill(L"已放行", true, m_palette, false);
            okPill.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(okPill, 2);
            fwRow.Children().Append(okPill);
        }
        else
        {
            auto fwBtn = LiquidGlass::CreateInkCapsuleButton(
                L"一键放行",
                m_palette,
                [this] {
                    if (OnCommand) OnCommand(TrayProtocol::Command::AllowFirewallRules, 0);
                },
                false,
                28.0);
            fwBtn.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(fwBtn, 2);
            fwRow.Children().Append(fwBtn);
        }
        netCardBody.Children().Append(fwRow);

        m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(netCardBody, m_palette));
    }

    // ------------------------------------------------------------------------
    // 卡片 3：键鼠共用、剪贴板共用与文件拖拽控制
    // ------------------------------------------------------------------------
    auto kvmCfg = Config::LoadSoftKvmConfig();
    StackPanel ctrlCardBody;
    ctrlCardBody.Spacing(12.0);

    auto makeSimpleToggleRow = [&](std::wstring const& title,
                                   LiquidGlass::InkToggle& toggleSlot,
                                   bool initialOn,
                                   std::function<void(bool)> onChanged) {
        Grid row;
        row.ColumnSpacing(12.0);
        ColumnDefinition c0; c0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition c1; c1.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(c0);
        row.ColumnDefinitions().Append(c1);

        TextBlock t;
        t.Text(hstring(title));
        t.FontSize(13.5);
        t.FontWeight(FontWeights::Medium());
        t.Foreground(Ui::Brush(m_palette.Ink));
        t.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(t, 0);
        row.Children().Append(t);

        toggleSlot = LiquidGlass::InkToggle(m_palette, initialOn, false);
        toggleSlot.SetAccessibleName(title);
        toggleSlot.OnToggled(std::move(onChanged));
        auto root = toggleSlot.Root();
        Grid::SetColumn(root, 1);
        row.Children().Append(root);
        return row;
    };

    // 穿越快捷键（Symmetric KVM v2 对等常驻：可点击录制自定义组合 + 一键恢复默认 Ctrl + Alt + K）
    auto makeStaticSpecRow = [&](wchar_t const* rowTitle, wchar_t const* specText) {
        Grid row;
        row.ColumnSpacing(12.0);
        ColumnDefinition rc0; rc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition rc1; rc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(rc0);
        row.ColumnDefinitions().Append(rc1);

        TextBlock titleLbl;
        titleLbl.Text(rowTitle);
        titleLbl.FontSize(13.5);
        titleLbl.FontWeight(FontWeights::Medium());
        titleLbl.Foreground(Ui::Brush(m_palette.Ink));
        titleLbl.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(titleLbl, 0);
        row.Children().Append(titleLbl);

        Border badge;
        badge.Background(Ui::Brush(m_palette.Tile));
        badge.BorderBrush(Ui::Brush(m_palette.Hairline));
        badge.BorderThickness(ThicknessHelper::FromUniformLength(1.0));
        badge.CornerRadius(CornerRadiusHelper::FromUniformRadius(13.0));
        badge.Padding(Thickness{ 11.0, 4.0, 11.0, 4.0 });
        badge.VerticalAlignment(VerticalAlignment::Center);

        TextBlock specLbl;
        specLbl.Text(specText);
        specLbl.FontSize(12.5);
        specLbl.FontWeight(FontWeights::Medium());
        specLbl.Foreground(Ui::Brush(m_palette.Titanium));
        badge.Child(specLbl);

        Grid::SetColumn(badge, 1);
        row.Children().Append(badge);
        return row;
    };

    {
        StackPanel triggerBlock;
        triggerBlock.Spacing(6.0);

        Grid triggerRow;
        triggerRow.ColumnSpacing(12.0);
        ColumnDefinition tc0; tc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition tc1; tc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        triggerRow.ColumnDefinitions().Append(tc0);
        triggerRow.ColumnDefinitions().Append(tc1);

        StackPanel titleCol;
        titleCol.Spacing(2.0);
        titleCol.VerticalAlignment(VerticalAlignment::Center);

        TextBlock trigTitle;
        trigTitle.Text(L"光标锁定快捷键");
        trigTitle.FontSize(13.5);
        trigTitle.FontWeight(FontWeights::Medium());
        trigTitle.Foreground(Ui::Brush(m_palette.Ink));
        titleCol.Children().Append(trigTitle);

        TextBlock trigSub;
        trigSub.Text(L"锁定当前屏幕或解锁跨屏；紧急收回后可按此恢复");
        trigSub.FontSize(11.5);
        trigSub.Foreground(Ui::Brush(m_palette.Titanium));
        titleCol.Children().Append(trigSub);

        Grid::SetColumn(titleCol, 0);
        triggerRow.Children().Append(titleCol);

        StackPanel rightControls;
        rightControls.Orientation(Orientation::Horizontal);
        rightControls.Spacing(8.0);
        rightControls.VerticalAlignment(VerticalAlignment::Center);

        bool const isCustomShortcut = (kvmCfg.toggleModMask != SoftKvm::kDefaultToggleModMask)
            || (kvmCfg.toggleVk != SoftKvm::kDefaultToggleVk);
        std::wstring const shortcutLabel = m_recordingKvmTrigger
            ? L"请按下组合键…"
            : Util::Utf8ToWide(SoftKvm::FormatToggleHotkeyUtf8(kvmCfg));

        Border recPill;
        recPill.MinWidth(116.0);
        recPill.Height(28.0);
        recPill.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
        recPill.CornerRadius(CornerRadiusHelper::FromUniformRadius(14.0));
        recPill.Background(Ui::Brush(m_recordingKvmTrigger ? m_palette.InkCapsuleFill : m_palette.Tile));
        recPill.BorderBrush(Ui::Brush(m_recordingKvmTrigger ? m_palette.InkCapsuleFill : m_palette.Hairline));
        recPill.BorderThickness(ThicknessHelper::FromUniformLength(1.0));
        recPill.VerticalAlignment(VerticalAlignment::Center);
        ToolTipService::SetToolTip(recPill, box_value(L"点击录制自定义跨屏锁定快捷键（按 Esc 取消）"));

        TextBlock recText;
        recText.Text(shortcutLabel);
        recText.FontSize(12.5);
        recText.FontWeight(FontWeights::Medium());
        recText.Foreground(Ui::Brush(m_recordingKvmTrigger ? m_palette.InkCapsuleText : m_palette.Ink));
        recText.HorizontalAlignment(HorizontalAlignment::Center);
        recText.VerticalAlignment(VerticalAlignment::Center);
        recText.IsHitTestVisible(false);
        recPill.Child(recText);

        recPill.Tapped([this](auto const&, TappedRoutedEventArgs const& args) {
            args.Handled(true);
            if (m_recordingKvmTrigger)
            {
                CancelKvmTriggerRecording();
            }
            else
            {
                StartKvmTriggerRecording();
            }
        });
        rightControls.Children().Append(recPill);

        if (isCustomShortcut && !m_recordingKvmTrigger)
        {
            Border resetPill;
            resetPill.Height(28.0);
            resetPill.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
            resetPill.CornerRadius(CornerRadiusHelper::FromUniformRadius(14.0));
            resetPill.Background(Ui::Brush(m_palette.Surface));
            resetPill.BorderBrush(Ui::Brush(m_palette.Hairline));
            resetPill.BorderThickness(ThicknessHelper::FromUniformLength(1.0));
            resetPill.VerticalAlignment(VerticalAlignment::Center);
            ToolTipService::SetToolTip(resetPill, box_value(L"恢复默认快捷键 Ctrl + Alt + K"));

            TextBlock resetText;
            resetText.Text(L"恢复默认");
            resetText.FontSize(12.0);
            resetText.FontWeight(FontWeights::Medium());
            resetText.Foreground(Ui::Brush(m_palette.Titanium));
            resetText.HorizontalAlignment(HorizontalAlignment::Center);
            resetText.VerticalAlignment(VerticalAlignment::Center);
            resetText.IsHitTestVisible(false);
            resetPill.Child(resetText);

            resetPill.Tapped([this](auto const&, TappedRoutedEventArgs const& args) {
                args.Handled(true);
                ResetKvmTriggerToDefault();
            });
            rightControls.Children().Append(resetPill);
        }

        Grid::SetColumn(rightControls, 1);
        triggerRow.Children().Append(rightControls);
        triggerBlock.Children().Append(triggerRow);

        if (!m_kvmTriggerHint.empty())
        {
            TextBlock hintLbl;
            hintLbl.Text(m_kvmTriggerHint);
            hintLbl.FontSize(11.5);
            hintLbl.Foreground(Ui::Brush(m_palette.Titanium));
            hintLbl.TextWrapping(TextWrapping::Wrap);
            triggerBlock.Children().Append(hintLbl);
        }

        auto triggerHairline = CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 });
        ctrlCardBody.Children().Append(triggerBlock);
        ctrlCardBody.Children().Append(triggerHairline);
    }
    ctrlCardBody.Children().Append(makeStaticSpecRow(L"按键映射", L"Option → Win · Cmd → Alt"));

    // 切源跟随焦点（双端对等常驻显示）
    {
        auto followHairline = CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 });
        auto followRow = makeSimpleToggleRow(
            L"切源自动跟随焦点",
            m_kvmFollowSwitchToggle,
            kvmCfg.followFocusOnInputSwitch,
            [this](bool on) {
                auto cfg = Config::LoadSoftKvmConfig();
                cfg.followFocusOnInputSwitch = on;
                Config::SaveSoftKvmConfig(cfg);
                if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
                m_lastSynergySig = BuildSynergySignature();
            });
        ctrlCardBody.Children().Append(followHairline);
        ctrlCardBody.Children().Append(followRow);
    }

    ctrlCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 系统输入服务（单行 Apple 极简风）
    {
        StackPanel svcBlock;
        svcBlock.Spacing(4.0);

        Grid svcRow;
        svcRow.ColumnSpacing(10.0);
        ColumnDefinition sc0; sc0.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition sc1; sc1.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition sc2; sc2.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition sc3; sc3.Width(GridLength{ 0.0, GridUnitType::Auto });
        svcRow.ColumnDefinitions().Append(sc0);
        svcRow.ColumnDefinitions().Append(sc1);
        svcRow.ColumnDefinitions().Append(sc2);
        svcRow.ColumnDefinitions().Append(sc3);

        auto svcIcon = LiquidGlass::CreateAirIconWell(L"\uE72E", m_palette, 28.0, 13.0, 8.0);
        svcIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(svcIcon, 0);
        svcRow.Children().Append(svcIcon);

        TextBlock svcTitle;
        svcTitle.Text(L"系统输入服务");
        svcTitle.FontSize(13.5);
        svcTitle.FontWeight(FontWeights::Medium());
        svcTitle.Foreground(Ui::Brush(m_palette.Ink));
        svcTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(svcTitle, 1);
        svcRow.Children().Append(svcTitle);

        StackPanel svcStatusGroup;
        svcStatusGroup.Orientation(Orientation::Horizontal);
        svcStatusGroup.Spacing(8.0);
        svcStatusGroup.VerticalAlignment(VerticalAlignment::Center);

        bool const svcBusy = m_snapshot.kvmInputServiceBusy;
        bool const svcInstalled = m_snapshot.kvmInputServiceInstalled;
        bool const svcRunning = m_snapshot.kvmInputServiceRunning;
        bool const svcConnected = m_snapshot.kvmInputServiceConnected;
        uint8_t const svcUpdateState = m_snapshot.kvmInputServiceUpdateState;
        bool const needsUpdate = (svcUpdateState == 2u || svcUpdateState == 3u);

        if (svcBusy)
        {
            svcStatusGroup.Children().Append(
                LiquidGlass::CreateStatusPill(L"处理中…", false, m_palette, false));
        }
        else if (svcConnected && svcRunning)
        {
            if (needsUpdate)
            {
                svcStatusGroup.Children().Append(
                    LiquidGlass::CreateStatusPill(L"需更新", false, m_palette, svcUpdateState == 3u));
                auto updateBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"更新服务",
                    m_palette,
                    [this] {
                        if (OnCommand) OnCommand(TrayProtocol::Command::UpdateInputService, 0);
                    },
                    /*prominent=*/false,
                    /*height=*/26.0);
                svcStatusGroup.Children().Append(updateBtn);
            }
            else
            {
                svcStatusGroup.Children().Append(
                    LiquidGlass::CreateStatusPill(L"运行中", true, m_palette, false));
            }
        }
        else if (svcInstalled)
        {
            svcStatusGroup.Children().Append(
                LiquidGlass::CreateStatusPill(needsUpdate ? L"需更新" : L"已安装", false, m_palette, svcUpdateState == 3u));
            if (needsUpdate)
            {
                auto updateBtn = LiquidGlass::CreateInkCapsuleButton(
                    L"更新服务",
                    m_palette,
                    [this] {
                        if (OnCommand) OnCommand(TrayProtocol::Command::UpdateInputService, 0);
                    },
                    /*prominent=*/false,
                    /*height=*/26.0);
                svcStatusGroup.Children().Append(updateBtn);
            }
        }
        else
        {
            svcStatusGroup.Children().Append(
                LiquidGlass::CreateStatusPill(L"未启用", false, m_palette, false));
        }

        Grid::SetColumn(svcStatusGroup, 2);
        svcRow.Children().Append(svcStatusGroup);

        m_kvmInputServiceToggle = LiquidGlass::InkToggle(m_palette, svcInstalled, false);
        m_kvmInputServiceToggle.SetAccessibleName(L"系统输入服务");
        m_kvmInputServiceToggle.SetEnabled(!svcBusy);
        m_kvmInputServiceToggle.OnToggled([this](bool on) {
            if (m_snapshot.kvmInputServiceBusy) return;
            if (OnCommand) OnCommand(TrayProtocol::Command::SetInputServiceEnabled, on ? 1 : 0);
        });
        Grid::SetColumn(m_kvmInputServiceToggle.Root(), 3);
        svcRow.Children().Append(m_kvmInputServiceToggle.Root());
        svcBlock.Children().Append(svcRow);

        if (!svcInstalled && m_snapshot.kvmUipiBlockedHint)
        {
            TextBlock uipiHint;
            uipiHint.Text(L"检测到高权窗口拦截，开启即可跨屏控制");
            uipiHint.FontSize(11.5);
            uipiHint.Foreground(Ui::Brush(m_palette.AmberText));
            uipiHint.MaxLines(1);
            uipiHint.TextTrimming(TextTrimming::CharacterEllipsis);
            uipiHint.Margin(Thickness{ 38.0, 0.0, 0.0, 0.0 });
            svcBlock.Children().Append(uipiHint);
        }

        ctrlCardBody.Children().Append(svcBlock);
    }

    ctrlCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 剪贴板与文件共享
    ctrlCardBody.Children().Append(makeSimpleToggleRow(
        L"剪贴板与文件共享",
        m_clipboardSyncToggle,
        Config::ClipboardSyncEnabled(),
        [this](bool on) {
            Config::SetClipboardSyncEnabled(on);
            if (OnCommand) OnCommand(TrayProtocol::Command::SetClipboardSyncEnabled, on ? 1 : 0);
        }));

    ctrlCardBody.Children().Append(CreateHairline(m_palette, Thickness{ 0.0, 2.0, 0.0, 2.0 }));

    // 接收文件夹（单行：名称 + 文件夹名按钮 + 打开按钮）
    {
        Grid dirRow;
        dirRow.ColumnSpacing(8.0);
        ColumnDefinition dc0; dc0.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition dc1; dc1.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition dc2; dc2.Width(GridLength{ 0.0, GridUnitType::Auto });
        dirRow.ColumnDefinitions().Append(dc0);
        dirRow.ColumnDefinitions().Append(dc1);
        dirRow.ColumnDefinitions().Append(dc2);

        TextBlock dirTitle;
        dirTitle.Text(L"接收文件夹");
        dirTitle.FontSize(13.5);
        dirTitle.FontWeight(FontWeights::Medium());
        dirTitle.Foreground(Ui::Brush(m_palette.Ink));
        dirTitle.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(dirTitle, 0);
        dirRow.Children().Append(dirTitle);

        std::wstring folderLabel = ExtractShortFolderName(Config::DefaultPasteDirectory());
        auto pickBtn = LiquidGlass::CreateInkCapsuleButton(
            folderLabel,
            m_palette,
            [this] {
                std::wstring cur = Config::DefaultPasteDirectory();
                if (auto chosen = ClipboardAndFileSync::PickFolderDialog(m_hwnd, cur))
                {
                    Config::SetDefaultPasteDirectory(*chosen);
                    m_lastSynergySig.clear();
                    if (OnCommand) OnCommand(TrayProtocol::Command::ReloadClipboardSyncPrefs, 0);
                    RebuildSynergyPane();
                }
            },
            /*prominent=*/false,
            28.0);
        Grid::SetColumn(pickBtn, 1);
        dirRow.Children().Append(pickBtn);

        auto openBtn = LiquidGlass::CreateInkCapsuleButton(
            L"打开",
            m_palette,
            [] {
                ClipboardAndFileSync::OpenFolderAndSelectPath(L"", Config::DefaultPasteDirectory());
            },
            /*prominent=*/false,
            28.0);
        Grid::SetColumn(openBtn, 2);
        dirRow.Children().Append(openBtn);
        ctrlCardBody.Children().Append(dirRow);
    }

    m_synergyStack.Children().Append(LiquidGlass::CreateAirCard(ctrlCardBody, m_palette));
}

void SettingsWindow::RenderUnifiedCanvas()
{
    if (!m_synergyCanvas) return;
    m_synergyCanvas.Children().Clear();
    m_canvasTileRoots.clear();
    m_canvasSeamBars.clear();

    if (m_canvasDisplays.empty())
    {
        return;
    }

    constexpr double kCanvasW = 680.0;
    constexpr double kCanvasH = 268.0;

    // 1. 计算所有屏幕在全局 mm 世界坐标中的包围盒并居中缩放（绝不翻转本地/对端）
    double minX = m_canvasDisplays.front().xMm;
    double minY = m_canvasDisplays.front().yMm;
    double maxX = minX + m_canvasDisplays.front().widthMm;
    double maxY = minY + m_canvasDisplays.front().heightMm;
    for (auto const& d : m_canvasDisplays)
    {
        minX = std::min(minX, d.xMm);
        minY = std::min(minY, d.yMm);
        maxX = std::max(maxX, d.xMm + d.widthMm);
        maxY = std::max(maxY, d.yMm + d.heightMm);
    }
    double worldW = std::max(300.0, maxX - minX);
    double worldH = std::max(200.0, maxY - minY);

    double availW = kCanvasW - 88.0;
    double availH = kCanvasH - 64.0;
    m_canvasScaleDipPerMm = std::clamp(std::min(availW / worldW, availH / worldH), 0.06, 0.28);

    double scaledW = (maxX - minX) * m_canvasScaleDipPerMm;
    double scaledH = (maxY - minY) * m_canvasScaleDipPerMm;
    m_canvasOriginOffsetX = (kCanvasW - scaledW) * 0.5 - minX * m_canvasScaleDipPerMm;
    m_canvasOriginOffsetY = (kCanvasH - scaledH) * 0.5 - minY * m_canvasScaleDipPerMm;

    // 2. 渲染每一块屏幕（内置屏 = 笔记本轮廓，外接屏 = 台式显示器轮廓，
    // 融合式方案 A 桌面布局骨架：macOS 顶部菜单栏 + 底部悬浮 Dock；Windows 顶部留空 + 底部贯穿实心任务栏）
    m_canvasTileRoots.reserve(m_canvasDisplays.size());
    for (size_t i = 0; i < m_canvasDisplays.size(); ++i)
    {
        auto const& d = m_canvasDisplays[i];
        double wDip = std::max(44.0, d.widthMm * m_canvasScaleDipPerMm);
        double hDip = std::max(32.0, d.heightMm * m_canvasScaleDipPerMm);
        bool isMac = (std::string(d.hostOs) == "macos");
        bool hasHostName = (d.hostName[0] != L'\0');
        double const screenCornerRadius = 7.0;
        double const screenBorderW = 1.6;
        double const labelBottomPad = isMac ? 1.0 : std::clamp(hDip * 0.11, 5.0, 10.0);

        // 屏幕矩形本体
        Border screenBox;
        screenBox.Width(wDip);
        screenBox.Height(hDip);
        screenBox.CornerRadius(LiquidGlass::UniformRadius(screenCornerRadius));
        screenBox.Background(Ui::Brush(m_palette.Surface));
        screenBox.BorderThickness(LiquidGlass::UniformThickness(screenBorderW));
        screenBox.BorderBrush(Ui::Brush(d.isLocal
            ? Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.62 : 0.56)
            : Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.42 : 0.36)));
        screenBox.HorizontalAlignment(HorizontalAlignment::Center);

        Grid screenContent;
        screenContent.HorizontalAlignment(HorizontalAlignment::Stretch);
        screenContent.VerticalAlignment(VerticalAlignment::Stretch);
        screenContent.IsHitTestVisible(false);

        auto skeletonLayer = LiquidGlass::CreateDisplayDesktopSkeletonLayer(
            isMac,
            wDip,
            hDip,
            screenCornerRadius,
            screenBorderW,
            m_palette.Ink,
            false);
        screenContent.Children().Append(skeletonLayer);

        StackPanel inner;
        inner.VerticalAlignment(VerticalAlignment::Center);
        inner.HorizontalAlignment(HorizontalAlignment::Center);
        inner.Spacing(2.5);
        inner.Margin(Thickness{ 0.0, 0.0, 0.0, labelBottomPad });
        inner.IsHitTestVisible(false);

        if (hasHostName && hDip >= 42.0)
        {
            Border hostPill;
            hostPill.CornerRadius(LiquidGlass::UniformRadius(6.0));
            hostPill.Padding(Thickness{ 5.5, 1.0, 5.5, 1.0 });
            hostPill.HorizontalAlignment(HorizontalAlignment::Center);
            hostPill.MaxWidth(std::max(32.0, wDip - 8.0));
            hostPill.Background(Ui::Brush(Ui::WithAlpha(
                m_palette.Tile,
                0.94)));

            TextBlock hostLabel;
            hostLabel.Text(hstring(d.hostName));
            hostLabel.FontSize(10.0);
            hostLabel.FontWeight(FontWeights::SemiBold());
            hostLabel.Foreground(Ui::Brush(d.isLocal ? m_palette.Ink : m_palette.Titanium));
            hostLabel.HorizontalAlignment(HorizontalAlignment::Center);
            hostLabel.MaxLines(1);
            hostLabel.TextTrimming(TextTrimming::CharacterEllipsis);
            hostPill.Child(hostLabel);
            inner.Children().Append(hostPill);
        }

        double const titleMinH = hasHostName ? 64.0 : 52.0;
        if (hDip >= titleMinH && d.title[0] != L'\0')
        {
            TextBlock nameLabel;
            nameLabel.Text(hstring(d.title));
            nameLabel.FontSize(10.5);
            nameLabel.Foreground(Ui::Brush(m_palette.Titanium));
            nameLabel.HorizontalAlignment(HorizontalAlignment::Center);
            nameLabel.MaxWidth(std::max(32.0, wDip - 10.0));
            nameLabel.MaxLines(1);
            nameLabel.TextTrimming(TextTrimming::CharacterEllipsis);
            inner.Children().Append(nameLabel);
        }
        screenContent.Children().Append(inner);
        screenBox.Child(screenContent);

        StackPanel tileRoot;
        tileRoot.Orientation(Orientation::Vertical);
        tileRoot.HorizontalAlignment(HorizontalAlignment::Center);
        tileRoot.Spacing(0.0);
        tileRoot.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        tileRoot.Children().Append(screenBox);

        if (d.isBuiltin)
        {
            // 笔记本底部键盘底座（宽度 = screenW * 1.14，高 4.5pt，底部圆角）
            double baseW = wDip * 1.14;
            tileRoot.Width(baseW);
            Border laptopBase;
            laptopBase.Width(baseW);
            laptopBase.Height(4.5);
            laptopBase.CornerRadius(CornerRadius{ 0.5, 0.5, 3.0, 3.0 });
            laptopBase.Background(Ui::Brush(Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.72 : 0.68)));
            laptopBase.HorizontalAlignment(HorizontalAlignment::Center);
            laptopBase.IsHitTestVisible(false);
            tileRoot.Children().Append(laptopBase);
        }
        else
        {
            // 台式显示器支架颈 + 平底座（颈 7×5pt + 底座 clamp(screenW*0.36, 18..34) × 3pt）
            tileRoot.Width(wDip);
            Border neck;
            neck.Width(7.0);
            neck.Height(5.0);
            neck.Background(Ui::Brush(Ui::WithAlpha(m_palette.Titanium, 0.72)));
            neck.HorizontalAlignment(HorizontalAlignment::Center);
            neck.IsHitTestVisible(false);
            tileRoot.Children().Append(neck);

            Border foot;
            foot.Width(std::clamp(wDip * 0.36, 18.0, 34.0));
            foot.Height(3.0);
            foot.CornerRadius(LiquidGlass::UniformRadius(1.5));
            foot.Background(Ui::Brush(Ui::WithAlpha(m_palette.Ink, m_palette.IsDark ? 0.66 : 0.62)));
            foot.HorizontalAlignment(HorizontalAlignment::Center);
            foot.IsHitTestVisible(false);
            tileRoot.Children().Append(foot);
        }

        // 每块屏幕独立指针拖拽（严格全限定 winrt::Windows::Foundation::IInspectable）：
        // 默认态只读禁拖；校准态解锁粗排，松手立即同步更新实屏光晕与接缝
        tileRoot.PointerPressed([this, i](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
            if (!m_snapshot.screenCalibrationActive) return;
            if (!m_synergyCanvas || i >= m_canvasDisplays.size() || i >= m_canvasTileRoots.size()) return;
            auto pt = e.GetCurrentPoint(m_synergyCanvas).Position();
            m_canvasDragging = true;
            m_canvasDragIndex = static_cast<int>(i);
            m_canvasDragStartPtrX = pt.X;
            m_canvasDragStartPtrY = pt.Y;
            m_canvasDragStartXMm = m_canvasDisplays[i].xMm;
            m_canvasDragStartYMm = m_canvasDisplays[i].yMm;
            m_canvasTileRoots[i].CapturePointer(e.Pointer());
            Canvas::SetZIndex(m_canvasTileRoots[i], 10);
            e.Handled(true);
        });

        tileRoot.PointerMoved([this, i](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
            if (!m_snapshot.screenCalibrationActive) return;
            if (!m_canvasDragging || m_canvasDragIndex != static_cast<int>(i) || !m_synergyCanvas) return;
            if (i >= m_canvasDisplays.size()) return;
            auto pt = e.GetCurrentPoint(m_synergyCanvas).Position();
            double scale = std::max(0.01, m_canvasScaleDipPerMm);
            double rawXMm = m_canvasDragStartXMm + (pt.X - m_canvasDragStartPtrX) / scale;
            double rawYMm = m_canvasDragStartYMm + (pt.Y - m_canvasDragStartPtrY) / scale;
            double snappedX = rawXMm;
            double snappedY = rawYMm;
            ApplyCanvasMagneticSnap(i, rawXMm, rawYMm, snappedX, snappedY);
            m_canvasDisplays[i].xMm = snappedX;
            m_canvasDisplays[i].yMm = snappedY;
            UpdateUnifiedCanvasPositionsAndSeams();
            e.Handled(true);
        });

        auto finishTileDrag = [this, i](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& e) {
            if (!m_canvasDragging || m_canvasDragIndex != static_cast<int>(i)) return;
            m_canvasDragging = false;
            m_canvasDragIndex = -1;
            if (i < m_canvasTileRoots.size())
            {
                m_canvasTileRoots[i].ReleasePointerCapture(e.Pointer());
                Canvas::SetZIndex(m_canvasTileRoots[i], 1);
            }
            ResolveCanvasOverlaps(i);
            if (m_snapshot.screenCalibrationActive)
            {
                CommitUnifiedCanvasApply();
            }
            else
            {
                RenderUnifiedCanvas();
            }
            e.Handled(true);
        };
        tileRoot.PointerReleased(finishTileDrag);
        tileRoot.PointerCaptureLost(finishTileDrag);

        Canvas::SetZIndex(tileRoot, 1);
        m_synergyCanvas.Children().Append(tileRoot);
        m_canvasTileRoots.push_back(tileRoot);
    }

    UpdateUnifiedCanvasPositionsAndSeams();
}

void SettingsWindow::UpdateUnifiedCanvasPositionsAndSeams()
{
    if (!m_synergyCanvas) return;

    // 1. 更新所有屏幕轮廓的精确画布坐标
    for (size_t i = 0; i < m_canvasDisplays.size() && i < m_canvasTileRoots.size(); ++i)
    {
        auto const& d = m_canvasDisplays[i];
        double wDip = std::max(44.0, d.widthMm * m_canvasScaleDipPerMm);
        double screenLeft = m_canvasOriginOffsetX + d.xMm * m_canvasScaleDipPerMm;
        double screenTop = m_canvasOriginOffsetY + d.yMm * m_canvasScaleDipPerMm;
        double extraLipLeft = d.isBuiltin ? (wDip * 0.07) : 0.0;
        Canvas::SetLeft(m_canvasTileRoots[i], screenLeft - extraLipLeft);
        Canvas::SetTop(m_canvasTileRoots[i], screenTop);
    }

    // 2. 清除旧边缝高亮并重绘全部相切边缝（CrossHost = SeamCrossHost 翡翠光缝，IntraHost = SeamIntraHost 单色微光缝，支持同构 Win↔Win）
    for (auto const& bar : m_canvasSeamBars)
    {
        uint32_t idx = 0;
        if (m_synergyCanvas.Children().IndexOf(bar, idx))
        {
            m_synergyCanvas.Children().RemoveAt(idx);
        }
    }
    m_canvasSeamBars.clear();

    auto addSeamBar = [&](double x, double y, double w, double h, PeerLayout::CanvasSeamKind kind) {
        bool const isCross = (kind == PeerLayout::CanvasSeamKind::CrossHost);
        Border bar;
        bar.Width(std::max(isCross ? 2.5 : 1.5, w));
        bar.Height(std::max(isCross ? 2.5 : 1.5, h));
        bar.CornerRadius(LiquidGlass::UniformRadius(1.0));
        bar.Background(Ui::Brush(isCross ? m_palette.SeamCrossHost : m_palette.SeamIntraHost));
        bar.IsHitTestVisible(false);
        Canvas::SetLeft(bar, x);
        Canvas::SetTop(bar, y);
        Canvas::SetZIndex(bar, isCross ? 21 : 20);
        m_synergyCanvas.Children().Append(bar);
        m_canvasSeamBars.push_back(bar);
    };

    for (size_t i = 0; i < m_canvasDisplays.size(); ++i)
    {
        auto const& A = m_canvasDisplays[i];
        for (size_t j = i + 1; j < m_canvasDisplays.size(); ++j)
        {
            auto const& B = m_canvasDisplays[j];
            auto const seamKind = PeerLayout::ClassifyCanvasSeamKind(
                A.hostId, A.isLocal, B.hostId, B.isLocal);
            if (seamKind == PeerLayout::CanvasSeamKind::None) continue;

            double const thickness = (seamKind == PeerLayout::CanvasSeamKind::CrossHost) ? 2.5 : 1.5;
            double const halfT = thickness * 0.5;

            double aRight = A.xMm + A.widthMm;
            double aBottom = A.yMm + A.heightMm;
            double bRight = B.xMm + B.widthMm;
            double bBottom = B.yMm + B.heightMm;

            double vStart = std::max(A.yMm, B.yMm);
            double vEnd = std::min(aBottom, bBottom);
            double hStart = std::max(A.xMm, B.xMm);
            double hEnd = std::min(aRight, bRight);

            if (vEnd - vStart >= PeerLayout::kSeamMinOverlapMm)
            {
                if (std::fabs(B.xMm - aRight) <= PeerLayout::kSeamTouchGapMaxMm)
                {
                    double xDip = m_canvasOriginOffsetX + ((aRight + B.xMm) * 0.5) * m_canvasScaleDipPerMm - halfT;
                    double yDip = m_canvasOriginOffsetY + vStart * m_canvasScaleDipPerMm;
                    addSeamBar(xDip, yDip, thickness, (vEnd - vStart) * m_canvasScaleDipPerMm, seamKind);
                }
                else if (std::fabs(bRight - A.xMm) <= PeerLayout::kSeamTouchGapMaxMm)
                {
                    double xDip = m_canvasOriginOffsetX + ((bRight + A.xMm) * 0.5) * m_canvasScaleDipPerMm - halfT;
                    double yDip = m_canvasOriginOffsetY + vStart * m_canvasScaleDipPerMm;
                    addSeamBar(xDip, yDip, thickness, (vEnd - vStart) * m_canvasScaleDipPerMm, seamKind);
                }
            }

            if (hEnd - hStart >= PeerLayout::kSeamMinOverlapMm)
            {
                if (std::fabs(B.yMm - aBottom) <= PeerLayout::kSeamTouchGapMaxMm)
                {
                    double xDip = m_canvasOriginOffsetX + hStart * m_canvasScaleDipPerMm;
                    double yDip = m_canvasOriginOffsetY + ((aBottom + B.yMm) * 0.5) * m_canvasScaleDipPerMm - halfT;
                    addSeamBar(xDip, yDip, (hEnd - hStart) * m_canvasScaleDipPerMm, thickness, seamKind);
                }
                else if (std::fabs(bBottom - A.yMm) <= PeerLayout::kSeamTouchGapMaxMm)
                {
                    double xDip = m_canvasOriginOffsetX + hStart * m_canvasScaleDipPerMm;
                    double yDip = m_canvasOriginOffsetY + ((bBottom + A.yMm) * 0.5) * m_canvasScaleDipPerMm - halfT;
                    addSeamBar(xDip, yDip, (hEnd - hStart) * m_canvasScaleDipPerMm, thickness, seamKind);
                }
            }
        }
    }
}

void SettingsWindow::ApplyCanvasMagneticSnap(
    size_t draggedIdx,
    double rawXMm,
    double rawYMm,
    double& outXMm,
    double& outYMm) const
{
    outXMm = rawXMm;
    outYMm = rawYMm;
    if (draggedIdx >= m_canvasDisplays.size()) return;

    auto const& D = m_canvasDisplays[draggedIdx];
    double snapMm = 10.0 / std::max(0.05, m_canvasScaleDipPerMm);
    double bestDx = snapMm + 1.0;
    double bestDy = snapMm + 1.0;
    double bestX = rawXMm;
    double bestY = rawYMm;

    for (size_t j = 0; j < m_canvasDisplays.size(); ++j)
    {
        if (j == draggedIdx) continue;
        auto const& O = m_canvasDisplays[j];
        double oRight = O.xMm + O.widthMm;
        double oBottom = O.yMm + O.heightMm;
        double oMidX = O.xMm + O.widthMm * 0.5;
        double oMidY = O.yMm + O.heightMm * 0.5;

        double const xCands[] = {
            oRight,                  // D.left -> O.right
            O.xMm - D.widthMm,       // D.right -> O.left
            O.xMm,                   // D.left -> O.left
            oRight - D.widthMm,      // D.right -> O.right
            oMidX - D.widthMm * 0.5, // D.midX -> O.midX
        };
        for (double cx : xCands)
        {
            double dist = std::fabs(rawXMm - cx);
            if (dist <= snapMm && dist < bestDx)
            {
                bestDx = dist;
                bestX = cx;
            }
        }

        double const yCands[] = {
            oBottom,                  // D.top -> O.bottom
            O.yMm - D.heightMm,       // D.bottom -> O.top
            O.yMm,                    // D.top -> O.top
            oBottom - D.heightMm,     // D.bottom -> O.bottom
            oMidY - D.heightMm * 0.5, // D.midY -> O.midY
        };
        for (double cy : yCands)
        {
            double dist = std::fabs(rawYMm - cy);
            if (dist <= snapMm && dist < bestDy)
            {
                bestDy = dist;
                bestY = cy;
            }
        }
    }

    if (bestDx <= snapMm) outXMm = bestX;
    if (bestDy <= snapMm) outYMm = bestY;
}

void SettingsWindow::ResolveCanvasOverlaps(size_t draggedIdx)
{
    if (draggedIdx >= m_canvasDisplays.size()) return;
    auto& D = m_canvasDisplays[draggedIdx];
    for (int iter = 0; iter < 16; ++iter)
    {
        bool hit = false;
        for (size_t j = 0; j < m_canvasDisplays.size(); ++j)
        {
            if (j == draggedIdx) continue;
            auto const& O = m_canvasDisplays[j];
            double ox = std::min(D.xMm + D.widthMm, O.xMm + O.widthMm) - std::max(D.xMm, O.xMm);
            double oy = std::min(D.yMm + D.heightMm, O.yMm + O.heightMm) - std::max(D.yMm, O.yMm);
            if (ox > 0.5 && oy > 0.5)
            {
                double pushRight = (O.xMm + O.widthMm) - D.xMm;
                double pushLeft = (O.xMm - D.widthMm) - D.xMm;
                double pushBottom = (O.yMm + O.heightMm) - D.yMm;
                double pushTop = (O.yMm - D.heightMm) - D.yMm;

                double bestAbs = std::fabs(pushRight);
                int dir = 0;
                if (std::fabs(pushLeft) < bestAbs) { bestAbs = std::fabs(pushLeft); dir = 1; }
                if (std::fabs(pushBottom) < bestAbs) { bestAbs = std::fabs(pushBottom); dir = 2; }
                if (std::fabs(pushTop) < bestAbs) { bestAbs = std::fabs(pushTop); dir = 3; }

                if (dir == 0) D.xMm += pushRight;
                else if (dir == 1) D.xMm += pushLeft;
                else if (dir == 2) D.yMm += pushBottom;
                else D.yMm += pushTop;
                hit = true;
                break;
            }
        }
        if (!hit) break;
    }
}

void SettingsWindow::CommitUnifiedCanvasApply()
{
    if (m_canvasDisplays.empty() || !OnApplyUnifiedLayout) return;

    TrayProtocol::PeerApplyLayoutPayload payload{};
    payload.applyToSystem = true;
    int count = std::min(static_cast<int>(m_canvasDisplays.size()), TrayProtocol::MaxUnifiedDisplays);
    payload.displayCount = count;
    for (int i = 0; i < count; ++i)
    {
        payload.displays[i] = m_canvasDisplays[static_cast<size_t>(i)];
        payload.displays[i].xMm = std::round(payload.displays[i].xMm * 10.0) / 10.0;
        payload.displays[i].yMm = std::round(payload.displays[i].yMm * 10.0) / 10.0;
    }

    m_canvasDirty = false;
    OnApplyUnifiedLayout(payload);
    RenderUnifiedCanvas();
}

void SettingsWindow::StartKvmTriggerRecording()
{
    CancelHotkeyRecording();
    m_kvmTriggerHint.clear();
    m_recordingKvmTrigger = true;
    m_kvmRecordingSeenMods = 0;
    if (OnSyncCommand) OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 1);
    else if (OnCommand) OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 1);
    InstallRecordingKeyboardHook();
    RebuildSynergyPane();
}

void SettingsWindow::CancelKvmTriggerRecording()
{
    if (!m_recordingKvmTrigger) return;
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    if (OnSyncCommand) OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
    else if (OnCommand) OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
    RebuildSynergyPane();
}

void SettingsWindow::ResetKvmTriggerToDefault()
{
    if (m_recordingKvmTrigger)
    {
        CancelKvmTriggerRecording();
    }
    m_kvmTriggerHint.clear();
    auto cfg = Config::LoadSoftKvmConfig();
    cfg.toggleModMask = SoftKvm::kDefaultToggleModMask;
    cfg.toggleVk = SoftKvm::kDefaultToggleVk;
    Config::SaveSoftKvmConfig(cfg);
    if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
    RebuildSynergyPane();
}

void SettingsWindow::CommitKvmCustomTrigger(uint32_t modMask, uint32_t vk)
{
    bool const wasRecording = m_recordingKvmTrigger;
    m_recordingKvmTrigger = false;
    m_kvmRecordingSeenMods = 0;
    UninstallRecordingKeyboardHook();
    if (wasRecording)
    {
        if (OnSyncCommand) OnSyncCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
        else if (OnCommand) OnCommand(TrayProtocol::Command::SetHotkeysSuspended, 0);
    }

    uint32_t const cleanMod = modMask & SoftKvm::kTriggerModMask;
    uint16_t const cleanVk = (vk <= 0xFEu) ? static_cast<uint16_t>(vk) : 0u;
    auto const err = SoftKvm::ValidateToggleHotkeyDetailed(cleanMod, cleanVk);
    if (err != SoftKvm::ToggleHotkeyValidationError::None)
    {
        switch (err)
        {
        case SoftKvm::ToggleHotkeyValidationError::BareEscapeForbidden:
            m_kvmTriggerHint = L"禁止单独使用 Esc（保留给 3 次 Esc 紧急收回）";
            break;
        case SoftKvm::ToggleHotkeyValidationError::MissingModifier:
            m_kvmTriggerHint = L"普通按键须搭配至少一个修饰键（或单独使用 F1–F12）";
            break;
        case SoftKvm::ToggleHotkeyValidationError::ModifierOnlyKey:
        case SoftKvm::ToggleHotkeyValidationError::EmptyKey:
        default:
            m_kvmTriggerHint = L"请按下包含主键的组合键（不支持纯修饰键）";
            break;
        }
        RebuildSynergyPane();
        return;
    }

    // 检查与本机切源 / 亮度全局快捷键冲突（注意 SoftKvm 与 Hotkeys 修饰键位掩码映射不同）
    uint32_t hkMods = 0;
    if (cleanMod & SoftKvm::kTriggerModCtrl) hkMods |= Hotkeys::kModControl;
    if (cleanMod & SoftKvm::kTriggerModAlt) hkMods |= Hotkeys::kModAlt;
    if (cleanMod & SoftKvm::kTriggerModShift) hkMods |= Hotkeys::kModShift;
    if (cleanMod & SoftKvm::kTriggerModWin) hkMods |= Hotkeys::kModWin;

    auto const hkCfg = Config::LoadHotkeys();
    for (auto action : Hotkeys::kAllHotkeyActions)
    {
        if (auto binding = hkCfg.Binding(action); binding.has_value())
        {
            if (binding->vk == cleanVk && (binding->modifiers & Hotkeys::kAllowedModifiersMask) == hkMods)
            {
                m_kvmTriggerHint = L"与本机「" + std::wstring(Hotkeys::HotkeyActionDisplayNameW(action))
                    + L"」快捷键冲突，请更换组合";
                RebuildSynergyPane();
                return;
            }
        }
    }

    // 检查与跨机文件粘贴快捷键 Ctrl + V 冲突
    if (cleanMod == SoftKvm::kTriggerModCtrl && cleanVk == static_cast<uint16_t>('V'))
    {
        m_kvmTriggerHint = L"与跨机粘贴快捷键 Ctrl + V 冲突，请更换组合";
        RebuildSynergyPane();
        return;
    }

    m_kvmTriggerHint.clear();
    auto cfg = Config::LoadSoftKvmConfig();
    cfg.toggleModMask = cleanMod;
    cfg.toggleVk = cleanVk;
    Config::SaveSoftKvmConfig(cfg);
    if (OnCommand) OnCommand(TrayProtocol::Command::ReloadSoftKvmConfig, 0);
    RebuildSynergyPane();
}
