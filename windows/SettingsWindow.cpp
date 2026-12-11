#include "pch.h"
#include "SettingsWindow.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <microsoft.ui.xaml.window.h>

#include "BleProtocol.h"
#include "Config.h"
#include "Startup.h"
#include "UiTheme.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;

namespace
{
    Brush SecondaryTextBrush()
    {
        return Application::Current().Resources().Lookup(box_value(L"TextFillColorSecondaryBrush")).as<Brush>();
    }

    constexpr double kCardRadius = 26.0;
    constexpr double kCardPadding = 14.0;

    Border WrapSectionCard(UIElement const& child, std::vector<Border>& sectionCards)
    {
        Border card;
        card.Padding(Thickness{ kCardPadding, kCardPadding, kCardPadding, kCardPadding });
        card.CornerRadius(CornerRadius{ kCardRadius, kCardRadius, kCardRadius, kCardRadius });
        card.BorderThickness(Thickness{ 1, 1, 1, 1 });
        card.Child(child);
        sectionCards.push_back(card);
        return card;
    }

    void ApplyCapsuleCorners(Control const& control)
    {
        control.CornerRadius(CornerRadius{ Ui::kCapsuleRadius, Ui::kCapsuleRadius, Ui::kCapsuleRadius, Ui::kCapsuleRadius });
    }

    TextBlock CreateHintText(hstring const& text)
    {
        TextBlock hint;
        hint.Text(text);
        hint.FontSize(12);
        hint.TextWrapping(TextWrapping::Wrap);
        hint.Foreground(SecondaryTextBrush());
        return hint;
    }
}

SettingsWindow::SettingsWindow()
{
    m_dispatcher = DispatcherQueue::GetForCurrentThread();
    m_window = Window();
    m_window.SystemBackdrop(DesktopAcrylicBackdrop());
    check_hresult(m_window.as<IWindowNative>()->get_WindowHandle(&m_hwnd));
    m_appWindow = m_window.AppWindow();
    m_appWindow.Title(L"设置 · MiDisplay");
    if (auto presenter = m_appWindow.Presenter().try_as<OverlappedPresenter>())
    {
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(false);
    }
    m_appWindow.Closing([this](auto const&, AppWindowClosingEventArgs const& args) {
        args.Cancel(true);
        Hide();
    });
    BuildUi();
    ApplyTheme();
    m_root.ActualThemeChanged([this](auto const&, auto const&) { ApplyTheme(); });
    m_root.Loaded([this](auto const&, auto const&) {
        ResizeToContent();
        if (auto xamlRoot = m_root.XamlRoot())
        {
            xamlRoot.Changed([this](auto const&, auto const&) { ResizeToContent(); });
        }
    });
}

SettingsWindow::~SettingsWindow()
{
    m_alive->store(false);
    StopScan();
}

void SettingsWindow::BuildUi()
{
    m_sectionCards.clear();
    m_root = Grid();
    m_root.Padding(Thickness{ 24, 20, 24, 20 });

    auto content = StackPanel();
    content.Spacing(16);

    ScrollViewer scroll;
    scroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    scroll.Content(content);
    m_root.Children().Append(scroll);

    // 标题区
    auto heading = StackPanel();
    heading.Spacing(4);
    TextBlock title;
    title.Text(L"设置");
    title.FontSize(22);
    title.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    heading.Children().Append(title);
    heading.Children().Append(CreateHintText(
        L"支持蓝牙（BLE 免网络直连）与无线 ADB 双通道同时启用、按实测延迟自动择优并互为热备，可管理多台显示器。"));
    content.Children().Append(heading);

    // 1. 多显示器管理卡片
    auto monitorStack = StackPanel();
    monitorStack.Spacing(10);

    auto selectorRow = Grid();
    selectorRow.ColumnSpacing(8);
    {
        ColumnDefinition col0; col0.Width(GridLength{ 1, GridUnitType::Star });
        ColumnDefinition col1; col1.Width(GridLength{ 0, GridUnitType::Auto });
        ColumnDefinition col2; col2.Width(GridLength{ 0, GridUnitType::Auto });
        selectorRow.ColumnDefinitions().Append(col0);
        selectorRow.ColumnDefinitions().Append(col1);
        selectorRow.ColumnDefinitions().Append(col2);
    }

    m_monitorSelector = ComboBox();
    m_monitorSelector.HorizontalAlignment(HorizontalAlignment::Stretch);
    Automation::AutomationProperties::SetName(m_monitorSelector, L"选择要编辑的显示器");
    m_monitorSelector.SelectionChanged([this](auto const&, auto const&) {
        if (m_loadingForm) return;
        int idx = m_monitorSelector.SelectedIndex();
        if (idx >= 0 && idx < static_cast<int>(m_drafts.size()) && idx != m_editingIndex)
        {
            CommitFormToCurrentDraft();
            LoadDraftToForm(idx);
        }
    });
    selectorRow.Children().Append(m_monitorSelector);

    m_addMonitorButton = Button();
    m_addMonitorButton.Content(box_value(L"＋ 添加显示器"));
    ApplyCapsuleCorners(m_addMonitorButton);
    m_addMonitorButton.Click([this](auto const&, auto const&) { AddMonitor(); });
    Grid::SetColumn(m_addMonitorButton, 1);
    selectorRow.Children().Append(m_addMonitorButton);

    m_deleteMonitorButton = Button();
    m_deleteMonitorButton.Content(box_value(L"删除"));
    ApplyCapsuleCorners(m_deleteMonitorButton);
    m_deleteMonitorButton.Click([this](auto const&, auto const&) { RemoveCurrentMonitor(); });
    Grid::SetColumn(m_deleteMonitorButton, 2);
    selectorRow.Children().Append(m_deleteMonitorButton);

    monitorStack.Children().Append(selectorRow);

    m_nameField = TextBox();
    m_nameField.Header(box_value(L"显示器名称"));
    m_nameField.PlaceholderText(L"例如 Redmi G Pro 27U / 左屏");
    m_nameField.MaxLength(36);
    m_nameField.IsSpellCheckEnabled(false);
    m_nameField.TextChanged([this](auto const&, auto const&) {
        if (m_loadingForm || m_editingIndex < 0 || m_editingIndex >= static_cast<int>(m_drafts.size())) return;
        m_drafts[static_cast<size_t>(m_editingIndex)].name = std::wstring(m_nameField.Text());
        RefreshMonitorSelector();
    });
    monitorStack.Children().Append(m_nameField);
    content.Children().Append(WrapSectionCard(monitorStack, m_sectionCards));

    // 2. 蓝牙（BLE 断网控制）卡片
    auto bleStack = StackPanel();
    bleStack.Spacing(10);

    m_bleSwitch = ToggleSwitch();
    m_bleSwitch.Header(box_value(L"蓝牙通道（BLE 断网直连）"));
    m_bleSwitch.OnContent(box_value(L"已启用"));
    m_bleSwitch.OffContent(box_value(L"未启用"));
    Automation::AutomationProperties::SetName(m_bleSwitch, L"启用蓝牙连接");
    m_bleSwitch.Toggled([this](auto const&, auto const&) {
        if (m_loadingForm) return;
        if (m_errorInfo && m_errorInfo.IsOpen()) m_errorInfo.IsOpen(false);
        UpdateChannelControlsState();
        ResizeToContent();
    });
    bleStack.Children().Append(m_bleSwitch);

    m_bleDetailsPanel = StackPanel();
    m_bleDetailsPanel.Spacing(10);

    auto scanHeader = Grid();
    scanHeader.ColumnSpacing(10);
    {
        ColumnDefinition c0; c0.Width(GridLength{ 0, GridUnitType::Auto });
        ColumnDefinition c1; c1.Width(GridLength{ 1, GridUnitType::Star });
        scanHeader.ColumnDefinitions().Append(c0);
        scanHeader.ColumnDefinitions().Append(c1);
    }

    m_scanButton = Button();
    m_scanButton.Content(box_value(L"扫描附近"));
    ApplyCapsuleCorners(m_scanButton);
    m_scanButton.Click([this](auto const&, auto const&) { ToggleScan(); });
    scanHeader.Children().Append(m_scanButton);

    m_scanStatusText = TextBlock();
    m_scanStatusText.Text(L"点选扫描到的显示器可自动绑定短 ID 与蓝牙地址");
    m_scanStatusText.FontSize(12);
    m_scanStatusText.VerticalAlignment(VerticalAlignment::Center);
    m_scanStatusText.TextWrapping(TextWrapping::Wrap);
    m_scanStatusText.Foreground(SecondaryTextBrush());
    Grid::SetColumn(m_scanStatusText, 1);
    scanHeader.Children().Append(m_scanStatusText);
    m_bleDetailsPanel.Children().Append(scanHeader);

    m_scanListPanel = StackPanel();
    m_scanListPanel.Spacing(6);
    m_scanListPanel.Visibility(Visibility::Collapsed);
    m_bleDetailsPanel.Children().Append(m_scanListPanel);

    m_bleDeviceIdField = TextBox();
    m_bleDeviceIdField.Header(box_value(L"设备短 ID（推荐，多屏防串台）"));
    m_bleDeviceIdField.PlaceholderText(L"例如 A3F9-1C02（扫描点选或一键配对自动填入）");
    m_bleDeviceIdField.MaxLength(16);
    m_bleDeviceIdField.IsSpellCheckEnabled(false);
    m_bleDeviceIdField.IsTextPredictionEnabled(false);
    m_bleDeviceIdField.TextChanged([this](auto const&, auto const&) {
        if (m_errorInfo && m_errorInfo.IsOpen())
        {
            m_errorInfo.IsOpen(false);
            ResizeToContent();
        }
    });
    m_bleDetailsPanel.Children().Append(m_bleDeviceIdField);

    m_bleTokenField = TextBox();
    m_bleTokenField.Header(box_value(L"配对 Token"));
    m_bleTokenField.PlaceholderText(L"填写显示器 MiDisplay BLE 页面显示的 Token");
    m_bleTokenField.MaxLength(113);
    m_bleTokenField.IsSpellCheckEnabled(false);
    m_bleTokenField.IsTextPredictionEnabled(false);
    m_bleTokenField.TextChanged([this](auto const&, auto const&) {
        if (m_errorInfo && m_errorInfo.IsOpen())
        {
            m_errorInfo.IsOpen(false);
            ResizeToContent();
        }
    });
    m_bleDetailsPanel.Children().Append(m_bleTokenField);

    m_provisionButton = Button();
    m_provisionButton.Content(box_value(L"通过 ADB 一键配对蓝牙"));
    ApplyCapsuleCorners(m_provisionButton);
    m_provisionButton.Click([this](auto const&, auto const&) { StartAdbProvisioning(); });
    m_bleDetailsPanel.Children().Append(m_provisionButton);

    bool hasBundledApk = BleProvisioner::BundledApkPath().has_value();
    m_bleDetailsPanel.Children().Append(CreateHintText(hasBundledApk
        ? L"已检测到 MiDisplayBLE.apk：填写下方显示器 IP 后点击一键配对，将自动安装服务、写入配对 Token 并读回设备短 ID。"
        : L"填写下方显示器 IP 后点击一键配对，可通过 ADB 自动向已安装服务的显示器写入 Token 并读回设备 ID（将 MiDisplayBLE.apk 放入程序目录或 Assets\\ 还可自动安装）。"));

    m_provisionInfo = InfoBar();
    m_provisionInfo.IsClosable(true);
    m_provisionInfo.IsOpen(false);
    m_bleDetailsPanel.Children().Append(m_provisionInfo);

    bleStack.Children().Append(m_bleDetailsPanel);
    content.Children().Append(WrapSectionCard(bleStack, m_sectionCards));

    // 3. 无线 ADB 通道卡片
    auto adbStack = StackPanel();
    adbStack.Spacing(10);

    m_adbSwitch = ToggleSwitch();
    m_adbSwitch.Header(box_value(L"无线 ADB 通道（局域网连接 / 热备通道）"));
    m_adbSwitch.OnContent(box_value(L"已启用"));
    m_adbSwitch.OffContent(box_value(L"未启用"));
    Automation::AutomationProperties::SetName(m_adbSwitch, L"启用无线 ADB");
    m_adbSwitch.Toggled([this](auto const&, auto const&) {
        if (m_loadingForm) return;
        if (m_errorInfo && m_errorInfo.IsOpen()) m_errorInfo.IsOpen(false);
        UpdateChannelControlsState();
        ResizeToContent();
    });
    adbStack.Children().Append(m_adbSwitch);

    m_adbAddressField = TextBox();
    m_adbAddressField.Header(box_value(L"显示器 IP 地址"));
    m_adbAddressField.PlaceholderText(L"例如 192.168.1.100:5555（端口可省略）");
    m_adbAddressField.MaxLength(64);
    m_adbAddressField.IsSpellCheckEnabled(false);
    m_adbAddressField.IsTextPredictionEnabled(false);
    Automation::AutomationProperties::SetName(m_adbAddressField, L"显示器 ADB 地址");
    m_adbAddressField.TextChanged([this](auto const&, auto const&) {
        if (m_errorInfo && m_errorInfo.IsOpen())
        {
            m_errorInfo.IsOpen(false);
            ResizeToContent();
        }
    });
    adbStack.Children().Append(m_adbAddressField);
    adbStack.Children().Append(CreateHintText(
        L"端口可省略，默认 5555。与蓝牙同时开启时将自动选择延迟更低的通道，主通道断开时自动故障转移。"));
    content.Children().Append(WrapSectionCard(adbStack, m_sectionCards));

    // 校验错误提示
    m_errorInfo = InfoBar();
    m_errorInfo.Severity(InfoBarSeverity::Error);
    m_errorInfo.IsClosable(false);
    m_errorInfo.IsOpen(false);
    content.Children().Append(m_errorInfo);

    // 4. 系统全局选项卡片（开机自启 & 音量键接管）
    auto sysStack = StackPanel();
    sysStack.Spacing(12);

    auto startupSection = StackPanel();
    startupSection.Spacing(6);
    m_startupSwitch = ToggleSwitch();
    m_startupSwitch.Header(box_value(L"开机自启"));
    Automation::AutomationProperties::SetName(m_startupSwitch, L"开机自启");
    m_startupSwitch.Toggled([this](auto const&, auto const&) { ChangeStartup(); });
    startupSection.Children().Append(m_startupSwitch);
    startupSection.Children().Append(CreateHintText(L"登录 Windows 后自动启动并驻留托盘，切换立即生效。"));
    m_startupError = InfoBar();
    m_startupError.Severity(InfoBarSeverity::Error);
    m_startupError.IsClosable(false);
    m_startupError.IsOpen(false);
    startupSection.Children().Append(m_startupError);
    sysStack.Children().Append(startupSection);

    auto volumeKeysSection = StackPanel();
    volumeKeysSection.Spacing(6);
    m_volumeKeySwitch = ToggleSwitch();
    m_volumeKeySwitch.Header(box_value(L"接管键盘音量键"));
    Automation::AutomationProperties::SetName(m_volumeKeySwitch, L"接管键盘音量键");
    m_volumeKeySwitch.Toggled([this](auto const&, auto const&) { ChangeVolumeKeys(); });
    volumeKeysSection.Children().Append(m_volumeKeySwitch);
    volumeKeysSection.Children().Append(CreateHintText(
        L"在线时用音量±和静音键控制当前选中显示器，离线时控制系统。按住 Alt 可临时调节系统音量；慢按 ±1，连按或长按加速至 ±2 / ±5。切换立即生效。"));
    m_volumeKeyError = InfoBar();
    m_volumeKeyError.Severity(InfoBarSeverity::Error);
    m_volumeKeyError.IsClosable(false);
    m_volumeKeyError.IsOpen(false);
    volumeKeysSection.Children().Append(m_volumeKeyError);
    sysStack.Children().Append(volumeKeysSection);

    auto monitorOsdSection = StackPanel();
    monitorOsdSection.Spacing(6);
    m_showMonitorVolumeOsdSwitch = ToggleSwitch();
    m_showMonitorVolumeOsdSwitch.Header(box_value(L"显示显示器自带音量条"));
    Automation::AutomationProperties::SetName(m_showMonitorVolumeOsdSwitch, L"显示显示器自带音量条");
    m_showMonitorVolumeOsdSwitch.Toggled([this](auto const&, auto const&) { ChangeShowMonitorVolumeOsd(); });
    monitorOsdSection.Children().Append(m_showMonitorVolumeOsdSwitch);
    monitorOsdSection.Children().Append(CreateHintText(
        L"默认关闭，仅显示电脑桌面原生音量浮层；开启后调音量或静音时同步弹出显示器 OSD。切换立即生效。"));
    m_showMonitorVolumeOsdError = InfoBar();
    m_showMonitorVolumeOsdError.Severity(InfoBarSeverity::Error);
    m_showMonitorVolumeOsdError.IsClosable(false);
    m_showMonitorVolumeOsdError.IsOpen(false);
    monitorOsdSection.Children().Append(m_showMonitorVolumeOsdError);
    sysStack.Children().Append(monitorOsdSection);

    content.Children().Append(WrapSectionCard(sysStack, m_sectionCards));

    // 底部操作按钮
    auto buttons = StackPanel();
    buttons.Orientation(Orientation::Horizontal);
    buttons.HorizontalAlignment(HorizontalAlignment::Right);
    buttons.Spacing(8);

    Button cancel;
    cancel.Content(box_value(L"关闭"));
    cancel.MinWidth(92);
    cancel.Padding(Thickness{ 16, 7, 16, 7 });
    ApplyCapsuleCorners(cancel);
    cancel.Click([this](auto const&, auto const&) { Hide(); });
    buttons.Children().Append(cancel);

    m_saveButton = Button();
    m_saveButton.Content(box_value(L"保存设置"));
    m_saveButton.MinWidth(104);
    m_saveButton.Padding(Thickness{ 18, 7, 18, 7 });
    m_saveButton.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
    ApplyCapsuleCorners(m_saveButton);
    m_saveButton.Click([this](auto const&, auto const&) { Save(); });
    buttons.Children().Append(m_saveButton);
    content.Children().Append(buttons);

    m_root.KeyDown([this](auto const&, KeyRoutedEventArgs const& args) {
        if (args.Key() == winrt::Windows::System::VirtualKey::Escape)
        {
            Hide();
            args.Handled(true);
        }
        else if (args.Key() == winrt::Windows::System::VirtualKey::Enter &&
                 (m_adbAddressField.FocusState() != FocusState::Unfocused ||
                  m_bleTokenField.FocusState() != FocusState::Unfocused ||
                  m_bleDeviceIdField.FocusState() != FocusState::Unfocused ||
                  m_nameField.FocusState() != FocusState::Unfocused))
        {
            Save();
            args.Handled(true);
        }
    });

    m_window.Content(m_root);
}

void SettingsWindow::ApplyTheme()
{
    if (!m_root)
    {
        return;
    }

    m_root.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

    auto const theme = m_root.ActualTheme();
    bool const dark = (theme == ElementTheme::Default)
        ? !Ui::SystemUsesLightTheme()
        : (theme == ElementTheme::Dark);

    BOOL dwmDark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dwmDark, sizeof(dwmDark));

    auto const palette = Ui::Palette(dark);
    auto const cardBg = Ui::Brush(palette.CardBackground);
    auto const cardBorder = Ui::Brush(palette.CardBorder);
    for (auto const& card : m_sectionCards)
    {
        if (card)
        {
            card.Background(cardBg);
            card.BorderBrush(cardBorder);
        }
    }

    if (m_saveButton)
    {
        auto const inkBrush = Ui::Brush(palette.Accent);
        auto const onInkBrush = Ui::Brush(palette.PanelBackground);
        m_saveButton.Background(inkBrush);
        m_saveButton.Foreground(onInkBrush);
        m_saveButton.BorderBrush(inkBrush);
        auto resources = m_saveButton.Resources();
        resources.Insert(box_value(L"ButtonBackgroundPointerOver"), inkBrush);
        resources.Insert(box_value(L"ButtonBackgroundPressed"), inkBrush);
        resources.Insert(box_value(L"ButtonForegroundPointerOver"), onInkBrush);
        resources.Insert(box_value(L"ButtonForegroundPressed"), onInkBrush);
    }
}

void SettingsWindow::ReloadDraftsFromConfig()
{
    m_drafts = Config::LoadMonitors();
    if (m_drafts.empty())
    {
        Config::MonitorProfile initial;
        initial.id = Config::GenerateId();
        initial.name = L"Redmi G Pro 27U";
        initial.bleEnabled = false;
        initial.bleToken = std::string(BleProtocol::kDefaultBleToken);
        initial.adbEnabled = true;
        m_drafts.push_back(std::move(initial));
    }

    int targetIndex = 0;
    if (auto selectedId = Config::SelectedMonitorId())
    {
        for (size_t i = 0; i < m_drafts.size(); ++i)
        {
            if (m_drafts[i].id == *selectedId)
            {
                targetIndex = static_cast<int>(i);
                break;
            }
        }
    }
    LoadDraftToForm(targetIndex);
}

void SettingsWindow::RefreshMonitorSelector()
{
    if (!m_monitorSelector) return;
    bool prevLoading = m_loadingForm;
    m_loadingForm = true;

    m_monitorSelector.Items().Clear();
    for (size_t i = 0; i < m_drafts.size(); ++i)
    {
        std::wstring title = std::to_wstring(i + 1) + L". " + m_drafts[i].DisplayName();
        m_monitorSelector.Items().Append(box_value(title));
    }
    if (!m_drafts.empty())
    {
        m_monitorSelector.SelectedIndex(std::clamp(m_editingIndex, 0, static_cast<int>(m_drafts.size()) - 1));
    }
    if (m_deleteMonitorButton)
    {
        m_deleteMonitorButton.IsEnabled(m_drafts.size() > 1);
    }

    m_loadingForm = prevLoading;
}

void SettingsWindow::LoadDraftToForm(int index)
{
    if (m_drafts.empty()) return;
    m_editingIndex = std::clamp(index, 0, static_cast<int>(m_drafts.size()) - 1);
    auto const& p = m_drafts[static_cast<size_t>(m_editingIndex)];

    m_loadingForm = true;
    RefreshMonitorSelector();
    m_nameField.Text(hstring(p.name));
    m_bleSwitch.IsOn(p.bleEnabled);
    m_bleDeviceIdField.Text(hstring(Util::Utf8ToWide(
        p.bleDeviceId.empty() ? "" : BleProtocol::FormatDeviceId(p.bleDeviceId))));
    m_bleTokenField.Text(hstring(Util::Utf8ToWide(p.bleToken)));
    m_adbSwitch.IsOn(p.adbEnabled);
    m_adbAddressField.Text(hstring(p.adbAddress));
    if (m_errorInfo) m_errorInfo.IsOpen(false);
    if (m_provisionInfo) m_provisionInfo.IsOpen(false);
    m_loadingForm = false;

    UpdateChannelControlsState();
    ResizeToContent();
}

void SettingsWindow::CommitFormToCurrentDraft()
{
    if (m_editingIndex < 0 || m_editingIndex >= static_cast<int>(m_drafts.size()))
    {
        return;
    }
    auto& p = m_drafts[static_cast<size_t>(m_editingIndex)];
    p.name = std::wstring(m_nameField.Text());
    p.bleEnabled = m_bleSwitch.IsOn();
    auto rawDevId = Util::WideToUtf8(std::wstring(m_bleDeviceIdField.Text()));
    auto trimmedDevId = Util::Trim(std::wstring(m_bleDeviceIdField.Text()));
    p.bleDeviceId = trimmedDevId.empty()
        ? std::string{}
        : BleProtocol::NormalizeDeviceId(rawDevId).value_or(rawDevId);
    p.bleToken = Util::WideToUtf8(std::wstring(m_bleTokenField.Text()));
    p.adbEnabled = m_adbSwitch.IsOn();
    p.adbAddress = Util::Trim(std::wstring(m_adbAddressField.Text()));
}

void SettingsWindow::AddMonitor()
{
    CommitFormToCurrentDraft();
    Config::MonitorProfile added;
    added.id = Config::GenerateId();
    added.name = L"显示器 " + std::to_wstring(m_drafts.size() + 1);
    added.bleEnabled = true;
    added.bleToken = std::string(BleProtocol::kDefaultBleToken);
    added.adbEnabled = false;
    m_drafts.push_back(std::move(added));
    LoadDraftToForm(static_cast<int>(m_drafts.size()) - 1);
}

void SettingsWindow::RemoveCurrentMonitor()
{
    if (m_drafts.size() <= 1) return;
    int idx = std::clamp(m_editingIndex, 0, static_cast<int>(m_drafts.size()) - 1);
    m_drafts.erase(m_drafts.begin() + idx);
    int nextIdx = std::min(idx, static_cast<int>(m_drafts.size()) - 1);
    LoadDraftToForm(nextIdx);
}

void SettingsWindow::UpdateChannelControlsState()
{
    bool bleOn = m_bleSwitch && m_bleSwitch.IsOn();
    if (m_bleDetailsPanel)
    {
        m_bleDetailsPanel.Opacity(bleOn ? 1.0 : 0.72);
    }
    bool adbOn = m_adbSwitch && m_adbSwitch.IsOn();
    if (m_adbAddressField)
    {
        m_adbAddressField.Opacity(adbOn ? 1.0 : 0.78);
    }
}

void SettingsWindow::ToggleScan()
{
    if (m_scanning)
    {
        StopScan();
        if (m_scanStatusText)
        {
            m_scanStatusText.Text(L"扫描已停止");
        }
        return;
    }

    if (!m_scanner)
    {
        m_scanner = std::make_unique<BleManager>();
        auto alive = m_alive;
        auto dispatcher = m_dispatcher;

        m_scanner->OnDiscoveryUpdate = [this, alive, dispatcher](
            std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
            auto copy = devices;
            dispatcher.TryEnqueue([this, alive, copy = std::move(copy)] {
                if (!alive->load()) return;
                RenderDiscoveredDevices(copy);
            });
        };

        m_scanner->OnCentralStateChange = [this, alive, dispatcher](BleStatus status) {
            dispatcher.TryEnqueue([this, alive, status] {
                if (!alive->load() || !m_scanStatusText) return;
                if (status == BleStatus::Scanning)
                {
                    m_scanStatusText.Text(L"正在搜索附近开启 MiDisplay BLE 的显示器…");
                }
                else
                {
                    m_scanStatusText.Text(hstring(BleStatusLabel(status)));
                }
                ResizeToContent();
            });
        };
    }

    m_scanning = true;
    m_scanButton.Content(box_value(L"停止扫描"));
    m_scanStatusText.Text(L"正在搜索附近开启 MiDisplay BLE 的显示器…");
    m_scanner->StartDiscovery();
    ResizeToContent();
}

void SettingsWindow::StopScan()
{
    m_scanning = false;
    if (m_scanner)
    {
        m_scanner->StopDiscovery();
    }
    if (m_scanButton)
    {
        m_scanButton.Content(box_value(L"扫描附近"));
    }
}

void SettingsWindow::RenderDiscoveredDevices(std::vector<BleProtocol::DiscoveredBleDevice> const& devices)
{
    if (!m_scanListPanel) return;
    m_scanListPanel.Children().Clear();

    if (devices.empty())
    {
        m_scanListPanel.Visibility(Visibility::Collapsed);
        if (m_scanning && m_scanStatusText)
        {
            m_scanStatusText.Text(L"正在搜索附近显示器…（请确认显示器蓝牙服务已运行）");
        }
        ResizeToContent();
        return;
    }

    if (m_scanStatusText)
    {
        m_scanStatusText.Text(hstring(L"发现 " + std::to_wstring(devices.size()) + L" 台设备，点击即可填入绑定："));
    }
    m_scanListPanel.Visibility(Visibility::Visible);

    for (auto const& dev : devices)
    {
        std::wstring label = Util::Utf8ToWide(dev.DisplayName());
        if (dev.deviceId)
        {
            label += L" · ID " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(*dev.deviceId));
        }
        else
        {
            label += L" · 旧版 APK (" + Util::Utf8ToWide(dev.AddressString()) + L")";
        }
        label += L" · " + std::to_wstring(dev.rssi) + L" dBm";

        Button itemBtn;
        itemBtn.HorizontalAlignment(HorizontalAlignment::Stretch);
        itemBtn.HorizontalContentAlignment(HorizontalAlignment::Left);
        itemBtn.CornerRadius(CornerRadius{ Ui::kTileRadius, Ui::kTileRadius, Ui::kTileRadius, Ui::kTileRadius });
        itemBtn.Content(box_value(label));

        auto chosenId = dev.deviceId;
        auto chosenAddr = dev.AddressString();
        itemBtn.Click([this, chosenId, chosenAddr](auto const&, auto const&) {
            m_bleSwitch.IsOn(true);
            if (chosenId)
            {
                m_bleDeviceIdField.Text(hstring(Util::Utf8ToWide(BleProtocol::FormatDeviceId(*chosenId))));
            }
            else
            {
                m_bleDeviceIdField.Text(L"");
            }
            if (m_editingIndex >= 0 && m_editingIndex < static_cast<int>(m_drafts.size()))
            {
                m_drafts[static_cast<size_t>(m_editingIndex)].bleAddress = chosenAddr;
            }
            if (m_scanStatusText)
            {
                m_scanStatusText.Text(hstring(L"已选择蓝牙设备 " + Util::Utf8ToWide(chosenAddr) + L"，请核对配对 Token 后保存。"));
            }
            m_bleTokenField.Focus(FocusState::Programmatic);
            m_bleTokenField.SelectAll();
            ResizeToContent();
        });

        m_scanListPanel.Children().Append(itemBtn);
    }
    ResizeToContent();
}

void SettingsWindow::StartAdbProvisioning()
{
    if (m_provisioning) return;

    std::wstring rawAddr = Util::Trim(std::wstring(m_adbAddressField.Text()));
    if (!Config::Normalize(rawAddr))
    {
        m_provisionInfo.Severity(InfoBarSeverity::Error);
        m_provisionInfo.Message(L"请先在下方「显示器 IP 地址」填入有效的显示器局域网 IPv4 地址。");
        m_provisionInfo.IsOpen(true);
        m_adbAddressField.Focus(FocusState::Programmatic);
        ResizeToContent();
        return;
    }

    std::string existingToken = Util::WideToUtf8(std::wstring(m_bleTokenField.Text()));
    m_provisioning = true;
    m_provisionButton.IsEnabled(false);
    m_provisionInfo.Severity(InfoBarSeverity::Informational);
    m_provisionInfo.Message(L"正在通过 ADB 连接显示器…");
    m_provisionInfo.IsOpen(true);
    ResizeToContent();

    auto alive = m_alive;
    auto dispatcher = m_dispatcher;
    int targetMonitorIndex = m_editingIndex;

    std::thread([this, alive, dispatcher, rawAddr, existingToken, targetMonitorIndex] {
        auto outcome = BleProvisioner::ProvisionViaAdb(
            rawAddr,
            existingToken,
            [this, alive, dispatcher](std::wstring const& stepText) {
                dispatcher.TryEnqueue([this, alive, stepText] {
                    if (!alive->load() || !m_provisionInfo) return;
                    m_provisionInfo.Severity(InfoBarSeverity::Informational);
                    m_provisionInfo.Message(hstring(stepText));
                    m_provisionInfo.IsOpen(true);
                    ResizeToContent();
                });
            });

        dispatcher.TryEnqueue([this, alive, outcome, targetMonitorIndex] {
            if (!alive->load()) return;
            m_provisioning = false;
            if (m_provisionButton) m_provisionButton.IsEnabled(true);

            if (!outcome.ok)
            {
                m_provisionInfo.Severity(InfoBarSeverity::Error);
                m_provisionInfo.Message(hstring(outcome.errorMessage));
                m_provisionInfo.IsOpen(true);
                ResizeToContent();
                return;
            }

            if (targetMonitorIndex == m_editingIndex)
            {
                m_bleSwitch.IsOn(true);
                m_bleTokenField.Text(hstring(Util::Utf8ToWide(outcome.token)));
                if (!outcome.deviceId.empty())
                {
                    m_bleDeviceIdField.Text(hstring(Util::Utf8ToWide(BleProtocol::FormatDeviceId(outcome.deviceId))));
                }
            }
            else if (targetMonitorIndex >= 0 && targetMonitorIndex < static_cast<int>(m_drafts.size()))
            {
                auto& d = m_drafts[static_cast<size_t>(targetMonitorIndex)];
                d.bleEnabled = true;
                d.bleToken = outcome.token;
                if (!outcome.deviceId.empty()) d.bleDeviceId = outcome.deviceId;
            }

            std::wstring msg = L"蓝牙一键配对完成！";
            if (!outcome.deviceId.empty())
            {
                msg += L"设备 ID: " + Util::Utf8ToWide(BleProtocol::FormatDeviceId(outcome.deviceId)) + L" · ";
            }
            msg += L"点击「保存设置」后即可生效（显示器可关闭 Wi-Fi 断网使用）。";
            m_provisionInfo.Severity(InfoBarSeverity::Success);
            m_provisionInfo.Message(hstring(msg));
            m_provisionInfo.IsOpen(true);
            ResizeToContent();
        });
    }).detach();
}

void SettingsWindow::Save()
{
    CommitFormToCurrentDraft();

    for (size_t i = 0; i < m_drafts.size(); ++i)
    {
        auto& p = m_drafts[i];
        std::wstring prefix = m_drafts.size() >= 2
            ? (L"「" + p.DisplayName() + L"」：")
            : std::wstring{};

        // 若用户填了合法 IP 但忘了打开开关且未开蓝牙，自动启用 ADB 方便一键上手
        if (!p.bleEnabled && !p.adbEnabled && !p.adbAddress.empty() && Config::Normalize(p.adbAddress))
        {
            p.adbEnabled = true;
        }

        if (!p.bleEnabled && !p.adbEnabled)
        {
            m_errorInfo.Message(hstring(prefix + L"请至少启用「蓝牙通道」或「无线 ADB 通道」中的一项。"));
            m_errorInfo.IsOpen(true);
            LoadDraftToForm(static_cast<int>(i));
            return;
        }

        if (p.bleEnabled)
        {
            if (!BleProtocol::IsValidToken(p.bleToken))
            {
                m_errorInfo.Message(hstring(prefix + L"蓝牙配对 Token 不能为空，长度不超过 113 字节且不能包含控制字符。"));
                m_errorInfo.IsOpen(true);
                LoadDraftToForm(static_cast<int>(i));
                m_bleTokenField.Focus(FocusState::Programmatic);
                return;
            }
            if (!p.bleDeviceId.empty())
            {
                auto normId = BleProtocol::NormalizeDeviceId(p.bleDeviceId);
                if (!normId)
                {
                    m_errorInfo.Message(hstring(prefix + L"设备短 ID 必须为 8 位十六进制字符（如 A3F9-1C02），或留空以自动匹配。"));
                    m_errorInfo.IsOpen(true);
                    LoadDraftToForm(static_cast<int>(i));
                    m_bleDeviceIdField.Focus(FocusState::Programmatic);
                    return;
                }
                p.bleDeviceId = *normId;
            }
        }
        else if (!p.bleDeviceId.empty())
        {
            p.bleDeviceId = BleProtocol::NormalizeDeviceId(p.bleDeviceId).value_or("");
        }

        if (p.adbEnabled)
        {
            auto normAddr = Config::Normalize(p.adbAddress);
            if (!normAddr)
            {
                m_errorInfo.Message(hstring(prefix + L"请输入有效的显示器 IPv4 地址，端口范围为 1–65535。"));
                m_errorInfo.IsOpen(true);
                LoadDraftToForm(static_cast<int>(i));
                m_adbAddressField.Focus(FocusState::Programmatic);
                return;
            }
            p.adbAddress = *normAddr;
        }
        else if (!p.adbAddress.empty())
        {
            if (auto normAddr = Config::Normalize(p.adbAddress))
            {
                p.adbAddress = *normAddr;
            }
        }
    }

    if (!m_drafts.empty())
    {
        int sel = std::clamp(m_editingIndex, 0, static_cast<int>(m_drafts.size()) - 1);
        Config::SetSelectedMonitorId(m_drafts[static_cast<size_t>(sel)].id);
    }

    if (!Config::SaveMonitors(m_drafts))
    {
        m_errorInfo.Message(L"无法写入注册表保存设置，请稍后重试。");
        m_errorInfo.IsOpen(true);
        ResizeToContent();
        return;
    }

    Hide();
    if (OnSaved) OnSaved();
}

void SettingsWindow::SyncStartupSwitch()
{
    auto enabled = Startup::IsEnabled();
    m_syncingStartup = true;
    m_startupSwitch.IsOn(enabled.value_or(false));
    m_startupSwitch.IsEnabled(enabled.has_value());
    m_syncingStartup = false;
    m_startupError.Message(L"无法读取 Windows 启动项，请检查权限后重新打开设置。");
    m_startupError.IsOpen(!enabled.has_value());
}

void SettingsWindow::ChangeStartup()
{
    if (m_syncingStartup) return;
    bool enabled = m_startupSwitch.IsOn();
    if (Startup::SetEnabled(enabled))
    {
        m_startupError.IsOpen(false);
    }
    else
    {
        m_syncingStartup = true;
        m_startupSwitch.IsOn(!enabled);
        m_syncingStartup = false;
        m_startupError.Message(L"无法更改开机自启设置，请检查启动项权限或应用路径长度后重试。");
        m_startupError.IsOpen(true);
    }
    ResizeToContent();
}

void SettingsWindow::Show()
{
    SyncStartupSwitch();
    SyncVolumeKeySwitch();
    SyncShowMonitorVolumeOsdSwitch();
    // 重复唤出时保留正在编辑的内容。
    if (!m_appWindow.IsVisible())
    {
        ReloadDraftsFromConfig();
        m_errorInfo.IsOpen(false);
        ResizeToContent();
        CenterOnScreen();
    }
    m_appWindow.Show();
    m_window.Activate();
    SetForegroundWindow(m_hwnd);
    ResizeToContent();
}

void SettingsWindow::Hide()
{
    StopScan();
    m_appWindow.Hide();
}

void SettingsWindow::ResizeToContent()
{
    if (!m_root || !m_appWindow || !m_hwnd) return;
    constexpr float widthDip = 500.0f;
    m_root.Measure({ widthDip, std::numeric_limits<float>::infinity() });
    double scale = static_cast<double>(GetDpiForWindow(m_hwnd)) / 96.0;
    if (scale <= 0.0) scale = 1.0;
    auto height = std::max(340.0f, m_root.DesiredSize().Height);
    MONITORINFO monitor{ sizeof(monitor) };
    if (GetMonitorInfoW(MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
    {
        float maxDip = static_cast<float>((monitor.rcWork.bottom - monitor.rcWork.top) / scale - 72.0);
        if (maxDip > 340.0f)
        {
            height = std::min(height, maxDip);
        }
    }
    m_appWindow.ResizeClient({
        static_cast<int>(std::ceil(widthDip * scale)),
        static_cast<int>(std::ceil(height * scale))
    });
}

void SettingsWindow::CenterOnScreen()
{
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO info{ sizeof(info) };
    if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &info)) return;
    auto size = m_appWindow.Size();
    int x = info.rcWork.left + (info.rcWork.right - info.rcWork.left - size.Width) / 2;
    int y = info.rcWork.top + (info.rcWork.bottom - info.rcWork.top - size.Height) / 2;
    m_appWindow.Move({ x, y });
}

void SettingsWindow::SyncVolumeKeySwitch()
{
    auto enabled = Config::CaptureVolumeKeys();
    m_syncingVolumeKeys = true;
    m_volumeKeySwitch.IsOn(enabled.value_or(false));
    m_volumeKeySwitch.IsEnabled(enabled.has_value());
    m_syncingVolumeKeys = false;
    bool active = enabled && (!*enabled || (OnCaptureChanged && OnCaptureChanged(true)));
    m_volumeKeyError.Message(enabled ? L"无法启用音量键监听，请关闭开关后重新开启。" : L"无法读取音量键设置，请检查权限后重新打开设置。");
    m_volumeKeyError.IsOpen(!active);
}

void SettingsWindow::ChangeVolumeKeys()
{
    if (m_syncingVolumeKeys) return;
    bool enabled = m_volumeKeySwitch.IsOn();
    bool applied = OnCaptureChanged && OnCaptureChanged(enabled);
    if (applied && Config::SetCaptureVolumeKeys(enabled))
    {
        m_volumeKeyError.IsOpen(false);
    }
    else
    {
        if (applied && OnCaptureChanged) OnCaptureChanged(!enabled);
        m_syncingVolumeKeys = true;
        m_volumeKeySwitch.IsOn(!enabled);
        m_syncingVolumeKeys = false;
        m_volumeKeyError.Message(L"无法保存设置或启用音量键监听，请稍后重试。");
        m_volumeKeyError.IsOpen(true);
    }
    ResizeToContent();
}

void SettingsWindow::SyncShowMonitorVolumeOsdSwitch()
{
    auto enabled = Config::ShowMonitorVolumeOsd();
    m_syncingShowMonitorVolumeOsd = true;
    m_showMonitorVolumeOsdSwitch.IsOn(enabled.value_or(false));
    m_showMonitorVolumeOsdSwitch.IsEnabled(enabled.has_value());
    m_syncingShowMonitorVolumeOsd = false;
    m_showMonitorVolumeOsdError.Message(L"无法读取显示器音量条设置，请检查权限后重新打开设置。");
    m_showMonitorVolumeOsdError.IsOpen(!enabled.has_value());
}

void SettingsWindow::ChangeShowMonitorVolumeOsd()
{
    if (m_syncingShowMonitorVolumeOsd) return;
    bool enabled = m_showMonitorVolumeOsdSwitch.IsOn();
    if (Config::SetShowMonitorVolumeOsd(enabled))
    {
        m_showMonitorVolumeOsdError.IsOpen(false);
    }
    else
    {
        m_syncingShowMonitorVolumeOsd = true;
        m_showMonitorVolumeOsdSwitch.IsOn(!enabled);
        m_syncingShowMonitorVolumeOsd = false;
        m_showMonitorVolumeOsdError.Message(L"无法保存显示器音量条设置，请稍后重试。");
        m_showMonitorVolumeOsdError.IsOpen(true);
    }
    ResizeToContent();
}
