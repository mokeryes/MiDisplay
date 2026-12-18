#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include "TrayProtocol.h"
#include "UiTheme.h"

// WinUI 3 纯代码三栏水平折叠音频混合器控件（344 DIP 卡片，严格对齐 AUDIO_MIXER_SPEC.md 第 2 章）。
// 仅依赖 TrayProtocol::Snapshot POD 与回调函数，与 TrayHost 守护进程解耦。
class AudioMixerDeckControl
{
public:
    using SendAudioCommand = std::function<void(TrayProtocol::AudioMixerCommandPayload const&)>;
    using SendScalarCommand = std::function<void(TrayProtocol::Command, int)>;

    AudioMixerDeckControl(
        UiPalette const& palette,
        SendAudioCommand sendAudio,
        SendScalarCommand sendScalar);
    ~AudioMixerDeckControl();

    AudioMixerDeckControl(AudioMixerDeckControl const&) = delete;
    AudioMixerDeckControl& operator=(AudioMixerDeckControl const&) = delete;

    winrt::Microsoft::UI::Xaml::Controls::Border Root() const noexcept { return m_rootCard; }

    void ApplyPalette(UiPalette const& palette);
    void Update(TrayProtocol::Snapshot const& snap);

private:
    void BuildUi();
    void BuildCollapsedPillar(int colIndex);
    void BuildMicExpandedBody();
    void BuildHostsExpandedBody();
    void BuildOutputsExpandedBody();

    void SetExpandedColumn(int colIndex, bool notifyHost);
    void SetMicRevealed(bool revealed, bool animate);
    void UpdateColumnLayoutImmediate();
    void StartColumnWidthAnimation();
    void StartCurtainAnimation();
    void UpdateCurtainPositionImmediate();

    void RefreshAllVisuals();
    void RefreshCollapsedSummary(int colIndex);
    void RefreshMicColumn();
    void RefreshHostsColumn();
    void RefreshOutputsColumn();
    void RefreshColumnChrome();

    winrt::Microsoft::UI::Xaml::Controls::Border CreateLiquidScrubTile(
        std::string const& targetId,
        std::wstring const& title,
        std::wstring const& subtitle,
        int volume,
        bool muted,
        bool highlightBorder,
        bool isMic,
        wchar_t const* leadingGlyph,
        bool showStatusDot,
        bool dotIsJade,
        TrayProtocol::AudioUiOp toggleMuteOp,
        TrayProtocol::AudioUiOp setVolumeOp);

    void EmitAudioCommand(
        TrayProtocol::AudioUiOp op,
        std::string const& targetId,
        int value,
        bool isPreview);

    static double EvalEaseOutCubicBezier(double t) noexcept;
    static bool AnimationsEnabled() noexcept;
    static std::wstring Utf8ToWideLocal(char const* s);
    static wchar_t const* OutputKindGlyph(int kind) noexcept;

    UiPalette m_palette{};
    SendAudioCommand m_sendAudio;
    SendScalarCommand m_sendScalar;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    TrayProtocol::Snapshot m_snapshot{};
    bool m_hasSnapshot{ false };
    int m_expandedCol{ 0 }; // -1=all-closed, 0=mic, 1=hosts, 2=outputs
    bool m_micRevealed{ true };
    bool m_anyTileDragging{ false };
    bool m_pendingUpdateAfterDrag{ false };

    // 根卡片与三栏布局
    winrt::Microsoft::UI::Xaml::Controls::Border m_rootCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_columnsGrid{ nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::ColumnDefinition, 3> m_colDefs{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_colBorders{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Grid, 3> m_collapsedViews{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Grid, 3> m_expandedViews{ nullptr, nullptr, nullptr };

    // 闭合态窄柱元素
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_collapsedIconWells{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::FontIcon, 3> m_collapsedIcons{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::StackPanel, 3> m_collapsedDotsPanels{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_collapsedMeterTracks{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_collapsedMeterFills{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::TextBlock, 3> m_collapsedSummaryTexts{ nullptr, nullptr, nullptr };
    std::array<bool, 3> m_colHovered{ false, false, false };

    // 展开态栏头元素
    std::array<winrt::Microsoft::UI::Xaml::Controls::Border, 3> m_expandedIconWells{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::FontIcon, 3> m_expandedIcons{ nullptr, nullptr, nullptr };
    std::array<winrt::Microsoft::UI::Xaml::Controls::TextBlock, 3> m_expandedTitles{ nullptr, nullptr, nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_micActionPill{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_micActionPillText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_hostsActionPill{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_hostsActionPillText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_outputsCountPill{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_outputsCountPillText{ nullptr };

    // 首栏：麦克风双层揭幕舞台（持久化节点）
    winrt::Microsoft::UI::Xaml::Controls::Border m_micPinnedSlot{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_micStageClip{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_micStage{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_micReceiversHeaderText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_micReceiversCountText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_micReceiversGrid{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_otherMicsCurtain{ nullptr };
    winrt::Microsoft::UI::Xaml::Media::TranslateTransform m_curtainTransform{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Border m_curtainHandle{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_curtainHandleText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_curtainMicsList{ nullptr };
    double m_micStageHeight{ 186.0 };

    // 第二栏：电脑音源列表 & 第三栏：发声设备列表
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_hostsList{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_outputsList{ nullptr };

    // 底部极简手势提示条
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_footerLeftText{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::TextBlock m_footerRightText{ nullptr };

    // 三栏宽度动画状态（~120Hz DispatcherQueueTimer, 380ms）
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_colAnimTimer{ nullptr };
    std::chrono::steady_clock::time_point m_colAnimStart{};
    std::array<double, 3> m_colStartW{ 198.0, 56.0, 56.0 };
    std::array<double, 3> m_colCurrentW{ 198.0, 56.0, 56.0 };
    std::array<double, 3> m_colTargetW{ 198.0, 56.0, 56.0 };

    // 麦克风帘幕滑动动画状态（~120Hz DispatcherQueueTimer, 420ms）
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_curtainAnimTimer{ nullptr };
    std::chrono::steady_clock::time_point m_curtainAnimStart{};
    double m_curtainStartY{ 0.0 };
    double m_curtainCurrentY{ 0.0 };
    double m_curtainTargetY{ 0.0 };

    // 结构签名缓存，避免无变化时闪烁重建
    std::string m_lastMicSig;
    std::string m_lastHostsSig;
    std::string m_lastOutputsSig;
    bool m_lastPaletteDark{ false };
};
