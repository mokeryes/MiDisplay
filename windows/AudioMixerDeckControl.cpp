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
    constexpr double kPi = 3.14159265358979323846;
    constexpr ULONGLONG kDragPreviewThrottleMs = 33ULL;

    // Segoe Fluent Icons 字形（严禁 Emoji）
    constexpr wchar_t const* kGlyphMic = L"\uE720";
    constexpr wchar_t const* kGlyphMicOff = L"\uF781";
    constexpr wchar_t const* kGlyphSpeaker = L"\uE767";
    constexpr wchar_t const* kGlyphMute = L"\uE74F";
    constexpr wchar_t const* kGlyphVol1 = L"\uE993";
    constexpr wchar_t const* kGlyphVol2 = L"\uE994";
    constexpr wchar_t const* kGlyphVol3 = L"\uE995";
    constexpr wchar_t const* kGlyphHeadphone = L"\uE7F6";
    constexpr wchar_t const* kGlyphDisplay = L"\uE7F4";
    constexpr wchar_t const* kGlyphLaptop = L"\uE770";
    constexpr wchar_t const* kGlyphBoxSpeaker = L"\uE7F5";
    constexpr wchar_t const* kGlyphPlus = L"\uE710";
    constexpr wchar_t const* kGlyphMinus = L"\uE738";
    constexpr wchar_t const* kGlyphCheck = L"\uE73E";
    constexpr wchar_t const* kGlyphChevronLeft = L"\uE76B";
    constexpr wchar_t const* kGlyphChevronRight = L"\uE76C";
    constexpr wchar_t const* kGlyphChevronDown = L"\uE70D";
    constexpr wchar_t const* kGlyphChevronUp = L"\uE70E";
    constexpr wchar_t const* kGlyphSwitch = L"\uE8AB";
    constexpr wchar_t const* kGlyphTapeMode = L"\uE958";
    constexpr wchar_t const* kGlyphMatrixMode = L"\uF0E2";
    constexpr wchar_t const* kGlyphDialMode = L"\uE9E9";
    constexpr wchar_t const* kGlyphPowerOff = L"\uE7E8";
    constexpr wchar_t const* kGlyphWave = L"\uE995";

    bool ContainsAsciiCaseInsensitive(char const* haystack, char const* needle) noexcept
    {
        if (haystack == nullptr || needle == nullptr || needle[0] == '\0') return false;
        size_t const nLen = std::strlen(needle);
        for (size_t i = 0; haystack[i] != '\0'; ++i)
        {
            size_t j = 0;
            while (j < nLen && haystack[i + j] != '\0')
            {
                unsigned char a = static_cast<unsigned char>(haystack[i + j]);
                unsigned char b = static_cast<unsigned char>(needle[j]);
                if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
                if (a != b) break;
                ++j;
            }
            if (j == nLen) return true;
        }
        return false;
    }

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

    void SetTooltipAndName(FrameworkElement const& el, std::wstring const& tip)
    {
        if (!el || tip.empty()) return;
        hstring const hs(tip);
        Automation::AutomationProperties::SetName(el, hs);
        ToolTipService::SetToolTip(el, winrt::box_value(hs));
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
        dot.HorizontalAlignment(HorizontalAlignment::Center);
        dot.IsHitTestVisible(false);
        return dot;
    }

    struct WeakDesktopSilhouette
    {
        winrt::weak_ref<Border> root;
        winrt::weak_ref<Border> macMenuBar;
        winrt::weak_ref<Border> macDockBar;
        winrt::weak_ref<Border> winTaskBar;

        static WeakDesktopSilhouette From(LiquidGlass::DesktopSilhouetteElements const& el)
        {
            WeakDesktopSilhouette w{};
            if (el.root) w.root = winrt::make_weak(el.root);
            if (el.macMenuBar) w.macMenuBar = winrt::make_weak(el.macMenuBar);
            if (el.macDockBar) w.macDockBar = winrt::make_weak(el.macDockBar);
            if (el.winTaskBar) w.winTaskBar = winrt::make_weak(el.winTaskBar);
            return w;
        }

        void Update(double widthDip, bool isMac, winrt::Windows::UI::Color const& tint) const
        {
            LiquidGlass::DesktopSilhouetteElements el{};
            el.root = root.get();
            el.macMenuBar = macMenuBar.get();
            el.macDockBar = macDockBar.get();
            el.winTaskBar = winTaskBar.get();
            if (el.root)
            {
                LiquidGlass::UpdateDesktopSilhouette(el, widthDip, isMac, tint);
            }
        }
    };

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
        std::function<void()> onClick,
        std::function<bool()> isEnabled = nullptr)
    {
        auto pressed = std::make_shared<bool>(false);
        auto hovered = std::make_shared<bool>(false);
        auto weakTarget = winrt::make_weak(target);

        target.PointerEntered([alive, hovered, weakTarget, hoverBg, isEnabled](auto const&, auto const&) {
            if (!*alive) return;
            if (isEnabled && !isEnabled()) return;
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

        target.PointerPressed([alive, pressed, weakTarget, isEnabled](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            if (isEnabled && !isEnabled()) return;
            auto strong = weakTarget.get();
            if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
            *pressed = true;
            strong.CapturePointer(args.Pointer());
            args.Handled(true);
        });

        target.PointerReleased([alive, pressed, hovered, weakTarget, normalBg, hoverBg, onClick, isEnabled](
                                   auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !*pressed) return;
            *pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool const enabled = !isEnabled || isEnabled();
            bool const inside = LiquidGlass::Detail::IsPointerInside(args, strong);
            strong.Background(Ui::Brush((enabled && *hovered && inside) ? hoverBg : normalBg));
            args.Handled(true);
            if (enabled && inside && onClick)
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

    winrt::Windows::Foundation::IReference<double> BoxDoubleRef(double value)
    {
        return winrt::box_value(value).as<winrt::Windows::Foundation::IReference<double>>();
    }

    // 共享水平按住拖动滚动状态（用于监听转盘顶部 Dock）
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
    StopAllDragTimers();
    if (m_reelTimer)
    {
        m_reelTimer.Stop();
        m_reelTimer = nullptr;
    }
    if (m_pulseTimer)
    {
        m_pulseTimer.Stop();
        m_pulseTimer = nullptr;
    }
    m_collapsedMasterSlider = {};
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

wchar_t const* AudioMixerDeckControl::VolumeLevelGlyph(int volume, bool muted) noexcept
{
    if (muted || volume <= 0) return kGlyphMute;
    if (volume < 34) return kGlyphVol1;
    if (volume < 67) return kGlyphVol2;
    return kGlyphVol3;
}

void AudioMixerDeckControl::RegisterDragTimer(DispatcherQueueTimer const& timer)
{
    if (!timer) return;
    // 清理已经停止的历史引用，防止增长
    m_dragTimers.erase(
        std::remove_if(m_dragTimers.begin(), m_dragTimers.end(), [](DispatcherQueueTimer const& t) {
            return !t || !t.IsRunning();
        }),
        m_dragTimers.end());
    m_dragTimers.push_back(timer);
}

void AudioMixerDeckControl::StopAllDragTimers()
{
    for (auto& timer : m_dragTimers)
    {
        if (timer)
        {
            timer.Stop();
            timer = nullptr;
        }
    }
    m_dragTimers.clear();
}

void AudioMixerDeckControl::NotifyLayoutChanged()
{
    if (OnLayoutChanged)
    {
        OnLayoutChanged();
    }
}

void AudioMixerDeckControl::ToggleRouterExpanded()
{
    m_routerExpanded = !m_routerExpanded;
    m_tapeFlipped = false;
    m_tapePickOutputId.clear();
    if (m_sendScalar)
    {
        m_sendScalar(TrayProtocol::Command::SetAudioRouterExpanded, m_routerExpanded ? 1 : 0);
    }
    RebuildAll(true);
    NotifyLayoutChanged();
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
    ++m_dragEpoch;
    m_anyTileDragging = false;
    m_pendingUpdateAfterDrag = false;
    StopAllDragTimers();
    if (m_reelTimer)
    {
        m_reelTimer.Stop();
        m_reelTimer = nullptr;
    }
    if (m_pulseTimer)
    {
        m_pulseTimer.Stop();
        m_pulseTimer = nullptr;
    }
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
    if (!visible)
    {
        ++m_dragEpoch;
        m_anyTileDragging = false;
        StopAllDragTimers();
        if (m_pendingUpdateAfterDrag)
        {
            m_pendingUpdateAfterDrag = false;
            RebuildAll(false);
        }
    }
    UpdateCassetteTimerState();
    UpdatePulseTimerState();
}

void AudioMixerDeckControl::Update(TrayProtocol::Snapshot const& snap)
{
    bool const firstSnap = !m_hasSnapshot;
    m_snapshot = snap;
    m_hasSnapshot = true;

    if (firstSnap || snap.audioRouterExpanded != m_lastSnapRouterExpanded)
    {
        m_lastSnapRouterExpanded = snap.audioRouterExpanded;
        m_routerExpanded = snap.audioRouterExpanded;
    }
    if (firstSnap || snap.audioMicExpanded != m_lastSnapMicExpanded)
    {
        m_lastSnapMicExpanded = snap.audioMicExpanded;
        m_micExpanded = snap.audioMicExpanded;
    }
    if (m_viewMode != snap.audioViewMode)
    {
        m_viewMode = snap.audioViewMode;
        m_tapeFlipped = false;
        m_tapePickOutputId.clear();
    }
    if (snap.audioFocusedOutputId[0] != '\0')
    {
        m_localFocusedOutputId = snap.audioFocusedOutputId;
    }

    if (m_anyTileDragging)
    {
        m_pendingUpdateAfterDrag = true;
        // P0 拖拽即时反馈：不重建正在拖拽的滑块/旋钮以保指针捕获不断，但立即轻量刷新底部实时输出读数
        if (m_routerExpanded)
        {
            RebuildReadout();
        }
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

bool AudioMixerDeckControl::IsHostMac(int hostIdx) const noexcept
{
    if (hostIdx < 0 || hostIdx >= TrayProtocol::MaxAudioHosts) return false;
    auto const& h = m_snapshot.audioHosts[hostIdx];
    if (ContainsAsciiCaseInsensitive(h.osLabel, "mac") || ContainsAsciiCaseInsensitive(h.osLabel, "darwin"))
    {
        return true;
    }
    if (ContainsAsciiCaseInsensitive(h.osLabel, "win"))
    {
        return false;
    }
    return ContainsAsciiCaseInsensitive(h.shortName, "mac") || ContainsAsciiCaseInsensitive(h.name, "mac");
}

bool AudioMixerDeckControl::IsHostIdMac(std::string const& hostId) const noexcept
{
    int const hc = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
    for (int i = 0; i < hc; ++i)
    {
        if (hostId == m_snapshot.audioHosts[i].hostId)
        {
            return IsHostMac(i);
        }
    }
    return false;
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

std::wstring AudioMixerDeckControl::ResolveHostTitleById(
    std::string const& hostId,
    char const* fallbackShort) const
{
    int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
    for (int i = 0; i < hostCount; ++i)
    {
        if (hostId == m_snapshot.audioHosts[i].hostId)
        {
            return HostDisplayFull(i);
        }
    }
    std::wstring fb = Utf8ToWideLocal(fallbackShort);
    return fb.empty() ? L"本机" : fb;
}

std::vector<AudioMixerDeckControl::HostOutputGroup> AudioMixerDeckControl::CollectGroupedOutputs() const
{
    std::vector<HostOutputGroup> groups;
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);

    for (int i = 0; i < outCount; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        std::string hid(o.hostId);
        if (groups.empty() || groups.back().hostId != hid)
        {
            HostOutputGroup g{};
            g.hostId = hid;
            g.hostTitle = ResolveHostTitleById(hid, o.hostShortName);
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

std::vector<AudioMixerDeckControl::HostMicGroup> AudioMixerDeckControl::CollectGroupedMics() const
{
    std::vector<HostMicGroup> groups;
    int const micCount = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);

    for (int i = 0; i < micCount; ++i)
    {
        auto const& m = m_snapshot.audioMics[i];
        std::string hid(m.hostId);
        if (groups.empty() || groups.back().hostId != hid)
        {
            HostMicGroup g{};
            g.hostId = hid;
            g.hostTitle = ResolveHostTitleById(hid, m.hostShortName);
            g.micIndices.push_back(i);
            groups.push_back(std::move(g));
        }
        else
        {
            groups.back().micIndices.push_back(i);
        }
    }
    return groups;
}

AudioMixerDeckControl::MasterOutputInfo AudioMixerDeckControl::ComputeMasterOutputInfo() const
{
    MasterOutputInfo info{};
    auto const visibleHosts = CollectVisibleHostIndices();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);

    std::vector<int> routedOnline;
    routedOnline.reserve(static_cast<size_t>(outCount));
    for (int i = 0; i < outCount; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        if (o.online && !o.suspendedByDisconnect && (o.routedHostsMask & onlineMask) != 0u)
        {
            routedOnline.push_back(i);
        }
    }

    if (!routedOnline.empty())
    {
        info.hasTarget = true;
        info.isInactive = false;

        int unmutedSum = 0;
        int unmutedCnt = 0;
        int allSum = 0;
        for (int oi : routedOnline)
        {
            auto const& o = m_snapshot.audioOutputs[oi];
            int const v = std::clamp(o.volume, 0, 100);
            allSum += v;
            if (!o.muted)
            {
                unmutedSum += v;
                ++unmutedCnt;
            }
        }

        if (unmutedCnt > 0)
        {
            info.muted = false;
            info.volume = static_cast<int>(std::lround(static_cast<double>(unmutedSum) / static_cast<double>(unmutedCnt)));
        }
        else
        {
            info.muted = true;
            info.volume = static_cast<int>(std::lround(static_cast<double>(allSum) / static_cast<double>(routedOnline.size())));
        }

        if (routedOnline.size() == 1u)
        {
            std::wstring n = Utf8ToWideLocal(m_snapshot.audioOutputs[routedOnline[0]].name);
            info.targetName = n.empty() ? L"活跃输出" : n;
        }
        else
        {
            info.targetName = std::to_wstring(routedOnline.size()) + L" 台活跃输出";
        }
        return info;
    }

    // 无活跃路由输出：回退焦点输出或本机默认系统输出（视觉柔化但仍可调）
    info.isInactive = true;
    int fallbackIdx = ResolveFocusedOutputIndex();
    if (fallbackIdx >= 0 && fallbackIdx < outCount)
    {
        auto const& fo = m_snapshot.audioOutputs[fallbackIdx];
        if (!fo.online || fo.suspendedByDisconnect)
        {
            fallbackIdx = -1;
        }
    }
    if (fallbackIdx < 0)
    {
        for (int i = 0; i < outCount; ++i)
        {
            auto const& o = m_snapshot.audioOutputs[i];
            if (o.online && !o.suspendedByDisconnect && o.isDefaultSystemOutput)
            {
                fallbackIdx = i;
                break;
            }
        }
    }
    if (fallbackIdx < 0)
    {
        for (int i = 0; i < outCount; ++i)
        {
            auto const& o = m_snapshot.audioOutputs[i];
            if (o.online && !o.suspendedByDisconnect)
            {
                fallbackIdx = i;
                break;
            }
        }
    }
    if (fallbackIdx < 0 && outCount > 0)
    {
        fallbackIdx = 0;
    }

    if (fallbackIdx >= 0)
    {
        auto const& o = m_snapshot.audioOutputs[fallbackIdx];
        info.hasTarget = true;
        info.volume = std::clamp(o.volume, 0, 100);
        info.muted = o.muted || o.suspendedByDisconnect || !o.online;
        std::wstring n = Utf8ToWideLocal(o.name);
        info.targetName = n.empty() ? L"默认输出" : n;
    }
    else
    {
        info.hasTarget = false;
        info.volume = 0;
        info.muted = true;
        info.targetName = L"无可用输出设备";
    }
    return info;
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
    sig += m_routerExpanded ? "R1|" : "R0|";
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
        sig += h.name;
        sig += ",";
        sig += h.shortName;
        sig += ",";
        sig += h.osLabel;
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
        sig += o.isDefaultSystemOutput ? "d" : "-";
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
        sig += m.hostId;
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
        UpdatePulseTimerState();
        return;
    }
    m_lastRenderSig = sig;

    m_leftReelTransform = nullptr;
    m_rightReelTransform = nullptr;
    m_pulsingDots.clear();

    if (m_headerHost)
    {
        m_headerHost.Margin(Thickness{ 2.0, 0.0, 2.0, m_routerExpanded ? 10.0 : 8.0 });
    }

    RebuildHeader();

    if (!m_routerExpanded)
    {
        RebuildCollapsedView();
        if (m_micHost)
        {
            m_micHost.Children().Clear();
            m_micHost.Visibility(Visibility::Collapsed);
        }
        if (m_readoutHost)
        {
            m_readoutHost.Children().Clear();
            m_readoutHost.Visibility(Visibility::Collapsed);
        }
    }
    else
    {
        m_collapsedMasterSlider = {};
        if (m_micHost) m_micHost.Visibility(Visibility::Visible);
        if (m_readoutHost) m_readoutHost.Visibility(Visibility::Visible);
        RebuildInstrument();
        RebuildMicBox();
        RebuildReadout();
    }

    UpdateCassetteTimerState();
    UpdatePulseTimerState();
}

void AudioMixerDeckControl::UpdateCassetteTimerState()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    bool const shouldSpin =
        m_panelVisible &&
        m_routerExpanded &&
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
                if (!m_leftReelTransform || !m_rightReelTransform || !m_panelVisible || !m_routerExpanded)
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

void AudioMixerDeckControl::UpdatePulseTimerState()
{
    bool const shouldPulse =
        m_panelVisible &&
        !m_routerExpanded &&
        !m_pulsingDots.empty() &&
        AnimationsEnabled();

    if (!shouldPulse)
    {
        if (m_pulseTimer && m_pulseTimer.IsRunning())
        {
            m_pulseTimer.Stop();
        }
        for (auto const& wd : m_pulsingDots)
        {
            if (auto dot = wd.get())
            {
                dot.Opacity(1.0);
            }
        }
        return;
    }

    if (!m_pulseTimer)
    {
        if (auto dq = DispatcherQueue::GetForCurrentThread())
        {
            m_pulseTimer = dq.CreateTimer();
            m_pulseTimer.Interval(std::chrono::milliseconds(60));
            m_pulseTimer.IsRepeating(true);
            auto alive = m_alive;
            m_pulseTimer.Tick([this, alive](auto const&, auto const&) {
                if (!*alive) return;
                if (!m_panelVisible || m_routerExpanded || m_pulsingDots.empty())
                {
                    if (m_pulseTimer) m_pulseTimer.Stop();
                    return;
                }
                m_pulsePhase += 0.18;
                if (m_pulsePhase > 2.0 * kPi) m_pulsePhase -= 2.0 * kPi;
                double const opacity = 0.42 + 0.58 * (0.5 + 0.5 * std::sin(m_pulsePhase));
                bool anyLive = false;
                for (auto const& wd : m_pulsingDots)
                {
                    if (auto dot = wd.get())
                    {
                        dot.Opacity(opacity);
                        anyLive = true;
                    }
                }
                if (!anyLive && m_pulseTimer)
                {
                    m_pulseTimer.Stop();
                }
            });
        }
    }

    if (m_pulseTimer && !m_pulseTimer.IsRunning())
    {
        m_pulseTimer.Start();
    }
}

// ============================================================================
// 卡片顶栏：左（图标 + "音频" + 折叠/展开箭头）；右（展开态纯图标视图钮 / 折叠态精简 AEC 胶囊）
// ============================================================================
void AudioMixerDeckControl::RebuildHeader()
{
    if (!m_headerHost) return;
    m_headerHost.Children().Clear();
    m_headerHost.ColumnDefinitions().Clear();

    AddCol(m_headerHost, GridUnitType::Star, 1.0);
    AddCol(m_headerHost, GridUnitType::Auto, 0.0);

    // 左侧可点击标题胶囊（点击展开/折叠音频路由）
    Border toggleHead;
    toggleHead.CornerRadius(LiquidGlass::UniformRadius(10.0));
    toggleHead.Padding(Thickness{ 4.0, 2.0, 8.0, 2.0 });
    toggleHead.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    toggleHead.HorizontalAlignment(HorizontalAlignment::Left);
    toggleHead.VerticalAlignment(VerticalAlignment::Center);
    SetTooltipAndName(toggleHead, m_routerExpanded ? L"折叠音频路由" : L"展开音频路由");

    StackPanel leftRow;
    leftRow.Orientation(Orientation::Horizontal);
    leftRow.Spacing(6.0);
    leftRow.VerticalAlignment(VerticalAlignment::Center);
    leftRow.IsHitTestVisible(false);

    leftRow.Children().Append(MakeIcon(kGlyphDialMode, 14.0, m_palette.Ink));

    TextBlock title;
    title.Text(L"音频");
    title.FontSize(14.0);
    title.FontWeight(FontWeights::SemiBold());
    title.Foreground(Ui::Brush(m_palette.Ink));
    title.VerticalAlignment(VerticalAlignment::Center);
    leftRow.Children().Append(title);

    leftRow.Children().Append(MakeIcon(
        m_routerExpanded ? kGlyphChevronUp : kGlyphChevronDown,
        11.0,
        m_palette.Titanium));

    toggleHead.Child(leftRow);

    BindSimpleHoverClick(
        toggleHead,
        m_alive,
        Ui::Rgba(0, 0, 0, 0),
        DeckTileHover(m_palette),
        [this]() {
            ToggleRouterExpanded();
        });

    Grid::SetColumn(toggleHead, 0);
    m_headerHost.Children().Append(toggleHead);

    // 右侧：展开态显示纯图标视图模式按钮；折叠态若 AEC 激活显示精简 AEC 翡翠胶囊
    if (m_routerExpanded)
    {
        Border modeChip;
        modeChip.Height(26.0);
        modeChip.CornerRadius(LiquidGlass::UniformRadius(13.0));
        modeChip.Padding(Thickness{ 9.0, 0.0, 8.0, 0.0 });
        modeChip.Background(Ui::Brush(DeckTile(m_palette)));
        modeChip.VerticalAlignment(VerticalAlignment::Center);
        SetTooltipAndName(
            modeChip,
            std::wstring(L"当前视图：") + ViewModeName(m_viewMode) + L" · 点击前往设置切换");

        StackPanel chipRow;
        chipRow.Orientation(Orientation::Horizontal);
        chipRow.Spacing(4.0);
        chipRow.VerticalAlignment(VerticalAlignment::Center);
        chipRow.IsHitTestVisible(false);

        chipRow.Children().Append(MakeIcon(ViewModeGlyph(m_viewMode), 13.0, m_palette.Ink));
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
    else if (m_snapshot.aecCurrentlyActive)
    {
        Border aecPill;
        aecPill.CornerRadius(LiquidGlass::UniformRadius(10.0));
        aecPill.Padding(Thickness{ 8.0, 2.0, 8.0, 2.0 });
        aecPill.Background(Ui::Brush(m_palette.JadeWash));
        aecPill.VerticalAlignment(VerticalAlignment::Center);
        SetTooltipAndName(aecPill, L"自动回声消除运行中");

        StackPanel aecRow;
        aecRow.Orientation(Orientation::Horizontal);
        aecRow.Spacing(4.0);
        aecRow.VerticalAlignment(VerticalAlignment::Center);
        aecRow.IsHitTestVisible(false);
        aecRow.Children().Append(MakeIcon(kGlyphWave, 11.5, m_palette.JadeText));

        TextBlock aecTb;
        aecTb.Text(L"AEC");
        aecTb.FontSize(12.0);
        aecTb.FontWeight(FontWeights::SemiBold());
        aecTb.Foreground(Ui::Brush(m_palette.JadeText));
        aecRow.Children().Append(aecTb);
        aecPill.Child(aecRow);

        Grid::SetColumn(aecPill, 1);
        m_headerHost.Children().Append(aecPill);
    }
}

// ============================================================================
// 折叠态主体：1. 经典水平主音量条（PrecisionSlider）  2. 麦/喇叭设备状态点阵脉冲栏
// ============================================================================
void AudioMixerDeckControl::RebuildCollapsedView()
{
    if (!m_instrumentHost) return;
    m_instrumentHost.Children().Clear();

    auto const visibleHosts = CollectVisibleHostIndices();
    uint32_t const onlineMask = ComputeVisibleHostMask(visibleHosts);
    MasterOutputInfo const info = ComputeMasterOutputInfo();

    StackPanel stack;
    stack.Orientation(Orientation::Vertical);
    stack.Spacing(9.0);

    // 1. 经典水平音量条：左 28x28 圆形静音钮 | 中 PrecisionSlider | 右等宽数值
    Grid volRow;
    volRow.ColumnSpacing(8.0);
    volRow.VerticalAlignment(VerticalAlignment::Center);
    AddCol(volRow, GridUnitType::Auto, 0.0);
    AddCol(volRow, GridUnitType::Star, 1.0);
    AddCol(volRow, GridUnitType::Auto, 0.0);

    Border muteBtn;
    muteBtn.Width(28.0);
    muteBtn.Height(28.0);
    muteBtn.CornerRadius(LiquidGlass::UniformRadius(14.0));
    muteBtn.Background(Ui::Brush(DeckTile(m_palette)));
    muteBtn.VerticalAlignment(VerticalAlignment::Center);
    SetTooltipAndName(muteBtn, (info.muted ? L"取消静音 · " : L"静音 · ") + info.targetName);

    auto const muteFg = (info.hasTarget && !info.muted)
        ? (info.isInactive ? m_palette.Titanium : m_palette.Ink)
        : DeckMutedText(m_palette);
    FontIcon muteIcon = MakeIcon(VolumeLevelGlyph(info.volume, info.muted), 13.0, muteFg);
    muteBtn.Child(muteIcon);

    bool const hasTarget = info.hasTarget;
    BindSimpleHoverClick(
        muteBtn,
        m_alive,
        DeckTile(m_palette),
        DeckTileHover(m_palette),
        [this]() {
            EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleMasterOutputMute, "", "", 0, false);
        },
        [hasTarget]() { return hasTarget; });
    Grid::SetColumn(muteBtn, 0);
    volRow.Children().Append(muteBtn);

    TextBlock pctTb;
    pctTb.MinWidth(38.0);
    pctTb.TextAlignment(TextAlignment::Right);
    pctTb.Text(info.hasTarget ? hstring(std::to_wstring(info.volume) + L"%") : L"—");
    pctTb.FontSize(12.5);
    pctTb.FontWeight(FontWeights::SemiBold());
    pctTb.Foreground(Ui::Brush(
        (!info.hasTarget || info.muted)
            ? DeckMutedText(m_palette)
            : (info.isInactive ? m_palette.Titanium : m_palette.Ink)));
    pctTb.TextDecorations((info.hasTarget && info.muted) ? TextDecorations::Strikethrough : TextDecorations::None);
    pctTb.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(pctTb);
    SetTooltipAndName(
        pctTb,
        info.targetName + L" · " + (info.muted ? L"已静音" : (std::to_wstring(info.volume) + L"%")));

    // 复用 LiquidGlass::PrecisionSlider（音频路由内彻底禁用滚轮调音，不吞事件、不抖动）
    m_collapsedMasterSlider = LiquidGlass::PrecisionSlider(m_palette, 0.0, 100.0);
    m_collapsedMasterSlider.SetWheelEnabled(false);
    m_collapsedMasterSlider.SetEnabled(info.hasTarget);
    m_collapsedMasterSlider.SetValue(static_cast<double>(info.volume));
    if (info.isInactive && info.hasTarget)
    {
        m_collapsedMasterSlider.Root().Opacity(0.72);
    }
    SetTooltipAndName(m_collapsedMasterSlider.Root(), info.targetName + L" · 拖动调节音量");

    struct MasterDragState
    {
        bool dragging{ false };
        int currentVol{ 0 };
        int lastSentVol{ -1 };
        ULONGLONG lastSendTick{ 0 };
        bool trailingPending{ false };
        DispatcherQueueTimer trailingTimer{ nullptr };
    };
    auto mst = std::make_shared<MasterDragState>();
    mst->currentVol = info.volume;

    auto weakPct = winrt::make_weak(pctTb);
    auto weakMuteIcon = winrt::make_weak(muteIcon);
    auto alive = m_alive;
    uint64_t const dragEpoch = m_dragEpoch;
    UiPalette const paletteCopy = m_palette;

    m_collapsedMasterSlider.OnEditingChanged([this, alive, mst, dragEpoch](bool editing) {
        if (!*alive || m_dragEpoch != dragEpoch) return;
        if (editing)
        {
            if (mst->trailingTimer)
            {
                mst->trailingTimer.Stop();
                mst->trailingTimer = nullptr;
            }
            mst->dragging = true;
            mst->lastSentVol = -1;
            mst->lastSendTick = 0;
            mst->trailingPending = false;
            m_anyTileDragging = true;
            EmitAudioCommand(TrayProtocol::AudioUiOp::BeginMasterOutputDrag, "", "", 0, false);
        }
        else
        {
            if (!mst->dragging) return;
            mst->dragging = false;
            mst->trailingPending = false;
            if (mst->trailingTimer)
            {
                mst->trailingTimer.Stop();
                mst->trailingTimer = nullptr;
            }
            m_anyTileDragging = false;
            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMasterOutputVolume, "", "", mst->currentVol, false);
            if (m_pendingUpdateAfterDrag)
            {
                m_pendingUpdateAfterDrag = false;
                RebuildAll(false);
            }
        }
    });

    m_collapsedMasterSlider.OnValueChanged([this, alive, mst, weakPct, weakMuteIcon, paletteCopy](double val) {
        if (!*alive) return;
        if (!mst->dragging)
        {
            m_collapsedMasterSlider.SetValue(static_cast<double>(mst->currentVol));
            return;
        }
        int const nextVol = std::clamp(static_cast<int>(std::lround(val)), 0, 100);
        mst->currentVol = nextVol;

        if (auto pt = weakPct.get())
        {
            pt.Text(hstring(std::to_wstring(nextVol) + L"%"));
            pt.TextDecorations(TextDecorations::None);
            pt.Foreground(Ui::Brush(paletteCopy.Ink));
        }
        if (auto mi = weakMuteIcon.get())
        {
            mi.Glyph(hstring(VolumeLevelGlyph(nextVol, false)));
            mi.Foreground(Ui::Brush(paletteCopy.Ink));
        }

        ULONGLONG const now = ::GetTickCount64();
        if (nextVol != mst->lastSentVol && (mst->lastSendTick == 0ULL || (now - mst->lastSendTick) >= kDragPreviewThrottleMs))
        {
            mst->lastSendTick = now;
            mst->lastSentVol = nextVol;
            mst->trailingPending = false;
            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMasterOutputVolume, "", "", nextVol, true);
        }
        else if (nextVol != mst->lastSentVol)
        {
            mst->trailingPending = true;
            if (!mst->trailingTimer)
            {
                if (auto dq = DispatcherQueue::GetForCurrentThread())
                {
                    mst->trailingTimer = dq.CreateTimer();
                    mst->trailingTimer.Interval(std::chrono::milliseconds(kDragPreviewThrottleMs));
                    mst->trailingTimer.IsRepeating(false);
                    std::weak_ptr<MasterDragState> weakMst = mst;
                    mst->trailingTimer.Tick([this, alive, weakMst](auto const&, auto const&) {
                        auto s = weakMst.lock();
                        if (!s || !*alive || !s->dragging || !s->trailingPending) return;
                        s->trailingPending = false;
                        if (s->currentVol != s->lastSentVol)
                        {
                            s->lastSendTick = ::GetTickCount64();
                            s->lastSentVol = s->currentVol;
                            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMasterOutputVolume, "", "", s->currentVol, true);
                        }
                    });
                    RegisterDragTimer(mst->trailingTimer);
                }
            }
            if (mst->trailingTimer && !mst->trailingTimer.IsRunning())
            {
                mst->trailingTimer.Start();
            }
        }
    });

    Grid::SetColumn(m_collapsedMasterSlider.Root(), 1);
    volRow.Children().Append(m_collapsedMasterSlider.Root());

    Grid::SetColumn(pctTb, 2);
    volRow.Children().Append(pctTb);
    stack.Children().Append(volRow);

    // 2. 设备状态点阵栏：并排展示小麦克风 Logo + N 枚圆点 与 小喇叭 Logo + M 枚圆点
    bool anyHostReceivesMic = false;
    std::wstring micReceiversSummary;
    for (int hi : visibleHosts)
    {
        if (m_snapshot.audioHosts[hi].receivesActiveMic)
        {
            anyHostReceivesMic = true;
            if (!micReceiversSummary.empty()) micReceiversSummary += L" + ";
            micReceiversSummary += HostDisplayShort(hi);
        }
    }

    Border dotBar;
    dotBar.CornerRadius(LiquidGlass::UniformRadius(11.0));
    dotBar.Background(Ui::Brush(DeckTile(m_palette)));
    dotBar.Padding(Thickness{ 10.0, 5.0, 10.0, 5.0 });
    SetTooltipAndName(dotBar, L"点击展开完整音频路由");

    Grid barGrid;
    barGrid.ColumnSpacing(12.0);
    barGrid.VerticalAlignment(VerticalAlignment::Center);
    AddCol(barGrid, GridUnitType::Auto, 0.0);
    AddCol(barGrid, GridUnitType::Star, 1.0);
    AddCol(barGrid, GridUnitType::Auto, 0.0);

    // 左侧：麦克风 Logo + N 枚在线设备圆点
    StackPanel micGroup;
    micGroup.Orientation(Orientation::Horizontal);
    micGroup.Spacing(2.0);
    micGroup.VerticalAlignment(VerticalAlignment::Center);

    int const micCount = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);
    int onlineMicCount = 0;
    bool anyMicLive = false;
    for (int i = 0; i < micCount; ++i)
    {
        auto const& m = m_snapshot.audioMics[i];
        if (!m.online) continue;
        ++onlineMicCount;
        if (m.isActive && !m.muted && anyHostReceivesMic) anyMicLive = true;
    }

    Border micLogoWrap;
    micLogoWrap.Padding(Thickness{ 0.0, 2.0, 4.0, 2.0 });
    micLogoWrap.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    micLogoWrap.Child(MakeIcon(kGlyphMic, 13.0, anyMicLive ? m_palette.Ink : m_palette.Titanium));
    SetTooltipAndName(
        micLogoWrap,
        onlineMicCount > 0
            ? (L"在线麦克风 (" + std::to_wstring(onlineMicCount) + L")")
            : L"无在线麦克风");
    micGroup.Children().Append(micLogoWrap);

    for (int i = 0; i < micCount; ++i)
    {
        auto const& m = m_snapshot.audioMics[i];
        if (!m.online) continue;
        bool const micLive = m.isActive && !m.muted && anyHostReceivesMic;

        auto dot = MakeDot(6.5, micLive ? m_palette.Jade : DeckSteel(m_palette));
        if (micLive)
        {
            m_pulsingDots.push_back(winrt::make_weak(dot));
        }

        std::wstring mName = Utf8ToWideLocal(m.name);
        if (mName.empty()) mName = L"麦克风";
        std::wstring mTip = mName;
        if (micLive)
        {
            mTip += L" · " + std::to_wstring(std::clamp(m.volume, 0, 100)) + L"% → " + micReceiversSummary;
        }
        else if (m.isActive && m.muted)
        {
            mTip += L" · 已静音";
        }
        else
        {
            mTip += L" · 未使用";
        }

        Border dotHit;
        dotHit.Width(11.0);
        dotHit.Height(18.0);
        dotHit.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        dotHit.Child(dot);
        SetTooltipAndName(dotHit, mTip);
        micGroup.Children().Append(dotHit);
    }

    Grid::SetColumn(micGroup, 0);
    barGrid.Children().Append(micGroup);

    // 中间：小喇叭 Logo + M 枚在线输出设备圆点
    StackPanel outGroup;
    outGroup.Orientation(Orientation::Horizontal);
    outGroup.Spacing(2.0);
    outGroup.VerticalAlignment(VerticalAlignment::Center);

    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    int onlineOutCount = 0;
    bool anyOutLive = false;
    for (int oi = 0; oi < outCount; ++oi)
    {
        auto const& o = m_snapshot.audioOutputs[oi];
        if (!o.online || o.suspendedByDisconnect) continue;
        ++onlineOutCount;
        if (IsOutputLive(oi, visibleHosts)) anyOutLive = true;
    }

    Border outLogoWrap;
    outLogoWrap.Padding(Thickness{ 0.0, 2.0, 4.0, 2.0 });
    outLogoWrap.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    outLogoWrap.Child(MakeIcon(kGlyphSpeaker, 13.0, anyOutLive ? m_palette.Ink : m_palette.Titanium));
    SetTooltipAndName(
        outLogoWrap,
        onlineOutCount > 0
            ? (L"在线输出设备 (" + std::to_wstring(onlineOutCount) + L")")
            : L"无在线输出设备");
    outGroup.Children().Append(outLogoWrap);

    for (int oi = 0; oi < outCount; ++oi)
    {
        auto const& o = m_snapshot.audioOutputs[oi];
        if (!o.online || o.suspendedByDisconnect) continue;
        bool const outLive = IsOutputLive(oi, visibleHosts);

        auto dot = MakeDot(6.5, outLive ? m_palette.Jade : DeckSteel(m_palette));
        if (outLive)
        {
            m_pulsingDots.push_back(winrt::make_weak(dot));
        }

        std::wstring oName = Utf8ToWideLocal(o.name);
        if (oName.empty()) oName = L"扬声器";
        std::wstring oTip = oName;
        uint32_t const routed = o.routedHostsMask & onlineMask;
        if (outLive)
        {
            std::wstring hostPart;
            for (int hi : visibleHosts)
            {
                if ((routed & (1u << static_cast<uint32_t>(hi))) == 0u) continue;
                int const eff = EffectiveVolume(oi, hi);
                if (eff <= 0) continue;
                if (!hostPart.empty()) hostPart += L" + ";
                hostPart += HostDisplayShort(hi) + L" " + std::to_wstring(eff) + L"%";
            }
            oTip += L" · " + (hostPart.empty() ? (std::to_wstring(std::clamp(o.volume, 0, 100)) + L"%") : hostPart);
        }
        else if (routed != 0u && o.muted)
        {
            oTip += L" · 已静音";
        }
        else
        {
            oTip += L" · 未使用";
        }

        Border dotHit;
        dotHit.Width(11.0);
        dotHit.Height(18.0);
        dotHit.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        dotHit.Child(dot);
        SetTooltipAndName(dotHit, oTip);
        outGroup.Children().Append(dotHit);
    }

    Grid::SetColumn(outGroup, 1);
    barGrid.Children().Append(outGroup);

    auto expandHint = MakeIcon(kGlyphChevronDown, 10.5, m_palette.Titanium);
    Grid::SetColumn(expandHint, 2);
    barGrid.Children().Append(expandHint);

    dotBar.Child(barGrid);
    BindSimpleHoverClick(
        dotBar,
        m_alive,
        DeckTile(m_palette),
        DeckTileHover(m_palette),
        [this]() {
            ToggleRouterExpanded();
        });
    stack.Children().Append(dotBar);

    m_instrumentHost.Children().Append(stack);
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
    TrayProtocol::AudioUiOp setVolumeOp,
    bool showHostSilhouette,
    bool hostIsMac,
    std::wstring const& tooltip)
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

    std::wstring const effectiveTip = tooltip.empty()
        ? (label + L" (" + std::to_wstring(clampedVol) + L"%) · 横拖调音量，单击静音")
        : tooltip;
    SetTooltipAndName(tile, effectiveTip);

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
    WeakDesktopSilhouette weakSilhouette{};
    double silhouetteWidth = 18.0;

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
        content.Padding(Thickness{ (normalGlyph != nullptr || showHostSilhouette) ? 10.0 : 8.0, 0.0, 10.0, 0.0 });
        content.ColumnSpacing(6.0);
        content.IsHitTestVisible(false);

        if (showHostSilhouette)
        {
            silhouetteWidth = 18.0;
            AddCol(content, GridUnitType::Auto, 0.0);
            AddCol(content, GridUnitType::Star, 1.0);
            AddCol(content, GridUnitType::Auto, 0.0);

            auto sil = LiquidGlass::CreateDesktopSilhouette(
                silhouetteWidth, hostIsMac, muted ? mutedFg : m_palette.Ink);
            weakSilhouette = WeakDesktopSilhouette::From(sil);
            Grid::SetColumn(sil.root, 0);
            content.Children().Append(sil.root);

            pctTb.FontSize(12.5);
            pctTb.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(pctTb, 2);
            content.Children().Append(pctTb);
        }
        else
        {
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
        }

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
        content.Spacing(3.0);
        content.Padding(Thickness{ 4.0, 0.0, 4.0, 0.0 });
        content.IsHitTestVisible(false);

        if (showHostSilhouette)
        {
            silhouetteWidth = 18.0;
            auto sil = LiquidGlass::CreateDesktopSilhouette(
                silhouetteWidth, hostIsMac, muted ? mutedFg : m_palette.Ink);
            weakSilhouette = WeakDesktopSilhouette::From(sil);
            content.Children().Append(sil.root);
        }
        else
        {
            labelTb = TextBlock();
            labelTb.Text(hstring(label));
            labelTb.FontSize(12.0);
            labelTb.FontWeight(FontWeights::SemiBold());
            labelTb.Foreground(Ui::Brush(muted ? mutedFg : m_palette.Ink));
            labelTb.HorizontalAlignment(HorizontalAlignment::Center);
            labelTb.MaxLines(1);
            labelTb.TextTrimming(TextTrimming::CharacterEllipsis);
            content.Children().Append(labelTb);
        }

        pctTb.FontSize(12.5);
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

    // 统一粘滞拖拽手势状态机（33ms 节流 + 首帧即时下发，严禁滚轮调音）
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

    auto updateVisual = [weakTile, weakFill, weakIcon, weakLabel, weakPct, weakSilhouette,
                         showHostSilhouette, hostIsMac, silhouetteWidth, paletteCopy, style, normalGlyph, mutedGlyph](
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
        if (showHostSilhouette)
        {
            weakSilhouette.Update(silhouetteWidth, hostIsMac, isMuted ? mutedColor : paletteCopy.Ink);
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
        bool justStartedDrag = false;
        if (!gst->wasDragging)
        {
            if (std::abs(dx) < 4.0) return;
            gst->wasDragging = true;
            justStartedDrag = true;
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
        if (justStartedDrag
            || (nextVol != gst->lastSentVol
                && (gst->lastSendTick == 0ULL || (now - gst->lastSendTick) >= kDragPreviewThrottleMs)))
        {
            gst->lastSendTick = now;
            gst->lastSentVol = nextVol;
            gst->trailingPending = false;
            EmitAudioCommand(setVolumeOp, targetId, "", nextVol, /*isPreview=*/true);
        }
        else if (nextVol != gst->lastSentVol)
        {
            gst->trailingPending = true;
            if (!gst->trailingTimer)
            {
                if (auto dq = DispatcherQueue::GetForCurrentThread())
                {
                    gst->trailingTimer = dq.CreateTimer();
                    gst->trailingTimer.Interval(std::chrono::milliseconds(kDragPreviewThrottleMs));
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
                    RegisterDragTimer(gst->trailingTimer);
                }
            }
            if (gst->trailingTimer && !gst->trailingTimer.IsRunning())
            {
                gst->trailingTimer.Start();
            }
        }
        args.Handled(true);
    });

    uint64_t const tileDragEpoch = m_dragEpoch;
    auto finishGesture = [this, alive = m_alive, gst, weakTile, baseBg, hoverBg, targetId, toggleMuteOp, setVolumeOp, tileDragEpoch](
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
        if (m_dragEpoch != tileDragEpoch) return;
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

    // 在线主机多选列表（桌面剪影 + 完整名 + 勾选）
    StackPanel choices;
    choices.Orientation(Orientation::Vertical);
    choices.Spacing(6.0);

    std::string const outId(outSlot.globalId);
    for (int hi : visibleHosts)
    {
        bool const connected = (activeMask & (1u << static_cast<uint32_t>(hi))) != 0u;
        std::string const hostId(m_snapshot.audioHosts[hi].hostId);
        std::wstring const fullHost = HostDisplayFull(hi);

        Border rowBtn;
        rowBtn.Height(40.0);
        rowBtn.CornerRadius(LiquidGlass::UniformRadius(12.0));
        rowBtn.Padding(Thickness{ 13.0, 0.0, 13.0, 0.0 });
        auto const bg = connected ? m_palette.InkCapsuleFill : DeckTile(m_palette);
        auto const hoverBg = connected ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
        auto const fg = connected ? m_palette.InkCapsuleText : m_palette.Ink;
        rowBtn.Background(Ui::Brush(bg));
        SetTooltipAndName(
            rowBtn,
            fullHost + (connected ? L" · 已接入，点击断开" : L" · 未接入，点击接入"));

        Grid rowGrid;
        rowGrid.ColumnSpacing(8.0);
        rowGrid.IsHitTestVisible(false);
        AddCol(rowGrid, GridUnitType::Auto, 0.0);
        AddCol(rowGrid, GridUnitType::Star, 1.0);
        AddCol(rowGrid, GridUnitType::Auto, 0.0);

        auto sil = LiquidGlass::CreateDesktopSilhouette(18.0, IsHostMac(hi), fg);
        Grid::SetColumn(sil.root, 0);
        rowGrid.Children().Append(sil.root);

        TextBlock nameTb;
        nameTb.Text(hstring(fullHost));
        nameTb.FontSize(13.0);
        nameTb.FontWeight(FontWeights::SemiBold());
        nameTb.Foreground(Ui::Brush(fg));
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        nameTb.MaxLines(1);
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        Grid::SetColumn(nameTb, 1);
        rowGrid.Children().Append(nameTb);

        auto trailIcon = MakeIcon(connected ? kGlyphCheck : kGlyphPlus, 13.0, fg);
        Grid::SetColumn(trailIcon, 2);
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
    SetTooltipAndName(disconnectBtn, L"断开此设备的全部音源路由");
    disconnectBtn.Child(MakeIcon(kGlyphPowerOff, 14.0, m_palette.Ink));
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
    SetTooltipAndName(doneBtn, L"完成选择");
    doneBtn.Child(MakeIcon(kGlyphCheck, 14.0, m_palette.InkCapsuleText));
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
// 视图 1：场景磁带（Tape）— 图标优先顶栏音源 + 极简控制栏 + 正面磁带与 3 列网格 / 背面编辑
// ============================================================================
void AudioMixerDeckControl::RebuildTapeView()
{
    auto const visibleHosts = CollectVisibleHostIndices();
    int const activeCnt = CountActiveOutputs(visibleHosts);

    StackPanel stack;
    stack.Orientation(Orientation::Vertical);
    stack.Spacing(9.0);

    // 1. 顶栏电脑音源条（桌面剪影 + %，完整主机名放悬浮提示）
    if (!visibleHosts.empty())
    {
        Grid sourceBar;
        sourceBar.ColumnSpacing(6.0);
        for (size_t i = 0; i < visibleHosts.size(); ++i)
        {
            AddCol(sourceBar, GridUnitType::Star, 1.0);
            int const hi = visibleHosts[i];
            auto const& h = m_snapshot.audioHosts[hi];
            std::wstring tip = HostDisplayFull(hi)
                + (h.muted ? L" · 已静音" : (L" · " + std::to_wstring(std::clamp(h.volume, 0, 100)) + L"%"))
                + L" · 横拖调音量，单击静音";
            auto tile = CreateVolumeTile(
                VolumeTileStyle::SingleRow,
                h.hostId,
                HostDisplayShort(hi),
                h.volume,
                h.muted,
                /*isMic=*/false,
                /*useSurfaceBg=*/false,
                /*showLivePip=*/false,
                /*normalGlyph=*/nullptr,
                TrayProtocol::AudioUiOp::ToggleHostMute,
                TrayProtocol::AudioUiOp::SetHostVolume,
                /*showHostSilhouette=*/true,
                IsHostMac(hi),
                tip);
            Grid::SetColumn(tile, static_cast<int>(i));
            sourceBar.Children().Append(tile);
        }
        stack.Children().Append(sourceBar);
    }

    // 2. 控制条：左 绿/灰点 + 喇叭图标 + 活跃数；右 纯图标翻面按钮（\uE8AB / \uE73E）
    Grid tapeBar;
    AddCol(tapeBar, GridUnitType::Star, 1.0);
    AddCol(tapeBar, GridUnitType::Auto, 0.0);

    Border metaWrap;
    metaWrap.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    metaWrap.HorizontalAlignment(HorizontalAlignment::Left);
    metaWrap.VerticalAlignment(VerticalAlignment::Center);
    SetTooltipAndName(
        metaWrap,
        m_tapeFlipped
            ? L"编辑模式：为各输出设备选择接入音源"
            : (activeCnt > 0
                ? (L"当前 " + std::to_wstring(activeCnt) + L" 台设备正在输出音频")
                : L"当前暂无活跃输出设备"));

    StackPanel metaRow;
    metaRow.Orientation(Orientation::Horizontal);
    metaRow.Spacing(6.0);
    metaRow.VerticalAlignment(VerticalAlignment::Center);
    metaRow.Padding(Thickness{ 2.0, 0.0, 0.0, 0.0 });
    metaRow.IsHitTestVisible(false);
    metaRow.Children().Append(MakeDot(6.0, activeCnt > 0 ? m_palette.Jade : DeckSteel(m_palette)));
    metaRow.Children().Append(MakeIcon(kGlyphSpeaker, 13.0, activeCnt > 0 ? m_palette.Ink : m_palette.Titanium));

    TextBlock metaTb;
    metaTb.Text(hstring(std::to_wstring(activeCnt)));
    metaTb.FontSize(12.5);
    metaTb.FontWeight(FontWeights::SemiBold());
    metaTb.Foreground(Ui::Brush(activeCnt > 0 ? m_palette.Ink : m_palette.Titanium));
    metaTb.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(metaTb);
    metaRow.Children().Append(metaTb);
    metaWrap.Child(metaRow);
    Grid::SetColumn(metaWrap, 0);
    tapeBar.Children().Append(metaWrap);

    Border flipPill;
    flipPill.Width(32.0);
    flipPill.Height(28.0);
    flipPill.CornerRadius(LiquidGlass::UniformRadius(14.0));
    auto const flipBg = m_tapeFlipped ? m_palette.InkCapsuleFill : DeckTile(m_palette);
    auto const flipHover = m_tapeFlipped ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
    auto const flipFg = m_tapeFlipped ? m_palette.InkCapsuleText : m_palette.Ink;
    flipPill.Background(Ui::Brush(flipBg));
    flipPill.Child(MakeIcon(m_tapeFlipped ? kGlyphCheck : kGlyphSwitch, 13.0, flipFg));
    SetTooltipAndName(flipPill, m_tapeFlipped ? L"完成线路编辑" : L"翻面编辑音频线路");

    BindSimpleHoverClick(flipPill, m_alive, flipBg, flipHover, [this]() {
        m_tapeFlipped = !m_tapeFlipped;
        m_tapePickOutputId.clear();
        RebuildAll(true);
        NotifyLayoutChanged();
    });
    Grid::SetColumn(flipPill, 1);
    tapeBar.Children().Append(flipPill);
    stack.Children().Append(tapeBar);

    // 3. 中央区：正面磁带 + 3 列输出网格 / 背面可滚动连线编辑行
    if (!m_tapeFlipped)
    {
        Border tapeBtn;
        tapeBtn.Height(142.0);
        tapeBtn.CornerRadius(LiquidGlass::UniformRadius(15.0));
        tapeBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        SetTooltipAndName(tapeBtn, L"点击磁带翻面编辑音频线路");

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
                NotifyLayoutChanged();
            });
        stack.Children().Append(tapeBtn);

        // 下方 3 列等宽输出设备网格（一行最多 3 个，超过自动换行）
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
                if (name.empty()) name = L"扬声器";
                bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
                bool const live = IsOutputLive(i, visibleHosts);
                std::wstring hostTitle = ResolveHostTitleById(o.hostId, o.hostShortName);
                std::wstring tip = hostTitle + L" · " + name
                    + L" (" + std::to_wstring(std::clamp(o.volume, 0, 100)) + L"%)"
                    + (muted ? L" · 已静音" : L"")
                    + L" · 横拖调音量，单击静音";

                auto tile = CreateVolumeTile(
                    VolumeTileStyle::TapeGridCard,
                    o.globalId,
                    name,
                    o.volume,
                    muted,
                    /*isMic=*/false,
                    /*useSurfaceBg=*/false,
                    /*showLivePip=*/live,
                    OutputKindGlyph(o.kind),
                    TrayProtocol::AudioUiOp::ToggleOutputMute,
                    TrayProtocol::AudioUiOp::SetOutputVolume,
                    /*showHostSilhouette=*/false,
                    /*hostIsMac=*/false,
                    tip);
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
                if (outName.empty()) outName = L"扬声器";
                bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
                uint32_t const mask = o.routedHostsMask & onlineMask;
                std::wstring joined = JoinedRoutedHosts(mask, visibleHosts, L" + ");
                bool const isConnected = !joined.empty();

                Grid row;
                row.ColumnSpacing(6.0);
                row.MinHeight(38.0);
                AddCol(row, GridUnitType::Star, 1.25);
                AddCol(row, GridUnitType::Star, 0.80);

                std::wstring volTip = groups[gi].hostTitle + L" · " + outName
                    + L" (" + std::to_wstring(std::clamp(o.volume, 0, 100)) + L"%) · 横拖调音量，单击静音";
                auto volTile = CreateVolumeTile(
                    VolumeTileStyle::SingleRow,
                    o.globalId,
                    outName,
                    o.volume,
                    muted,
                    /*isMic=*/false,
                    /*useSurfaceBg=*/false,
                    /*showLivePip=*/false,
                    OutputKindGlyph(o.kind),
                    TrayProtocol::AudioUiOp::ToggleOutputMute,
                    TrayProtocol::AudioUiOp::SetOutputVolume,
                    /*showHostSilhouette=*/false,
                    /*hostIsMac=*/false,
                    volTip);
                Grid::SetColumn(volTile, 0);
                row.Children().Append(volTile);

                Border pickBtn;
                pickBtn.Height(38.0);
                pickBtn.CornerRadius(LiquidGlass::UniformRadius(12.0));
                pickBtn.Padding(Thickness{ 10.0, 0.0, 10.0, 0.0 });
                pickBtn.Background(Ui::Brush(DeckTile(m_palette)));
                SetTooltipAndName(
                    pickBtn,
                    outName + L" · " + (isConnected ? (L"已接入：" + joined) : L"未接入任何音源") + L" · 点击选择");

                Grid pickGrid;
                pickGrid.IsHitTestVisible(false);
                AddCol(pickGrid, GridUnitType::Star, 1.0);
                AddCol(pickGrid, GridUnitType::Auto, 0.0);

                if (isConnected)
                {
                    StackPanel hostIcons;
                    hostIcons.Orientation(Orientation::Horizontal);
                    hostIcons.Spacing(5.0);
                    hostIcons.VerticalAlignment(VerticalAlignment::Center);
                    for (int hi : visibleHosts)
                    {
                        if ((mask & (1u << static_cast<uint32_t>(hi))) != 0u)
                        {
                            auto sil = LiquidGlass::CreateDesktopSilhouette(16.0, IsHostMac(hi), m_palette.Ink);
                            hostIcons.Children().Append(sil.root);
                        }
                    }
                    Grid::SetColumn(hostIcons, 0);
                    pickGrid.Children().Append(hostIcons);
                }
                else
                {
                    auto offIcon = MakeIcon(kGlyphPowerOff, 13.0, DeckMutedText(m_palette));
                    offIcon.HorizontalAlignment(HorizontalAlignment::Left);
                    Grid::SetColumn(offIcon, 0);
                    pickGrid.Children().Append(offIcon);
                }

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
// 视图 2：触点矩阵（Matrix）— 固定高 316 DIP，左上角纯图标 + 主机剪影列头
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

    // 顶行（高 48 DIP）：左 46% 纯图标（\uE8AB），右等分电脑音源剪影列头
    Grid head;
    configureMatrixCols(head);

    Border axisBox;
    axisBox.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    axisBox.CornerRadius(LiquidGlass::UniformRadius(12.0));
    axisBox.VerticalAlignment(VerticalAlignment::Stretch);
    axisBox.HorizontalAlignment(HorizontalAlignment::Stretch);
    axisBox.Child(MakeIcon(kGlyphSwitch, 15.0, m_palette.Titanium));
    SetTooltipAndName(axisBox, L"行：输出设备 / 列：音源主机");
    Grid::SetColumn(axisBox, 0);
    head.Children().Append(axisBox);

    for (size_t i = 0; i < nHosts; ++i)
    {
        int const hi = visibleHosts[i];
        auto const& h = m_snapshot.audioHosts[hi];
        std::wstring tip = HostDisplayFull(hi)
            + (h.muted ? L" · 已静音" : (L" · " + std::to_wstring(std::clamp(h.volume, 0, 100)) + L"%"))
            + L" · 横拖调音量，单击静音";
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
            TrayProtocol::AudioUiOp::SetHostVolume,
            /*showHostSilhouette=*/true,
            IsHostMac(hi),
            tip);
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
            if (outName.empty()) outName = L"扬声器";
            bool const muted = o.muted || o.suspendedByDisconnect || !o.online;
            std::string const outId(o.globalId);

            Grid row;
            row.MinHeight(46.0);
            configureMatrixCols(row);

            std::wstring outTip = groups[gi].hostTitle + L" · " + outName
                + L" (" + std::to_wstring(std::clamp(o.volume, 0, 100)) + L"%)"
                + (muted ? L" · 已静音" : L"")
                + L" · 横拖调音量，单击静音";
            auto outTile = CreateVolumeTile(
                VolumeTileStyle::MatrixOutput,
                outId,
                outName,
                o.volume,
                muted,
                /*isMic=*/false,
                /*useSurfaceBg=*/false,
                /*showLivePip=*/false,
                OutputKindGlyph(o.kind),
                TrayProtocol::AudioUiOp::ToggleOutputMute,
                TrayProtocol::AudioUiOp::SetOutputVolume,
                /*showHostSilhouette=*/false,
                /*hostIsMac=*/false,
                outTip);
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
                SetTooltipAndName(
                    cell,
                    HostDisplayFull(hi) + L" → " + outName
                        + (active
                            ? (eff > 0 ? (L" · 输出中 " + std::to_wstring(eff) + L"%（点击断开）") : L" · 已连接但静音（点击断开）")
                            : L" · 点击接入路由"));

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
// 视图 3：监听转盘（Dial）— < / > 翻页 Dock + 真实圆周极角旋转 + 剪影通道条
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

    // 1. 顶部设备列表（3 列 Grid：左 < 按钮 | 中可横拖 ScrollViewer | 右 > 按钮）
    Border dockShell;
    dockShell.CornerRadius(LiquidGlass::UniformRadius(14.0));
    dockShell.Background(Ui::Brush(DeckTile(m_palette)));
    dockShell.Padding(Thickness{ 4.0, 4.0, 4.0, 4.0 });

    Grid dockOuter;
    dockOuter.ColumnSpacing(2.0);
    AddCol(dockOuter, GridUnitType::Auto, 0.0);
    AddCol(dockOuter, GridUnitType::Star, 1.0);
    AddCol(dockOuter, GridUnitType::Auto, 0.0);

    auto leftEnabled = std::make_shared<bool>(false);
    auto rightEnabled = std::make_shared<bool>(false);

    Border leftArrowBtn;
    leftArrowBtn.Width(24.0);
    leftArrowBtn.Height(44.0);
    leftArrowBtn.CornerRadius(LiquidGlass::UniformRadius(10.0));
    leftArrowBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    leftArrowBtn.Visibility(Visibility::Collapsed);
    leftArrowBtn.Child(MakeIcon(kGlyphChevronLeft, 12.0, m_palette.Ink));
    SetTooltipAndName(leftArrowBtn, L"查看左侧隐藏设备");
    Grid::SetColumn(leftArrowBtn, 0);
    dockOuter.Children().Append(leftArrowBtn);

    Border rightArrowBtn;
    rightArrowBtn.Width(24.0);
    rightArrowBtn.Height(44.0);
    rightArrowBtn.CornerRadius(LiquidGlass::UniformRadius(10.0));
    rightArrowBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    rightArrowBtn.Visibility(Visibility::Collapsed);
    rightArrowBtn.Child(MakeIcon(kGlyphChevronRight, 12.0, m_palette.Ink));
    SetTooltipAndName(rightArrowBtn, L"查看右侧隐藏设备");
    Grid::SetColumn(rightArrowBtn, 2);
    dockOuter.Children().Append(rightArrowBtn);

    ScrollViewer dockScroll;
    dockScroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Hidden);
    dockScroll.VerticalScrollBarVisibility(ScrollBarVisibility::Disabled);

    auto weakLeftBtn = winrt::make_weak(leftArrowBtn);
    auto weakRightBtn = winrt::make_weak(rightArrowBtn);
    auto weakDockSv = winrt::make_weak(dockScroll);
    auto syncDockArrows = [weakLeftBtn, weakRightBtn, leftEnabled, rightEnabled](double offset, double maxScroll) {
        bool const overflow = maxScroll > 1.0;
        *leftEnabled = overflow && (offset > 1.0);
        *rightEnabled = overflow && (offset < maxScroll - 1.0);
        if (auto lb = weakLeftBtn.get())
        {
            lb.Visibility(overflow ? Visibility::Visible : Visibility::Collapsed);
            lb.Opacity(*leftEnabled ? 1.0 : 0.28);
        }
        if (auto rb = weakRightBtn.get())
        {
            rb.Visibility(overflow ? Visibility::Visible : Visibility::Collapsed);
            rb.Opacity(*rightEnabled ? 1.0 : 0.28);
        }
    };

    BindSimpleHoverClick(
        leftArrowBtn,
        m_alive,
        Ui::Rgba(0, 0, 0, 0),
        DeckTileHover(m_palette),
        [this, weakDockSv, syncDockArrows]() {
            if (auto sv = weakDockSv.get())
            {
                double const maxScroll = sv.ScrollableWidth();
                double const next = std::max(0.0, sv.HorizontalOffset() - 132.0);
                m_savedDockScrollX = next;
                sv.ChangeView(BoxDoubleRef(next), nullptr, nullptr, false);
                syncDockArrows(next, maxScroll);
            }
        },
        [leftEnabled]() { return *leftEnabled; });

    BindSimpleHoverClick(
        rightArrowBtn,
        m_alive,
        Ui::Rgba(0, 0, 0, 0),
        DeckTileHover(m_palette),
        [this, weakDockSv, syncDockArrows]() {
            if (auto sv = weakDockSv.get())
            {
                double const maxScroll = sv.ScrollableWidth();
                double const next = std::min(maxScroll, sv.HorizontalOffset() + 132.0);
                m_savedDockScrollX = next;
                sv.ChangeView(BoxDoubleRef(next), nullptr, nullptr, false);
                syncDockArrows(next, maxScroll);
            }
        },
        [rightEnabled]() { return *rightEnabled; });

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
        bool const groupIsMac = IsHostIdMac(groups[gi].hostId);
        for (int oi : groups[gi].outputIndices)
        {
            auto const& item = m_snapshot.audioOutputs[oi];
            bool const chosen = (oi == focusedIdx);
            bool const live = IsOutputLive(oi, visibleHosts);
            bool const muted = item.muted || item.suspendedByDisconnect || !item.online;
            std::wstring name = Utf8ToWideLocal(item.name);
            if (name.empty()) name = L"扬声器";
            std::string const outId(item.globalId);

            // 图标优先 Dock 项：设备类型大图标 + 翡翠活点 + 紧凑主机剪影，完整信息放悬浮提示
            Border btn;
            btn.MinWidth(52.0);
            btn.Height(44.0);
            btn.Padding(Thickness{ 8.0, 0.0, 8.0, 0.0 });
            btn.CornerRadius(LiquidGlass::UniformRadius(10.0));
            btn.Background(Ui::Brush(chosen ? DeckSurfaceSolid(m_palette) : Ui::Rgba(0, 0, 0, 0)));
            SetTooltipAndName(
                btn,
                groups[gi].hostTitle + L" · " + name
                    + L" (" + std::to_wstring(std::clamp(item.volume, 0, 100)) + L"%)"
                    + (muted ? L" · 已静音" : L""));

            StackPanel btnStack;
            btnStack.Orientation(Orientation::Vertical);
            btnStack.HorizontalAlignment(HorizontalAlignment::Center);
            btnStack.VerticalAlignment(VerticalAlignment::Center);
            btnStack.Spacing(3.0);
            btnStack.IsHitTestVisible(false);

            auto const fg = chosen ? m_palette.Ink : m_palette.Titanium;
            btnStack.Children().Append(MakeIcon(OutputKindGlyph(item.kind), 16.0, fg));

            StackPanel subRow;
            subRow.Orientation(Orientation::Horizontal);
            subRow.HorizontalAlignment(HorizontalAlignment::Center);
            subRow.VerticalAlignment(VerticalAlignment::Center);
            subRow.Spacing(4.0);
            if (live)
            {
                subRow.Children().Append(MakeDot(5.0, m_palette.Jade));
            }
            auto hostSil = LiquidGlass::CreateDesktopSilhouette(14.0, groupIsMac, fg);
            subRow.Children().Append(hostSil.root);
            btnStack.Children().Append(subRow);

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
                [this, weakDockSv, syncDockArrows](double offset) {
                    m_savedDockScrollX = offset;
                    if (auto sv = weakDockSv.get())
                    {
                        syncDockArrows(offset, sv.ScrollableWidth());
                    }
                });
            dockRow.Children().Append(btn);
        }
    }

    dockScroll.Content(dockRow);
    auto alive = m_alive;
    dockScroll.ViewChanged([this, alive, syncDockArrows](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
        if (!*alive) return;
        if (auto sv = sender.try_as<ScrollViewer>())
        {
            m_savedDockScrollX = sv.HorizontalOffset();
            syncDockArrows(sv.HorizontalOffset(), sv.ScrollableWidth());
        }
    });
    dockScroll.SizeChanged([alive, syncDockArrows](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
        if (!*alive) return;
        if (auto sv = sender.try_as<ScrollViewer>())
        {
            syncDockArrows(sv.HorizontalOffset(), sv.ScrollableWidth());
        }
    });
    dockRow.SizeChanged([alive, weakDockSv, syncDockArrows](auto const&, auto const&) {
        if (!*alive) return;
        if (auto sv = weakDockSv.get())
        {
            syncDockArrows(sv.HorizontalOffset(), sv.ScrollableWidth());
        }
    });

    double const restoreX = m_savedDockScrollX;
    dockScroll.Loaded([alive, restoreX, syncDockArrows](winrt::Windows::Foundation::IInspectable const& sender, auto const&) {
        if (!*alive) return;
        if (auto sv = sender.try_as<ScrollViewer>())
        {
            if (restoreX > 0.5)
            {
                sv.ChangeView(BoxDoubleRef(restoreX), nullptr, nullptr, true);
            }
            syncDockArrows(sv.HorizontalOffset(), sv.ScrollableWidth());
        }
    });

    Grid::SetColumn(dockScroll, 1);
    dockOuter.Children().Append(dockScroll);
    dockShell.Child(dockOuter);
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
        std::wstring outName = Utf8ToWideLocal(outSlot.name);
        if (outName.empty()) outName = L"扬声器";
        int const curVol = std::clamp(outSlot.volume, 0, 100);
        bool const curMuted = outSlot.muted || outSlot.suspendedByDisconnect || !outSlot.online;

        auto makeTrimBtn = [&](wchar_t const* glyph, int delta, HorizontalAlignment align, Thickness margin, wchar_t const* tip) {
            Border btn;
            btn.Width(32.0);
            btn.Height(32.0);
            btn.CornerRadius(LiquidGlass::UniformRadius(16.0));
            btn.Background(Ui::Brush(DeckTile(m_palette)));
            btn.HorizontalAlignment(align);
            btn.VerticalAlignment(VerticalAlignment::Center);
            btn.Margin(margin);
            SetTooltipAndName(btn, tip);
            btn.Child(MakeIcon(glyph, 13.0, m_palette.Ink));
            BindSimpleHoverClick(btn, m_alive, DeckTile(m_palette), DeckTileHover(m_palette), [this, outId, curVol, delta]() {
                int const next = std::clamp(curVol + delta, 0, 100);
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", next, false);
            });
            return btn;
        };

        knobArea.Children().Append(makeTrimBtn(kGlyphMinus, -1, HorizontalAlignment::Left, Thickness{ 8.0, 0.0, 0.0, 0.0 }, L"音量 -1%"));
        knobArea.Children().Append(makeTrimBtn(kGlyphPlus, 1, HorizontalAlignment::Right, Thickness{ 0.0, 0.0, 8.0, 0.0 }, L"音量 +1%"));

        // 168x168 旋钮交互体（真实圆心极角旋转，圆心 (84, 84)）
        Grid knob;
        knob.Width(168.0);
        knob.Height(168.0);
        knob.HorizontalAlignment(HorizontalAlignment::Center);
        knob.VerticalAlignment(VerticalAlignment::Center);
        knob.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        SetTooltipAndName(knob, outName + L" · 围绕圆心旋转调音，单击静音");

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
        subName.Text(hstring(curMuted ? L"静音" : outName));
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

        // 真实圆心极角跟踪手势（280° = 0..100%，中心 8 DIP 防抖，过 4 DIP 零初跳锚定，33ms 实时预览，严禁滚轮）
        struct DialDragState
        {
            bool pointerDown{ false };
            bool wasDragging{ false };
            bool hasLastAngle{ false };
            double startX{ 0.0 };
            double startY{ 0.0 };
            double lastAngleDeg{ 0.0 };
            double exactVol{ 0.0 };
            int currentVol{ 0 };
            int lastSentVol{ -1 };
            ULONGLONG lastSendTick{ 0 };
            bool trailingPending{ false };
            DispatcherQueueTimer trailingTimer{ nullptr };
        };
        auto dst = std::make_shared<DialDragState>();
        dst->exactVol = static_cast<double>(curVol);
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
            dst->hasLastAngle = false;
            dst->startX = static_cast<double>(pt.X);
            dst->startY = static_cast<double>(pt.Y);
            dst->exactVol = static_cast<double>(dst->currentVol);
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
            double const x = static_cast<double>(pt.X);
            double const y = static_cast<double>(pt.Y);

            bool justStartedDrag = false;
            if (!dst->wasDragging)
            {
                if (std::hypot(x - dst->startX, y - dst->startY) < 4.0) return;
                dst->wasDragging = true;
                justStartedDrag = true;
                m_anyTileDragging = true;
            }

            constexpr double kCenterX = 84.0;
            constexpr double kCenterY = 84.0;
            double const rx = x - kCenterX;
            double const ry = y - kCenterY;
            if (std::hypot(rx, ry) < 8.0)
            {
                args.Handled(true);
                return;
            }

            double const curAngleDeg = std::atan2(ry, rx) * (180.0 / kPi);
            if (!dst->hasLastAngle)
            {
                dst->lastAngleDeg = curAngleDeg;
                dst->hasLastAngle = true;
            }
            else
            {
                double const dAngle = AudioMixer::UnwrapAngleDeltaDeg(curAngleDeg, dst->lastAngleDeg);
                dst->exactVol = AudioMixer::ComputeRotaryDialDeltaVolume(dst->exactVol, dAngle);
                dst->lastAngleDeg = curAngleDeg;
            }

            int const nextVol = std::clamp(static_cast<int>(std::lround(dst->exactVol)), 0, 100);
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
            if (auto sn = weakSubName.get()) sn.Text(hstring(outName));

            ULONGLONG const now = ::GetTickCount64();
            if (justStartedDrag
                || (nextVol != dst->lastSentVol
                    && (dst->lastSendTick == 0ULL || (now - dst->lastSendTick) >= kDragPreviewThrottleMs)))
            {
                dst->lastSendTick = now;
                dst->lastSentVol = nextVol;
                dst->trailingPending = false;
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", nextVol, true);
            }
            else if (nextVol != dst->lastSentVol)
            {
                dst->trailingPending = true;
                if (!dst->trailingTimer)
                {
                    if (auto dq = DispatcherQueue::GetForCurrentThread())
                    {
                        dst->trailingTimer = dq.CreateTimer();
                        dst->trailingTimer.Interval(std::chrono::milliseconds(kDragPreviewThrottleMs));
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
                        RegisterDragTimer(dst->trailingTimer);
                    }
                }
                if (dst->trailingTimer && !dst->trailingTimer.IsRunning())
                {
                    dst->trailingTimer.Start();
                }
            }
            args.Handled(true);
        });

        uint64_t const dialDragEpoch = m_dragEpoch;
        auto finishDial = [this, alive, dst, weakKnob, outId, dialDragEpoch](bool isRelease, PointerRoutedEventArgs const* argsPtr) {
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
            dst->hasLastAngle = false;
            if (m_dragEpoch != dialDragEpoch) return;
            if (wasDragging)
            {
                m_anyTileDragging = false;
                int const finalVol = std::clamp(static_cast<int>(std::lround(dst->exactVol)), 0, 100);
                EmitAudioCommand(TrayProtocol::AudioUiOp::SetOutputVolume, outId, "", finalVol, false);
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

    // 3. 底部 channels 行：每台在线电脑左侧剪影音源块 + 右侧路由通断开关
    if (!visibleHosts.empty() && focusedIdx >= 0)
    {
        auto const& outSlot = m_snapshot.audioOutputs[focusedIdx];
        std::string const outId(outSlot.globalId);
        std::wstring outName = Utf8ToWideLocal(outSlot.name);
        if (outName.empty()) outName = L"扬声器";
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

            std::wstring hostTip = HostDisplayFull(hi)
                + (h.muted ? L" · 已静音" : (L" · " + std::to_wstring(std::clamp(h.volume, 0, 100)) + L"%"))
                + L" · 横拖调音量，单击静音";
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
                TrayProtocol::AudioUiOp::SetHostVolume,
                /*showHostSilhouette=*/true,
                IsHostMac(hi),
                hostTip);
            Grid::SetColumn(hostTile, 0);
            chGrid.Children().Append(hostTile);

            Border swBtn;
            swBtn.Height(38.0);
            swBtn.CornerRadius(LiquidGlass::UniformRadius(10.0));
            auto const swBg = active ? m_palette.InkCapsuleFill : Ui::Rgba(0, 0, 0, 0);
            auto const swHover = active ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
            swBtn.Background(Ui::Brush(swBg));
            SetTooltipAndName(
                swBtn,
                HostDisplayFull(hi) + L" → " + outName + (active ? L" · 已接入（点击断开）" : L" · 点击接入"));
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
// 统一麦克风区域：横铺展示卡片（高 42 DIP，带独立静音按钮 + 水位横拖）+ 动态 3 列分组卡片展开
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

    Border micBox;
    micBox.Margin(Thickness{ 0.0, 10.0, 0.0, 0.0 });
    micBox.CornerRadius(LiquidGlass::UniformRadius(14.0));
    micBox.Background(Ui::Brush(DeckTile(m_palette)));
    AttachBoundsClip(micBox);

    StackPanel boxStack;
    boxStack.Orientation(Orientation::Vertical);

    // —— 顶栏：铺满 100% 宽度的 42 DIP 横向增益卡片（支持横拖调 SetMicVolume，非拖拽点击切换展开）——
    bool const hasMic = (activeMicIdx >= 0);
    int const initVol = hasMic ? std::clamp(m_snapshot.audioMics[activeMicIdx].volume, 0, 100) : 0;
    bool const initMuted = !hasMic || m_snapshot.audioMics[activeMicIdx].muted || !m_snapshot.audioMics[activeMicIdx].online;
    std::string const activeMicId = hasMic ? std::string(m_snapshot.audioMics[activeMicIdx].globalId) : std::string{};
    std::wstring micFullName = hasMic ? Utf8ToWideLocal(m_snapshot.audioMics[activeMicIdx].name) : L"无可用麦克风";
    if (micFullName.empty()) micFullName = L"麦克风";

    auto const baseBg = DeckTile(m_palette);
    auto const hoverBg = DeckTileHover(m_palette);
    auto const mutedFg = DeckMutedText(m_palette);

    Border headerCard;
    headerCard.Height(42.0);
    headerCard.CornerRadius(LiquidGlass::UniformRadius(14.0));
    headerCard.Background(Ui::Brush(baseBg));
    headerCard.BorderThickness(LiquidGlass::UniformThickness(1.5));
    headerCard.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    AttachBoundsClip(headerCard);
    SetTooltipAndName(
        headerCard,
        hasMic
            ? (micFullName + L" (" + std::to_wstring(initVol) + L"%) · 横拖调节输入增益，点击展开/收起")
            : L"无可用麦克风 · 点击展开/收起");

    Grid headerRoot;
    headerRoot.HorizontalAlignment(HorizontalAlignment::Stretch);
    headerRoot.VerticalAlignment(VerticalAlignment::Stretch);

    Border fillBar;
    fillBar.HorizontalAlignment(HorizontalAlignment::Left);
    fillBar.VerticalAlignment(VerticalAlignment::Stretch);
    fillBar.IsHitTestVisible(false);
    fillBar.Background(Ui::Brush(DeckVolFill(m_palette)));
    fillBar.BorderThickness(Thickness{ 0.0, 0.0, 1.0, 0.0 });
    fillBar.BorderBrush(Ui::Brush((!initMuted && initVol > 0) ? m_palette.Hairline : Ui::Rgba(0, 0, 0, 0)));
    headerRoot.Children().Append(fillBar);

    Grid content;
    content.Padding(Thickness{ 6.0, 0.0, 10.0, 0.0 });
    content.ColumnSpacing(6.0);
    AddCol(content, GridUnitType::Auto, 0.0);
    AddCol(content, GridUnitType::Star, 1.0);
    AddCol(content, GridUnitType::Auto, 0.0);

    // 最左：独立静音图标按钮（\uE720 / \uF781）
    Border micMuteBtn;
    micMuteBtn.Width(28.0);
    micMuteBtn.Height(28.0);
    micMuteBtn.CornerRadius(LiquidGlass::UniformRadius(14.0));
    micMuteBtn.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    micMuteBtn.VerticalAlignment(VerticalAlignment::Center);
    SetTooltipAndName(micMuteBtn, L"静音/取消静音当前麦克风");

    FontIcon micMuteIcon = MakeIcon(
        initMuted ? kGlyphMicOff : kGlyphMic,
        14.0,
        initMuted ? mutedFg : m_palette.Ink);
    micMuteBtn.Child(micMuteIcon);

    BindSimpleHoverClick(
        micMuteBtn,
        m_alive,
        Ui::Rgba(0, 0, 0, 0),
        DeckSurfaceSolid(m_palette),
        [this, activeMicId]() {
            if (!activeMicId.empty())
            {
                EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleMicMute, activeMicId, "", 0, false);
            }
        },
        [hasMic]() { return hasMic; });
    Grid::SetColumn(micMuteBtn, 0);
    content.Children().Append(micMuteBtn);

    // 中间：当前麦简短名
    TextBlock nameTb;
    nameTb.Text(hstring(micFullName));
    nameTb.FontSize(12.5);
    nameTb.FontWeight(FontWeights::SemiBold());
    nameTb.Foreground(Ui::Brush(initMuted ? mutedFg : m_palette.Ink));
    nameTb.MaxLines(1);
    nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
    nameTb.VerticalAlignment(VerticalAlignment::Center);
    nameTb.IsHitTestVisible(false);
    Grid::SetColumn(nameTb, 1);
    content.Children().Append(nameTb);

    // 右侧：等宽输入增益 % + 接收主机桌面剪影微型徽标 + 展开箭头
    StackPanel rightCluster;
    rightCluster.Orientation(Orientation::Horizontal);
    rightCluster.Spacing(6.0);
    rightCluster.VerticalAlignment(VerticalAlignment::Center);
    rightCluster.IsHitTestVisible(false);

    TextBlock gainTb;
    gainTb.Text(hasMic ? hstring(std::to_wstring(initVol) + L"%") : L"—");
    gainTb.FontSize(12.5);
    gainTb.FontWeight(FontWeights::SemiBold());
    gainTb.Foreground(Ui::Brush(initMuted ? mutedFg : m_palette.Ink));
    gainTb.TextDecorations((hasMic && initMuted) ? TextDecorations::Strikethrough : TextDecorations::None);
    gainTb.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(gainTb);
    rightCluster.Children().Append(gainTb);

    for (int hi : visibleHosts)
    {
        if (m_snapshot.audioHosts[hi].receivesActiveMic)
        {
            auto sil = LiquidGlass::CreateDesktopSilhouette(15.0, IsHostMac(hi), m_palette.Titanium);
            rightCluster.Children().Append(sil.root);
        }
    }

    rightCluster.Children().Append(MakeIcon(
        m_micExpanded ? kGlyphChevronUp : kGlyphChevronDown,
        11.0,
        m_palette.Titanium));

    Grid::SetColumn(rightCluster, 2);
    content.Children().Append(rightCluster);

    headerRoot.Children().Append(content);
    headerCard.Child(headerRoot);

    // 卡片主体手势：横拖调 SetMicVolume（33ms 节流），非拖拽单击切换 SetAudioMicExpanded + OnLayoutChanged
    struct MicCardDragState
    {
        bool pointerDown{ false };
        bool hovered{ false };
        bool wasDragging{ false };
        double startX{ 0.0 };
        double tileWidth{ 280.0 };
        int startVol{ 0 };
        int currentVol{ 0 };
        bool currentMuted{ false };
        int lastSentVol{ -1 };
        ULONGLONG lastSendTick{ 0 };
        bool trailingPending{ false };
        DispatcherQueueTimer trailingTimer{ nullptr };
    };
    auto mst = std::make_shared<MicCardDragState>();
    mst->startVol = initVol;
    mst->currentVol = initVol;
    mst->currentMuted = initMuted;

    auto weakCard = winrt::make_weak(headerCard);
    auto weakFill = winrt::make_weak(fillBar);
    auto weakMicIcon = winrt::make_weak(micMuteIcon);
    auto weakName = winrt::make_weak(nameTb);
    auto weakGain = winrt::make_weak(gainTb);
    UiPalette const paletteCopy = m_palette;

    auto updateMicVisual = [weakCard, weakFill, weakMicIcon, weakName, weakGain, paletteCopy, hasMic](int vol, bool isMuted) {
        auto strongCard = weakCard.get();
        auto strongFill = weakFill.get();
        auto const mutedColor = DeckMutedText(paletteCopy);
        double const w = (strongCard && strongCard.ActualWidth() > 1.0) ? strongCard.ActualWidth() : 280.0;
        if (strongFill)
        {
            double const fillW = (!hasMic || isMuted) ? 0.0 : (w * (static_cast<double>(std::clamp(vol, 0, 100)) / 100.0));
            strongFill.Width(fillW);
            strongFill.BorderBrush(Ui::Brush((hasMic && !isMuted && vol > 0) ? paletteCopy.Hairline : Ui::Rgba(0, 0, 0, 0)));
        }
        if (auto ic = weakMicIcon.get())
        {
            ic.Glyph(hstring(isMuted ? kGlyphMicOff : kGlyphMic));
            ic.Foreground(Ui::Brush(isMuted ? mutedColor : paletteCopy.Ink));
        }
        if (auto lb = weakName.get())
        {
            lb.Foreground(Ui::Brush(isMuted ? mutedColor : paletteCopy.Ink));
        }
        if (auto gt = weakGain.get(); gt && hasMic)
        {
            gt.Text(hstring(std::to_wstring(std::clamp(vol, 0, 100)) + L"%"));
            gt.TextDecorations(isMuted ? TextDecorations::Strikethrough : TextDecorations::None);
            gt.Foreground(Ui::Brush(isMuted ? mutedColor : paletteCopy.Ink));
        }
    };

    headerCard.SizeChanged([mst, updateMicVisual](auto const&, SizeChangedEventArgs const& args) {
        double const w = static_cast<double>(args.NewSize().Width);
        if (w > 1.0)
        {
            mst->tileWidth = w;
            updateMicVisual(mst->currentVol, mst->currentMuted);
        }
    });

    headerCard.PointerEntered([alive = m_alive, mst, weakCard, hoverBg](auto const&, auto const&) {
        if (!*alive) return;
        mst->hovered = true;
        if (auto strong = weakCard.get())
        {
            strong.Background(Ui::Brush(hoverBg));
        }
    });

    headerCard.PointerExited([alive = m_alive, mst, weakCard, baseBg](auto const&, auto const&) {
        if (!*alive) return;
        mst->hovered = false;
        if (!mst->pointerDown)
        {
            if (auto strong = weakCard.get())
            {
                strong.Background(Ui::Brush(baseBg));
            }
        }
    });

    headerCard.PointerPressed([alive = m_alive, mst, weakCard](auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive) return;
        auto strong = weakCard.get();
        if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;

        mst->pointerDown = true;
        mst->wasDragging = false;
        mst->startX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        mst->tileWidth = std::max(120.0, strong.ActualWidth());
        mst->startVol = mst->currentVol;
        mst->lastSentVol = -1;
        mst->lastSendTick = 0;
        strong.CapturePointer(args.Pointer());
        args.Handled(true);
    });

    headerCard.PointerMoved([this, alive = m_alive, mst, weakCard, updateMicVisual, activeMicId, hasMic, paletteCopy](
                                auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive || !mst->pointerDown || !hasMic) return;
        auto strong = weakCard.get();
        if (!strong) return;

        double const curX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        double const dx = curX - mst->startX;
        bool justStartedDrag = false;
        if (!mst->wasDragging)
        {
            if (std::abs(dx) < 4.0) return;
            mst->wasDragging = true;
            justStartedDrag = true;
            m_anyTileDragging = true;
            strong.BorderBrush(Ui::Brush(paletteCopy.Ink));
        }

        double const denom = std::max(120.0, mst->tileWidth);
        int const nextVol = std::clamp(
            static_cast<int>(std::lround(static_cast<double>(mst->startVol) + (dx * 100.0 / denom))),
            0,
            100);
        mst->currentVol = nextVol;
        mst->currentMuted = false;
        updateMicVisual(nextVol, false);

        ULONGLONG const now = ::GetTickCount64();
        if (justStartedDrag
            || (nextVol != mst->lastSentVol
                && (mst->lastSendTick == 0ULL || (now - mst->lastSendTick) >= kDragPreviewThrottleMs)))
        {
            mst->lastSendTick = now;
            mst->lastSentVol = nextVol;
            mst->trailingPending = false;
            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMicVolume, activeMicId, "", nextVol, true);
        }
        else if (nextVol != mst->lastSentVol)
        {
            mst->trailingPending = true;
            if (!mst->trailingTimer)
            {
                if (auto dq = DispatcherQueue::GetForCurrentThread())
                {
                    mst->trailingTimer = dq.CreateTimer();
                    mst->trailingTimer.Interval(std::chrono::milliseconds(kDragPreviewThrottleMs));
                    mst->trailingTimer.IsRepeating(false);
                    std::weak_ptr<MicCardDragState> weakMst = mst;
                    mst->trailingTimer.Tick([this, alive, weakMst, activeMicId](auto const&, auto const&) {
                        auto s = weakMst.lock();
                        if (!s || !*alive || !s->pointerDown || !s->trailingPending) return;
                        s->trailingPending = false;
                        if (s->currentVol != s->lastSentVol)
                        {
                            s->lastSendTick = ::GetTickCount64();
                            s->lastSentVol = s->currentVol;
                            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMicVolume, activeMicId, "", s->currentVol, true);
                        }
                    });
                    RegisterDragTimer(mst->trailingTimer);
                }
            }
            if (mst->trailingTimer && !mst->trailingTimer.IsRunning())
            {
                mst->trailingTimer.Start();
            }
        }
        args.Handled(true);
    });

    uint64_t const micDragEpoch = m_dragEpoch;
    auto finishMicCard = [this, alive = m_alive, mst, weakCard, baseBg, hoverBg, activeMicId, hasMic, micDragEpoch](
                             bool isRelease, PointerRoutedEventArgs const* argsPtr) {
        if (!*alive || !mst->pointerDown) return;
        mst->pointerDown = false;
        mst->trailingPending = false;
        if (mst->trailingTimer)
        {
            mst->trailingTimer.Stop();
            mst->trailingTimer = nullptr;
        }
        auto strong = weakCard.get();
        if (strong && argsPtr != nullptr)
        {
            strong.ReleasePointerCapture(argsPtr->Pointer());
        }
        bool const inside = (strong && argsPtr != nullptr) && LiquidGlass::Detail::IsPointerInside(*argsPtr, strong);
        if (strong)
        {
            strong.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
            strong.Background(Ui::Brush((mst->hovered && inside) ? hoverBg : baseBg));
        }

        bool const wasDragging = mst->wasDragging;
        mst->wasDragging = false;
        if (m_dragEpoch != micDragEpoch) return;
        if (wasDragging && hasMic)
        {
            m_anyTileDragging = false;
            EmitAudioCommand(TrayProtocol::AudioUiOp::SetMicVolume, activeMicId, "", mst->currentVol, false);
            if (m_pendingUpdateAfterDrag)
            {
                m_pendingUpdateAfterDrag = false;
                RebuildAll(false);
            }
        }
        else if (isRelease && inside)
        {
            m_micExpanded = !m_micExpanded;
            if (m_sendScalar)
            {
                m_sendScalar(TrayProtocol::Command::SetAudioMicExpanded, m_micExpanded ? 1 : 0);
            }
            RebuildAll(true);
            NotifyLayoutChanged();
        }
    };

    headerCard.PointerReleased([finishMicCard](auto const&, PointerRoutedEventArgs const& args) {
        finishMicCard(true, &args);
        args.Handled(true);
    });
    headerCard.PointerCanceled([finishMicCard](auto const&, auto const&) {
        finishMicCard(false, nullptr);
    });
    headerCard.PointerCaptureLost([finishMicCard](auto const&, auto const&) {
        finishMicCard(false, nullptr);
    });

    boxStack.Children().Append(headerCard);

    // —— 展开态：按物理连接主机归属分组的 3 列等宽圆角 12 DIP 输入卡片网格 + 发送至主机剪影切换行 ——
    if (m_micExpanded)
    {
        Border divider;
        divider.Height(0.5);
        divider.Background(Ui::Brush(m_palette.Hairline));
        divider.Margin(Thickness{ 8.0, 0.0, 8.0, 0.0 });
        boxStack.Children().Append(divider);

        StackPanel micSet;
        micSet.Orientation(Orientation::Vertical);
        micSet.Spacing(8.0);
        micSet.Padding(Thickness{ 8.0, 9.0, 8.0, 9.0 });

        auto const micGroups = CollectGroupedMics();
        if (!micGroups.empty())
        {
            for (size_t gi = 0; gi < micGroups.size(); ++gi)
            {
                micSet.Children().Append(CreateHostGroupHeader(micGroups[gi].hostTitle, gi == 0, m_palette));

                Grid micGrid;
                micGrid.ColumnSpacing(6.0);
                micGrid.RowSpacing(6.0);
                AddCol(micGrid, GridUnitType::Star, 1.0);
                AddCol(micGrid, GridUnitType::Star, 1.0);
                AddCol(micGrid, GridUnitType::Star, 1.0);

                size_t const groupCount = micGroups[gi].micIndices.size();
                size_t const numRows = (groupCount + 2u) / 3u;
                for (size_t r = 0; r < numRows; ++r)
                {
                    AddRow(micGrid, GridUnitType::Auto, 0.0);
                }

                for (size_t k = 0; k < groupCount; ++k)
                {
                    int const mi = micGroups[gi].micIndices[k];
                    auto const& m = m_snapshot.audioMics[mi];
                    bool const selected = (mi == activeMicIdx);
                    bool const micMuted = m.muted || !m.online;
                    std::wstring mName = Utf8ToWideLocal(m.name);
                    if (mName.empty()) mName = L"麦克风";
                    std::string const micId(m.globalId);

                    Border card;
                    card.Height(50.0);
                    card.CornerRadius(LiquidGlass::UniformRadius(12.0));
                    card.Padding(Thickness{ 6.0, 5.0, 6.0, 5.0 });
                    card.BorderThickness(LiquidGlass::UniformThickness(1.0));
                    auto const bg = selected ? m_palette.InkCapsuleFill : DeckSurfaceSolid(m_palette);
                    auto const cardHover = selected ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
                    auto const fg = selected
                        ? m_palette.InkCapsuleText
                        : (m.online ? m_palette.Ink : DeckMutedText(m_palette));
                    card.Background(Ui::Brush(bg));
                    card.BorderBrush(Ui::Brush(selected ? Ui::Rgba(0, 0, 0, 0) : m_palette.Hairline));
                    SetTooltipAndName(
                        card,
                        micGroups[gi].hostTitle + L" · " + mName
                            + (selected ? L"（当前输入）" : L" · 点击设为当前输入"));

                    StackPanel inner;
                    inner.Orientation(Orientation::Vertical);
                    inner.HorizontalAlignment(HorizontalAlignment::Center);
                    inner.VerticalAlignment(VerticalAlignment::Center);
                    inner.Spacing(3.0);
                    inner.IsHitTestVisible(false);

                    StackPanel iconRow;
                    iconRow.Orientation(Orientation::Horizontal);
                    iconRow.HorizontalAlignment(HorizontalAlignment::Center);
                    iconRow.VerticalAlignment(VerticalAlignment::Center);
                    iconRow.Spacing(4.0);
                    iconRow.Children().Append(MakeIcon(micMuted ? kGlyphMicOff : kGlyphMic, 14.0, fg));
                    if (selected && !micMuted)
                    {
                        iconRow.Children().Append(MakeDot(5.0, m_palette.Jade));
                    }
                    inner.Children().Append(iconRow);

                    TextBlock tb;
                    tb.Text(hstring(mName));
                    tb.FontSize(12.0);
                    tb.FontWeight(FontWeights::SemiBold());
                    tb.Foreground(Ui::Brush(fg));
                    tb.HorizontalAlignment(HorizontalAlignment::Center);
                    tb.MaxLines(1);
                    tb.TextTrimming(TextTrimming::CharacterEllipsis);
                    inner.Children().Append(tb);

                    card.Child(inner);

                    BindSimpleHoverClick(card, m_alive, bg, cardHover, [this, micId]() {
                        EmitAudioCommand(TrayProtocol::AudioUiOp::SelectActiveMic, micId, "", 0, false);
                    });

                    Grid::SetRow(card, static_cast<int>(k / 3u));
                    Grid::SetColumn(card, static_cast<int>(k % 3u));
                    micGrid.Children().Append(card);
                }
                micSet.Children().Append(micGrid);
            }
        }
        else
        {
            TextBlock noMicTb;
            noMicTb.Text(L"未检测到麦克风设备");
            noMicTb.FontSize(12.0);
            noMicTb.Foreground(Ui::Brush(DeckMutedText(m_palette)));
            micSet.Children().Append(noMicTb);
        }

        // 「发送至」主机切换行（桌面剪影 + 勾选/加号图标，完整主机名放悬浮提示）
        if (!visibleHosts.empty())
        {
            TextBlock sendHead;
            sendHead.Text(L"发送至");
            sendHead.FontSize(12.0);
            sendHead.FontWeight(FontWeights::SemiBold());
            sendHead.Foreground(Ui::Brush(m_palette.Titanium));
            sendHead.Margin(Thickness{ 2.0, 2.0, 0.0, 0.0 });
            micSet.Children().Append(sendHead);

            Grid sendRow;
            sendRow.ColumnSpacing(6.0);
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
                btn.BorderThickness(LiquidGlass::UniformThickness(1.0));
                auto const bg = on ? m_palette.InkCapsuleFill : DeckSurfaceSolid(m_palette);
                auto const btnHover = on ? m_palette.InkCapsuleFill : DeckTileHover(m_palette);
                auto const fg = on ? m_palette.InkCapsuleText : m_palette.Ink;
                btn.Background(Ui::Brush(bg));
                btn.BorderBrush(Ui::Brush(on ? Ui::Rgba(0, 0, 0, 0) : m_palette.Hairline));
                SetTooltipAndName(
                    btn,
                    L"发送麦克风音频至 " + HostDisplayFull(hi) + (on ? L"（已开启）" : L"（未开启）"));

                StackPanel inner;
                inner.Orientation(Orientation::Horizontal);
                inner.HorizontalAlignment(HorizontalAlignment::Center);
                inner.VerticalAlignment(VerticalAlignment::Center);
                inner.Spacing(6.0);
                inner.IsHitTestVisible(false);

                auto sil = LiquidGlass::CreateDesktopSilhouette(18.0, IsHostMac(hi), fg);
                inner.Children().Append(sil.root);
                inner.Children().Append(MakeIcon(on ? kGlyphCheck : kGlyphPlus, 12.0, fg));
                btn.Child(inner);

                BindSimpleHoverClick(btn, m_alive, bg, btnHover, [this, hostId]() {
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
// 共用实时输出读数（图标优先：设备图标 + 绿点 + 主机剪影 + 翡翠有效 %，整行悬浮完整信息）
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

    Border titleWrap;
    titleWrap.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    titleWrap.HorizontalAlignment(HorizontalAlignment::Left);
    titleWrap.VerticalAlignment(VerticalAlignment::Center);
    SetTooltipAndName(titleWrap, L"实时有效输出音量");

    StackPanel titleRow;
    titleRow.Orientation(Orientation::Horizontal);
    titleRow.Spacing(5.0);
    titleRow.VerticalAlignment(VerticalAlignment::Center);
    titleRow.IsHitTestVisible(false);
    titleRow.Children().Append(MakeIcon(kGlyphSpeaker, 12.5, m_palette.Titanium));

    TextBlock outTitle;
    outTitle.Text(L"输出");
    outTitle.FontSize(12.0);
    outTitle.FontWeight(FontWeights::SemiBold());
    outTitle.Foreground(Ui::Brush(m_palette.Titanium));
    outTitle.VerticalAlignment(VerticalAlignment::Center);
    titleRow.Children().Append(outTitle);
    titleWrap.Child(titleRow);
    Grid::SetColumn(titleWrap, 0);
    footHead.Children().Append(titleWrap);

    if (m_snapshot.aecCurrentlyActive)
    {
        Border aecPill;
        aecPill.CornerRadius(LiquidGlass::UniformRadius(10.0));
        aecPill.Padding(Thickness{ 8.0, 2.0, 8.0, 2.0 });
        aecPill.Background(Ui::Brush(m_palette.JadeWash));
        SetTooltipAndName(aecPill, L"自动回声消除运行中");

        StackPanel aecRow;
        aecRow.Orientation(Orientation::Horizontal);
        aecRow.Spacing(4.0);
        aecRow.VerticalAlignment(VerticalAlignment::Center);
        aecRow.IsHitTestVisible(false);
        aecRow.Children().Append(MakeIcon(kGlyphWave, 11.5, m_palette.JadeText));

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
    rowsStack.Spacing(3.0);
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
        if (outName.empty()) outName = L"扬声器";
        std::wstring hostOwner = ResolveHostTitleById(o.hostId, o.hostShortName);

        Grid row;
        row.MinHeight(24.0);
        row.ColumnSpacing(8.0);
        row.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        AddCol(row, GridUnitType::Star, 1.0);
        AddCol(row, GridUnitType::Auto, 0.0);

        StackPanel leftSide;
        leftSide.Orientation(Orientation::Horizontal);
        leftSide.Spacing(6.0);
        leftSide.VerticalAlignment(VerticalAlignment::Center);
        leftSide.IsHitTestVisible(false);
        leftSide.Children().Append(MakeIcon(
            OutputKindGlyph(o.kind),
            13.0,
            live ? m_palette.Ink : DeckMutedText(m_palette)));
        if (live)
        {
            leftSide.Children().Append(MakeDot(5.5, m_palette.Jade));
        }

        TextBlock nameTb;
        nameTb.Text(hstring(outName));
        nameTb.FontSize(12.5);
        nameTb.Foreground(Ui::Brush(live ? m_palette.Ink : DeckMutedText(m_palette)));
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
        rightSide.IsHitTestVisible(false);

        std::wstring tipDetail;
        for (int hi : visibleHosts)
        {
            if ((mask & (1u << static_cast<uint32_t>(hi))) == 0u) continue;
            auto const& h = m_snapshot.audioHosts[hi];
            int const eff = EffectiveVolume(oi, hi);
            bool const anyMuted = h.muted || o.muted || o.suspendedByDisconnect || !o.online;

            StackPanel sigItem;
            sigItem.Orientation(Orientation::Horizontal);
            sigItem.VerticalAlignment(VerticalAlignment::Center);
            sigItem.Spacing(4.0);

            auto sil = LiquidGlass::CreateDesktopSilhouette(
                14.0, IsHostMac(hi), eff > 0 ? m_palette.Titanium : DeckMutedText(m_palette));
            sigItem.Children().Append(sil.root);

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

            if (!tipDetail.empty()) tipDetail += L" + ";
            tipDetail += HostDisplayFull(hi) + L" "
                + (eff > 0 ? (std::to_wstring(eff) + L"%") : (anyMuted ? L"静音" : L"0%"));
        }

        SetTooltipAndName(row, hostOwner + L" · " + outName + L" · " + tipDetail);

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
