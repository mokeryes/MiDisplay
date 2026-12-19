#pragma once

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

// WinUI 3 托盘音频路由主控件：
// - 3 套可切换视图（场景磁带 Tape / 触点矩阵 Matrix / 监听转盘 Dial），彻底移除旧版三栏手风琴
// - 共用音频输入（单行最多 4 个，超出支持按住横向拖动 + 左右柔和渐隐）与共用实时输出读数
// - 统一粘滞拖拽防误触静音，严禁滚轮调音，物理归属顺序固定不跳动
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

    std::function<void()> OnOpenAudioSettings;

    void ApplyPalette(UiPalette const& palette);
    void Update(TrayProtocol::Snapshot const& snap);
    void SetPanelVisible(bool visible);

private:
    enum class VolumeTileStyle
    {
        SingleRow = 0,
        TapeGridCard = 1,
        MatrixHeader = 2,
        MatrixOutput = 3,
    };

    struct HostOutputGroup
    {
        std::string hostId;
        std::wstring hostTitle;
        std::vector<int> outputIndices;
    };

    void BuildUi();
    void RebuildAll(bool force = false);
    void RebuildHeader();
    void RebuildInstrument();
    void RebuildTapeView();
    void RebuildMatrixView();
    void RebuildDialView();
    void RebuildMicBox();
    void RebuildReadout();

    winrt::Microsoft::UI::Xaml::Controls::Border CreateVolumeTile(
        VolumeTileStyle style,
        std::string const& targetId,
        std::wstring const& label,
        int volume,
        bool muted,
        bool isMic,
        bool useSurfaceBg,
        bool showLivePip,
        wchar_t const* normalGlyph,
        TrayProtocol::AudioUiOp toggleMuteOp,
        TrayProtocol::AudioUiOp setVolumeOp);

    winrt::Microsoft::UI::Xaml::UIElement CreateSignalBars(bool isLive, winrt::Windows::UI::Color barColor);
    winrt::Microsoft::UI::Xaml::Controls::Border CreatePickerOverlaySheet();

    void EmitAudioCommand(
        TrayProtocol::AudioUiOp op,
        std::string const& targetId,
        std::string const& secondaryId,
        int value,
        bool isPreview);

    void UpdateCassetteTimerState();
    std::string ComputeRenderSignature() const;

    std::vector<int> CollectVisibleHostIndices() const;
    uint32_t ComputeVisibleHostMask(std::vector<int> const& visibleHosts) const noexcept;
    std::vector<HostOutputGroup> CollectGroupedOutputs() const;
    int ResolveFocusedOutputIndex() const noexcept;
    int HostGain(int hostIdx) const noexcept;
    int OutputGain(int outIdx) const noexcept;
    int EffectiveVolume(int outIdx, int hostIdx) const noexcept;
    bool IsOutputLive(int outIdx, std::vector<int> const& visibleHosts) const noexcept;
    int CountActiveOutputs(std::vector<int> const& visibleHosts) const noexcept;
    std::wstring JoinedRoutedHosts(uint32_t mask, std::vector<int> const& visibleHosts, wchar_t const* sep) const;
    std::wstring HostDisplayShort(int hostIdx) const;
    std::wstring HostDisplayFull(int hostIdx) const;

    static bool AnimationsEnabled() noexcept;
    static std::wstring Utf8ToWideLocal(char const* s);
    static wchar_t const* OutputKindGlyph(int kind) noexcept;

    UiPalette m_palette{};
    SendAudioCommand m_sendAudio;
    SendScalarCommand m_sendScalar;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    TrayProtocol::Snapshot m_snapshot{};
    bool m_hasSnapshot{ false };
    bool m_panelVisible{ false };

    // 本地交互态（与 Snapshot 同步，并支持即时响应）
    TrayProtocol::AudioRouterViewMode m_viewMode{ TrayProtocol::AudioRouterViewMode::Tape };
    bool m_micExpanded{ true };
    bool m_tapeFlipped{ false };
    std::string m_tapePickOutputId;
    std::string m_localFocusedOutputId;
    bool m_anyTileDragging{ false };
    bool m_pendingUpdateAfterDrag{ false };

    // 滚动位置保持
    double m_savedMatrixScrollY{ 0.0 };
    double m_savedEditorScrollY{ 0.0 };
    double m_savedDockScrollX{ 0.0 };
    double m_savedMicRailScrollX{ 0.0 };

    // 根骨架与区块宿主
    winrt::Microsoft::UI::Xaml::Controls::Border m_rootCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_rootStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_headerHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_instrumentHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_micHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_readoutHost{ nullptr };

    // 磁带双卷轴旋转定时器（仅托盘可见且有活跃输出时运行，不可见或静默立即停表零 CPU）
    winrt::Microsoft::UI::Xaml::Media::RotateTransform m_leftReelTransform{ nullptr };
    winrt::Microsoft::UI::Xaml::Media::RotateTransform m_rightReelTransform{ nullptr };
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_reelTimer{ nullptr };
    double m_reelAngleDeg{ 0.0 };

    // 渲染签名去重
    std::string m_lastRenderSig;
};
