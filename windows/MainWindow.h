#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include "AudioMixerDeckControl.h"
#include "LiquidGlass.h"
#include "PanelPlacement.h"
#include "TrayProtocol.h"
#include "UiTheme.h"

// 托盘弹出 Liquid Glass 主控制面板（宽 376 DIP，1:1 对齐 macOS PanelContent.swift）。
// Level 0 Air 微光画布 + Level 1 近不透明内容卡 + Level 2 悬浮光学玻璃控件，常驻隐藏 0ms 秒开。
class MainWindow
{
public:
    using SendCommand = std::function<void(TrayProtocol::Command, int)>;

    MainWindow(TrayProtocol::Snapshot const& state, SendCommand send);
    ~MainWindow();

    MainWindow(MainWindow const&) = delete;
    MainWindow& operator=(MainWindow const&) = delete;

    void ApplyState();
    void TogglePanel();
    void ShowPanel();
    void HidePanel();
    bool IsVisible() const;

    void SetTrayRectProvider(std::function<bool(RECT&)> provider) { m_trayRectProvider = std::move(provider); }

    std::function<void()> OnOpenSettings;
    std::function<void()> OnOpenAudioSettings;
    std::function<void()> OnExit;

private:
    struct SourceTile
    {
        int id{ 0 };
        std::wstring name;
        winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::FontIcon icon{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock label{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::StackPanel trailing{ nullptr };
        LiquidGlass::DesktopSilhouetteElements osSilhouette{};
        winrt::Microsoft::UI::Xaml::Controls::FontIcon check{ nullptr };
        bool hovered{ false };
        bool pressed{ false };
        bool enabled{ false };
        bool selected{ false };
    };

    struct OptionPill
    {
        int value{ 0 };
        std::wstring label;
        winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock text{ nullptr };
        bool hovered{ false };
        bool pressed{ false };
        bool enabled{ false };
        bool selected{ false };
    };

    struct MonitorSignatureItem
    {
        std::wstring name;
        bool online{ false };
        bool isBuiltin{ false };
        bool isPortrait{ false };
        bool operator==(MonitorSignatureItem const&) const = default;
    };

    struct DisplaySignatureItem
    {
        std::wstring title;
        std::wstring subtitle;
        std::wstring boundMonitorName;
        bool isBuiltin{ false };
        bool isPortrait{ false };
        bool isSmartMonitor{ true };
        TrayProtocol::DisplayBackend backend{ TrayProtocol::DisplayBackend::Smart };
        bool operator==(DisplaySignatureItem const&) const = default;
    };

    void SetupWindow();
    void BuildUi();
    winrt::Microsoft::UI::Xaml::UIElement BuildTopHeaderBar();
    winrt::Microsoft::UI::Xaml::UIElement BuildEmptyStateCard();
    winrt::Microsoft::UI::Xaml::UIElement BuildSourceCard();
    winrt::Microsoft::UI::Xaml::UIElement BuildSlidersCard();
    winrt::Microsoft::UI::Xaml::UIElement BuildPictureCard();
    winrt::Microsoft::UI::Xaml::UIElement BuildDisplayCard();
    winrt::Microsoft::UI::Xaml::UIElement BuildQuietFooter();

    void RebuildHeaderButtons();
    void RebuildEmptyCardAction();
    void RebuildTransferBannerIfNeeded(bool force = false);
    void RebuildBleBannerIfNeeded(bool force = false);
    void RebuildDisplayListIfNeeded(bool force = false);
    void UpdateStatusPillIfNeeded(bool force = false);

    void ApplyPalette();
    void UpdateHeader();
    void UpdateMonitorSwitcher(bool force = false);
    void UpdateSyncToggleVisual();
    void UpdateSourceTiles();
    void RebuildDdcSourceTilesIfNeeded(bool force = false);
    void UpdateSlidersFromState();
    void UpdateBacklightReadout();
    void UpdateVolumeReadout();
    void UpdateMuteButtonVisual();
    void UpdatePictureCard();
    void UpdatePictureOptionVisuals();
    void UpdateDisplayCard(bool force = false);
    void UpdateSwapButtonVisual();
    void UpdateExitButtonVisual();

    bool HasAnyOnlineMonitor() const;
    std::wstring FormatEyebrow() const;
    std::wstring FormatShortChannelBadge() const;

    void ResizeToFitContent();
    void CapturePanelAnchor();
    void PositionPanel();
    void ApplyRoundedRegion(int width, int height, double scale);
    void OpenSettings();
    double ScaleFactor() const;
    double MaxPanelHeightDip() const;

    static LRESULT CALLBACK FrameSubclassProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
        UINT_PTR subclassId, DWORD_PTR refData);

    TrayProtocol::Snapshot const& m_state;
    SendCommand m_send;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    winrt::Microsoft::UI::Xaml::Window m_window{ nullptr };
    winrt::Microsoft::UI::Windowing::AppWindow m_appWindow{ nullptr };
    HWND m_hwnd{ nullptr };
    bool m_dwmCorners{ false };
    std::optional<PanelPlacement::Anchor> m_panelAnchor;
    bool m_resizing{ false };
    bool m_dark{ false };
    UiPalette m_palette{};

    // 根画布与滚动壳
    winrt::Microsoft::UI::Xaml::Controls::Grid m_root{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_airBackdrop{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::ScrollViewer m_scrollViewer{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_contentStack{ nullptr };

    // 1. 顶部悬浮 Header
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_eyebrowText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_titleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_headerButtonsHost{ nullptr };

    // 2. 多显示器分段玻璃胶囊（图标优先 + Hover 完整名悬浮）
    winrt::Microsoft::UI::Xaml::Controls::Border m_monitorSwitcherHost{ nullptr };
    std::vector<MonitorSignatureItem> m_lastMonitorSig;
    int m_lastMonitorSelected{ -1 };
    bool m_lastMonitorDark{ false };

    // 3. 空态引导卡 & 蓝牙修复/告警横幅
    winrt::Microsoft::UI::Xaml::Controls::Border m_emptyCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_emptyIconWellHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_emptyTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_emptyDescText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_emptyActionHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_transferBannerHost{ nullptr };
    std::wstring m_lastTransferBannerSig;
    winrt::Microsoft::UI::Xaml::Controls::Border m_bleBannerHost{ nullptr };
    std::wstring m_lastBleBannerSig;

    // 4. 信号源卡片
    winrt::Microsoft::UI::Xaml::Controls::Border m_sourceCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_sourceGrid{ nullptr };
    uint8_t m_lastSourceLayoutMask{ 0 };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_sourceTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_currentSourceText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_syncToggleBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_syncToggleIcon{ nullptr };
    bool m_syncToggleHovered{ false };
    bool m_syncTogglePressed{ false };
    winrt::Microsoft::UI::Xaml::Controls::Border m_statusPillHost{ nullptr };
    std::wstring m_lastStatusPillText;
    TrayProtocol::TransportChannel m_lastStatusPillChannel{ TrayProtocol::TransportChannel::None };
    bool m_lastStatusPillOnline{ false };
    bool m_lastStatusPillDark{ false };
    bool m_statusPillInitialized{ false };
    std::vector<SourceTile> m_sourceTiles;
    winrt::Microsoft::UI::Xaml::Controls::Grid m_ddcSourceGrid{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_ddcSourceHintText{ nullptr };
    std::wstring m_lastDdcInputSig;
    bool m_lastDdcInputDark{ false };

    // 5. 背光与音量卡片
    winrt::Microsoft::UI::Xaml::Controls::Border m_slidersCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_backlightLabel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_gammaModeBadge{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_gammaModeBadgeText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_backlightValueText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_backlightUnitText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_sunDimIcon{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_sunBrightIcon{ nullptr };
    LiquidGlass::PrecisionSlider m_backlightSlider;
    winrt::Microsoft::UI::Xaml::Controls::Border m_slidersDivider{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_volumeBlock{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_volumeLabel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_volumeValueText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_muteButtonBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_muteIcon{ nullptr };
    bool m_muteHovered{ false };
    bool m_mutePressed{ false };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_volumeMaxIcon{ nullptr };
    LiquidGlass::PrecisionSlider m_volumeSlider;

    // 6. 画面与控光可折叠卡片
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureHeaderButton{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_pictureTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_pictureSummaryText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_pictureChevron{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_pictureBodyPanel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureDivider{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_pictureModeLabel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_hdrBadge{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_hdrBadgeText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_pictureModeTrack{ nullptr };
    std::vector<OptionPill> m_pictureModePills;
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_dimmingLabel{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_dimmingTrack{ nullptr };
    std::vector<OptionPill> m_dimmingPills;
    bool m_expandPictureControls{ false };

    // 6.5 跨设备三栏音频混合器卡片
    std::unique_ptr<AudioMixerDeckControl> m_audioMixerDeck;

    // 7. 物理屏幕卡片
    winrt::Microsoft::UI::Xaml::Controls::Border m_displayCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_displayTitleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_displayCountText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_swapButtonBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_swapButtonIcon{ nullptr };
    bool m_swapHovered{ false };
    bool m_swapPressed{ false };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_displayListPanel{ nullptr };
    std::vector<DisplaySignatureItem> m_lastDisplaySig;
    bool m_lastDisplayDark{ false };

    // 8. 极简底栏
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_footerBrandText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_exitButtonBorder{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::FontIcon m_exitButtonIcon{ nullptr };
    bool m_exitHovered{ false };
    bool m_exitPressed{ false };

    std::function<bool(RECT&)> m_trayRectProvider;
    bool m_volumeDragging{ false };
    bool m_backlightDragging{ false };
    ULONGLONG m_lastBacklightSendTick{ 0 };
    int m_lastBacklightSentValue{ -1 };
    ULONGLONG m_lastVolumeSendTick{ 0 };
    int m_lastVolumeSentValue{ -1 };
    double m_panelWidthDip{ 376.0 };
    std::chrono::steady_clock::time_point m_lastHidden{};
};
