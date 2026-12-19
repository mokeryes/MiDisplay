#include "pch.h"

#include "AudioMixerDeckControl.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include <winrt/Windows.UI.ViewManagement.h>

#include "AudioMixerProtocol.h"
#include "AudioRouterThumbnails.h"
#include "LiquidGlass.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Text::FontWeights;
using winrt::Windows::UI::Text::TextDecorations;

using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;

namespace
{
    // Segoe Fluent Icons 字形（严禁 Emoji）
    constexpr wchar_t const* kGlyphMic = L"\uE720";
    constexpr wchar_t const* kGlyphMicOff = L"\uEC54";
    constexpr wchar_t const* kGlyphSpeaker = L"\uE767";
    constexpr wchar_t const* kGlyphMute = L"\uE74F";
    constexpr wchar_t const* kGlyphHeadphone = L"\uE7F6";
    constexpr wchar_t const* kGlyphDisplay = L"\uE7F4";
    constexpr wchar_t const* kGlyphLaptop = L"\uE770";
    constexpr wchar_t const* kGlyphBoxSpeaker = L"\uE7F5";
    constexpr wchar_t const* kGlyphPlus = L"\uE710";
    constexpr wchar_t const* kGlyphMinus = L"\uE738";
    constexpr wchar_t const* kGlyphCheck = L"\uE73E";
    constexpr wchar_t const* kGlyphChevronRight = L"\uE76C";
    constexpr wchar_t const* kGlyphChevronDown = L"\uE70D";
    constexpr wchar_t const* kGlyphChevronUp = L"\uE70E";
    constexpr wchar_t const* kGlyphArrowRight = L"\uE72A";
    constexpr wchar_t const* kGlyphSwitch = L"\uE8AB";
    constexpr wchar_t const* kGlyphTapeMode = L"\uE958";
    constexpr wchar_t const* kGlyphMatrixMode = L"\uF0E2";
    constexpr wchar_t const* kGlyphDialMode = L"\uE9E9";
    constexpr wchar_t const* kGlyphPowerOff = L"\uE7E8";
    constexpr wchar_t const* kGlyphWave = L"\uE995";

    winrt::Windows::UI::Color DeckSurfaceSolid(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x20, 0x21, 0x27) : Ui::Rgb(0xFF, 0xFF, 0xFF);
    }

    winrt::Windows::UI::Color DeckTile(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x27, 0x29, 0x30) : Ui::Rgb(0xF2, 0xF3, 0xF6);
    }

    winrt::Windows::UI::Color DeckTileHover(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x30, 0x32, 0x3B) : Ui::Rgb(0xE9, 0xEB, 0xEF);
    }

    winrt::Windows::UI::Color DeckHairStrong(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::WithAlpha(Ui::Rgb(0xFF, 0xFF, 0xFF), 0.16)
            : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.14);
    }

    winrt::Windows::UI::Color DeckVolFill(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::WithAlpha(Ui::Rgb(0xF4, 0xF4, 0xF7), 0.145)
            : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.105);
    }

    winrt::Windows::UI::Color DeckSteel(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x4B, 0x4D, 0x57) : Ui::Rgb(0xD0, 0xD2, 0xD9);
    }

    winrt::Windows::UI::Color DeckMutedText(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x94, 0x94, 0x9E) : Ui::Rgb(0x6E, 0x6E, 0x77);
    }

    winrt::Windows::UI::Color DeckKnobTop(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x44, 0x46, 0x50) : Ui::Rgb(0xFF, 0xFF, 0xFF);
    }

    winrt::Windows::UI::Color DeckKnobBottom(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x25, 0x26, 0x2D) : Ui::Rgb(0xDC, 0xDF, 0xE5);
    }

    void AddCol(Grid const& grid, GridUnitType type, double value)
    {
        ColumnDefinition def;
        def.Width(GridLength{ value, type });
        grid.ColumnDefinitions().Append(def);
    }

    void AddRow(Grid const& grid, GridUnitType type, double value)
    {
        RowDefinition def;
        def.Height(GridLength{ value, type });
        grid.RowDefinitions().Append(def);
    }

    FontIcon MakeIcon(wchar_t const* glyph, double size, winrt::Windows::UI::Color color)
    {
        FontIcon icon;
        icon.FontFamily(LiquidGlass::IconFontFamily());
        icon.Glyph(hstring(glyph));
        icon.FontSize(size);
        icon.Foreground(Ui::Brush(color));
        icon.VerticalAlignment(VerticalAlignment::Center);
        icon.HorizontalAlignment(HorizontalAlignment::Center);
        icon.IsHitTestVisible(false);
        return icon;
    }

    XamlEllipse MakeDot(double size, winrt::Windows::UI::Color color)
    {
        XamlEllipse dot;
        dot.Width(size);
        dot.Height(size);
        dot.Fill(Ui::Brush(color));
        dot.VerticalAlignment(VerticalAlignment::Center);
        dot.IsHitTestVisible(false);
        return dot;
    }

    void AttachBoundsClip(FrameworkElement const& element)
    {
        auto weak = winrt::make_weak(element);
        element.SizeChanged([weak](auto const&, SizeChangedEventArgs const& args) {
            if (auto strong = weak.get())
            {
                RectangleGeometry clip;
                clip.Rect(winrt::Windows::Foundation::Rect{
                    0.0f, 0.0f, args.NewSize().Width, args.NewSize().Height });
                strong.Clip(clip);
            }
        });
    }

    void BindSimpleHoverClick(
        Border const& target,
        std::shared_ptr<bool> const& alive,
        winrt::Windows::UI::Color normalBg,
        winrt::Windows::UI::Color hoverBg,
        std::function<void()> onClick)
    {
        auto pressed = std::make_shared<bool>(false);
        auto hovered = std::make_shared<bool>(false);
        auto weakTarget = winrt::make_weak(target);

        target.PointerEntered([alive, hovered, weakTarget, hoverBg](auto const&, auto const&) {
            if (!*alive) return;
            *hovered = true;
            if (auto strong = weakTarget.get())
            {
                strong.Background(Ui::Brush(hoverBg));
            }
        });

        target.PointerExited([alive, hovered, pressed, weakTarget, normalBg](auto const&, auto const&) {
            if (!*alive) return;
            *hovered = false;
            if (!*pressed)
            {
                if (auto strong = weakTarget.get())
                {
                    strong.Background(Ui::Brush(normalBg));
                }
            }
        });

        target.PointerPressed([alive, pressed, weakTarget](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
            *pressed = true;
            strong.CapturePointer(args.Pointer());
            args.Handled(true);
        });

        target.PointerReleased([alive, pressed, hovered, weakTarget, normalBg, hoverBg, onClick](
                                   auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !*pressed) return;
            *pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool const inside = LiquidGlass::Detail::IsPointerInside(args, strong);
            strong.Background(Ui::Brush((*hovered && inside) ? hoverBg : normalBg));
            args.Handled(true);
            if (inside && onClick)
            {
                onClick();
            }
        });

        auto cancel = [alive, pressed, weakTarget, normalBg](auto const&, auto const&) {
            if (!*alive) return;
            *pressed = false;
            if (auto strong = weakTarget.get())
            {
                strong.Background(Ui::Brush(normalBg));
            }
        };
        target.PointerCanceled(cancel);
        target.PointerCaptureLost(cancel);
    }

    LinearGradientBrush MakeEdgeFadeBrush(winrt::Windows::UI::Color bgColor, bool leftToRight)
    {
        LinearGradientBrush brush;
        brush.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.5f });
        brush.EndPoint(winrt::Windows::Foundation::Point{ 1.0f, 0.5f });
        brush.GradientStops().Append(LiquidGlass::Detail::MakeStop(
            Ui::WithAlpha(bgColor, leftToRight ? 1.0 : 0.0), 0.0));
        brush.GradientStops().Append(LiquidGlass::Detail::MakeStop(
            Ui::WithAlpha(bgColor, leftToRight ? 0.0 : 1.0), 1.0));
        return brush;
    }

    winrt::Windows::Foundation::IReference<double> BoxDoubleRef(double value)
    {
        return winrt::box_value(value).as<winrt::Windows::Foundation::IReference<double>>();
    }

    // 共享水平按住拖动滚动状态（用于麦克风轨道 > 4 项及监听转盘顶部 Dock）
    struct HorizontalDragScrollState
    {
        bool pointerDown{ false };
        bool wasDragging{ false };
        double startX{ 0.0 };
        double startOffset{ 0.0 };
    };

    void BindHorizontalDragScrollItem(
        Border const& item,
        ScrollViewer const& sv,
        std::shared_ptr<HorizontalDragScrollState> const& dragState,
        std::shared_ptr<bool> const& alive,
        std::function<void()> onTap,
        std::function<void(double)> onScrollUpdated)
    {
        auto weakItem = winrt::make_weak(item);
        auto weakSv = winrt::make_weak(sv);

        item.PointerPressed([alive, dragState, weakItem, weakSv](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strongItem = weakItem.get();
            auto strongSv = weakSv.get();
            if (!strongItem || !strongSv || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strongItem)) return;

            dragState->pointerDown = true;
            dragState->wasDragging = false;
            dragState->startX = static_cast<double>(args.GetCurrentPoint(strongSv).Position().X);
            dragState->startOffset = strongSv.HorizontalOffset();
            strongItem.CapturePointer(args.Pointer());
            args.Handled(true);
        });

        item.PointerMoved([alive, dragState, weakSv, onScrollUpdated](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive || !dragState->pointerDown) return;
            auto strongSv = weakSv.get();
            if (!strongSv) return;

            double const maxScroll = strongSv.ScrollableWidth();
            if (maxScroll <= 1.0) return;

            double const curX = static_cast<double>(args.GetCurrentPoint(strongSv).Position().X);
            double const dx = curX - dragState->startX;
            if (!dragState->wasDragging)
            {
                if (std::abs(dx) < 4.0) return;
                dragState->wasDragging = true;
            }

            double const target = std::clamp(dragState->startOffset - dx, 0.0, maxScroll);
            strongSv.ChangeView(
                BoxDoubleRef(target),
                nullptr,
                nullptr,
                true);
            if (onScrollUpdated)
            {
                onScrollUpdated(target);
            }
            args.Handled(true);
        });

        item.PointerReleased([alive, dragState, weakItem, onTap](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive || !dragState->pointerDown) return;
            dragState->pointerDown = false;
            auto strongItem = weakItem.get();
            if (strongItem)
            {
                strongItem.ReleasePointerCapture(args.Pointer());
            }
            bool const dragged = dragState->wasDragging;
            dragState->wasDragging = false;
            args.Handled(true);
            if (!dragged && strongItem && LiquidGlass::Detail::IsPointerInside(args, strongItem) && onTap)
            {
                onTap();
            }
        });

        auto cancel = [alive, dragState](auto const&, auto const&) {
            if (!*alive) return;
            dragState->pointerDown = false;
            dragState->wasDragging = false;
        };
        item.PointerCanceled(cancel);
        item.PointerCaptureLost(cancel);
    }

    TextBlock CreateHostGroupHeader(std::wstring const& title, bool isFirst, UiPalette const& palette)
    {
        TextBlock hdr;
        hdr.Text(hstring(title));
        hdr.FontSize(12.0);
        hdr.FontWeight(FontWeights::SemiBold());
        hdr.Foreground(Ui::Brush(palette.Titanium));
        hdr.MaxLines(1);
        hdr.TextTrimming(TextTrimming::CharacterEllipsis);
        hdr.Margin(Thickness{ 2.0, isFirst ? 0.0 : 4.0, 2.0, 2.0 });
        return hdr;
    }

    wchar_t const* ViewModeName(TrayProtocol::AudioRouterViewMode mode) noexcept
    {
        switch (mode)
        {
        case TrayProtocol::AudioRouterViewMode::Tape: return L"场景磁带";
        case TrayProtocol::AudioRouterViewMode::Matrix: return L"触点矩阵";
        case TrayProtocol::AudioRouterViewMode::Dial: return L"监听转盘";
        }
        return L"场景磁带";
    }

    wchar_t const* ViewModeGlyph(TrayProtocol::AudioRouterViewMode mode) noexcept
    {
        switch (mode)
        {
        case TrayProtocol::AudioRouterViewMode::Tape: return kGlyphTapeMode;
        case TrayProtocol::AudioRouterViewMode::Matrix: return kGlyphMatrixMode;
        case TrayProtocol::AudioRouterViewMode::Dial: return kGlyphDialMode;
        }
        return kGlyphTapeMode;
    }
} // namespace

AudioMixerDeckControl::AudioMixerDeckControl(
    UiPalette const& palette,
    SendAudioCommand sendAudio,
    SendScalarCommand sendScalar)
    : m_palette(palette)
    , m_sendAudio(std::move(sendAudio))
    , m_sendScalar(std::move(sendScalar))
{
    BuildUi();
    ApplyPalette(palette);
}

AudioMixerDeckControl::~AudioMixerDeckControl()
{
    *m_alive = false;
    if (m_reelTimer)
    {
        m_reelTimer.Stop();
        m_reelTimer = nullptr;
    }
}

bool AudioMixerDeckControl::AnimationsEnabled() noexcept
{
    try
    {
        winrt::Windows::UI::ViewManagement::UISettings settings;
        return settings.AnimationsEnabled();
    }
    catch (...)
    {
        return true;
    }
}

std::wstring AudioMixerDeckControl::Utf8ToWideLocal(char const* s)
{
    if (s == nullptr || s[0] == '\0') return {};
    int const len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len);
    return out;
}

wchar_t const* AudioMixerDeckControl::OutputKindGlyph(int kind) noexcept
{
    switch (static_cast<AudioMixer::AudioEndpointKind>(kind))
    {
    case AudioMixer::AudioEndpointKind::Headphones:
        return kGlyphHeadphone;
    case AudioMixer::AudioEndpointKind::DisplaySpeaker:
        return kGlyphDisplay;
    case AudioMixer::AudioEndpointKind::BuiltInSpeaker:
        return kGlyphLaptop;
    case AudioMixer::AudioEndpointKind::ExternalSpeaker:
        return kGlyphBoxSpeaker;
    default:
        return kGlyphSpeaker;
    }
}

void AudioMixerDeckControl::BuildUi()
{
    m_rootCard = Border();
    m_rootCard.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_rootCard.CornerRadius(LiquidGlass::UniformRadius(24.0));
    m_rootCard.Padding(Thickness{ 13.0, 13.0, 13.0, 13.0 });
    m_rootCard.BorderThickness(LiquidGlass::UniformThickness(1.0));

    m_rootStack = StackPanel();
    m_rootStack.Orientation(Orientation::Vertical);
    m_rootStack.HorizontalAlignment(HorizontalAlignment::Stretch);

    m_headerHost = Grid();
    m_headerHost.Margin(Thickness{ 2.0, 0.0, 2.0, 10.0 });
    m_rootStack.Children().Append(m_headerHost);

    m_instrumentHost = Grid();
    m_instrumentHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_rootStack.Children().Append(m_instrumentHost);

    m_micHost = Grid();
    m_micHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_rootStack.Children().Append(m_micHost);

    m_readoutHost = Grid();
    m_readoutHost.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_rootStack.Children().Append(m_readoutHost);

    m_rootCard.Child(m_rootStack);
}

void AudioMixerDeckControl::ApplyPalette(UiPalette const& palette)
{
    m_palette = palette;
    m_anyTileDragging = false;
    m_pendingUpdateAfterDrag = false;
    if (m_rootCard)
    {
        LiquidGlass::ApplyAirCardPalette(m_rootCard, m_palette);
    }
    m_lastRenderSig.clear();
    RebuildAll(true);
}

void AudioMixerDeckControl::SetPanelVisible(bool visible)
{
    if (m_panelVisible == visible) return;
    m_panelVisible = visible;
    UpdateCassetteTimerState();
}

void AudioMixerDeckControl::Update(TrayProtocol::Snapshot const& snap)
{
    m_snapshot = snap;
    m_hasSnapshot = true;

    if (m_viewMode != snap.audioViewMode)
    {
        m_viewMode = snap.audioViewMode;
        m_tapeFlipped = false;
        m_tapePickOutputId.clear();
    }
    m_micExpanded = snap.audioMicExpanded;
    if (snap.audioFocusedOutputId[0] != '\0')
    {
        m_localFocusedOutputId = snap.audioFocusedOutputId;
    }

    if (m_anyTileDragging)
    {
        m_pendingUpdateAfterDrag = true;
        return;
    }

    RebuildAll(false);
}

std::vector<int> AudioMixerDeckControl::CollectVisibleHostIndices() const
{
    std::vector<int> out;
    int const hc = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
    out.reserve(static_cast<size_t>(hc));
    for (int i = 0; i < hc; ++i)
    {
        if (m_snapshot.audioHosts[i].online)
        {
            out.push_back(i);
        }
    }
    if (out.empty())
    {
        for (int i = 0; i < hc; ++i)
        {
            out.push_back(i);
        }
    }
    return out;
}

uint32_t AudioMixerDeckControl::ComputeVisibleHostMask(std::vector<int> const& visibleHosts) const noexcept
{
    uint32_t mask = 0u;
    for (int idx : visibleHosts)
    {
        if (idx >= 0 && idx < 32)
        {
            mask |= (1u << static_cast<uint32_t>(idx));
        }
    }
    return mask;
}

std::wstring AudioMixerDeckControl::HostDisplayShort(int hostIdx) const
{
    if (hostIdx < 0 || hostIdx >= TrayProtocol::MaxAudioHosts) return L"主机";
    auto const& h = m_snapshot.audioHosts[hostIdx];
    std::wstring s = Utf8ToWideLocal(h.shortName);
    if (!s.empty()) return s;
    s = Utf8ToWideLocal(h.name);
    if (!s.empty()) return s;
    return h.isLocal ? L"本机" : L"对端";
}

std::wstring AudioMixerDeckControl::HostDisplayFull(int hostIdx) const
{
    if (hostIdx < 0 || hostIdx >= TrayProtocol::MaxAudioHosts) return L"主机";
    auto const& h = m_snapshot.audioHosts[hostIdx];
    std::wstring s = Utf8ToWideLocal(h.name);
    if (!s.empty()) return s;
    return HostDisplayShort(hostIdx);
}

std::vector<AudioMixerDeckControl::HostOutputGroup> AudioMixerDeckControl::CollectGroupedOutputs() const
{
    std::vector<HostOutputGroup> groups;
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);

    auto resolveHostTitle = [&](std::string const& hostId, char const* fallbackShort) -> std::wstring {
        for (int i = 0; i < hostCount; ++i)
        {
            if (hostId == m_snapshot.audioHosts[i].hostId)
            {
                return HostDisplayFull(i);
            }
        }
        std::wstring fb = Utf8ToWideLocal(fallbackShort);
        return fb.empty() ? L"本机" : fb;
    };

    for (int i = 0; i < outCount; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        std::string hid(o.hostId);
        if (groups.empty() || groups.back().hostId != hid)
        {
            HostOutputGroup g{};
            g.hostId = hid;
            g.hostTitle = resolveHostTitle(hid, o.hostShortName);
            g.outputIndices.push_back(i);
            groups.push_back(std::move(g));
        }
        else
        {
            groups.back().outputIndices.push_back(i);
        }
    }
    return groups;
}

int AudioMixerDeckControl::ResolveFocusedOutputIndex() const noexcept
{
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    if (outCount <= 0) return -1;

    if (!m_localFocusedOutputId.empty())
    {
        for (int i = 0; i < outCount; ++i)
        {
            if (m_localFocusedOutputId == m_snapshot.audioOutputs[i].globalId)
            {
                return i;
            }
        }
    }
    return 0;
}

int AudioMixerDeckControl::HostGain(int hostIdx) const noexcept
{
    if (hostIdx < 0 || hostIdx >= TrayProtocol::MaxAudioHosts) return 0;
    auto const& h = m_snapshot.audioHosts[hostIdx];
    if (!h.online || h.muted) return 0;
    return std::clamp(h.volume, 0, 100);
}

int AudioMixerDeckControl::OutputGain(int outIdx) const noexcept
{
    if (outIdx < 0 || outIdx >= TrayProtocol::MaxAudioOutputs) return 0;
    auto const& o = m_snapshot.audioOutputs[outIdx];
    if (!o.online || o.muted || o.suspendedByDisconnect) return 0;
    return std::clamp(o.volume, 0, 100);
}

int AudioMixerDeckControl::EffectiveVolume(int outIdx, int hostIdx) const noexcept
{
    if (outIdx < 0 || outIdx >= TrayProtocol::MaxAudioOutputs) return 0;
    if (hostIdx < 0 || hostIdx >= TrayProtocol::MaxAudioHosts) return 0;
    auto const& o = m_snapshot.audioOutputs[outIdx];
    uint32_t const bit = (1u << static_cast<uint32_t>(hostIdx));
    if ((o.routedHostsMask & bit) == 0u) return 0;
    int const hg = HostGain(hostIdx);
    int const og = OutputGain(outIdx);
    if (hg <= 0 || og <= 0) return 0;
    return static_cast<int>(std::lround(static_cast<double>(hg * og) / 100.0));
}

bool AudioMixerDeckControl::IsOutputLive(int outIdx, std::vector<int> const& visibleHosts) const noexcept
{
    for (int hi : visibleHosts)
    {
        if (EffectiveVolume(outIdx, hi) > 0) return true;
    }
    return false;
}

int AudioMixerDeckControl::CountActiveOutputs(std::vector<int> const& visibleHosts) const noexcept
{
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    int count = 0;
    for (int i = 0; i < outCount; ++i)
    {
        if (IsOutputLive(i, visibleHosts)) ++count;
    }
    return count;
}

std::wstring AudioMixerDeckControl::JoinedRoutedHosts(
    uint32_t mask,
    std::vector<int> const& visibleHosts,
    wchar_t const* sep) const
{
    std::wstring out;
    for (int hi : visibleHosts)
    {
        uint32_t const bit = (1u << static_cast<uint32_t>(hi));
        if ((mask & bit) != 0u)
        {
            if (!out.empty()) out += sep;
            out += HostDisplayShort(hi);
        }
    }
    return out;
}

void AudioMixerDeckControl::EmitAudioCommand(
    TrayProtocol::AudioUiOp op,
    std::string const& targetId,
    std::string const& secondaryId,
    int value,
    bool isPreview)
{
    if (!m_sendAudio) return;
    TrayProtocol::AudioMixerCommandPayload payload{};
    payload.op = op;
    payload.value = value;
    payload.isPreview = isPreview;
    if (!targetId.empty())
    {
        size_t const n = std::min(targetId.size(), std::size(payload.targetId) - 1);
        std::memcpy(payload.targetId, targetId.data(), n);
        payload.targetId[n] = '\0';
    }
    if (!secondaryId.empty())
    {
        size_t const n = std::min(secondaryId.size(), std::size(payload.secondaryId) - 1);
        std::memcpy(payload.secondaryId, secondaryId.data(), n);
        payload.secondaryId[n] = '\0';
    }
    m_sendAudio(payload);
}

std::string AudioMixerDeckControl::ComputeRenderSignature() const
{
    std::string sig;
    sig.reserve(512);
    sig += m_palette.IsDark ? "D|" : "L|";
    sig += std::to_string(static_cast<int>(m_viewMode));
    sig += m_micExpanded ? "|M1" : "|M0";
    sig += m_tapeFlipped ? "|F1|" : "|F0|";
    sig += m_tapePickOutputId;
    sig += "|FO:";
    sig += m_localFocusedOutputId;
    sig += m_snapshot.aecCurrentlyActive ? "|A1" : "|A0";

    int const hc = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
    sig += "|H:" + std::to_string(hc);
    for (int i = 0; i < hc; ++i)
    {
        auto const& h = m_snapshot.audioHosts[i];
        sig += ";";
        sig += h.hostId;
        sig += ",";
        sig += h.shortName;
        sig += ",";
        sig += std::to_string(h.volume);
        sig += h.muted ? "m" : "u";
        sig += h.online ? "o" : "x";
        sig += h.receivesActiveMic ? "r" : "-";
    }

    int const oc = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    sig += "|O:" + std::to_string(oc);
    for (int i = 0; i < oc; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        sig += ";";
        sig += o.globalId;
        sig += ",";
        sig += o.name;
        sig += ",";
        sig += std::to_string(o.kind);
        sig += ",";
        sig += std::to_string(o.volume);
        sig += o.muted ? "m" : "u";
        sig += o.online ? "o" : "x";
        sig += o.suspendedByDisconnect ? "s" : "-";
        sig += ",";
        sig += std::to_string(o.routedHostsMask);
    }

    int const mc = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);
    sig += "|I:" + std::to_string(mc);
    for (int i = 0; i < mc; ++i)
    {
        auto const& m = m_snapshot.audioMics[i];
        sig += ";";
        sig += m.globalId;
        sig += ",";
        sig += m.name;
        sig += ",";
        sig += std::to_string(m.volume);
        sig += m.isActive ? "a" : "-";
        sig += m.muted ? "m" : "u";
        sig += m.online ? "o" : "x";
    }
    return sig;
}

void AudioMixerDeckControl::RebuildAll(bool force)
{
    std::string const sig = ComputeRenderSignature();
    if (!force && sig == m_lastRenderSig)
    {
        UpdateCassetteTimerState();
        return;
    }
    m_lastRenderSig = sig;

    m_leftReelTransform = nullptr;
    m_rightReelTransform = nullptr;

    RebuildHeader();
    RebuildInstrument();
    RebuildMicBox();
    RebuildReadout();
    UpdateCassetteTimerState();
}

void AudioMixerDeckControl::UpdateCassetteTimerState()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    bool const shouldSpin =
        m_panelVisible &&
        m_viewMode == TrayProtocol::AudioRouterViewMode::Tape &&
        !m_tapeFlipped &&
        m_tapePickOutputId.empty() &&
        m_leftReelTransform != nullptr &&
        m_rightReelTransform != nullptr &&
        CountActiveOutputs(visibleHosts) > 0 &&
        AnimationsEnabled();

    if (!shouldSpin)
    {
        if (m_reelTimer && m_reelTimer.IsRunning())
        {
            m_reelTimer.Stop();
        }
        return;
    }

    if (!m_reelTimer)
    {
        if (auto dq = DispatcherQueue::GetForCurrentThread())
        {
            m_reelTimer = dq.CreateTimer();
            m_reelTimer.Interval(std::chrono::milliseconds(33));
            m_reelTimer.IsRepeating(true);
            auto alive = m_alive;
            m_reelTimer.Tick([this, alive](auto const&, auto const&) {
                if (!*alive) return;
                if (!m_leftReelTransform || !m_rightReelTransform || !m_panelVisible)
                {
                    if (m_reelTimer) m_reelTimer.Stop();
                    return;
                }
                m_reelAngleDeg = std::fmod(m_reelAngleDeg + 1.7, 360.0);
                m_leftReelTransform.Angle(m_reelAngleDeg);
                m_rightReelTransform.Angle(m_reelAngleDeg);
            });
        }
    }

    if (m_reelTimer && !m_reelTimer.IsRunning())
    {
        m_reelTimer.Start();
    }
}

void AudioMixerDeckControl::RebuildHeader()
{
    if (!m_headerHost) return;
    m_headerHost.Children().Clear();
    m_headerHost.ColumnDefinitions().Clear();

    AddCol(m_headerHost, GridUnitType::Star, 1.0);
    AddCol(m_headerHost, GridUnitType::Auto, 0.0);

    TextBlock title;
    title.Text(L"音频路由");
    title.FontSize(14.0);
    title.FontWeight(FontWeights::SemiBold());
    title.Foreground(Ui::Brush(m_palette.Ink));
    title.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(title, 0);
    m_headerHost.Children().Append(title);

    Border modeChip;
    modeChip.Height(26.0);
    modeChip.CornerRadius(LiquidGlass::UniformRadius(13.0));
    modeChip.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
    modeChip.Background(Ui::Brush(DeckTile(m_palette)));
    modeChip.VerticalAlignment(VerticalAlignment::Center);
    Automation::AutomationProperties::SetName(modeChip, L"切换音频路由视图设置");

    StackPanel chipRow;
    chipRow.Orientation(Orientation::Horizontal);
    chipRow.Spacing(5.0);
    chipRow.VerticalAlignment(VerticalAlignment::Center);
    chipRow.IsHitTestVisible(false);

    chipRow.Children().Append(MakeIcon(ViewModeGlyph(m_viewMode), 12.0, m_palette.Titanium));

    TextBlock modeLabel;
    modeLabel.Text(ViewModeName(m_viewMode));
    modeLabel.FontSize(12.0);
    modeLabel.FontWeight(FontWeights::SemiBold());
    modeLabel.Foreground(Ui::Brush(m_palette.Titanium));
    modeLabel.VerticalAlignment(VerticalAlignment::Center);
    chipRow.Children().Append(modeLabel);

    chipRow.Children().Append(MakeIcon(kGlyphChevronRight, 10.0, m_palette.Titanium));
    modeChip.Child(chipRow);

    BindSimpleHoverClick(
        modeChip,
        m_alive,
        DeckTile(m_palette),
        DeckTileHover(m_palette),
        [this]() {
            if (OnOpenAudioSettings)
            {
                OnOpenAudioSettings();
            }
        });

    Grid::SetColumn(modeChip, 1);
    m_headerHost.Children().Append(modeChip);
}

UIElement AudioMixerDeckControl::CreateSignalBars(bool isLive, winrt::Windows::UI::Color barColor)
{
    static constexpr std::array<double, 6> kLiveHeights = { 5.0, 12.0, 16.0, 9.0, 14.0, 7.0 };
    static constexpr double kSilentRatio = 0.32;

    StackPanel panel;
    panel.Orientation(Orientation::Horizontal);
    panel.Spacing(2.0);
    panel.Height(16.0);
    panel.VerticalAlignment(VerticalAlignment::Center);
    panel.HorizontalAlignment(HorizontalAlignment::Center);
    panel.IsHitTestVisible(false);

    for (double rawH : kLiveHeights)
    {
        Border bar;
        bar.Width(2.0);
        double const h = isLive ? rawH : std::max(2.0, std::round(rawH * kSilentRatio));
        bar.Height(h);
        bar.CornerRadius(LiquidGlass::UniformRadius(1.0));
        bar.Background(Ui::Brush(barColor));
        bar.VerticalAlignment(VerticalAlignment::Center);
        panel.Children().Append(bar);
    }
    return panel;
}

Border AudioMixerDeckControl::CreateVolumeTile(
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
    TrayProtocol::AudioUiOp setVolumeOp)
{
    int const clampedVol = std::clamp(volume, 0, 100);
    auto const baseBg = useSurfaceBg ? DeckSurfaceSolid(m_palette) : DeckTile(m_palette);
    auto const hoverBg = DeckTileHover(m_palette);
    auto const mutedFg = DeckMutedText(m_palette);
    wchar_t const* const mutedGlyph = isMic ? kGlyphMicOff : kGlyphMute;

    Border tile;
    tile.HorizontalAlignment(HorizontalAlignment::Stretch);
    tile.CornerRadius(LiquidGlass::UniformRadius(12.0));
    tile.Background(Ui::Brush(baseBg));
    tile.BorderThickness(LiquidGlass::UniformThickness(1.5));
    tile.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

    if (style == VolumeTileStyle::SingleRow) tile.Height(38.0);
    else if (style == VolumeTileStyle::TapeGridCard) tile.Height(52.0);
    else if (style == VolumeTileStyle::MatrixHeader) tile.Height(48.0);
    else if (style == VolumeTileStyle::MatrixOutput) tile.Height(46.0);
    AttachBoundsClip(tile);

    Grid rootGrid;
    rootGrid.HorizontalAlignment(HorizontalAlignment::Stretch);
    rootGrid.VerticalAlignment(VerticalAlignment::Stretch);

    // 左侧液态水位填充层（静音时宽度归 0）
    Border fillBar;
    fillBar.HorizontalAlignment(HorizontalAlignment::Left);
    fillBar.VerticalAlignment(VerticalAlignment::Stretch);
    fillBar.IsHitTestVisible(false);
    fillBar.Background(Ui::Brush(DeckVolFill(m_palette)));
    fillBar.BorderThickness(Thickness{ 0.0, 0.0, 1.0, 0.0 });
    fillBar.BorderBrush(Ui::Brush((!muted && clampedVol > 0) ? m_palette.Hairline : Ui::Rgba(0, 0, 0, 0)));
    rootGrid.Children().Append(fillBar);

    FontIcon leadIcon{ nullptr };
    TextBlock labelTb{ nullptr };
    TextBlock pctTb;
    pctTb.Text(hstring(std::to_wstring(clampedVol) + L"%"));
    pctTb.FontWeight(FontWeights::SemiBold());
    pctTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
    pctTb.TextDecorations(muted ? TextDecorations::Strikethrough : TextDecorations::None);
    pctTb.IsHitTestVisible(false);
    LiquidGlass::SetTabularDigits(pctTb);

    if (style == VolumeTileStyle::SingleRow)
    {
        Grid content;
        content.Padding(Thickness{ normalGlyph != nullptr ? 10.0 : 8.0, 0.0, normalGlyph != nullptr ? 10.0 : 8.0, 0.0 });
        content.ColumnSpacing(6.0);
        content.IsHitTestVisible(false);

        int colOffset = 0;
        if (normalGlyph != nullptr)
        {
            AddCol(content, GridUnitType::Auto, 0.0);
            leadIcon = MakeIcon(muted ? mutedGlyph : normalGlyph, 14.0, muted ? mutedFg : m_palette.Ink);
            Grid::SetColumn(leadIcon, 0);
            content.Children().Append(leadIcon);
            colOffset = 1;
        }
        AddCol(content, GridUnitType::Star, 1.0);
        AddCol(content, GridUnitType::Auto, 0.0);

        labelTb = TextBlock();
        labelTb.Text(hstring(label));
        labelTb.FontSize(12.5);
        labelTb.FontWeight(FontWeights::SemiBold());
        labelTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
        labelTb.MaxLines(1);
        labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
        labelTb.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(labelTb, colOffset);
        content.Children().Append(labelTb);

        pctTb.FontSize(12.5);
        pctTb.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(pctTb, colOffset + 1);
        content.Children().Append(pctTb);

        rootGrid.Children().Append(content);
    }
    else if (style == VolumeTileStyle::TapeGridCard)
    {
        Grid content;
        content.Padding(Thickness{ 9.0, 7.0, 9.0, 7.0 });
        content.RowSpacing(2.0);
        content.IsHitTestVisible(false);
        AddRow(content, GridUnitType::Auto, 0.0);
        AddRow(content, GridUnitType::Star, 1.0);

        Grid topRow;
        AddCol(topRow, GridUnitType::Auto, 0.0);
        AddCol(topRow, GridUnitType::Star, 1.0);
        AddCol(topRow, GridUnitType::Auto, 0.0);

        if (normalGlyph != nullptr)
        {
            leadIcon = MakeIcon(muted ? mutedGlyph : normalGlyph, 14.0, muted ? mutedFg : m_palette.Ink);
            Grid::SetColumn(leadIcon, 0);
            topRow.Children().Append(leadIcon);
        }
        pctTb.FontSize(12.5);
        pctTb.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(pctTb, 2);
        topRow.Children().Append(pctTb);
        Grid::SetRow(topRow, 0);
        content.Children().Append(topRow);

        StackPanel nameRow;
        nameRow.Orientation(Orientation::Horizontal);
        nameRow.Spacing(4.0);
        nameRow.VerticalAlignment(VerticalAlignment::Bottom);
        if (showLivePip)
        {
            nameRow.Children().Append(MakeDot(5.0, m_palette.Jade));
        }

        labelTb = TextBlock();
        labelTb.Text(hstring(label));
        labelTb.FontSize(12.0);
        labelTb.FontWeight(FontWeights::SemiBold());
        labelTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
        labelTb.MaxLines(1);
        labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
        labelTb.VerticalAlignment(VerticalAlignment::Center);
        nameRow.Children().Append(labelTb);

        Grid::SetRow(nameRow, 1);
        content.Children().Append(nameRow);
        rootGrid.Children().Append(content);
    }
    else if (style == VolumeTileStyle::MatrixHeader)
    {
        StackPanel content;
        content.Orientation(Orientation::Vertical);
        content.HorizontalAlignment(HorizontalAlignment::Center);
        content.VerticalAlignment(VerticalAlignment::Center);
        content.Spacing(0.0);
        content.Padding(Thickness{ 4.0, 0.0, 4.0, 0.0 });
        content.IsHitTestVisible(false);

        labelTb = TextBlock();
        labelTb.Text(hstring(label));
        labelTb.FontSize(12.0);
        labelTb.FontWeight(FontWeights::SemiBold());
        labelTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
        labelTb.HorizontalAlignment(HorizontalAlignment::Center);
        labelTb.MaxLines(1);
        labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
        content.Children().Append(labelTb);

        pctTb.FontSize(13.5);
        pctTb.HorizontalAlignment(HorizontalAlignment::Center);
        content.Children().Append(pctTb);

        rootGrid.Children().Append(content);
    }
    else
    {
        // MatrixOutput: 左侧图标跨两行，右侧上设备名下百分比
        Grid content;
        content.Padding(Thickness{ 9.0, 5.0, 9.0, 5.0 });
        content.ColumnSpacing(7.0);
        content.IsHitTestVisible(false);
        AddCol(content, GridUnitType::Auto, 0.0);
        AddCol(content, GridUnitType::Star, 1.0);

        if (normalGlyph != nullptr)
        {
            leadIcon = MakeIcon(muted ? mutedGlyph : normalGlyph, 14.0, muted ? mutedFg : m_palette.Ink);
            Grid::SetColumn(leadIcon, 0);
            content.Children().Append(leadIcon);
        }

        StackPanel textCol;
        textCol.Orientation(Orientation::Vertical);
        textCol.VerticalAlignment(VerticalAlignment::Center);

        labelTb = TextBlock();
        labelTb.Text(hstring(label));
        labelTb.FontSize(12.5);
        labelTb.FontWeight(FontWeights::SemiBold());
        labelTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
        labelTb.MaxLines(1);
        labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
        textCol.Children().Append(labelTb);

        pctTb.FontSize(12.0);
        pctTb.FontWeight(FontWeights::Medium());
        pctTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Titanium));
        textCol.Children().Append(pctTb);

        Grid::SetColumn(textCol, 1);
        content.Children().Append(textCol);
        rootGrid.Children().Append(content);
    }

    tile.Child(rootGrid);

    // 统一粘滞拖拽手势状态机（严禁滚轮调音）
    struct DragState
    {
        bool pointerDown{ false };
        bool hovered{ false };
        bool wasDragging{ false };
        double startX{ 0.0 };
        double tileWidth{ 110.0 };
        int startVol{ 0 };
        int currentVol{ 0 };
        bool currentMuted{ false };
        int lastSentVol{ -1 };
        ULONGLONG lastSendTick{ 0 };
        bool trailingPending{ false };
        DispatcherQueueTimer trailingTimer{ nullptr };
    };
    auto gst = std::make_shared<DragState>();
    gst->startVol = clampedVol;
    gst->currentVol = clampedVol;
    gst->currentMuted = muted;

    auto weakTile = winrt::make_weak(tile);
    auto weakFill = winrt::make_weak(fillBar);
    auto weakIcon = winrt::make_weak(leadIcon);
    auto weakLabel = winrt::make_weak(labelTb);
    auto weakPct = winrt::make_weak(pctTb);
    UiPalette const paletteCopy = m_palette;

    auto updateVisual = [weakTile, weakFill, weakIcon, weakLabel, weakPct, paletteCopy, style, normalGlyph, mutedGlyph](
                            int vol, bool isMuted) {
        auto strongTile = weakTile.get();
        auto strongFill = weakFill.get();
        auto const mutedColor = DeckMutedText(paletteCopy);
        double const w = (strongTile && strongTile.ActualWidth() > 1.0) ? strongTile.ActualWidth() : 110.0;
        if (strongFill)
        {
            double const fillW = isMuted ? 0.0 : (w * (static_cast<double>(std::clamp(vol, 0, 100)) / 100.0));
            strongFill.Width(fillW);
            strongFill.BorderBrush(Ui::Brush((!isMuted && vol > 0) ? paletteCopy.Hairline : Ui::Rgba(0, 0, 0, 0)));
        }
        if (auto ic = weakIcon.get())
        {
            if (normalGlyph != nullptr)
            {
                ic.Glyph(hstring(isMuted ? mutedGlyph : normalGlyph));
            }
            ic.Foreground(Ui::Brush(isMuted ? mutedColor : paletteCopy.Ink));
        }
        if (auto lb = weakLabel.get())
        {
            lb.Foreground(Ui::Brush(isMuted ? mutedColor : paletteCopy.Ink));
        }
        if (auto pt = weakPct.get())
        {
            pt.Text(hstring(std::to_wstring(std::clamp(vol, 0, 100)) + L"%"));
            pt.TextDecorations(isMuted ? TextDecorations::Strikethrough : TextDecorations::None);
            auto const pctFg = isMuted
                ? mutedColor
                : ((style == VolumeTileStyle::MatrixOutput) ? paletteCopy.Titanium : paletteCopy.Ink);
            pt.Foreground(Ui::Brush(pctFg));
        }
    };

    tile.SizeChanged([gst, updateVisual](auto const&, SizeChangedEventArgs const& args) {
        double const w = static_cast<double>(args.NewSize().Width);
        if (w > 1.0)
        {
            gst->tileWidth = w;
            updateVisual(gst->currentVol, gst->currentMuted);
        }
    });

    tile.PointerEntered([alive = m_alive, gst, weakTile, hoverBg](auto const&, auto const&) {
        if (!*alive) return;
        gst->hovered = true;
        if (auto strong = weakTile.get())
        {
            strong.Background(Ui::Brush(hoverBg));
        }
    });

    tile.PointerExited([alive = m_alive, gst, weakTile, baseBg](auto const&, auto const&) {
        if (!*alive) return;
        gst->hovered = false;
        if (!gst->pointerDown)
        {
            if (auto strong = weakTile.get())
            {
                strong.Background(Ui::Brush(baseBg));
            }
        }
    });

    tile.PointerPressed([alive = m_alive, gst, weakTile](auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive) return;
        auto strong = weakTile.get();
        if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;

        gst->pointerDown = true;
        gst->wasDragging = false;
        gst->startX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        gst->tileWidth = std::max(105.0, strong.ActualWidth());
        gst->startVol = gst->currentVol;
        gst->lastSentVol = -1;
        gst->lastSendTick = 0;
        strong.CapturePointer(args.Pointer());
        args.Handled(true);
    });

    tile.PointerMoved([this, alive = m_alive, gst, weakTile, updateVisual, targetId, setVolumeOp, paletteCopy](
                          auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive || !gst->pointerDown) return;
        auto strong = weakTile.get();
        if (!strong) return;

        double const curX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        double const dx = curX - gst->startX;
        if (!gst->wasDragging)
        {
            if (std::abs(dx) < 4.0) return;
            gst->wasDragging = true;
            m_anyTileDragging = true;
            strong.BorderBrush(Ui::Brush(paletteCopy.Ink));
        }

        double const denom = std::max(105.0, gst->tileWidth);
        int const nextVol = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(gst->startVol) + (dx * 100.0 / denom))),
            0,
            100);
        gst->currentVol = nextVol;
        gst->currentMuted = false;
        updateVisual(nextVol, false);

        ULONGLONG const now = ::GetTickCount64();
        if (nextVol != gst->lastSentVol && (now - gst->lastSendTick) >= 50ULL)
        {
            gst->lastSendTick = now;
            gst->lastSentVol = nextVol;
            gst->trailingPending = false;
            EmitAudioCommand(setVolumeOp, targetId, "", nextVol, /*isPreview=*/true);
        }
        else
        {
            gst->trailingPending = true;
            if (!gst->trailingTimer)
            {
                if (auto dq = DispatcherQueue::GetForCurrentThread())
                {
                    gst->trailingTimer = dq.CreateTimer();
                    gst->trailingTimer.Interval(std::chrono::milliseconds(50));
                    gst->trailingTimer.IsRepeating(false);
                    std::weak_ptr<DragState> weakGst = gst;
                    gst->trailingTimer.Tick([this, alive, weakGst, targetId, setVolumeOp](auto const&, auto const&) {
                        auto s = weakGst.lock();
                        if (!s || !*alive || !s->pointerDown || !s->trailingPending) return;
                        s->trailingPending = false;
                        if (s->currentVol != s->lastSentVol)
                        {
                            s->lastSendTick = ::GetTickCount64();
                            s->lastSentVol = s->currentVol;
                            EmitAudioCommand(setVolumeOp, targetId, "", s->currentVol, /*isPreview=*/true);
                        }
                    });
                }
            }
            if (gst->trailingTimer && !gst->trailingTimer.IsRunning())
            {
                gst->trailingTimer.Start();
            }
        }
        args.Handled(true);
    });

    auto finishGesture = [this, alive = m_alive, gst, weakTile, baseBg, hoverBg, targetId, toggleMuteOp, setVolumeOp](
                             bool isRelease, PointerRoutedEventArgs const* argsPtr) {
        if (!*alive || !gst->pointerDown) return;
        gst->pointerDown = false;
        gst->trailingPending = false;
        if (gst->trailingTimer)
        {
            gst->trailingTimer.Stop();
            gst->trailingTimer = nullptr;
        }
        auto strong = weakTile.get();
        if (strong && argsPtr != nullptr)
        {
            strong.ReleasePointerCapture(argsPtr->Pointer());
        }
        if (strong)
        {
            strong.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            strong.Background(Ui::Brush(gst->hovered ? hoverBg : baseBg));
        }

        bool const wasDragging = gst->wasDragging;
        gst->wasDragging = false;
        if (wasDragging)
        {
            m_anyTileDragging = false;
            EmitAudioCommand(setVolumeOp, targetId, "", gst->currentVol, /*isPreview=*/false);
            if (m_pendingUpdateAfterDrag)
            {
                m_pendingUpdateAfterDrag = false;
                RebuildAll(false);
            }
        }
        else if (isRelease)
        {
            EmitAudioCommand(toggleMuteOp, targetId, "", 0, /*isPreview=*/false);
        }
    };

    tile.PointerReleased([finishGesture](auto const&, PointerRoutedEventArgs const& args) {
        finishGesture(true, &args);
        args.Handled(true);
    });
    tile.PointerCanceled([finishGesture](auto const&, auto const&) {
        finishGesture(false, nullptr);
    });
    tile.PointerCaptureLost([finishGesture](auto const&, auto const&) {
        finishGesture(false, nullptr);
    });

    return tile;
}

void AudioMixerDeckControl::RebuildInstrument()
{
    if (!m_instrumentHost) return;
    m_instrumentHost.Children().Clear();

    switch (m_viewMode)
    {
    case TrayProtocol::AudioRouterViewMode::Tape:
        RebuildTapeView();
        break;
    case TrayProtocol::AudioRouterViewMode::Matrix:
        RebuildMatrixView();
        break;
    case TrayProtocol::AudioRouterViewMode::Dial:
        RebuildDialView();
        break;
    }
}

Border AudioMixerDeckControl::CreatePickerOverlaySheet()
{
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    int targetIdx = -1;
    for (int i = 0; i < outCount; ++i)
    {
        if (m_tapePickOutputId == m_snapshot.audioOutputs[i].globalId)
        {
            targetIdx = i;
            break;
        }
    }
    if (targetIdx < 0)
    {
        return Border{ nullptr };
    }

    auto const& outSlot = m_snapshot.audioOutputs[targetIdx];
    auto const visibleHosts = CollectVisibleHostIndices();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);
    uint32_t const activeMask = outSlot.routedHostsMask & onlineMask;

    Border sheet;
    sheet.CornerRadius(LiquidGlass::UniformRadius(16.0));
    sheet.Background(Ui::Brush(Ui::WithAlpha(DeckSurfaceSolid(m_palette), 0.96)));
    sheet.BorderThickness(LiquidGlass::UniformThickness(1.0));
    sheet.BorderBrush(Ui::Brush(DeckHairStrong(m_palette)));
    sheet.Padding(Thickness{ 16.0, 16.0, 16.0, 16.0 });
    sheet.HorizontalAlignment(HorizontalAlignment::Stretch);
    sheet.VerticalAlignment(VerticalAlignment::Stretch);

    StackPanel content;
    content.Orientation(Orientation::Vertical);
    content.VerticalAlignment(VerticalAlignment::Center);
    content.Spacing(11.0);

    // 标题行
    StackPanel headRow;
    headRow.Orientation(Orientation::Horizontal);
    headRow.Spacing(7.0);
    headRow.Children().Append(MakeIcon(OutputKindGlyph(outSlot.kind), 16.0, m_palette.Ink));

    TextBlock headText;
    std::wstring outName = Utf8ToWideLocal(outSlot.name);
    headText.Text(hstring(outName.empty() ? L"输出设备" : outName));
    headText.FontSize(15.0);
    headText.FontWeight(FontWeights::Bold());
    headText.Foreground(Ui::Brush(m_palette.Ink));
    headText.MaxLines(1);
    headText.TextTrimming(TextTrimming::CharacterEllipsis);
    headText.VerticalAlignment(VerticalAlignment::Center);
    headRow.Children().Append(headText);
    content.Children().Append(headRow);

    // 在线主机多选列表（点击即时生效）
    StackPanel choices;
    choices.Orientation(Orientation::Vertical);
    choices.Spacing(6.0);

    std::string const outId(outSlot.globalId);
    for (int hi : visibleHosts)
    {
        bool const connected = (activeMask & (1u << static_cast<uint32_t>(hi))) != 0u;
        std::string const hostId(m_snapshot.audioHosts[hi].hostId);

        Border rowBtn;
        rowBtn.Height(40.0);
        rowBtn.CornerRadius(LiquidGlass::UniformRadius(12.0));
        rowBtn.Padding(Thickness{ 13.0, 0.0, 13.0, 0.0 });
        auto const bg = connected ? m_palette.InkCapsuleFill : DeckTile(m_palette);
        auto const hoverBg = connected ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
        auto const fg = connected ? m_palette.InkCapsuleText : m_palette.Ink;
        rowBtn.Background(Ui::Brush(bg));

        Grid rowGrid;
        rowGrid.IsHitTestVisible(false);
        AddCol(rowGrid, GridUnitType::Star, 1.0);
        AddCol(rowGrid, GridUnitType::Auto, 0.0);

        TextBlock nameTb;
        nameTb.Text(hstring(HostDisplayFull(hi)));
        nameTb.FontSize(13.0);
        nameTb.FontWeight(FontWeights::SemiBold());
        nameTb.Foreground(Ui::Brush(fg));
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        nameTb.MaxLines(1);
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        Grid::SetColumn(nameTb, 0);
        rowGrid.Children().Append(nameTb);

        auto trailIcon = MakeIcon(connected ? kGlyphCheck : kGlyphPlus, 13.0, fg);
        Grid::SetColumn(trailIcon, 1);
        rowGrid.Children().Append(trailIcon);
        rowBtn.Child(rowGrid);

        BindSimpleHoverClick(rowBtn, m_alive, bg, hoverBg, [this, outId, hostId]() {
            EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleOutputHostRoute, outId, hostId, 0, false);
        });
        choices.Children().Append(rowBtn);
    }
    content.Children().Append(choices);

    // 底栏：断开 + 完成
    Grid foot;
    foot.ColumnSpacing(7.0);
    foot.Margin(Thickness{ 0.0, 2.0, 0.0, 0.0 });
    AddCol(foot, GridUnitType::Star, 1.0);
    AddCol(foot, GridUnitType::Star, 1.0);

    Border disconnectBtn;
    disconnectBtn.Height(36.0);
    disconnectBtn.CornerRadius(LiquidGlass::UniformRadius(11.0));
    disconnectBtn.Background(Ui::Brush(DeckTile(m_palette)));
    TextBlock discTb;
    discTb.Text(L"断开");
    discTb.FontSize(12.5);
    discTb.FontWeight(FontWeights::SemiBold());
    discTb.Foreground(Ui::Brush(m_palette.Ink));
    discTb.HorizontalAlignment(HorizontalAlignment::Center);
    discTb.VerticalAlignment(VerticalAlignment::Center);
    discTb.IsHitTestVisible(false);
    disconnectBtn.Child(discTb);
    BindSimpleHoverClick(disconnectBtn, m_alive, DeckTile(m_palette), DeckTileHover(m_palette), [this, outId]() {
        EmitAudioCommand(TrayProtocol::AudioUiOp::DisconnectAllOutputRoutes, outId, "", 0, false);
        m_tapePickOutputId.clear();
        RebuildAll(true);
    });
    Grid::SetColumn(disconnectBtn, 0);
    foot.Children().Append(disconnectBtn);

    Border doneBtn;
    doneBtn.Height(36.0);
    doneBtn.CornerRadius(LiquidGlass::UniformRadius(11.0));
    doneBtn.Background(Ui::Brush(m_palette.InkCapsuleFill));
    TextBlock doneTb;
    doneTb.Text(L"完成");
    doneTb.FontSize(12.5);
    doneTb.FontWeight(FontWeights::SemiBold());
    doneTb.Foreground(Ui::Brush(m_palette.InkCapsuleText));
    doneTb.HorizontalAlignment(HorizontalAlignment::Center);
    doneTb.VerticalAlignment(VerticalAlignment::Center);
    doneTb.IsHitTestVisible(false);
    doneBtn.Child(doneTb);
    BindSimpleHoverClick(doneBtn, m_alive, m_palette.InkCapsuleFill, m_palette.InkCapsuleFill, [this]() {
        m_tapePickOutputId.clear();
        RebuildAll(true);
    });
    Grid::SetColumn(doneBtn, 1);
    foot.Children().Append(doneBtn);

    content.Children().Append(foot);
    sheet.Child(content);
    return sheet;
}

// ============================================================================
// 视图 1：场景磁带（Tape）— 极简状态条、正面磁带 + 3 列输出网格、背面即时连线编辑
// ============================================================================
void AudioMixerDeckControl::RebuildTapeView()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    int const activeCnt = CountActiveOutputs(visibleHosts);

    StackPanel stack;
    stack.Orientation(Orientation::Vertical);
    stack.Spacing(9.0);

    // 1. 顶栏电脑音源条（各在线主机 38 DIP 音量块横排）
    if (!visibleHosts.empty())
    {
        Grid sourceBar;
        sourceBar.ColumnSpacing(6.0);
        for (size_t i = 0; i < visibleHosts.size(); ++i)
        {
            AddCol(sourceBar, GridUnitType::Star, 1.0);
            int const hi = visibleHosts[i];
            auto const& h = m_snapshot.audioHosts[hi];
            auto tile = CreateVolumeTile(
                VolumeTileStyle::SingleRow,
                h.hostId,
                HostDisplayShort(hi),
                h.volume,
                h.muted,
                /*isMic=*/false,
                /*useSurfaceBg=*/false,
                /*showLivePip=*/false,
                h.isLocal ? kGlyphLaptop : kGlyphDisplay,
                TrayProtocol::AudioUiOp::ToggleHostMute,
                TrayProtocol::AudioUiOp::SetHostVolume);
            Grid::SetColumn(tile, static_cast<int>(i));
            sourceBar.Children().Append(tile);
        }
        stack.Children().Append(sourceBar);
    }

    // 2. 控制条：左 6x6 状态圆点 + 状态文案；右 编辑线路/完成（改动即时生效）
    Grid tapeBar;
    AddCol(tapeBar, GridUnitType::Star, 1.0);
    AddCol(tapeBar, GridUnitType::Auto, 0.0);

    StackPanel metaRow;
    metaRow.Orientation(Orientation::Horizontal);
    metaRow.Spacing(6.0);
    metaRow.VerticalAlignment(VerticalAlignment::Center);
    metaRow.Padding(Thickness{ 2.0, 0.0, 0.0, 0.0 });
    metaRow.Children().Append(MakeDot(6.0, activeCnt > 0 ? m_palette.Jade : DeckSteel(m_palette)));

    TextBlock metaTb;
    if (m_tapeFlipped)
    {
        metaTb.Text(L"选择各设备接入音源");
    }
    else if (activeCnt > 0)
    {
        metaTb.Text(hstring(std::to_wstring(activeCnt) + L" 台设备输出中"));
    }
    else
    {
        metaTb.Text(L"暂无输出");
    }
    metaTb.FontSize(12.0);
    metaTb.FontWeight(FontWeights::SemiBold());
    metaTb.Foreground(Ui::Brush(m_palette.Titanium));
    metaTb.VerticalAlignment(VerticalAlignment::Center);
    metaRow.Children().Append(metaTb);
    Grid::SetColumn(metaRow, 0);
    tapeBar.Children().Append(metaRow);

    Border flipPill;
    flipPill.Height(28.0);
    flipPill.CornerRadius(LiquidGlass::UniformRadius(14.0));
    flipPill.Padding(Thickness{ 11.0, 0.0, 11.0, 0.0 });
    flipPill.Background(Ui::Brush(DeckTile(m_palette)));

    StackPanel flipContent;
    flipContent.Orientation(Orientation::Horizontal);
    flipContent.Spacing(5.0);
    flipContent.VerticalAlignment(VerticalAlignment::Center);
    flipContent.IsHitTestVisible(false);
    flipContent.Children().Append(MakeIcon(kGlyphSwitch, 12.0, m_palette.Ink));

    TextBlock flipTb;
    flipTb.Text(m_tapeFlipped ? L"完成" : L"编辑线路");
    flipTb.FontSize(12.0);
    flipTb.FontWeight(FontWeights::SemiBold());
    flipTb.Foreground(Ui::Brush(m_palette.Ink));
    flipTb.VerticalAlignment(VerticalAlignment::Center);
    flipContent.Children().Append(flipTb);
    flipPill.Child(flipContent);

    BindSimpleHoverClick(flipPill, m_alive, DeckTile(m_palette), DeckTileHover(m_palette), [this]() {
        m_tapeFlipped = !m_tapeFlipped;
        m_tapePickOutputId.clear();
        RebuildAll(true);
    });
    Grid::SetColumn(flipPill, 1);
    tapeBar.Children().Append(flipPill);
    stack.Children().Append(tapeBar);

    // 3. 中央区：正面磁带 + 3 列输出网格 / 背面可滚动连线编辑行
    if (!m_tapeFlipped)
    {
        // 142 DIP 高可点击矢量磁带
        Border tapeBtn;
        tapeBtn.Height(142.0);
        tapeBtn.CornerRadius(LiquidGlass::UniformRadius(15.0));
        tapeBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        Automation::AutomationProperties::SetName(tapeBtn, L"翻面编辑线路");

        auto cassette = AudioRouterThumbnails::BuildCassetteCanvas(activeCnt, m_palette);
        m_leftReelTransform = cassette.leftReel;
        m_rightReelTransform = cassette.rightReel;
        if (m_leftReelTransform) m_leftReelTransform.Angle(m_reelAngleDeg);
        if (m_rightReelTransform) m_rightReelTransform.Angle(m_reelAngleDeg);
        tapeBtn.Child(cassette.root);

        BindSimpleHoverClick(
            tapeBtn,
            m_alive,
            Ui::Rgba(0, 0, 0, 0),
            Ui::Rgba(0, 0, 0, 0),
            [this]() {
                m_tapeFlipped = true;
                m_tapePickOutputId.clear();
                RebuildAll(true);
            });
        stack.Children().Append(tapeBtn);

        // 下方 3 列等宽输出设备网格（一行最多 3 个，超过自动排入第二行）
        int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
        if (outCount > 0)
        {
            Grid outGrid;
            outGrid.ColumnSpacing(6.0);
            outGrid.RowSpacing(6.0);
            AddCol(outGrid, GridUnitType::Star, 1.0);
            AddCol(outGrid, GridUnitType::Star, 1.0);
            AddCol(outGrid, GridUnitType::Star, 1.0);

            int const numRows = (outCount + 2) / 3;
            for (int r = 0; r < numRows; ++r)
            {
                AddRow(outGrid, GridUnitType::Auto, 0.0);
            }

            for (int i = 0; i < outCount; ++i)
            {
                auto const& o = m_snapshot.audioOutputs[i];
                std::wstring name = Utf8ToWideLocal(o.name);
                bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
                bool const live = IsOutputLive(i, visibleHosts);

                auto tile = CreateVolumeTile(
                    VolumeTileStyle::TapeGridCard,
                    o.globalId,
                    name.empty() ? L"扬声器" : name,
                    o.volume,
                    muted,
                    /*isMic=*/false,
                    /*useSurfaceBg=*/false,
                    /*showLivePip=*/live,
                    OutputKindGlyph(o.kind),
                    TrayProtocol::AudioUiOp::ToggleOutputMute,
                    TrayProtocol::AudioUiOp::SetOutputVolume);
                Grid::SetRow(tile, i / 3);
                Grid::SetColumn(tile, i % 3);
                outGrid.Children().Append(tile);
            }
            stack.Children().Append(outGrid);
        }
    }
    else
    {
        // 背面：按物理主机分组的可滚动设备连线编辑行（MaxHeight 224）
        ScrollViewer editorScroll;
        editorScroll.MaxHeight(224.0);
        editorScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        editorScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);

        StackPanel editorList;
        editorList.Orientation(Orientation::Vertical);
        editorList.Spacing(6.0);
        editorList.Padding(Thickness{ 0.0, 0.0, 2.0, 0.0 });

        uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);
        auto const groups = CollectGroupedOutputs();
        for (size_t gi = 0; gi < groups.size(); ++gi)
        {
            editorList.Children().Append(CreateHostGroupHeader(groups[gi].hostTitle, gi == 0, m_palette));
            for (int oi : groups[gi].outputIndices)
            {
                auto const& o = m_snapshot.audioOutputs[oi];
                std::wstring outName = Utf8ToWideLocal(o.name);
                bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
                uint32_t const mask = o.routedHostsMask & onlineMask;
                std::wstring joined = JoinedRoutedHosts(mask, visibleHosts, L" + ");
                bool const isConnected = !joined.empty();

                Grid row;
                row.ColumnSpacing(6.0);
                row.MinHeight(38.0);
                AddCol(row, GridUnitType::Star, 1.15);
                AddCol(row, GridUnitType::Star, 0.90);

                auto volTile = CreateVolumeTile(
                    VolumeTileStyle::SingleRow,
                    o.globalId,
                    outName.empty() ? L"扬声器" : outName,
                    o.volume,
                    muted,
                    /*isMic=*/false,
                    /*useSurfaceBg=*/false,
                    /*showLivePip=*/false,
                    OutputKindGlyph(o.kind),
                    TrayProtocol::AudioUiOp::ToggleOutputMute,
                    TrayProtocol::AudioUiOp::SetOutputVolume);
                Grid::SetColumn(volTile, 0);
                row.Children().Append(volTile);

                Border pickBtn;
                pickBtn.Height(38.0);
                pickBtn.CornerRadius(LiquidGlass::UniformRadius(12.0));
                pickBtn.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
                pickBtn.Background(Ui::Brush(DeckTile(m_palette)));

                Grid pickGrid;
                pickGrid.IsHitTestVisible(false);
                AddCol(pickGrid, GridUnitType::Star, 1.0);
                AddCol(pickGrid, GridUnitType::Auto, 0.0);

                TextBlock pickTb;
                pickTb.Text(hstring(isConnected ? joined : L"未连接"));
                pickTb.FontSize(12.5);
                pickTb.FontWeight(FontWeights::SemiBold());
                pickTb.Foreground(Ui::Brush(isConnected ? m_palette.Ink : DeckMutedText(m_palette)));
                pickTb.MaxLines(1);
                pickTb.TextTrimming(TextTrimming::CharacterEllipsis);
                pickTb.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(pickTb, 0);
                pickGrid.Children().Append(pickTb);

                auto chev = MakeIcon(kGlyphChevronDown, 11.0, isConnected ? m_palette.Ink : DeckMutedText(m_palette));
                Grid::SetColumn(chev, 1);
                pickGrid.Children().Append(chev);
                pickBtn.Child(pickGrid);

                std::string const outId(o.globalId);
                BindSimpleHoverClick(pickBtn, m_alive, DeckTile(m_palette), DeckTileHover(m_palette), [this, outId]() {
                    m_tapePickOutputId = outId;
                    RebuildAll(true);
                });

                Grid::SetColumn(pickBtn, 1);
                row.Children().Append(pickBtn);
                editorList.Children().Append(row);
            }
        }

        editorScroll.Content(editorList);
        auto alive = m_alive;
        editorScroll.ViewChanged([this, alive](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
            if (!*alive) return;
            if (auto sv = sender.try_as<ScrollViewer>())
            {
                m_savedEditorScrollY = sv.VerticalOffset();
            }
        });
        if (m_savedEditorScrollY > 0.5)
        {
            double const restoreY = m_savedEditorScrollY;
            editorScroll.Loaded([alive, restoreY](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                if (!*alive) return;
                if (auto sv = sender.try_as<ScrollViewer>())
                {
                    sv.ChangeView(nullptr, BoxDoubleRef(restoreY), nullptr, true);
                }
            });
        }
        stack.Children().Append(editorScroll);
    }

    m_instrumentHost.Children().Append(stack);

    // 选源浮层（点击选源按钮时叠放于视图区域之上）
    if (!m_tapePickOutputId.empty())
    {
        if (auto sheet = CreatePickerOverlaySheet())
        {
            m_instrumentHost.Children().Append(sheet);
        }
    }
}

// ============================================================================
// 视图 2：触点矩阵（Matrix）— 固定高 316 DIP
// ============================================================================
void AudioMixerDeckControl::RebuildMatrixView()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    size_t const nHosts = visibleHosts.size();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);

    Grid wrap;
    wrap.Height(316.0);
    wrap.RowSpacing(6.0);
    AddRow(wrap, GridUnitType::Pixel, 48.0);
    AddRow(wrap, GridUnitType::Star, 1.0);

    auto configureMatrixCols = [nHosts](Grid const& g) {
        g.ColumnSpacing(6.0);
        AddCol(g, GridUnitType::Star, 46.0);
        if (nHosts > 0)
        {
            double const each = 54.0 / static_cast<double>(nHosts);
            for (size_t i = 0; i < nHosts; ++i)
            {
                AddCol(g, GridUnitType::Star, each);
            }
        }
    };

    // 顶行（高 48 DIP）：左 46%「输出 / 音源」，右等分电脑音源列头
    Grid head;
    configureMatrixCols(head);

    StackPanel axis;
    axis.Orientation(Orientation::Horizontal);
    axis.Spacing(6.0);
    axis.Padding(Thickness{ 6.0, 0.0, 0.0, 0.0 });
    axis.VerticalAlignment(VerticalAlignment::Center);
    axis.Children().Append(MakeIcon(kGlyphSwitch, 14.0, m_palette.Titanium));

    TextBlock axisTb;
    axisTb.Text(L"输出 / 音源");
    axisTb.FontSize(12.0);
    axisTb.FontWeight(FontWeights::SemiBold());
    axisTb.Foreground(Ui::Brush(m_palette.Titanium));
    axisTb.VerticalAlignment(VerticalAlignment::Center);
    axis.Children().Append(axisTb);
    Grid::SetColumn(axis, 0);
    head.Children().Append(axis);

    for (size_t i = 0; i < nHosts; ++i)
    {
        int const hi = visibleHosts[i];
        auto const& h = m_snapshot.audioHosts[hi];
        auto srcTile = CreateVolumeTile(
            VolumeTileStyle::MatrixHeader,
            h.hostId,
            HostDisplayShort(hi),
            h.volume,
            h.muted,
            /*isMic=*/false,
            /*useSurfaceBg=*/false,
            /*showLivePip=*/false,
            /*normalGlyph=*/nullptr,
            TrayProtocol::AudioUiOp::ToggleHostMute,
            TrayProtocol::AudioUiOp::SetHostVolume);
        Grid::SetColumn(srcTile, static_cast<int>(i + 1));
        head.Children().Append(srcTile);
    }
    Grid::SetRow(head, 0);
    wrap.Children().Append(head);

    // 主体可滚动区：按物理主机分组，每行高 46 DIP
    ScrollViewer bodyScroll;
    bodyScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    bodyScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);

    StackPanel bodyList;
    bodyList.Orientation(Orientation::Vertical);
    bodyList.Spacing(6.0);
    bodyList.Padding(Thickness{ 0.0, 0.0, 2.0, 0.0 });

    auto const groups = CollectGroupedOutputs();
    for (size_t gi = 0; gi < groups.size(); ++gi)
    {
        bodyList.Children().Append(CreateHostGroupHeader(groups[gi].hostTitle, gi == 0, m_palette));
        for (int oi : groups[gi].outputIndices)
        {
            auto const& o = m_snapshot.audioOutputs[oi];
            std::wstring outName = Utf8ToWideLocal(o.name);
            bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
            std::string const outId(o.globalId);

            Grid row;
            row.MinHeight(46.0);
            configureMatrixCols(row);

            auto outTile = CreateVolumeTile(
                VolumeTileStyle::MatrixOutput,
                outId,
                outName.empty() ? L"扬声器" : outName,
                o.volume,
                muted,
                /*isMic=*/false,
                /*useSurfaceBg=*/false,
                /*showLivePip=*/false,
                OutputKindGlyph(o.kind),
                TrayProtocol::AudioUiOp::ToggleOutputMute,
                TrayProtocol::AudioUiOp::SetOutputVolume);
            Grid::SetColumn(outTile, 0);
            row.Children().Append(outTile);

            for (size_t i = 0; i < nHosts; ++i)
            {
                int const hi = visibleHosts[i];
                std::string const hostId(m_snapshot.audioHosts[hi].hostId);
                bool const active = ((o.routedHostsMask & onlineMask) & (1u << static_cast<uint32_t>(hi))) != 0u;
                int const eff = EffectiveVolume(oi, hi);

                Border cell;
                cell.Height(46.0);
                cell.CornerRadius(LiquidGlass::UniformRadius(12.0));
                auto const bg = active ? m_palette.InkCapsuleFill : DeckTile(m_palette);
                auto const hoverBg = active ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
                cell.Background(Ui::Brush(bg));

                Grid cellGrid;
                cellGrid.IsHitTestVisible(false);
                if (active)
                {
                    cellGrid.Children().Append(CreateSignalBars(eff > 0, m_palette.InkCapsuleText));
                    if (eff > 0)
                    {
                        auto pip = MakeDot(5.0, m_palette.Jade);
                        pip.HorizontalAlignment(HorizontalAlignment::Right);
                        pip.VerticalAlignment(VerticalAlignment::Top);
                        pip.Margin(Thickness{ 0.0, 7.0, 7.0, 0.0 });
                        cellGrid.Children().Append(pip);
                    }
                }
                else
                {
                    cellGrid.Children().Append(MakeIcon(kGlyphPlus, 13.0, DeckMutedText(m_palette)));
                }
                cell.Child(cellGrid);

                BindSimpleHoverClick(cell, m_alive, bg, hoverBg, [this, outId, hostId]() {
                    EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleOutputHostRoute, outId, hostId, 0, false);
                });

                Grid::SetColumn(cell, static_cast<int>(i + 1));
                row.Children().Append(cell);
            }

            bodyList.Children().Append(row);
        }
    }

    bodyScroll.Content(bodyList);
    auto alive = m_alive;
    bodyScroll.ViewChanged([this, alive](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
        if (!*alive) return;
        if (auto sv = sender.try_as<ScrollViewer>())
        {
            m_savedMatrixScrollY = sv.VerticalOffset();
        }
    });
    if (m_savedMatrixScrollY > 0.5)
    {
        double const restoreY = m_savedMatrixScrollY;
        bodyScroll.Loaded([alive, restoreY](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
            if (!*alive) return;
            if (auto sv = sender.try_as<ScrollViewer>())
            {
                sv.ChangeView(nullptr, BoxDoubleRef(restoreY), nullptr, true);
            }
        });
    }

    Grid::SetRow(bodyScroll, 1);
    wrap.Children().Append(bodyScroll);
    m_instrumentHost.Children().Append(wrap);
}

// ============================================================================
// 视图 3：监听转盘（Dial）— 固定高 316 DIP
// ============================================================================
void AudioMixerDeckControl::RebuildDialView()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);
    int const focusedIdx = ResolveFocusedOutputIndex();

    Grid wrap;
    wrap.Height(316.0);
    wrap.RowSpacing(9.0);
    AddRow(wrap, GridUnitType::Auto, 0.0);
    AddRow(wrap, GridUnitType::Star, 1.0);
    AddRow(wrap, GridUnitType::Auto, 0.0);

    // 1. 顶部按住横拖 Dock（按物理主机分组并以 1 DIP 竖线分隔）
    Border dockShell;
    dockShell.CornerRadius(LiquidGlass::UniformRadius(14.0));
    dockShell.Background(Ui::Brush(DeckTile(m_palette)));
    dockShell.Padding(Thickness{ 4.0, 4.0, 4.0, 4.0 });

    ScrollViewer dockScroll;
    dockScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Hidden);
    dockScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);

    StackPanel dockRow;
    dockRow.Orientation(Orientation::Horizontal);
    dockRow.Spacing(4.0);

    auto dockDrag = std::make_shared<HorizontalDragScrollState>();
    auto const groups = CollectGroupedOutputs();
    for (size_t gi = 0; gi < groups.size(); ++gi)
    {
        if (gi > 0)
        {
            Border sep;
            sep.Width(1.0);
            sep.Background(Ui::Brush(DeckHairStrong(m_palette)));
            sep.Margin(Thickness{ 2.0, 7.0, 2.0, 7.0 });
            dockRow.Children().Append(sep);
        }
        for (int oi : groups[gi].outputIndices)
        {
            auto const& item = m_snapshot.audioOutputs[oi];
            bool const chosen = (oi == focusedIdx);
            bool const live = IsOutputLive(oi, visibleHosts);
            std::wstring name = Utf8ToWideLocal(item.name);
            std::string const outId(item.globalId);

            Border btn;
            btn.MinWidth(74.0);
            btn.Height(44.0);
            btn.Padding(Thickness{ 9.0, 0.0, 9.0, 0.0 });
            btn.CornerRadius(LiquidGlass::UniformRadius(10.0));
            btn.Background(Ui::Brush(chosen ? DeckSurfaceSolid(m_palette) : Ui::Rgba(0, 0, 0, 0)));

            StackPanel btnStack;
            btnStack.Orientation(Orientation::Vertical);
            btnStack.HorizontalAlignment(HorizontalAlignment::Center);
            btnStack.VerticalAlignment(VerticalAlignment::Center);
            btnStack.Spacing(2.0);
            btnStack.IsHitTestVisible(false);

            auto const fg = chosen ? m_palette.Ink : m_palette.Titanium;
            btnStack.Children().Append(MakeIcon(OutputKindGlyph(item.kind), 14.0, fg));

            StackPanel labelRow;
            labelRow.Orientation(Orientation::Horizontal);
            labelRow.HorizontalAlignment(HorizontalAlignment::Center);
            labelRow.Spacing(4.0);
            if (live)
            {
                labelRow.Children().Append(MakeDot(5.0, m_palette.Jade));
            }
            TextBlock tb;
            tb.Text(hstring(name.empty() ? L"扬声器" : name));
            tb.FontSize(12.0);
            tb.FontWeight(FontWeights::SemiBold());
            tb.Foreground(Ui::Brush(fg));
            tb.MaxWidth(76.0);
            tb.MaxLines(1);
            tb.TextTrimming(TextTrimming::CharacterEllipsis);
            labelRow.Children().Append(tb);
            btnStack.Children().Append(labelRow);

            btn.Child(btnStack);

            BindHorizontalDragScrollItem(
                btn,
                dockScroll,
                dockDrag,
                m_alive,
                [this, outId]() {
                    m_localFocusedOutputId = outId;
                    EmitAudioCommand(TrayProtocol::AudioUiOp::SelectFocusedOutput, outId, "", 0, false);
                    RebuildAll(true);
                },
                [this](double offset) {
                    m_savedDockScrollX = offset;
                });
            dockRow.Children().Append(btn);
        }
    }

    dockScroll.Content(dockRow);
    auto alive = m_alive;
    dockScroll.ViewChanged([this, alive](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
        if (!*alive) return;
        if (auto sv = sender.try_as<ScrollViewer>())
        {
            m_savedDockScrollX = sv.HorizontalOffset();
        }
    });
    if (m_savedDockScrollX > 0.5)
    {
        double const restoreX = m_savedDockScrollX;
        dockScroll.Loaded([alive, restoreX](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
            if (!*alive) return;
            if (auto sv = sender.try_as<ScrollViewer>())
            {
                sv.ChangeView(BoxDoubleRef(restoreX), nullptr, nullptr, true);
            }
        });
    }
    dockShell.Child(dockScroll);
    Grid::SetRow(dockShell, 0);
    wrap.Children().Append(dockShell);

    // 2. 中央 168x168 精密单色旋钮 + 两侧 32x32 圆形 -/+ 微调钮
    Grid knobArea;
    knobArea.MinHeight(178.0);
    knobArea.HorizontalAlignment(HorizontalAlignment::Stretch);

    if (focusedIdx >= 0)
    {
        auto const& outSlot = m_snapshot.audioOutputs[focusedIdx];
        std::string const outId(outSlot.globalId);
        std::wstring const outName = Utf8ToWideLocal(outSlot.name);
        int const curVol = std::clamp(outSlot.volume, 0, 100);
        bool const curMuted = outSlot.muted || outSlot.suspendedByDisconnect || !outSlot.online;

        auto makeTrimBtn = [&](wchar_t const* glyph, int delta, HorizontalAlignment align, Thickness margin, wchar_t const* name) {
            Border btn;
            btn.Width(32.0);
            btn.Height(32.0);
            btn.CornerRadius(LiquidGlass::UniformRadius(16.0));
            btn.Background(Ui::Brush(DeckTile(m_palette)));
            btn.HorizontalAlignment(align);
            btn.VerticalAlignment(VerticalAlignment::Center);
            btn.Margin(margin);
            Automation::AutomationProperties::SetName(btn, name);
            btn.Child(MakeIcon(glyph, 13.0, m_palette.Ink));
            BindSimpleHoverClick(btn, m_alive, DeckTile(m_palette), DeckTileHover(m_palette), [this, outId, curVol, delta]() {
                int const next = std::clamp(curVol + delta, 0, 100);
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", next, false);
            });
            return btn;
        };

        knobArea.Children().Append(makeTrimBtn(kGlyphMinus, -1, HorizontalAlignment::Left, Thickness{ 8.0, 0.0, 0.0, 0.0 }, L"减小音量"));
        knobArea.Children().Append(makeTrimBtn(kGlyphPlus, 1, HorizontalAlignment::Right, Thickness{ 0.0, 0.0, 8.0, 0.0 }, L"增大音量"));

        // 168x168 旋钮交互体
        Grid knob;
        knob.Width(168.0);
        knob.Height(168.0);
        knob.HorizontalAlignment(HorizontalAlignment::Center);
        knob.VerticalAlignment(VerticalAlignment::Center);
        knob.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

        Grid ticksHost;
        ticksHost.Width(168.0);
        ticksHost.Height(168.0);
        ticksHost.IsHitTestVisible(false);
        ticksHost.Children().Append(AudioRouterThumbnails::BuildDialTicksCanvas(curVol, curMuted, m_palette));
        knob.Children().Append(ticksHost);

        // 内盘 122x122
        LinearGradientBrush faceBg;
        faceBg.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
        faceBg.EndPoint(winrt::Windows::Foundation::Point{ 1.0f, 1.0f });
        faceBg.GradientStops().Append(LiquidGlass::Detail::MakeStop(DeckKnobTop(m_palette), 0.0));
        faceBg.GradientStops().Append(LiquidGlass::Detail::MakeStop(DeckKnobBottom(m_palette), 1.0));

        Border face;
        face.Width(122.0);
        face.Height(122.0);
        face.CornerRadius(LiquidGlass::UniformRadius(61.0));
        face.Background(faceBg);
        face.BorderThickness(LiquidGlass::UniformThickness(1.0));
        face.BorderBrush(Ui::Brush(m_palette.Hairline));
        face.HorizontalAlignment(HorizontalAlignment::Center);
        face.VerticalAlignment(VerticalAlignment::Center);
        face.IsHitTestVisible(false);

        Grid faceGrid;
        // 旋转指针
        Canvas needleCanvas;
        needleCanvas.Width(122.0);
        needleCanvas.Height(122.0);
        needleCanvas.IsHitTestVisible(false);

        RotateTransform needleRot;
        needleRot.CenterX(61.0);
        needleRot.CenterY(61.0);
        needleRot.Angle(static_cast<double>(curVol) * 2.8 - 140.0);
        needleCanvas.RenderTransform(needleRot);

        Border needlePill;
        needlePill.Width(3.0);
        needlePill.Height(9.0);
        needlePill.CornerRadius(LiquidGlass::UniformRadius(1.5));
        needlePill.Background(Ui::Brush(curMuted ? DeckMutedText(m_palette) : m_palette.Ink));
        Canvas::SetLeft(needlePill, 59.5);
        Canvas::SetTop(needlePill, 7.0);
        needleCanvas.Children().Append(needlePill);
        faceGrid.Children().Append(needleCanvas);

        // 中央大号百分比 + 设备名/静音
        StackPanel centerReadout;
        centerReadout.Orientation(Orientation::Vertical);
        centerReadout.HorizontalAlignment(HorizontalAlignment::Center);
        centerReadout.VerticalAlignment(VerticalAlignment::Center);

        StackPanel numRow;
        numRow.Orientation(Orientation::Horizontal);
        numRow.HorizontalAlignment(HorizontalAlignment::Center);

        TextBlock bigNum;
        bigNum.Text(hstring(std::to_wstring(curVol)));
        bigNum.FontSize(30.0);
        bigNum.FontWeight(FontWeights::SemiBold());
        bigNum.Foreground(Ui::Brush(curMuted ? DeckMutedText(m_palette) : m_palette.Ink));
        bigNum.TextDecorations(curMuted ? TextDecorations::Strikethrough : TextDecorations::None);
        LiquidGlass::SetTabularDigits(bigNum);
        numRow.Children().Append(bigNum);

        TextBlock pctSign;
        pctSign.Text(L"%");
        pctSign.FontSize(14.0);
        pctSign.FontWeight(FontWeights::SemiBold());
        pctSign.Foreground(Ui::Brush(curMuted ? DeckMutedText(m_palette) : m_palette.Ink));
        pctSign.VerticalAlignment(VerticalAlignment::Bottom);
        pctSign.Margin(Thickness{ 1.0, 0.0, 0.0, 5.0 });
        numRow.Children().Append(pctSign);
        centerReadout.Children().Append(numRow);

        TextBlock subName;
        subName.Text(hstring(curMuted ? L"静音" : (outName.empty() ? L"扬声器" : outName)));
        subName.FontSize(12.0);
        subName.Foreground(Ui::Brush(m_palette.Titanium));
        subName.MaxWidth(94.0);
        subName.MaxLines(1);
        subName.TextTrimming(TextTrimming::CharacterEllipsis);
        subName.HorizontalAlignment(HorizontalAlignment::Center);
        centerReadout.Children().Append(subName);

        faceGrid.Children().Append(centerReadout);
        face.Child(faceGrid);
        knob.Children().Append(face);

        // 旋钮拖拽手势（>= 4 DIP 锁主轴 x/y，1.5 DIP = 1%，严禁滚轮调音）
        struct DialDragState
        {
            bool pointerDown{ false };
            bool wasDragging{ false };
            int lockedAxis{ 0 }; // 0=none, 1=x, 2=y
            double startX{ 0.0 };
            double startY{ 0.0 };
            int startVol{ 0 };
            int currentVol{ 0 };
            int lastSentVol{ -1 };
            ULONGLONG lastSendTick{ 0 };
            bool trailingPending{ false };
            DispatcherQueueTimer trailingTimer{ nullptr };
        };
        auto dst = std::make_shared<DialDragState>();
        dst->startVol = curVol;
        dst->currentVol = curVol;

        auto weakKnob = winrt::make_weak(knob);
        auto weakTicks = winrt::make_weak(ticksHost);
        auto weakNeedle = winrt::make_weak(needleRot);
        auto weakNeedlePill = winrt::make_weak(needlePill);
        auto weakBigNum = winrt::make_weak(bigNum);
        auto weakPctSign = winrt::make_weak(pctSign);
        auto weakSubName = winrt::make_weak(subName);
        UiPalette const paletteCopy = m_palette;

        knob.PointerPressed([alive, dst, weakKnob](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakKnob.get();
            if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;

            auto const pt = args.GetCurrentPoint(strong).Position();
            dst->pointerDown = true;
            dst->wasDragging = false;
            dst->lockedAxis = 0;
            dst->startX = static_cast<double>(pt.X);
            dst->startY = static_cast<double>(pt.Y);
            dst->startVol = dst->currentVol;
            dst->lastSentVol = -1;
            dst->lastSendTick = 0;
            strong.CapturePointer(args.Pointer());
            args.Handled(true);
        });

        knob.PointerMoved([this, alive, dst, weakKnob, weakTicks, weakNeedle, weakNeedlePill, weakBigNum, weakPctSign, weakSubName, outId, outName, paletteCopy](
                              auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive || !dst->pointerDown) return;
            auto strong = weakKnob.get();
            if (!strong) return;

            auto const pt = args.GetCurrentPoint(strong).Position();
            double const dx = static_cast<double>(pt.X) - dst->startX;
            double const dy = dst->startY - static_cast<double>(pt.Y); // 向上拖动增大音量

            if (!dst->wasDragging)
            {
                if (std::hypot(dx, dy) < 4.0) return;
                dst->wasDragging = true;
                dst->lockedAxis = (std::abs(dx) > std::abs(dy)) ? 1 : 2;
                m_anyTileDragging = true;
            }

            double const delta = ((dst->lockedAxis == 1) ? dx : dy) / 1.5;
            int const nextVol = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(dst->startVol) + delta)),
                0,
                100);
            dst->currentVol = nextVol;

            if (auto th = weakTicks.get())
            {
                th.Children().Clear();
                th.Children().Append(AudioRouterThumbnails::BuildDialTicksCanvas(nextVol, false, paletteCopy));
            }
            if (auto nr = weakNeedle.get()) nr.Angle(static_cast<double>(nextVol) * 2.8 - 140.0);
            if (auto np = weakNeedlePill.get()) np.Background(Ui::Brush(paletteCopy.Ink));
            if (auto bn = weakBigNum.get())
            {
                bn.Text(hstring(std::to_wstring(nextVol)));
                bn.Foreground(Ui::Brush(paletteCopy.Ink));
                bn.TextDecorations(TextDecorations::None);
            }
            if (auto ps = weakPctSign.get()) ps.Foreground(Ui::Brush(paletteCopy.Ink));
            if (auto sn = weakSubName.get()) sn.Text(hstring(outName.empty() ? L"扬声器" : outName));

            ULONGLONG const now = ::GetTickCount64();
            if (nextVol != dst->lastSentVol && (now - dst->lastSendTick) >= 50ULL)
            {
                dst->lastSendTick = now;
                dst->lastSentVol = nextVol;
                dst->trailingPending = false;
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", nextVol, true);
            }
            else
            {
                dst->trailingPending = true;
                if (!dst->trailingTimer)
                {
                    if (auto dq = DispatcherQueue::GetForCurrentThread())
                    {
                        dst->trailingTimer = dq.CreateTimer();
                        dst->trailingTimer.Interval(std::chrono::milliseconds(50));
                        dst->trailingTimer.IsRepeating(false);
                        std::weak_ptr<DialDragState> weakDst = dst;
                        dst->trailingTimer.Tick([this, alive, weakDst, outId](auto const&, auto const&) {
                            auto s = weakDst.lock();
                            if (!s || !*alive || !s->pointerDown || !s->trailingPending) return;
                            s->trailingPending = false;
                            if (s->currentVol != s->lastSentVol)
                            {
                                s->lastSendTick = ::GetTickCount64();
                                s->lastSentVol = s->currentVol;
                                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", s->currentVol, true);
                            }
                        });
                    }
                }
                if (dst->trailingTimer && !dst->trailingTimer.IsRunning())
                {
                    dst->trailingTimer.Start();
                }
            }
            args.Handled(true);
        });

        auto finishDial = [this, alive, dst, weakKnob, outId](bool isRelease, PointerRoutedEventArgs const* argsPtr) {
            if (!*alive || !dst->pointerDown) return;
            dst->pointerDown = false;
            dst->trailingPending = false;
            if (dst->trailingTimer)
            {
                dst->trailingTimer.Stop();
                dst->trailingTimer = nullptr;
            }
            if (auto strong = weakKnob.get(); strong && argsPtr != nullptr)
            {
                strong.ReleasePointerCapture(argsPtr->Pointer());
            }
            bool const wasDragging = dst->wasDragging;
            dst->wasDragging = false;
            dst->lockedAxis = 0;
            if (wasDragging)
            {
                m_anyTileDragging = false;
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", dst->currentVol, false);
                if (m_pendingUpdateAfterDrag)
                {
                    m_pendingUpdateAfterDrag = false;
                    RebuildAll(false);
                }
            }
            else if (isRelease)
            {
                EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleOutputMute, outId, "", 0, false);
            }
        };

        knob.PointerReleased([finishDial](auto const&, PointerRoutedEventArgs const& args) {
            finishDial(true, &args);
            args.Handled(true);
        });
        knob.PointerCanceled([finishDial](auto const&, auto const&) {
            finishDial(false, nullptr);
        });
        knob.PointerCaptureLost([finishDial](auto const&, auto const&) {
            finishDial(false, nullptr);
        });

        knobArea.Children().Append(knob);
    }
    Grid::SetRow(knobArea, 1);
    wrap.Children().Append(knobArea);

    // 3. 底部 channels 行：每台在线电脑左侧 38 DIP 音源音量块 + 右侧 36x38 路由通断开关
    if (!visibleHosts.empty() && focusedIdx >= 0)
    {
        auto const& outSlot = m_snapshot.audioOutputs[focusedIdx];
        std::string const outId(outSlot.globalId);
        bool const compact = (visibleHosts.size() >= 3);

        Grid channels;
        channels.ColumnSpacing(6.0);
        for (size_t i = 0; i < visibleHosts.size(); ++i)
        {
            AddCol(channels, GridUnitType::Star, 1.0);
            int const hi = visibleHosts[i];
            auto const& h = m_snapshot.audioHosts[hi];
            std::string const hostId(h.hostId);
            bool const active = ((outSlot.routedHostsMask & onlineMask) & (1u << static_cast<uint32_t>(hi))) != 0u;
            int const eff = EffectiveVolume(focusedIdx, hi);

            Border chCard;
            chCard.CornerRadius(LiquidGlass::UniformRadius(13.0));
            chCard.Padding(Thickness{ 3.0, 3.0, 3.0, 3.0 });
            chCard.Background(Ui::Brush(DeckTile(m_palette)));

            Grid chGrid;
            chGrid.ColumnSpacing(3.0);
            AddCol(chGrid, GridUnitType::Star, 1.0);
            AddCol(chGrid, GridUnitType::Pixel, compact ? 30.0 : 36.0);

            auto hostTile = CreateVolumeTile(
                VolumeTileStyle::SingleRow,
                hostId,
                HostDisplayShort(hi),
                h.volume,
                h.muted,
                /*isMic=*/false,
                /*useSurfaceBg=*/true,
                /*showLivePip=*/false,
                /*normalGlyph=*/nullptr,
                TrayProtocol::AudioUiOp::ToggleHostMute,
                TrayProtocol::AudioUiOp::SetHostVolume);
            Grid::SetColumn(hostTile, 0);
            chGrid.Children().Append(hostTile);

            Border swBtn;
            swBtn.Height(38.0);
            swBtn.CornerRadius(LiquidGlass::UniformRadius(10.0));
            auto const swBg = active ? m_palette.InkCapsuleFill : Ui::Rgba(0, 0, 0, 0);
            auto const swHover = active ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
            swBtn.Background(Ui::Brush(swBg));
            if (active)
            {
                swBtn.Child(CreateSignalBars(eff > 0, m_palette.InkCapsuleText));
            }
            else
            {
                swBtn.Child(MakeIcon(kGlyphPowerOff, 14.0, DeckMutedText(m_palette)));
            }

            BindSimpleHoverClick(swBtn, m_alive, swBg, swHover, [this, outId, hostId]() {
                EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleOutputHostRoute, outId, hostId, 0, false);
            });
            Grid::SetColumn(swBtn, 1);
            chGrid.Children().Append(swBtn);

            chCard.Child(chGrid);
            Grid::SetColumn(chCard, static_cast<int>(i));
            channels.Children().Append(chCard);
        }
        Grid::SetRow(channels, 2);
        wrap.Children().Append(channels);
    }

    m_instrumentHost.Children().Append(wrap);
}

// ============================================================================
// 共用音频输入（麦克风单行最多 4 个 + 按住横拖 + 左右柔和渐隐）
// ============================================================================
void AudioMixerDeckControl::RebuildMicBox()
{
    if (!m_micHost) return;
    m_micHost.Children().Clear();

    int const micCount = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);
    auto const visibleHosts = CollectVisibleHostIndices();

    int activeMicIdx = -1;
    for (int i = 0; i < micCount; ++i)
    {
        if (m_snapshot.audioMics[i].isActive)
        {
            activeMicIdx = i;
            break;
        }
    }
    if (activeMicIdx < 0 && micCount > 0)
    {
        activeMicIdx = 0;
    }

    // 计算当前接收麦克风的主机文本
    std::wstring sendTxt;
    for (int hi : visibleHosts)
    {
        if (m_snapshot.audioHosts[hi].receivesActiveMic)
        {
            if (!sendTxt.empty()) sendTxt += L"+";
            sendTxt += HostDisplayShort(hi);
        }
    }
    if (sendTxt.empty()) sendTxt = L"未发送";

    Border micBox;
    micBox.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });
    micBox.Padding(Thickness{ 6.0, 6.0, 6.0, 6.0 });
    micBox.CornerRadius(LiquidGlass::UniformRadius(15.0));
    micBox.Background(Ui::Brush(DeckTile(m_palette)));

    StackPanel boxStack;
    boxStack.Orientation(Orientation::Vertical);

    // 主条（高 38 DIP）：左当前主麦音量块 + 右展开按钮
    Grid mainRow;
    mainRow.Height(38.0);
    mainRow.ColumnSpacing(5.0);
    AddCol(mainRow, GridUnitType::Star, 1.0);
    AddCol(mainRow, GridUnitType::Auto, 0.0);

    if (activeMicIdx >= 0)
    {
        auto const& mic = m_snapshot.audioMics[activeMicIdx];
        std::wstring micName = Utf8ToWideLocal(mic.name);
        auto micTile = CreateVolumeTile(
            VolumeTileStyle::SingleRow,
            mic.globalId,
            micName.empty() ? L"麦克风" : micName,
            mic.volume,
            mic.muted || !mic.online,
            /*isMic=*/true,
            /*useSurfaceBg=*/true,
            /*showLivePip=*/false,
            kGlyphMic,
            TrayProtocol::AudioUiOp::ToggleMicMute,
            TrayProtocol::AudioUiOp::SetMicVolume);
        Grid::SetColumn(micTile, 0);
        mainRow.Children().Append(micTile);
    }
    else
    {
        Border emptyTile;
        emptyTile.Height(38.0);
        emptyTile.CornerRadius(LiquidGlass::UniformRadius(12.0));
        emptyTile.Background(Ui::Brush(DeckSurfaceSolid(m_palette)));
        emptyTile.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
        TextBlock emptyTb;
        emptyTb.Text(L"无可用麦克风");
        emptyTb.FontSize(12.5);
        emptyTb.Foreground(Ui::Brush(DeckMutedText(m_palette)));
        emptyTb.VerticalAlignment(VerticalAlignment::Center);
        emptyTile.Child(emptyTb);
        Grid::SetColumn(emptyTile, 0);
        mainRow.Children().Append(emptyTile);
    }

    Border toggleBtn;
    toggleBtn.Height(38.0);
    toggleBtn.Padding(Thickness{ 9.0, 0.0, 9.0, 0.0 });
    toggleBtn.CornerRadius(LiquidGlass::UniformRadius(11.0));
    toggleBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

    StackPanel toggleRow;
    toggleRow.Orientation(Orientation::Horizontal);
    toggleRow.Spacing(4.0);
    toggleRow.VerticalAlignment(VerticalAlignment::Center);
    toggleRow.IsHitTestVisible(false);
    toggleRow.Children().Append(MakeIcon(kGlyphArrowRight, 11.0, m_palette.Ink));

    TextBlock sendTb;
    sendTb.Text(hstring(sendTxt));
    sendTb.FontSize(12.5);
    sendTb.FontWeight(FontWeights::SemiBold());
    sendTb.Foreground(Ui::Brush(m_palette.Ink));
    sendTb.VerticalAlignment(VerticalAlignment::Center);
    toggleRow.Children().Append(sendTb);

    toggleRow.Children().Append(MakeIcon(m_micExpanded ? kGlyphChevronUp : kGlyphChevronDown, 11.0, m_palette.Ink));
    toggleBtn.Child(toggleRow);

    BindSimpleHoverClick(toggleBtn, m_alive, Ui::Rgba(0, 0, 0, 0), DeckTileHover(m_palette), [this]() {
        m_micExpanded = !m_micExpanded;
        if (m_sendScalar)
        {
            m_sendScalar(TrayProtocol::Command::SetAudioMicExpanded, m_micExpanded ? 1 : 0);
        }
        RebuildAll(true);
    });
    Grid::SetColumn(toggleBtn, 1);
    mainRow.Children().Append(toggleBtn);
    boxStack.Children().Append(mainRow);

    // 展开态：输入（单行最多 4 个，>4 支持按住横拖 + 左右 28 DIP 渐隐遮罩）+ 发送至
    if (m_micExpanded)
    {
        Border divider;
        divider.Height(0.5);
        divider.Background(Ui::Brush(m_palette.Hairline));
        divider.Margin(Thickness{ 2.0, 7.0, 2.0, 0.0 });
        boxStack.Children().Append(divider);

        StackPanel micSet;
        micSet.Orientation(Orientation::Vertical);
        micSet.Spacing(8.0);
        micSet.Padding(Thickness{ 2.0, 10.0, 2.0, 2.0 });

        TextBlock inHead;
        inHead.Text(L"输入");
        inHead.FontSize(12.0);
        inHead.FontWeight(FontWeights::SemiBold());
        inHead.Foreground(Ui::Brush(m_palette.Titanium));
        inHead.Margin(Thickness{ 2.0, 0.0, 0.0, 0.0 });
        micSet.Children().Append(inHead);

        if (micCount > 0 && micCount <= 4)
        {
            // <= 4 个：等宽填满整行，无滚动
            Grid fitGrid;
            fitGrid.Height(36.0);
            fitGrid.ColumnSpacing(5.0);
            for (int i = 0; i < micCount; ++i)
            {
                AddCol(fitGrid, GridUnitType::Star, 1.0);
                auto const& m = m_snapshot.audioMics[i];
                bool const selected = (i == activeMicIdx);
                std::wstring name = Utf8ToWideLocal(m.name);
                std::string const micId(m.globalId);

                Border item;
                item.Height(36.0);
                item.Padding(Thickness{ 6.0, 0.0, 6.0, 0.0 });
                item.CornerRadius(LiquidGlass::UniformRadius(10.0));
                auto const bg = selected ? m_palette.InkCapsuleFill : DeckSurfaceSolid(m_palette);
                auto const hoverBg = selected ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
                item.Background(Ui::Brush(bg));

                TextBlock tb;
                tb.Text(hstring(name.empty() ? L"麦克风" : name));
                tb.FontSize(12.0);
                tb.FontWeight(FontWeights::SemiBold());
                tb.Foreground(Ui::Brush(selected ? m_palette.InkCapsuleText : m_palette.Ink));
                tb.HorizontalAlignment(HorizontalAlignment::Center);
                tb.VerticalAlignment(VerticalAlignment::Center);
                tb.MaxLines(1);
                tb.TextTrimming(TextTrimming::CharacterEllipsis);
                tb.IsHitTestVisible(false);
                item.Child(tb);

                BindSimpleHoverClick(item, m_alive, bg, hoverBg, [this, micId]() {
                    EmitAudioCommand(TrayProtocol::AudioUiOp::SelectActiveMic, micId, "", 0, false);
                });
                Grid::SetColumn(item, i);
                fitGrid.Children().Append(item);
            }
            micSet.Children().Append(fitGrid);
        }
        else if (micCount > 4)
        {
            // > 4 个：每项固定宽 (viewport - 24) / 4，支持按住横向拖动 + 左右 28 DIP 柔和渐隐遮罩
            Grid railWrap;
            railWrap.Height(36.0);
            railWrap.HorizontalAlignment(HorizontalAlignment::Stretch);

            ScrollViewer railScroll;
            railScroll.Height(36.0);
            railScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Hidden);
            railScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);

            StackPanel railStack;
            railStack.Orientation(Orientation::Horizontal);
            railStack.Spacing(5.0);

            Border leftFade;
            leftFade.Width(28.0);
            leftFade.Height(36.0);
            leftFade.HorizontalAlignment(HorizontalAlignment::Left);
            leftFade.IsHitTestVisible(false);
            leftFade.Background(MakeEdgeFadeBrush(DeckTile(m_palette), true));
            leftFade.Visibility(Visibility::Collapsed);

            Border rightFade;
            rightFade.Width(28.0);
            rightFade.Height(36.0);
            rightFade.HorizontalAlignment(HorizontalAlignment::Right);
            rightFade.IsHitTestVisible(false);
            rightFade.Background(MakeEdgeFadeBrush(DeckTile(m_palette), false));
            rightFade.Visibility(Visibility::Visible);

            auto weakLeftFade = winrt::make_weak(leftFade);
            auto weakRightFade = winrt::make_weak(rightFade);
            auto syncFades = [weakLeftFade, weakRightFade](double offset, double maxScroll) {
                if (auto lf = weakLeftFade.get())
                {
                    lf.Visibility(offset > 3.0 ? Visibility::Visible : Visibility::Collapsed);
                }
                if (auto rf = weakRightFade.get())
                {
                    rf.Visibility((maxScroll > 3.0 && offset < maxScroll - 3.0) ? Visibility::Visible : Visibility::Collapsed);
                }
            };

            auto railDrag = std::make_shared<HorizontalDragScrollState>();
            auto itemBorders = std::make_shared<std::vector<winrt::weak_ref<Border>>>();
            itemBorders->reserve(static_cast<size_t>(micCount));

            for (int i = 0; i < micCount; ++i)
            {
                auto const& m = m_snapshot.audioMics[i];
                bool const selected = (i == activeMicIdx);
                std::wstring name = Utf8ToWideLocal(m.name);
                std::string const micId(m.globalId);

                Border item;
                item.Width(72.0);
                item.Height(36.0);
                item.Padding(Thickness{ 6.0, 0.0, 6.0, 0.0 });
                item.CornerRadius(LiquidGlass::UniformRadius(10.0));
                item.Background(Ui::Brush(selected ? m_palette.InkCapsuleFill : DeckSurfaceSolid(m_palette)));

                TextBlock tb;
                tb.Text(hstring(name.empty() ? L"麦克风" : name));
                tb.FontSize(12.0);
                tb.FontWeight(FontWeights::SemiBold());
                tb.Foreground(Ui::Brush(selected ? m_palette.InkCapsuleText : m_palette.Ink));
                tb.HorizontalAlignment(HorizontalAlignment::Center);
                tb.VerticalAlignment(VerticalAlignment::Center);
                tb.MaxLines(1);
                tb.TextTrimming(TextTrimming::CharacterEllipsis);
                tb.IsHitTestVisible(false);
                item.Child(tb);

                auto weakSv = winrt::make_weak(railScroll);
                BindHorizontalDragScrollItem(
                    item,
                    railScroll,
                    railDrag,
                    m_alive,
                    [this, micId]() {
                        EmitAudioCommand(TrayProtocol::AudioUiOp::SelectActiveMic, micId, "", 0, false);
                    },
                    [this, weakSv, syncFades](double offset) {
                        m_savedMicRailScrollX = offset;
                        if (auto sv = weakSv.get())
                        {
                            syncFades(offset, sv.ScrollableWidth());
                        }
                    });

                itemBorders->push_back(winrt::make_weak(item));
                railStack.Children().Append(item);
            }

            railScroll.Content(railStack);
            auto alive = m_alive;
            railScroll.SizeChanged([alive, itemBorders, syncFades](winrt::Windows::Foundation::IInspectable const& sender, SizeChangedEventArgs const& args) {
                if (!*alive) return;
                double const vpW = static_cast<double>(args.NewSize().Width);
                if (vpW > 40.0)
                {
                    double const itemW = std::max(56.0, (vpW - 24.0) / 4.0);
                    for (auto const& wb : *itemBorders)
                    {
                        if (auto b = wb.get())
                        {
                            b.Width(itemW);
                        }
                    }
                }
                if (auto sv = sender.try_as<ScrollViewer>())
                {
                    syncFades(sv.HorizontalOffset(), sv.ScrollableWidth());
                }
            });

            railScroll.ViewChanged([this, alive, syncFades](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                if (!*alive) return;
                if (auto sv = sender.try_as<ScrollViewer>())
                {
                    m_savedMicRailScrollX = sv.HorizontalOffset();
                    syncFades(sv.HorizontalOffset(), sv.ScrollableWidth());
                }
            });

            double const restoreX = m_savedMicRailScrollX;
            railScroll.Loaded([alive, restoreX, syncFades](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
                if (!*alive) return;
                if (auto sv = sender.try_as<ScrollViewer>())
                {
                    if (restoreX > 0.5)
                    {
                        sv.ChangeView(BoxDoubleRef(restoreX), nullptr, nullptr, true);
                    }
                    syncFades(sv.HorizontalOffset(), sv.ScrollableWidth());
                }
            });

            railWrap.Children().Append(railScroll);
            railWrap.Children().Append(leftFade);
            railWrap.Children().Append(rightFade);
            micSet.Children().Append(railWrap);
        }

        // 发送至（在线主机等宽多选胶囊）
        TextBlock sendHead;
        sendHead.Text(L"发送至");
        sendHead.FontSize(12.0);
        sendHead.FontWeight(FontWeights::SemiBold());
        sendHead.Foreground(Ui::Brush(m_palette.Titanium));
        sendHead.Margin(Thickness{ 2.0, 0.0, 0.0, 0.0 });
        micSet.Children().Append(sendHead);

        if (!visibleHosts.empty())
        {
            Grid sendRow;
            sendRow.ColumnSpacing(5.0);
            for (size_t i = 0; i < visibleHosts.size(); ++i)
            {
                AddCol(sendRow, GridUnitType::Star, 1.0);
                int const hi = visibleHosts[i];
                auto const& h = m_snapshot.audioHosts[hi];
                bool const on = h.receivesActiveMic;
                std::string const hostId(h.hostId);

                Border btn;
                btn.Height(36.0);
                btn.CornerRadius(LiquidGlass::UniformRadius(10.0));
                auto const bg = on ? m_palette.InkCapsuleFill : DeckSurfaceSolid(m_palette);
                auto const hoverBg = on ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
                auto const fg = on ? m_palette.InkCapsuleText : m_palette.Ink;
                btn.Background(Ui::Brush(bg));

                StackPanel inner;
                inner.Orientation(Orientation::Horizontal);
                inner.HorizontalAlignment(HorizontalAlignment::Center);
                inner.VerticalAlignment(VerticalAlignment::Center);
                inner.Spacing(5.0);
                inner.IsHitTestVisible(false);
                inner.Children().Append(MakeIcon(on ? kGlyphCheck : kGlyphPlus, 11.5, fg));

                TextBlock tb;
                tb.Text(hstring(HostDisplayShort(hi)));
                tb.FontSize(12.5);
                tb.FontWeight(FontWeights::SemiBold());
                tb.Foreground(Ui::Brush(fg));
                tb.VerticalAlignment(VerticalAlignment::Center);
                inner.Children().Append(tb);
                btn.Child(inner);

                BindSimpleHoverClick(btn, m_alive, bg, hoverBg, [this, hostId]() {
                    EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleMicReceiver, hostId, "", 0, false);
                });
                Grid::SetColumn(btn, static_cast<int>(i));
                sendRow.Children().Append(btn);
            }
            micSet.Children().Append(sendRow);
        }

        boxStack.Children().Append(micSet);
    }

    micBox.Child(boxStack);
    m_micHost.Children().Append(micBox);
}

// ============================================================================
// 共用实时输出读数（顶行「输出」+ 仅 AEC 活跃时显示翡翠胶囊；逐行有效音量）
// ============================================================================
void AudioMixerDeckControl::RebuildReadout()
{
    if (!m_readoutHost) return;
    m_readoutHost.Children().Clear();

    auto const visibleHosts = CollectVisibleHostIndices();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);

    StackPanel wrap;
    wrap.Orientation(Orientation::Vertical);
    wrap.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });

    Border divider;
    divider.Height(0.5);
    divider.Background(Ui::Brush(m_palette.Hairline));
    divider.Margin(Thickness{ 0.0, 0.0, 0.0, 9.0 });
    wrap.Children().Append(divider);

    Grid footHead;
    footHead.Margin(Thickness{ 3.0, 0.0, 3.0, 5.0 });
    AddCol(footHead, GridUnitType::Star, 1.0);
    AddCol(footHead, GridUnitType::Auto, 0.0);

    TextBlock outTitle;
    outTitle.Text(L"输出");
    outTitle.FontSize(12.0);
    outTitle.FontWeight(FontWeights::SemiBold());
    outTitle.Foreground(Ui::Brush(m_palette.Titanium));
    outTitle.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(outTitle, 0);
    footHead.Children().Append(outTitle);

    if (m_snapshot.aecCurrentlyActive)
    {
        Border aecPill;
        aecPill.CornerRadius(LiquidGlass::UniformRadius(10.0));
        aecPill.Padding(Thickness{ 8.0, 2.0, 8.0, 2.0 });
        aecPill.Background(Ui::Brush(m_palette.JadeWash));

        StackPanel aecRow;
        aecRow.Orientation(Orientation::Horizontal);
        aecRow.Spacing(4.0);
        aecRow.VerticalAlignment(VerticalAlignment::Center);
        aecRow.Children().Append(MakeIcon(kGlyphWave, 11.0, m_palette.JadeText));

        TextBlock aecTb;
        aecTb.Text(L"AEC");
        aecTb.FontSize(12.0);
        aecTb.FontWeight(FontWeights::SemiBold());
        aecTb.Foreground(Ui::Brush(m_palette.JadeText));
        aecRow.Children().Append(aecTb);
        aecPill.Child(aecRow);

        Grid::SetColumn(aecPill, 1);
        footHead.Children().Append(aecPill);
    }
    wrap.Children().Append(footHead);

    StackPanel rowsStack;
    rowsStack.Orientation(Orientation::Vertical);
    rowsStack.Spacing(2.0);
    rowsStack.Padding(Thickness{ 3.0, 0.0, 3.0, 0.0 });

    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    int routedCount = 0;

    for (int oi = 0; oi < outCount; ++oi)
    {
        auto const& o = m_snapshot.audioOutputs[oi];
        uint32_t const mask = o.routedHostsMask & onlineMask;
        if (mask == 0u) continue;
        ++routedCount;

        bool const live = IsOutputLive(oi, visibleHosts);
        std::wstring outName = Utf8ToWideLocal(o.name);

        Grid row;
        row.MinHeight(22.0);
        row.ColumnSpacing(8.0);
        AddCol(row, GridUnitType::Star, 1.0);
        AddCol(row, GridUnitType::Auto, 0.0);

        StackPanel leftSide;
        leftSide.Orientation(Orientation::Horizontal);
        leftSide.Spacing(6.0);
        leftSide.VerticalAlignment(VerticalAlignment::Center);
        if (live)
        {
            leftSide.Children().Append(MakeDot(5.5, m_palette.Jade));
        }

        TextBlock nameTb;
        nameTb.Text(hstring(outName.empty() ? L"扬声器" : outName));
        nameTb.FontSize(12.5);
        nameTb.Foreground(Ui::Brush(m_palette.Ink));
        nameTb.MaxLines(1);
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        leftSide.Children().Append(nameTb);
        Grid::SetColumn(leftSide, 0);
        row.Children().Append(leftSide);

        StackPanel rightSide;
        rightSide.Orientation(Orientation::Horizontal);
        rightSide.HorizontalAlignment(HorizontalAlignment::Right);
        rightSide.VerticalAlignment(VerticalAlignment::Center);
        rightSide.Spacing(8.0);

        for (int hi : visibleHosts)
        {
            if ((mask & (1u << static_cast<uint32_t>(hi))) == 0u) continue;
            auto const& h = m_snapshot.audioHosts[hi];
            int const eff = EffectiveVolume(oi, hi);
            bool const anyMuted = h.muted || o.muted || o.suspendedByDisconnect || !o.online;

            StackPanel sigItem;
            sigItem.Orientation(Orientation::Horizontal);
            sigItem.Spacing(3.0);

            TextBlock hostTb;
            hostTb.Text(hstring(HostDisplayShort(hi)));
            hostTb.FontSize(12.5);
            hostTb.Foreground(Ui::Brush(eff > 0 ? m_palette.Titanium : DeckMutedText(m_palette)));
            sigItem.Children().Append(hostTb);

            TextBlock valTb;
            valTb.FontSize(12.5);
            LiquidGlass::SetTabularDigits(valTb);
            if (eff > 0)
            {
                valTb.Text(hstring(std::to_wstring(eff) + L"%"));
                valTb.FontWeight(FontWeights::Bold());
                valTb.Foreground(Ui::Brush(m_palette.JadeText));
            }
            else
            {
                valTb.Text(anyMuted ? L"静音" : L"0%");
                valTb.FontWeight(FontWeights::Normal());
                valTb.Foreground(Ui::Brush(DeckMutedText(m_palette)));
            }
            sigItem.Children().Append(valTb);
            rightSide.Children().Append(sigItem);
        }

        Grid::SetColumn(rightSide, 1);
        row.Children().Append(rightSide);
        rowsStack.Children().Append(row);
    }

    if (routedCount == 0)
    {
        TextBlock emptyTb;
        emptyTb.Text(L"无输出");
        emptyTb.FontSize(12.5);
        emptyTb.Foreground(Ui::Brush(DeckMutedText(m_palette)));
        emptyTb.MinHeight(22.0);
        rowsStack.Children().Append(emptyTb);
    }

    wrap.Children().Append(rowsStack);
    m_readoutHost.Children().Append(wrap);
}
