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
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

#include "LiquidGlass.h"
#include "TrayProtocol.h"
#include "UiTheme.h"

// WinUI 3 托盘音频路由主控件 v3.0：
// - 默认折叠态（经典水平主音量条 + 麦/喇叭设备状态点阵脉冲灯）↔ 动态展开（3 套视图 + 统一麦克风卡片 + 实时输出读数）
// - 监听转盘支持 < / > 翻页按钮与真实圆周极角旋转调音
// - 全图标/Logo 优先 + Hover 悬浮提示，统一 33ms 实时拖拽调音，严禁滚轮调音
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
    std::function<void()> OnLayoutChanged;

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

    struct HostMicGroup
    {
        std::string hostId;
        std::wstring hostTitle;
        std::vector<int> micIndices;
    };

    struct MasterOutputInfo
    {
        int volume{ 0 };
        bool muted{ false };
        bool isInactive{ false };
        bool hasTarget{ false };
        std::wstring targetName;
    };

    void BuildUi();
    void RebuildAll(bool force = false);
    void RebuildHeader();
    void RebuildCollapsedView();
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
        TrayProtocol::AudioUiOp setVolumeOp,
        bool showHostSilhouette = false,
        bool hostIsMac = false,
        std::wstring const& tooltip = {});

    winrt::Microsoft::UI::Xaml::UIElement CreateSignalBars(bool isLive, winrt::Windows::UI::Color barColor);
    winrt::Microsoft::UI::Xaml::Controls::Border CreatePickerOverlaySheet();

    void EmitAudioCommand(
        TrayProtocol::AudioUiOp op,
        std::string const& targetId,
        std::string const& secondaryId,
        int value,
        bool isPreview);

    void ToggleRouterExpanded();
    void NotifyLayoutChanged();
    void RegisterDragTimer(winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer const& timer);
    void StopAllDragTimers();
    void UpdateCassetteTimerState();
    void UpdatePulseTimerState();
    std::string ComputeRenderSignature() const;

    MasterOutputInfo ComputeMasterOutputInfo() const;
    std::vector<int> CollectVisibleHostIndices() const;
    uint32_t ComputeVisibleHostMask(std::vector<int> const& visibleHosts) const noexcept;
    std::vector<HostOutputGroup> CollectGroupedOutputs() const;
    std::vector<HostMicGroup> CollectGroupedMics() const;
    int ResolveFocusedOutputIndex() const noexcept;
    int HostGain(int hostIdx) const noexcept;
    int OutputGain(int outIdx) const noexcept;
    int EffectiveVolume(int outIdx, int hostIdx) const noexcept;
    bool IsOutputLive(int outIdx, std::vector<int> const& visibleHosts) const noexcept;
    int CountActiveOutputs(std::vector<int> const& visibleHosts) const noexcept;
    bool IsHostMac(int hostIdx) const noexcept;
    bool IsHostIdMac(std::string const& hostId) const noexcept;
    std::wstring ResolveHostTitleById(std::string const& hostId, char const* fallbackShort) const;
    std::wstring JoinedRoutedHosts(uint32_t mask, std::vector<int> const& visibleHosts, wchar_t const* sep) const;
    std::wstring HostDisplayShort(int hostIdx) const;
    std::wstring HostDisplayFull(int hostIdx) const;

    static bool AnimationsEnabled() noexcept;
    static std::wstring Utf8ToWideLocal(char const* s);
    static wchar_t const* OutputKindGlyph(int kind) noexcept;
    static wchar_t const* VolumeLevelGlyph(int volume, bool muted) noexcept;

    UiPalette m_palette{};
    SendAudioCommand m_sendAudio;
    SendScalarCommand m_sendScalar;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    TrayProtocol::Snapshot m_snapshot{};
    bool m_hasSnapshot{ false };
    bool m_panelVisible{ false };

    // 本地交互态（与 Snapshot 同步，并支持即时乐观响应）
    TrayProtocol::AudioRouterViewMode m_viewMode{ TrayProtocol::AudioRouterViewMode::Tape };
    bool m_routerExpanded{ false };
    bool m_lastSnapRouterExpanded{ false };
    bool m_micExpanded{ true };
    bool m_lastSnapMicExpanded{ true };
    bool m_tapeFlipped{ false };
    std::string m_tapePickOutputId;
    std::string m_localFocusedOutputId;
    bool m_anyTileDragging{ false };
    bool m_pendingUpdateAfterDrag{ false };
    uint64_t m_dragEpoch{ 0 };

    // 滚动位置保持
    double m_savedMatrixScrollY{ 0.0 };
    double m_savedEditorScrollY{ 0.0 };
    double m_savedDockScrollX{ 0.0 };

    // 根骨架与区块宿主
    winrt::Microsoft::UI::Xaml::Controls::Border m_rootCard{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::StackPanel m_rootStack{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_headerHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_instrumentHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_micHost{ nullptr };
    winrt::Microsoft::UI::Xaml::Controls::Grid m_readoutHost{ nullptr };

    // 磁带双卷轴旋转定时器（仅托盘可见且展开磁带正面有活跃输出时运行，不可见立即停表零 CPU）
    winrt::Microsoft::UI::Xaml::Media::RotateTransform m_leftReelTransform{ nullptr };
    winrt::Microsoft::UI::Xaml::Media::RotateTransform m_rightReelTransform{ nullptr };
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_reelTimer{ nullptr };
    double m_reelAngleDeg{ 0.0 };

    // 折叠态活跃设备翡翠圆点脉冲呼吸定时器（仅托盘可见且折叠态有活跃绿点且开启动画时运行，不可见立即停表零 CPU）
    std::vector<winrt::weak_ref<winrt::Microsoft::UI::Xaml::Shapes::Ellipse>> m_pulsingDots;
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_pulseTimer{ nullptr };
    double m_pulsePhase{ 0.0 };

    // 折叠态经典主音量条（仅作视觉/状态持有，避免 lambda 强捕获循环引用）
    LiquidGlass::PrecisionSlider m_collapsedMasterSlider;

    // 追踪拖拽节流尾定时器，确保 ApplyPalette / 析构时全部停表置空
    std::vector<winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer> m_dragTimers;

    // 渲染签名去重
    std::string m_lastRenderSig;
};
