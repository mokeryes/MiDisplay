#include "pch.h"

#include "AudioMixerDeckControl.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <winrt/Windows.UI.ViewManagement.h>

#include "AudioMixerProtocol.h"
#include "LiquidGlass.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Text::FontWeights;

namespace
{
    constexpr double kDeckCardWidth = 344.0;
    constexpr double kDeckCardRadius = 24.0;
    constexpr double kDeckCardPadding = 10.0;
    constexpr double kDeckColumnsHeight = 312.0;
    constexpr double kDeckColumnGap = 7.0;
    constexpr double kDeckInnerNetWidth = 310.0; // 324 - 7*2
    constexpr double kExpandedColWidth = 198.0;
    constexpr double kCollapsedColWidth = 56.0;
    constexpr double kAllClosedColWidth = kDeckInnerNetWidth / 3.0; // 103.3333
    constexpr double kCurtainHandleHeight = 30.0;
    constexpr double kColAnimDurationMs = 380.0;
    constexpr double kCurtainAnimDurationMs = 420.0;

    // Segoe Fluent Icons 字形（严禁 Emoji）
    constexpr wchar_t const* kGlyphMic = L"\uE720";
    constexpr wchar_t const* kGlyphMicOff = L"\uEC54";
    constexpr wchar_t const* kGlyphComputer = L"\uE7F4";
    constexpr wchar_t const* kGlyphSpeaker = L"\uE767";
    constexpr wchar_t const* kGlyphHeadphone = L"\uE7F6";

    winrt::Windows::UI::Color DeckSurfaceColor(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::Rgba(0xEB, 0x1F, 0x1F, 0x24)
            : Ui::Rgba(0xEB, 0xFF, 0xFF, 0xFF);
    }

    winrt::Windows::UI::Color DeckSurfaceSolidColor(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x23, 0x23, 0x29) : Ui::Rgb(0xFF, 0xFF, 0xFF);
    }

    winrt::Windows::UI::Color DeckTileColor(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x2A, 0x2A, 0x32) : Ui::Rgb(0xF2, 0xF2, 0xF5);
    }

    winrt::Windows::UI::Color DeckTileHoverColor(UiPalette const& p) noexcept
    {
        return p.IsDark ? Ui::Rgb(0x33, 0x33, 0x3D) : Ui::Rgb(0xEA, 0xEA, 0xEF);
    }

    winrt::Windows::UI::Color DeckHairStrongColor(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::WithAlpha(Ui::Rgb(0xFF, 0xFF, 0xFF), 0.16)
            : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.15);
    }

    winrt::Windows::UI::Color DeckScrubFillActive(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::WithAlpha(Ui::Rgb(0xF2, 0xF2, 0xF5), 0.16)
            : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.13);
    }

    winrt::Windows::UI::Color DeckScrubFillMuted(UiPalette const& p) noexcept
    {
        return p.IsDark
            ? Ui::WithAlpha(Ui::Rgb(0xFF, 0xFF, 0xFF), 0.04)
            : Ui::WithAlpha(Ui::Rgb(0x11, 0x11, 0x14), 0.04);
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

    void BindSimpleClick(
        Border const& target,
        std::shared_ptr<bool> const& alive,
        std::function<void()> onClick)
    {
        auto pressed = std::make_shared<bool>(false);
        auto weakTarget = winrt::make_weak(target);

        target.PointerPressed([alive, pressed, weakTarget](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
            *pressed = true;
            strong.CapturePointer(args.Pointer());
            args.Handled(true);
        });

        target.PointerReleased([alive, pressed, weakTarget, onClick](auto const&, PointerRoutedEventArgs const& args) {
            if (!*alive) return;
            auto strong = weakTarget.get();
            if (!strong || !*pressed) return;
            *pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool const inside = LiquidGlass::Detail::IsPointerInside(args, strong);
            args.Handled(true);
            if (inside && onClick)
            {
                onClick();
            }
        });

        auto cancel = [alive, pressed](auto const&, auto const&) {
            if (!*alive) return;
            *pressed = false;
        };
        target.PointerCanceled(cancel);
        target.PointerCaptureLost(cancel);
    }

    std::string FindLocalAudioHostId(TrayProtocol::Snapshot const& snap)
    {
        int const hostCount = std::clamp(snap.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
        for (int i = 0; i < hostCount; ++i)
        {
            if (snap.audioHosts[i].isLocal && snap.audioHosts[i].hostId[0] != '\0')
            {
                return std::string(snap.audioHosts[i].hostId);
            }
        }
        return {};
    }

    TextBlock CreatePhysicalHostGroupHeader(
        std::string const& hostId,
        std::wstring const& hostShortName,
        std::string const& localHostId,
        bool isFirstGroup,
        UiPalette const& palette)
    {
        bool const isLocal = (!localHostId.empty() && hostId == localHostId);
        std::wstring label = isLocal ? L"本机" : L"对端";
        if (!hostShortName.empty())
        {
            label += L" · ";
            label += hostShortName;
        }

        TextBlock header;
        header.Text(hstring(label));
        header.FontSize(10.5);
        header.FontWeight(FontWeights::SemiBold());
        header.MaxLines(1);
        header.TextTrimming(TextTrimming::CharacterEllipsis);
        header.Foreground(Ui::Brush(palette.Titanium));
        header.Margin(Thickness{ 2.0, isFirstGroup ? 0.0 : 8.0, 2.0, 0.0 });
        return header;
    }
} // namespace

AudioMixerDeckControl::AudioMixerDeckControl(
    UiPalette const& palette,
    SendAudioCommand sendAudio,
    SendScalarCommand sendScalar)
    : m_palette(palette)
    , m_sendAudio(std::move(sendAudio))
    , m_sendScalar(std::move(sendScalar))
    , m_lastPaletteDark(palette.IsDark)
{
    BuildUi();
    ApplyPalette(palette);
    UpdateColumnLayoutImmediate();
    UpdateCurtainPositionImmediate();
}

AudioMixerDeckControl::~AudioMixerDeckControl()
{
    *m_alive = false;
    if (m_colAnimTimer)
    {
        m_colAnimTimer.Stop();
        m_colAnimTimer = nullptr;
    }
    if (m_curtainAnimTimer)
    {
        m_curtainAnimTimer.Stop();
        m_curtainAnimTimer = nullptr;
    }
}

double AudioMixerDeckControl::EvalEaseOutCubicBezier(double t) noexcept
{
    // cubic-bezier(0.22, 1.0, 0.36, 1.0)
    double const clamped = std::clamp(t, 0.0, 1.0);
    if (clamped <= 0.0) return 0.0;
    if (clamped >= 1.0) return 1.0;

    constexpr double x1 = 0.22;
    constexpr double y1 = 1.0;
    constexpr double x2 = 0.36;
    constexpr double y2 = 1.0;

    auto bezierX = [](double u) noexcept {
        double const inv = 1.0 - u;
        return 3.0 * inv * inv * u * x1 + 3.0 * inv * u * u * x2 + u * u * u;
    };
    auto bezierY = [](double u) noexcept {
        double const inv = 1.0 - u;
        return 3.0 * inv * inv * u * y1 + 3.0 * inv * u * u * y2 + u * u * u;
    };

    double lo = 0.0;
    double hi = 1.0;
    for (int i = 0; i < 14; ++i)
    {
        double const mid = 0.5 * (lo + hi);
        if (bezierX(mid) < clamped)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }
    return bezierY(0.5 * (lo + hi));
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
    if (!s || s[0] == '\0') return {};
    int const len = ::MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len - 1);
    return out;
}

wchar_t const* AudioMixerDeckControl::OutputKindGlyph(int kind) noexcept
{
    switch (static_cast<AudioMixer::AudioEndpointKind>(kind))
    {
    case AudioMixer::AudioEndpointKind::Headphones:
        return kGlyphHeadphone;
    case AudioMixer::AudioEndpointKind::DisplaySpeaker:
        return kGlyphComputer;
    default:
        return kGlyphSpeaker;
    }
}

void AudioMixerDeckControl::EmitAudioCommand(
    TrayProtocol::AudioUiOp op,
    std::string const& targetId,
    int value,
    bool isPreview)
{
    if (!m_sendAudio) return;
    TrayProtocol::AudioMixerCommandPayload payload{};
    payload.op = op;
    payload.value = value;
    payload.isPreview = isPreview;
    size_t const copyLen = std::min(targetId.size(), std::size(payload.targetId) - 1);
    if (copyLen > 0)
    {
        std::memcpy(payload.targetId, targetId.data(), copyLen);
    }
    payload.targetId[copyLen] = '\0';
    m_sendAudio(payload);
}

void AudioMixerDeckControl::BuildUi()
{
    m_rootCard = Border();
    m_rootCard.Width(kDeckCardWidth);
    m_rootCard.CornerRadius(LiquidGlass::UniformRadius(kDeckCardRadius));
    m_rootCard.Padding(LiquidGlass::UniformThickness(kDeckCardPadding));
    m_rootCard.BorderThickness(LiquidGlass::UniformThickness(0.5));

    StackPanel cardStack;
    cardStack.Spacing(8.0);

    // 三栏水平轨道（固定高 312 DIP，净宽 324 = 310 + 7*2）
    m_columnsGrid = Grid();
    m_columnsGrid.Height(kDeckColumnsHeight);
    m_columnsGrid.Width(kDeckCardWidth - kDeckCardPadding * 2.0);

    for (int i = 0; i < 3; ++i)
    {
        m_colDefs[static_cast<size_t>(i)] = ColumnDefinition();
        m_colDefs[static_cast<size_t>(i)].Width(GridLength{ m_colCurrentW[static_cast<size_t>(i)], GridUnitType::Pixel });
        m_columnsGrid.ColumnDefinitions().Append(m_colDefs[static_cast<size_t>(i)]);
        if (i < 2)
        {
            ColumnDefinition gap;
            gap.Width(GridLength{ kDeckColumnGap, GridUnitType::Pixel });
            m_columnsGrid.ColumnDefinitions().Append(gap);
        }
    }

    for (int col = 0; col < 3; ++col)
    {
        auto& colBorder = m_colBorders[static_cast<size_t>(col)];
        colBorder = Border();
        colBorder.CornerRadius(LiquidGlass::UniformRadius(16.0));
        colBorder.BorderThickness(LiquidGlass::UniformThickness(1.0));
        AttachBoundsClip(colBorder);

        Grid colRoot;
        colRoot.HorizontalAlignment(HorizontalAlignment::Stretch);
        colRoot.VerticalAlignment(VerticalAlignment::Stretch);

        m_collapsedViews[static_cast<size_t>(col)] = Grid();
        m_expandedViews[static_cast<size_t>(col)] = Grid();

        BuildCollapsedPillar(col);
        colRoot.Children().Append(m_collapsedViews[static_cast<size_t>(col)]);
        colRoot.Children().Append(m_expandedViews[static_cast<size_t>(col)]);
        colBorder.Child(colRoot);

        // 闭合态悬停高亮
        colBorder.PointerEntered([this, alive = m_alive, col](auto const&, auto const&) {
            if (!*alive) return;
            m_colHovered[static_cast<size_t>(col)] = true;
            RefreshColumnChrome();
        });
        colBorder.PointerExited([this, alive = m_alive, col](auto const&, auto const&) {
            if (!*alive) return;
            m_colHovered[static_cast<size_t>(col)] = false;
            RefreshColumnChrome();
        });

        Grid::SetColumn(colBorder, col * 2);
        m_columnsGrid.Children().Append(colBorder);
    }

    BuildMicExpandedBody();
    BuildHostsExpandedBody();
    BuildOutputsExpandedBody();

    cardStack.Children().Append(m_columnsGrid);

    // 底部 14 DIP 极简手势提示条
    Grid footerRow;
    footerRow.Height(14.0);
    footerRow.Padding(Thickness{ 4.0, 0.0, 4.0, 0.0 });
    AddCol(footerRow, GridUnitType::Star, 1.0);
    AddCol(footerRow, GridUnitType::Auto, 0.0);

    m_footerLeftText = TextBlock();
    m_footerLeftText.Text(L"点栏顶图标展开/折叠");
    m_footerLeftText.FontSize(10.5);
    m_footerLeftText.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(m_footerLeftText, 0);
    footerRow.Children().Append(m_footerLeftText);

    m_footerRightText = TextBlock();
    m_footerRightText.Text(L"单击静音 · 按住横拖调音量");
    m_footerRightText.FontSize(10.5);
    m_footerRightText.VerticalAlignment(VerticalAlignment::Center);
    m_footerRightText.HorizontalAlignment(HorizontalAlignment::Right);
    Grid::SetColumn(m_footerRightText, 1);
    footerRow.Children().Append(m_footerRightText);

    cardStack.Children().Append(footerRow);
    m_rootCard.Child(cardStack);
}

void AudioMixerDeckControl::BuildCollapsedPillar(int colIndex)
{
    auto const idx = static_cast<size_t>(colIndex);
    Grid& pillar = m_collapsedViews[idx];
    pillar.Padding(Thickness{ 4.0, 10.0, 4.0, 10.0 });
    pillar.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

    AddRow(pillar, GridUnitType::Auto, 0.0); // 0: 26x26 图标井
    AddRow(pillar, GridUnitType::Auto, 0.0); // 1: 状态点阵列
    AddRow(pillar, GridUnitType::Star, 1.0); // 2: 竖向水位柱
    AddRow(pillar, GridUnitType::Auto, 0.0); // 3: 底部摘要数字

    Border iconWell;
    iconWell.Width(26.0);
    iconWell.Height(26.0);
    iconWell.CornerRadius(LiquidGlass::UniformRadius(8.0));
    iconWell.HorizontalAlignment(HorizontalAlignment::Center);
    iconWell.Margin(Thickness{ 0.0, 0.0, 0.0, 10.0 });

    FontIcon icon;
    icon.FontFamily(LiquidGlass::IconFontFamily());
    icon.Glyph(colIndex == 0 ? kGlyphMic : (colIndex == 1 ? kGlyphComputer : kGlyphSpeaker));
    icon.FontSize(13.0);
    icon.HorizontalAlignment(HorizontalAlignment::Center);
    icon.VerticalAlignment(VerticalAlignment::Center);
    iconWell.Child(icon);

    m_collapsedIconWells[idx] = iconWell;
    m_collapsedIcons[idx] = icon;
    Grid::SetRow(iconWell, 0);
    pillar.Children().Append(iconWell);

    StackPanel dots;
    dots.Orientation(Orientation::Vertical);
    dots.Spacing(4.0);
    dots.HorizontalAlignment(HorizontalAlignment::Center);
    dots.Margin(Thickness{ 0.0, 0.0, 0.0, 8.0 });
    m_collapsedDotsPanels[idx] = dots;
    Grid::SetRow(dots, 1);
    pillar.Children().Append(dots);

    Border meterTrack;
    meterTrack.Width(8.0);
    meterTrack.MaxHeight(120.0);
    meterTrack.CornerRadius(LiquidGlass::UniformRadius(4.0));
    meterTrack.HorizontalAlignment(HorizontalAlignment::Center);
    meterTrack.VerticalAlignment(VerticalAlignment::Stretch);
    meterTrack.Margin(Thickness{ 0.0, 2.0, 0.0, 8.0 });

    Grid meterInner;
    meterInner.VerticalAlignment(VerticalAlignment::Stretch);
    Border meterFill;
    meterFill.Width(8.0);
    meterFill.Height(0.0);
    meterFill.CornerRadius(LiquidGlass::UniformRadius(4.0));
    meterFill.VerticalAlignment(VerticalAlignment::Bottom);
    meterInner.Children().Append(meterFill);
    meterTrack.Child(meterInner);

    m_collapsedMeterTracks[idx] = meterTrack;
    m_collapsedMeterFills[idx] = meterFill;
    Grid::SetRow(meterTrack, 2);
    pillar.Children().Append(meterTrack);

    TextBlock summary;
    summary.FontSize(10.5);
    summary.FontWeight(FontWeights::SemiBold());
    summary.HorizontalAlignment(HorizontalAlignment::Center);
    summary.TextAlignment(TextAlignment::Center);
    LiquidGlass::SetTabularDigits(summary);
    summary.Text(colIndex == 0 ? L"70%" : (colIndex == 1 ? L"1/1" : L"0 路"));
    m_collapsedSummaryTexts[idx] = summary;
    Grid::SetRow(summary, 3);
    pillar.Children().Append(summary);

    // 整柱点击展开
    auto pressed = std::make_shared<bool>(false);
    auto weakPillar = winrt::make_weak(pillar);
    pillar.PointerPressed([alive = m_alive, pressed, weakPillar](auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive) return;
        auto strong = weakPillar.get();
        if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
        *pressed = true;
        strong.CapturePointer(args.Pointer());
        args.Handled(true);
    });
    pillar.PointerReleased([this, alive = m_alive, pressed, weakPillar, colIndex](auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive) return;
        auto strong = weakPillar.get();
        if (!strong || !*pressed) return;
        *pressed = false;
        strong.ReleasePointerCapture(args.Pointer());
        bool const inside = LiquidGlass::Detail::IsPointerInside(args, strong);
        args.Handled(true);
        if (inside)
        {
            SetExpandedColumn(colIndex, true);
        }
    });
    auto cancel = [alive = m_alive, pressed](auto const&, auto const&) {
        if (!*alive) return;
        *pressed = false;
    };
    pillar.PointerCanceled(cancel);
    pillar.PointerCaptureLost(cancel);
}

void AudioMixerDeckControl::BuildMicExpandedBody()
{
    Grid& root = m_expandedViews[0];
    root.Padding(Thickness{ 9.0, 10.0, 9.0, 9.0 });
    AddRow(root, GridUnitType::Auto, 0.0); // 0: ColHead
    AddRow(root, GridUnitType::Star, 1.0); // 1: MicExpandedShell

    // 栏头
    Grid head;
    head.MinHeight(26.0);
    head.Margin(Thickness{ 0.0, 0.0, 0.0, 8.0 });
    AddCol(head, GridUnitType::Star, 1.0);
    AddCol(head, GridUnitType::Auto, 0.0);

    Border headLeftClick;
    headLeftClick.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    StackPanel headLeft;
    headLeft.Orientation(Orientation::Horizontal);
    headLeft.Spacing(6.0);
    headLeft.VerticalAlignment(VerticalAlignment::Center);
    headLeft.IsHitTestVisible(false);

    Border iconWell;
    iconWell.Width(26.0);
    iconWell.Height(26.0);
    iconWell.CornerRadius(LiquidGlass::UniformRadius(8.0));
    FontIcon icon;
    icon.FontFamily(LiquidGlass::IconFontFamily());
    icon.Glyph(kGlyphMic);
    icon.FontSize(13.0);
    icon.HorizontalAlignment(HorizontalAlignment::Center);
    icon.VerticalAlignment(VerticalAlignment::Center);
    iconWell.Child(icon);
    m_expandedIconWells[0] = iconWell;
    m_expandedIcons[0] = icon;
    headLeft.Children().Append(iconWell);

    TextBlock title;
    title.Text(L"麦克风");
    title.FontSize(12.5);
    title.FontWeight(FontWeights::SemiBold());
    title.VerticalAlignment(VerticalAlignment::Center);
    m_expandedTitles[0] = title;
    headLeft.Children().Append(title);

    headLeftClick.Child(headLeft);
    BindSimpleClick(headLeftClick, m_alive, [this] { SetExpandedColumn(-1, true); });
    Grid::SetColumn(headLeftClick, 0);
    head.Children().Append(headLeftClick);

    m_micActionPill = Border();
    m_micActionPill.CornerRadius(LiquidGlass::UniformRadius(999.0));
    m_micActionPill.Padding(Thickness{ 8.0, 3.0, 8.0, 3.0 });
    m_micActionPill.VerticalAlignment(VerticalAlignment::Center);

    m_micActionPillText = TextBlock();
    m_micActionPillText.Text(L"换麦");
    m_micActionPillText.FontSize(10.5);
    m_micActionPillText.FontWeight(FontWeights::SemiBold());
    m_micActionPillText.IsHitTestVisible(false);
    m_micActionPill.Child(m_micActionPillText);

    BindSimpleClick(m_micActionPill, m_alive, [this] {
        SetMicRevealed(!m_micRevealed, true);
    });
    Grid::SetColumn(m_micActionPill, 1);
    head.Children().Append(m_micActionPill);

    Grid::SetRow(head, 0);
    root.Children().Append(head);

    // 持久化双层揭幕舞台（MicExpandedShell）
    Grid shell;
    AddRow(shell, GridUnitType::Auto, 0.0); // 0: MicPinnedSlot
    AddRow(shell, GridUnitType::Star, 1.0); // 1: MicStage

    m_micPinnedSlot = Border();
    m_micPinnedSlot.Margin(Thickness{ 0.0, 0.0, 0.0, 8.0 });
    Grid::SetRow(m_micPinnedSlot, 0);
    shell.Children().Append(m_micPinnedSlot);

    m_micStageClip = Border();
    m_micStageClip.CornerRadius(LiquidGlass::UniformRadius(12.0));
    AttachBoundsClip(m_micStageClip);

    m_micStage = Grid();
    m_micStage.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_micStage.VerticalAlignment(VerticalAlignment::Stretch);

    // 底层：接收电脑 2 列静态网格（底部留 36 DIP Padding 防把手遮挡）
    ScrollViewer hostsScroller;
    hostsScroller.VerticalScrollMode(ScrollMode::Auto);
    hostsScroller.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
    hostsScroller.HorizontalScrollMode(ScrollMode::Disabled);
    hostsScroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);

    StackPanel hostsLayer;
    hostsLayer.Spacing(6.0);
    hostsLayer.Padding(Thickness{ 0.0, 0.0, 0.0, 36.0 });

    Grid recvHeader;
    AddCol(recvHeader, GridUnitType::Star, 1.0);
    AddCol(recvHeader, GridUnitType::Auto, 0.0);

    m_micReceiversHeaderText = TextBlock();
    m_micReceiversHeaderText.Text(L"收音送往电脑（可多选）");
    m_micReceiversHeaderText.FontSize(10.5);
    m_micReceiversHeaderText.FontWeight(FontWeights::Medium());
    Grid::SetColumn(m_micReceiversHeaderText, 0);
    recvHeader.Children().Append(m_micReceiversHeaderText);

    m_micReceiversCountText = TextBlock();
    m_micReceiversCountText.Text(L"0/0");
    m_micReceiversCountText.FontSize(10.5);
    m_micReceiversCountText.FontWeight(FontWeights::SemiBold());
    LiquidGlass::SetTabularDigits(m_micReceiversCountText);
    Grid::SetColumn(m_micReceiversCountText, 1);
    recvHeader.Children().Append(m_micReceiversCountText);
    hostsLayer.Children().Append(recvHeader);

    m_micReceiversGrid = Grid();
    m_micReceiversGrid.ColumnSpacing(6.0);
    m_micReceiversGrid.RowSpacing(6.0);
    AddCol(m_micReceiversGrid, GridUnitType::Star, 1.0);
    AddCol(m_micReceiversGrid, GridUnitType::Star, 1.0);
    hostsLayer.Children().Append(m_micReceiversGrid);

    hostsScroller.Content(hostsLayer);
    m_micStage.Children().Append(hostsScroller);

    // 上层：OtherMicsCurtain（TranslateTransform 滑动帘幕）
    m_otherMicsCurtain = Border();
    m_otherMicsCurtain.CornerRadius(LiquidGlass::UniformRadius(12.0));
    m_otherMicsCurtain.BorderThickness(LiquidGlass::UniformThickness(1.0));
    m_otherMicsCurtain.HorizontalAlignment(HorizontalAlignment::Stretch);
    m_otherMicsCurtain.VerticalAlignment(VerticalAlignment::Stretch);
    m_curtainTransform = TranslateTransform();
    m_otherMicsCurtain.RenderTransform(m_curtainTransform);

    Grid curtainGrid;
    AddRow(curtainGrid, GridUnitType::Auto, 0.0); // 0: 30 DIP 把手
    AddRow(curtainGrid, GridUnitType::Star, 1.0); // 1: 全网麦克风列表

    m_curtainHandle = Border();
    m_curtainHandle.Height(kCurtainHandleHeight);
    m_curtainHandle.Padding(Thickness{ 8.0, 0.0, 8.0, 0.0 });
    m_curtainHandleText = TextBlock();
    m_curtainHandleText.Text(L"当前仅 1 个可用麦克风");
    m_curtainHandleText.FontSize(10.5);
    m_curtainHandleText.FontWeight(FontWeights::SemiBold());
    m_curtainHandleText.HorizontalAlignment(HorizontalAlignment::Center);
    m_curtainHandleText.VerticalAlignment(VerticalAlignment::Center);
    m_curtainHandleText.IsHitTestVisible(false);
    m_curtainHandle.Child(m_curtainHandleText);

    BindSimpleClick(m_curtainHandle, m_alive, [this] {
        if (m_micRevealed)
        {
            SetMicRevealed(false, true);
        }
        else
        {
            SetMicRevealed(true, true);
        }
    });
    Grid::SetRow(m_curtainHandle, 0);
    curtainGrid.Children().Append(m_curtainHandle);

    ScrollViewer micsScroller;
    micsScroller.VerticalScrollMode(ScrollMode::Auto);
    micsScroller.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
    micsScroller.HorizontalScrollMode(ScrollMode::Disabled);
    micsScroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    micsScroller.Padding(Thickness{ 4.0, 4.0, 4.0, 6.0 });

    m_curtainMicsList = StackPanel();
    m_curtainMicsList.Spacing(6.0);
    micsScroller.Content(m_curtainMicsList);
    Grid::SetRow(micsScroller, 1);
    curtainGrid.Children().Append(micsScroller);

    m_otherMicsCurtain.Child(curtainGrid);
    m_micStage.Children().Append(m_otherMicsCurtain);

    m_micStage.SizeChanged([this, alive = m_alive](auto const&, SizeChangedEventArgs const& args) {
        if (!*alive) return;
        double const h = static_cast<double>(args.NewSize().Height);
        if (h > 40.0 && std::fabs(h - m_micStageHeight) > 0.5)
        {
            m_micStageHeight = h;
            if (!m_curtainAnimTimer || !m_curtainAnimTimer.IsRunning())
            {
                UpdateCurtainPositionImmediate();
            }
        }
    });

    m_micStageClip.Child(m_micStage);
    Grid::SetRow(m_micStageClip, 1);
    shell.Children().Append(m_micStageClip);

    Grid::SetRow(shell, 1);
    root.Children().Append(shell);
}

void AudioMixerDeckControl::BuildHostsExpandedBody()
{
    Grid& root = m_expandedViews[1];
    root.Padding(Thickness{ 9.0, 10.0, 9.0, 9.0 });
    AddRow(root, GridUnitType::Auto, 0.0);
    AddRow(root, GridUnitType::Star, 1.0);

    Grid head;
    head.MinHeight(26.0);
    head.Margin(Thickness{ 0.0, 0.0, 0.0, 8.0 });
    AddCol(head, GridUnitType::Star, 1.0);
    AddCol(head, GridUnitType::Auto, 0.0);

    Border headLeftClick;
    headLeftClick.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    StackPanel headLeft;
    headLeft.Orientation(Orientation::Horizontal);
    headLeft.Spacing(6.0);
    headLeft.VerticalAlignment(VerticalAlignment::Center);
    headLeft.IsHitTestVisible(false);

    Border iconWell;
    iconWell.Width(26.0);
    iconWell.Height(26.0);
    iconWell.CornerRadius(LiquidGlass::UniformRadius(8.0));
    FontIcon icon;
    icon.FontFamily(LiquidGlass::IconFontFamily());
    icon.Glyph(kGlyphComputer);
    icon.FontSize(13.0);
    icon.HorizontalAlignment(HorizontalAlignment::Center);
    icon.VerticalAlignment(VerticalAlignment::Center);
    iconWell.Child(icon);
    m_expandedIconWells[1] = iconWell;
    m_expandedIcons[1] = icon;
    headLeft.Children().Append(iconWell);

    TextBlock title;
    title.Text(L"电脑音源");
    title.FontSize(12.5);
    title.FontWeight(FontWeights::SemiBold());
    title.VerticalAlignment(VerticalAlignment::Center);
    m_expandedTitles[1] = title;
    headLeft.Children().Append(title);

    headLeftClick.Child(headLeft);
    BindSimpleClick(headLeftClick, m_alive, [this] { SetExpandedColumn(-1, true); });
    Grid::SetColumn(headLeftClick, 0);
    head.Children().Append(headLeftClick);

    m_hostsActionPill = Border();
    m_hostsActionPill.CornerRadius(LiquidGlass::UniformRadius(999.0));
    m_hostsActionPill.Padding(Thickness{ 8.0, 3.0, 8.0, 3.0 });
    m_hostsActionPill.VerticalAlignment(VerticalAlignment::Center);

    m_hostsActionPillText = TextBlock();
    m_hostsActionPillText.Text(L"全关");
    m_hostsActionPillText.FontSize(10.5);
    m_hostsActionPillText.FontWeight(FontWeights::SemiBold());
    m_hostsActionPillText.IsHitTestVisible(false);
    m_hostsActionPill.Child(m_hostsActionPillText);

    BindSimpleClick(m_hostsActionPill, m_alive, [this] {
        if (m_sendScalar)
        {
            m_sendScalar(TrayProtocol::Command::ToggleAllAudioHosts, 0);
        }
    });
    Grid::SetColumn(m_hostsActionPill, 1);
    head.Children().Append(m_hostsActionPill);

    Grid::SetRow(head, 0);
    root.Children().Append(head);

    ScrollViewer scroller;
    scroller.VerticalScrollMode(ScrollMode::Auto);
    scroller.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
    scroller.HorizontalScrollMode(ScrollMode::Disabled);
    scroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);

    m_hostsList = StackPanel();
    m_hostsList.Spacing(6.0);
    scroller.Content(m_hostsList);

    Grid::SetRow(scroller, 1);
    root.Children().Append(scroller);
}

void AudioMixerDeckControl::BuildOutputsExpandedBody()
{
    Grid& root = m_expandedViews[2];
    root.Padding(Thickness{ 9.0, 10.0, 9.0, 9.0 });
    AddRow(root, GridUnitType::Auto, 0.0);
    AddRow(root, GridUnitType::Star, 1.0);

    Grid head;
    head.MinHeight(26.0);
    head.Margin(Thickness{ 0.0, 0.0, 0.0, 8.0 });
    AddCol(head, GridUnitType::Star, 1.0);
    AddCol(head, GridUnitType::Auto, 0.0);

    Border headLeftClick;
    headLeftClick.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
    StackPanel headLeft;
    headLeft.Orientation(Orientation::Horizontal);
    headLeft.Spacing(6.0);
    headLeft.VerticalAlignment(VerticalAlignment::Center);
    headLeft.IsHitTestVisible(false);

    Border iconWell;
    iconWell.Width(26.0);
    iconWell.Height(26.0);
    iconWell.CornerRadius(LiquidGlass::UniformRadius(8.0));
    FontIcon icon;
    icon.FontFamily(LiquidGlass::IconFontFamily());
    icon.Glyph(kGlyphSpeaker);
    icon.FontSize(13.0);
    icon.HorizontalAlignment(HorizontalAlignment::Center);
    icon.VerticalAlignment(VerticalAlignment::Center);
    iconWell.Child(icon);
    m_expandedIconWells[2] = iconWell;
    m_expandedIcons[2] = icon;
    headLeft.Children().Append(iconWell);

    TextBlock title;
    title.Text(L"发声设备");
    title.FontSize(12.5);
    title.FontWeight(FontWeights::SemiBold());
    title.VerticalAlignment(VerticalAlignment::Center);
    m_expandedTitles[2] = title;
    headLeft.Children().Append(title);

    headLeftClick.Child(headLeft);
    BindSimpleClick(headLeftClick, m_alive, [this] { SetExpandedColumn(-1, true); });
    Grid::SetColumn(headLeftClick, 0);
    head.Children().Append(headLeftClick);

    m_outputsCountPill = Border();
    m_outputsCountPill.CornerRadius(LiquidGlass::UniformRadius(999.0));
    m_outputsCountPill.Padding(Thickness{ 8.0, 3.0, 8.0, 3.0 });
    m_outputsCountPill.VerticalAlignment(VerticalAlignment::Center);

    m_outputsCountPillText = TextBlock();
    m_outputsCountPillText.Text(L"多选 · 0");
    m_outputsCountPillText.FontSize(10.5);
    m_outputsCountPillText.FontWeight(FontWeights::SemiBold());
    LiquidGlass::SetTabularDigits(m_outputsCountPillText);
    m_outputsCountPill.Child(m_outputsCountPillText);
    Grid::SetColumn(m_outputsCountPill, 1);
    head.Children().Append(m_outputsCountPill);

    Grid::SetRow(head, 0);
    root.Children().Append(head);

    ScrollViewer scroller;
    scroller.VerticalScrollMode(ScrollMode::Auto);
    scroller.VerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
    scroller.HorizontalScrollMode(ScrollMode::Disabled);
    scroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);

    m_outputsList = StackPanel();
    m_outputsList.Spacing(6.0);
    scroller.Content(m_outputsList);

    Grid::SetRow(scroller, 1);
    root.Children().Append(scroller);
}

void AudioMixerDeckControl::SetExpandedColumn(int colIndex, bool notifyHost)
{
    int const clamped = (colIndex < -1 || colIndex > 2) ? 0 : colIndex;
    if (clamped == m_expandedCol)
    {
        return;
    }
    m_expandedCol = clamped;
    if (notifyHost && m_sendScalar)
    {
        m_sendScalar(TrayProtocol::Command::SetAudioExpandedColumn, m_expandedCol);
    }

    for (int i = 0; i < 3; ++i)
    {
        if (m_expandedCol < 0)
        {
            m_colTargetW[static_cast<size_t>(i)] = kAllClosedColWidth;
        }
        else
        {
            m_colTargetW[static_cast<size_t>(i)] = (i == m_expandedCol) ? kExpandedColWidth : kCollapsedColWidth;
        }
    }

    RefreshColumnChrome();
    if (AnimationsEnabled())
    {
        StartColumnWidthAnimation();
    }
    else
    {
        UpdateColumnLayoutImmediate();
    }
}

void AudioMixerDeckControl::SetMicRevealed(bool revealed, bool animate)
{
    m_micRevealed = revealed;
    if (m_micPinnedSlot)
    {
        m_micPinnedSlot.Visibility(m_micRevealed ? Visibility::Visible : Visibility::Collapsed);
    }
    if (m_micActionPillText)
    {
        m_micActionPillText.Text(m_micRevealed ? L"换麦" : L"返回");
    }
    RefreshColumnChrome();

    if (animate && AnimationsEnabled())
    {
        StartCurtainAnimation();
    }
    else
    {
        UpdateCurtainPositionImmediate();
    }
}

void AudioMixerDeckControl::UpdateColumnLayoutImmediate()
{
    if (m_colAnimTimer)
    {
        m_colAnimTimer.Stop();
    }
    for (int i = 0; i < 3; ++i)
    {
        double const w = (m_expandedCol < 0)
            ? kAllClosedColWidth
            : ((i == m_expandedCol) ? kExpandedColWidth : kCollapsedColWidth);
        m_colStartW[static_cast<size_t>(i)] = w;
        m_colCurrentW[static_cast<size_t>(i)] = w;
        m_colTargetW[static_cast<size_t>(i)] = w;
        if (m_colDefs[static_cast<size_t>(i)])
        {
            m_colDefs[static_cast<size_t>(i)].Width(GridLength{ w, GridUnitType::Pixel });
        }
    }
    RefreshColumnChrome();
}

void AudioMixerDeckControl::StartColumnWidthAnimation()
{
    auto dq = DispatcherQueue::GetForCurrentThread();
    if (!dq)
    {
        UpdateColumnLayoutImmediate();
        return;
    }

    m_colStartW = m_colCurrentW;
    m_colAnimStart = std::chrono::steady_clock::now();

    if (!m_colAnimTimer)
    {
        m_colAnimTimer = dq.CreateTimer();
        m_colAnimTimer.Interval(std::chrono::milliseconds(8)); // ~120Hz
        m_colAnimTimer.IsRepeating(true);
        m_colAnimTimer.Tick([this, alive = m_alive](auto const&, auto const&) {
            if (!*alive) return;
            auto const elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - m_colAnimStart).count();
            double const t = std::clamp(elapsedMs / kColAnimDurationMs, 0.0, 1.0);
            double const e = EvalEaseOutCubicBezier(t);
            for (int i = 0; i < 3; ++i)
            {
                auto const idx = static_cast<size_t>(i);
                double const w = m_colStartW[idx] + (m_colTargetW[idx] - m_colStartW[idx]) * e;
                m_colCurrentW[idx] = w;
                if (m_colDefs[idx])
                {
                    m_colDefs[idx].Width(GridLength{ w, GridUnitType::Pixel });
                }
            }
            if (t >= 1.0 && m_colAnimTimer)
            {
                m_colAnimTimer.Stop();
            }
        });
    }
    m_colAnimTimer.Start();
}

void AudioMixerDeckControl::UpdateCurtainPositionImmediate()
{
    if (m_curtainAnimTimer)
    {
        m_curtainAnimTimer.Stop();
    }
    double const targetY = m_micRevealed ? std::max(0.0, m_micStageHeight - kCurtainHandleHeight) : 0.0;
    m_curtainStartY = targetY;
    m_curtainCurrentY = targetY;
    m_curtainTargetY = targetY;
    if (m_curtainTransform)
    {
        m_curtainTransform.Y(targetY);
    }
}

void AudioMixerDeckControl::StartCurtainAnimation()
{
    auto dq = DispatcherQueue::GetForCurrentThread();
    if (!dq || !m_curtainTransform)
    {
        UpdateCurtainPositionImmediate();
        return;
    }

    m_curtainStartY = m_curtainCurrentY;
    m_curtainTargetY = m_micRevealed ? std::max(0.0, m_micStageHeight - kCurtainHandleHeight) : 0.0;
    m_curtainAnimStart = std::chrono::steady_clock::now();

    if (!m_curtainAnimTimer)
    {
        m_curtainAnimTimer = dq.CreateTimer();
        m_curtainAnimTimer.Interval(std::chrono::milliseconds(8));
        m_curtainAnimTimer.IsRepeating(true);
        m_curtainAnimTimer.Tick([this, alive = m_alive](auto const&, auto const&) {
            if (!*alive || !m_curtainTransform) return;
            auto const elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - m_curtainAnimStart).count();
            double const t = std::clamp(elapsedMs / kCurtainAnimDurationMs, 0.0, 1.0);
            double const e = EvalEaseOutCubicBezier(t);
            m_curtainCurrentY = m_curtainStartY + (m_curtainTargetY - m_curtainStartY) * e;
            m_curtainTransform.Y(m_curtainCurrentY);
            if (t >= 1.0 && m_curtainAnimTimer)
            {
                m_curtainAnimTimer.Stop();
            }
        });
    }
    m_curtainAnimTimer.Start();
}

void AudioMixerDeckControl::ApplyPalette(UiPalette const& palette)
{
    m_palette = palette;
    m_lastPaletteDark = palette.IsDark;

    if (m_rootCard)
    {
        m_rootCard.Background(Ui::Brush(DeckSurfaceColor(m_palette)));
        m_rootCard.BorderBrush(LiquidGlass::CreateRimBrush(m_palette));
    }
    if (m_footerLeftText) m_footerLeftText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_footerRightText) m_footerRightText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_micReceiversHeaderText) m_micReceiversHeaderText.Foreground(Ui::Brush(m_palette.Titanium));
    if (m_micReceiversCountText) m_micReceiversCountText.Foreground(Ui::Brush(m_palette.Titanium));

    if (m_otherMicsCurtain)
    {
        m_otherMicsCurtain.Background(Ui::Brush(DeckSurfaceSolidColor(m_palette)));
        m_otherMicsCurtain.BorderBrush(Ui::Brush(DeckHairStrongColor(m_palette)));
    }
    if (m_curtainHandle)
    {
        m_curtainHandle.Background(Ui::Brush(DeckTileColor(m_palette)));
    }
    if (m_curtainHandleText)
    {
        m_curtainHandleText.Foreground(Ui::Brush(m_palette.Titanium));
    }

    // 强制重绘内部瓷片
    m_lastMicSig.clear();
    m_lastHostsSig.clear();
    m_lastOutputsSig.clear();
    RefreshAllVisuals();
}

void AudioMixerDeckControl::Update(TrayProtocol::Snapshot const& snap)
{
    m_snapshot = snap;
    m_hasSnapshot = true;

    int const snapCol = (snap.audioExpandedColumn >= -1 && snap.audioExpandedColumn <= 2)
        ? snap.audioExpandedColumn
        : 0;
    if (snapCol != m_expandedCol)
    {
        SetExpandedColumn(snapCol, false);
    }

    if (m_anyTileDragging)
    {
        m_pendingUpdateAfterDrag = true;
        for (int i = 0; i < 3; ++i) RefreshCollapsedSummary(i);
        return;
    }

    RefreshAllVisuals();
}

void AudioMixerDeckControl::RefreshAllVisuals()
{
    RefreshColumnChrome();
    for (int i = 0; i < 3; ++i)
    {
        RefreshCollapsedSummary(i);
    }
    RefreshMicColumn();
    RefreshHostsColumn();
    RefreshOutputsColumn();
}

void AudioMixerDeckControl::RefreshColumnChrome()
{
    auto const surfaceSolid = DeckSurfaceSolidColor(m_palette);
    auto const tileBg = DeckTileColor(m_palette);
    auto const tileHover = DeckTileHoverColor(m_palette);
    auto const hair = m_palette.Hairline;
    auto const hairStrong = DeckHairStrongColor(m_palette);
    auto const ink = m_palette.Ink;
    auto const inkInv = m_palette.InkCapsuleText;

    for (int i = 0; i < 3; ++i)
    {
        auto const idx = static_cast<size_t>(i);
        bool const expanded = (m_expandedCol == i);
        if (m_colBorders[idx])
        {
            if (expanded)
            {
                m_colBorders[idx].Background(Ui::Brush(surfaceSolid));
                m_colBorders[idx].BorderBrush(Ui::Brush(hairStrong));
            }
            else
            {
                m_colBorders[idx].Background(Ui::Brush(m_colHovered[idx] ? tileHover : tileBg));
                m_colBorders[idx].BorderBrush(Ui::Brush(m_colHovered[idx] ? hairStrong : hair));
            }
        }
        if (m_collapsedViews[idx])
        {
            m_collapsedViews[idx].Visibility(expanded ? Visibility::Collapsed : Visibility::Visible);
        }
        if (m_expandedViews[idx])
        {
            m_expandedViews[idx].Visibility(expanded ? Visibility::Visible : Visibility::Collapsed);
        }
        if (m_collapsedIconWells[idx])
        {
            m_collapsedIconWells[idx].Background(Ui::Brush(surfaceSolid));
        }
        if (m_collapsedIcons[idx])
        {
            m_collapsedIcons[idx].Foreground(Ui::Brush(ink));
        }
        if (m_collapsedSummaryTexts[idx])
        {
            m_collapsedSummaryTexts[idx].Foreground(Ui::Brush(m_palette.Titanium));
        }
        if (m_collapsedMeterTracks[idx])
        {
            m_collapsedMeterTracks[idx].Background(Ui::Brush(hair));
        }
        if (m_expandedIconWells[idx])
        {
            m_expandedIconWells[idx].Background(Ui::Brush(ink));
        }
        if (m_expandedIcons[idx])
        {
            m_expandedIcons[idx].Foreground(Ui::Brush(inkInv));
        }
        if (m_expandedTitles[idx])
        {
            m_expandedTitles[idx].Foreground(Ui::Brush(ink));
        }
    }

    if (m_micActionPill && m_micActionPillText)
    {
        bool const pickerOpen = !m_micRevealed;
        m_micActionPill.Background(Ui::Brush(pickerOpen ? ink : tileBg));
        m_micActionPillText.Foreground(Ui::Brush(pickerOpen ? inkInv : m_palette.Titanium));
        m_micActionPillText.Text(pickerOpen ? L"返回" : L"换麦");
    }
    if (m_hostsActionPill && m_hostsActionPillText)
    {
        m_hostsActionPill.Background(Ui::Brush(tileBg));
        m_hostsActionPillText.Foreground(Ui::Brush(m_palette.Titanium));
    }
    if (m_outputsCountPill && m_outputsCountPillText)
    {
        m_outputsCountPill.Background(Ui::Brush(tileBg));
        m_outputsCountPillText.Foreground(Ui::Brush(m_palette.Titanium));
    }
}

void AudioMixerDeckControl::RefreshCollapsedSummary(int colIndex)
{
    auto const idx = static_cast<size_t>(colIndex);
    auto& dotsPanel = m_collapsedDotsPanels[idx];
    auto& meterFill = m_collapsedMeterFills[idx];
    auto& summaryText = m_collapsedSummaryTexts[idx];
    if (!dotsPanel || !meterFill || !summaryText) return;

    dotsPanel.Children().Clear();
    auto const hairStrong = DeckHairStrongColor(m_palette);
    auto makeDot = [](winrt::Windows::UI::Color color) {
        LiquidGlass::Detail::XamlEllipse dot;
        dot.Width(6.0);
        dot.Height(6.0);
        dot.Fill(Ui::Brush(color));
        return dot;
    };

    double meterPct = 0.0;
    bool meterMuted = false;

    if (colIndex == 0)
    {
        int const micCount = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);
        TrayProtocol::AudioMicSlot const* activeMic = nullptr;
        for (int i = 0; i < micCount; ++i)
        {
            if (m_snapshot.audioMics[i].isActive)
            {
                activeMic = &m_snapshot.audioMics[i];
                break;
            }
        }
        if (!activeMic && micCount > 0) activeMic = &m_snapshot.audioMics[0];

        bool const micMuted = !activeMic || activeMic->muted || activeMic->volume <= 0;
        int const micVol = activeMic ? std::clamp(activeMic->volume, 0, 100) : 0;
        meterPct = micMuted ? 0.0 : static_cast<double>(micVol) / 100.0;
        meterMuted = micMuted;

        if (m_collapsedIcons[0])
        {
            m_collapsedIcons[0].Glyph(micMuted ? kGlyphMicOff : kGlyphMic);
        }
        if (m_expandedIcons[0])
        {
            m_expandedIcons[0].Glyph(micMuted ? kGlyphMicOff : kGlyphMic);
        }

        int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
        for (int i = 0; i < hostCount; ++i)
        {
            auto const& h = m_snapshot.audioHosts[i];
            if (!h.online) continue;
            bool const receiving = h.receivesActiveMic && !micMuted;
            dotsPanel.Children().Append(makeDot(receiving ? m_palette.Jade : hairStrong));
        }

        summaryText.Text(micMuted ? hstring(L"闭麦") : hstring(std::to_wstring(micVol) + L"%"));
        summaryText.Foreground(Ui::Brush(micMuted ? m_palette.EmberText : m_palette.Titanium));
    }
    else if (colIndex == 1)
    {
        int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
        int onlineCount = 0;
        int activeCount = 0;
        int volSum = 0;
        for (int i = 0; i < hostCount; ++i)
        {
            auto const& h = m_snapshot.audioHosts[i];
            if (!h.online) continue;
            ++onlineCount;
            bool const on = !h.muted && h.volume > 0;
            dotsPanel.Children().Append(makeDot(on ? m_palette.Ink : hairStrong));
            if (on)
            {
                ++activeCount;
                volSum += std::clamp(h.volume, 0, 100);
            }
        }
        meterMuted = (activeCount == 0);
        meterPct = (activeCount > 0) ? (static_cast<double>(volSum) / static_cast<double>(activeCount) / 100.0) : 0.0;
        summaryText.Text(hstring(std::to_wstring(activeCount) + L"/" + std::to_wstring(onlineCount)));
        summaryText.Foreground(Ui::Brush(m_palette.Titanium));
    }
    else
    {
        int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
        int activeCount = 0;
        int volSum = 0;
        int dotAdded = 0;
        for (int i = 0; i < outCount; ++i)
        {
            auto const& o = m_snapshot.audioOutputs[i];
            bool const on = o.online && !o.muted && !o.suspendedByDisconnect;
            if (dotAdded < 6)
            {
                dotsPanel.Children().Append(makeDot(on ? m_palette.Ink : hairStrong));
                ++dotAdded;
            }
            if (on)
            {
                ++activeCount;
                volSum += std::clamp(o.volume, 0, 100);
            }
        }
        meterMuted = (activeCount == 0);
        meterPct = (activeCount > 0) ? (static_cast<double>(volSum) / static_cast<double>(activeCount) / 100.0) : 0.0;
        summaryText.Text(hstring(std::to_wstring(activeCount) + L" 路"));
        summaryText.Foreground(Ui::Brush(m_palette.Titanium));
    }

    double const trackMaxH = 112.0;
    meterFill.Height(std::clamp(meterPct, 0.0, 1.0) * trackMaxH);
    meterFill.Background(Ui::Brush(
        meterMuted ? Ui::WithAlpha(m_palette.Titanium2, 0.45) : m_palette.Ink));
}

void AudioMixerDeckControl::RefreshMicColumn()
{
    int const micCount = std::clamp(m_snapshot.audioMicCount, 0, TrayProtocol::MaxAudioMics);
    int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);
    std::string const localHostId = FindLocalAudioHostId(m_snapshot);

    // 构造签名避免冗余重建
    std::string sig;
    sig.reserve(512);
    sig += m_micRevealed ? "R1|" : "R0|";
    sig += localHostId;
    sig += '|';
    for (int i = 0; i < micCount; ++i)
    {
        auto const& m = m_snapshot.audioMics[i];
        sig += m.globalId;
        sig += '@';
        sig += m.hostId;
        sig += '/';
        sig += m.hostShortName;
        sig += ':';
        sig += std::to_string(m.volume);
        sig += m.isActive ? 'A' : 'a';
        sig += m.muted ? 'M' : 'm';
        sig += '|';
    }
    sig += "#";
    for (int i = 0; i < hostCount; ++i)
    {
        auto const& h = m_snapshot.audioHosts[i];
        sig += h.hostId;
        sig += h.receivesActiveMic ? '1' : '0';
        sig += h.hasVirtualMicSink ? 'V' : 'v';
        sig += h.online ? 'O' : 'o';
        sig += '|';
    }
    if (sig == m_lastMicSig)
    {
        return;
    }
    m_lastMicSig = sig;

    // 1. 顶部停驻主麦槽
    TrayProtocol::AudioMicSlot const* activeMic = nullptr;
    for (int i = 0; i < micCount; ++i)
    {
        if (m_snapshot.audioMics[i].isActive)
        {
            activeMic = &m_snapshot.audioMics[i];
            break;
        }
    }
    if (!activeMic && micCount > 0) activeMic = &m_snapshot.audioMics[0];

    if (m_micPinnedSlot)
    {
        m_micPinnedSlot.Visibility(m_micRevealed ? Visibility::Visible : Visibility::Collapsed);
        if (activeMic)
        {
            std::wstring const nameW = Utf8ToWideLocal(activeMic->name);
            std::wstring const hostW = Utf8ToWideLocal(activeMic->hostShortName);
            std::wstring const subW = activeMic->muted
                ? L"已闭麦"
                : (hostW.empty() ? L"唯一收音中" : (hostW + L" · 唯一收音中"));
            m_micPinnedSlot.Child(CreateLiquidScrubTile(
                activeMic->globalId,
                nameW.empty() ? L"默认麦克风" : nameW,
                subW,
                activeMic->volume,
                activeMic->muted,
                /*highlightBorder=*/true,
                /*isMic=*/true,
                nullptr,
                /*showStatusDot=*/true,
                /*dotIsJade=*/!activeMic->muted,
                TrayProtocol::AudioUiOp::ToggleMicMute,
                TrayProtocol::AudioUiOp::SetMicVolume));
        }
        else
        {
            Border emptyBox;
            emptyBox.CornerRadius(LiquidGlass::UniformRadius(12.0));
            emptyBox.Background(Ui::Brush(DeckTileColor(m_palette)));
            emptyBox.Padding(Thickness{ 10.0, 10.0, 10.0, 10.0 });
            TextBlock t;
            t.Text(L"未检测到可用麦克风");
            t.FontSize(11.5);
            t.Foreground(Ui::Brush(m_palette.Titanium));
            emptyBox.Child(t);
            m_micPinnedSlot.Child(emptyBox);
        }
    }

    // 2. 底层 2 列接收电脑静态网格
    if (m_micReceiversGrid)
    {
        m_micReceiversGrid.Children().Clear();
        m_micReceiversGrid.RowDefinitions().Clear();

        int onlineHosts = 0;
        int receivingHosts = 0;
        int cellIdx = 0;
        bool anyReceivingNeedsVirtualMic = false;
        for (int i = 0; i < hostCount; ++i)
        {
            auto const& h = m_snapshot.audioHosts[i];
            if (!h.online) continue;
            ++onlineHosts;
            if (h.receivesActiveMic) ++receivingHosts;

            int const row = cellIdx / 2;
            int const col = cellIdx % 2;
            if (col == 0)
            {
                AddRow(m_micReceiversGrid, GridUnitType::Auto, 0.0);
            }

            Border cell;
            cell.CornerRadius(LiquidGlass::UniformRadius(11.0));
            cell.Padding(Thickness{ 8.0, 7.0, 8.0, 7.0 });
            cell.Background(Ui::Brush(h.receivesActiveMic ? m_palette.Ink : DeckTileColor(m_palette)));

            StackPanel inner;
            inner.Spacing(3.0);
            inner.IsHitTestVisible(false);

            TextBlock hostTitle;
            std::wstring shortW = Utf8ToWideLocal(h.shortName);
            if (shortW.empty()) shortW = Utf8ToWideLocal(h.name);
            hostTitle.Text(hstring(shortW.empty() ? L"电脑" : shortW));
            hostTitle.FontSize(11.5);
            hostTitle.FontWeight(FontWeights::SemiBold());
            hostTitle.MaxLines(1);
            hostTitle.TextTrimming(TextTrimming::CharacterEllipsis);
            hostTitle.Foreground(Ui::Brush(h.receivesActiveMic ? m_palette.InkCapsuleText : m_palette.Ink));
            inner.Children().Append(hostTitle);

            StackPanel statusRow;
            statusRow.Orientation(Orientation::Horizontal);
            statusRow.Spacing(4.0);

            FontIcon stIcon;
            stIcon.FontFamily(LiquidGlass::IconFontFamily());
            stIcon.Glyph(h.receivesActiveMic ? kGlyphMic : kGlyphMicOff);
            stIcon.FontSize(10.0);
            stIcon.Foreground(Ui::Brush(h.receivesActiveMic ? m_palette.InkCapsuleText : m_palette.Titanium));
            stIcon.VerticalAlignment(VerticalAlignment::Center);
            statusRow.Children().Append(stIcon);

            TextBlock stText;
            stText.Text(h.receivesActiveMic ? L"接收收音" : L"未接收");
            stText.FontSize(10.0);
            stText.Foreground(Ui::Brush(h.receivesActiveMic
                ? Ui::WithAlpha(m_palette.InkCapsuleText, 0.85)
                : m_palette.Titanium));
            stText.VerticalAlignment(VerticalAlignment::Center);
            statusRow.Children().Append(stText);
            inner.Children().Append(statusRow);

            // 跨机收音端缺少虚拟麦时显示单色极简角标（修复 H10：对本机接收对端麦同样生效，严禁彩色/蓝色/Emoji）
            bool const needsVirtualMic = (!h.hasVirtualMicSink
                && activeMic != nullptr
                && std::strcmp(activeMic->hostId, h.hostId) != 0);
            if (needsVirtualMic)
            {
                if (h.receivesActiveMic)
                {
                    anyReceivingNeedsVirtualMic = true;
                }
                TextBlock warn;
                warn.Text(L"需虚拟麦");
                warn.FontSize(9.5);
                warn.Foreground(Ui::Brush(h.receivesActiveMic
                    ? Ui::WithAlpha(m_palette.InkCapsuleText, 0.75)
                    : m_palette.Titanium));
                inner.Children().Append(warn);
            }

            cell.Child(inner);
            std::string hostIdCopy(h.hostId);
            BindSimpleClick(cell, m_alive, [this, hostIdCopy] {
                EmitAudioCommand(TrayProtocol::AudioUiOp::ToggleMicReceiver, hostIdCopy, 0, false);
            });

            Grid::SetRow(cell, row);
            Grid::SetColumn(cell, col);
            m_micReceiversGrid.Children().Append(cell);
            ++cellIdx;
        }

        if (anyReceivingNeedsVirtualMic)
        {
            int const hintRow = (cellIdx + 1) / 2;
            AddRow(m_micReceiversGrid, GridUnitType::Auto, 0.0);
            TextBlock hint;
            hint.Text(L"跨机收音需在接收端安装 VB-Cable / BlackHole");
            hint.FontSize(10.0);
            hint.Foreground(Ui::Brush(m_palette.Titanium));
            hint.TextWrapping(TextWrapping::Wrap);
            hint.Margin(Thickness{ 2.0, 2.0, 2.0, 0.0 });
            Grid::SetRow(hint, hintRow);
            Grid::SetColumn(hint, 0);
            Grid::SetColumnSpan(hint, 2);
            m_micReceiversGrid.Children().Append(hint);
        }

        if (m_micReceiversCountText)
        {
            m_micReceiversCountText.Text(hstring(
                std::to_wstring(receivingHosts) + L"/" + std::to_wstring(onlineHosts)));
        }
    }

    // 3. 上层滑动帘幕把手文案 + 按物理连接归属分组的全网麦克风固定列表
    if (m_curtainHandleText)
    {
        if (micCount > 1)
        {
            m_curtainHandleText.Text(hstring(
                L"共 " + std::to_wstring(micCount) + L" 个麦克风 ▴"));
        }
        else
        {
            m_curtainHandleText.Text(L"当前仅 1 个可用麦克风");
        }
    }

    if (m_curtainMicsList)
    {
        m_curtainMicsList.Children().Clear();
        std::string lastHostId;
        bool hasGroup = false;
        for (int i = 0; i < micCount; ++i)
        {
            auto const& m = m_snapshot.audioMics[i];
            std::string const curHostId(m.hostId);
            if (!hasGroup || curHostId != lastHostId)
            {
                m_curtainMicsList.Children().Append(CreatePhysicalHostGroupHeader(
                    curHostId,
                    Utf8ToWideLocal(m.hostShortName),
                    localHostId,
                    !hasGroup,
                    m_palette));
                lastHostId = curHostId;
                hasGroup = true;
            }
            Border item;
            item.CornerRadius(LiquidGlass::UniformRadius(10.0));
            item.Padding(Thickness{ 10.0, 8.0, 10.0, 8.0 });
            item.BorderThickness(LiquidGlass::UniformThickness(1.0));
            item.Background(Ui::Brush(DeckTileColor(m_palette)));
            item.BorderBrush(Ui::Brush(m.isActive ? m_palette.Ink : Ui::Rgba(0, 0, 0, 0)));

            Grid row;
            row.ColumnSpacing(6.0);
            row.IsHitTestVisible(false);
            AddCol(row, GridUnitType::Auto, 0.0);
            AddCol(row, GridUnitType::Star, 1.0);
            AddCol(row, GridUnitType::Auto, 0.0);

            if (m.isActive)
            {
                LiquidGlass::Detail::XamlEllipse dot;
                dot.Width(6.0);
                dot.Height(6.0);
                dot.Fill(Ui::Brush(m.muted ? m_palette.Ember : m_palette.Jade));
                dot.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(dot, 0);
                row.Children().Append(dot);
            }

            StackPanel texts;
            texts.Spacing(1.0);
            TextBlock tName;
            tName.Text(hstring(Utf8ToWideLocal(m.name)));
            tName.FontSize(11.5);
            tName.FontWeight(FontWeights::SemiBold());
            tName.MaxLines(1);
            tName.TextTrimming(TextTrimming::CharacterEllipsis);
            tName.Foreground(Ui::Brush(m_palette.Ink));
            texts.Children().Append(tName);

            TextBlock tHost;
            tHost.Text(hstring(Utf8ToWideLocal(m.hostShortName)));
            tHost.FontSize(10.0);
            tHost.MaxLines(1);
            tHost.TextTrimming(TextTrimming::CharacterEllipsis);
            tHost.Foreground(Ui::Brush(m_palette.Titanium));
            texts.Children().Append(tHost);
            Grid::SetColumn(texts, 1);
            row.Children().Append(texts);

            TextBlock trailing;
            trailing.FontSize(11.0);
            trailing.FontWeight(FontWeights::SemiBold());
            trailing.VerticalAlignment(VerticalAlignment::Center);
            LiquidGlass::SetTabularDigits(trailing);
            if (m.isActive)
            {
                trailing.Text(m.muted ? hstring(L"闭麦") : hstring(std::to_wstring(std::clamp(m.volume, 0, 100)) + L"%"));
                trailing.Foreground(Ui::Brush(m.muted ? m_palette.EmberText : m_palette.JadeText));
            }
            else
            {
                trailing.Text(L"选择");
                trailing.Foreground(Ui::Brush(m_palette.Titanium));
            }
            Grid::SetColumn(trailing, 2);
            row.Children().Append(trailing);

            item.Child(row);
            std::string micIdCopy(m.globalId);
            BindSimpleClick(item, m_alive, [this, micIdCopy] {
                EmitAudioCommand(TrayProtocol::AudioUiOp::SelectActiveMic, micIdCopy, 0, false);
                SetMicRevealed(true, true);
            });
            m_curtainMicsList.Children().Append(item);
        }
    }
}

void AudioMixerDeckControl::RefreshHostsColumn()
{
    int const hostCount = std::clamp(m_snapshot.audioHostCount, 0, TrayProtocol::MaxAudioHosts);

    bool allOnlineUnmuted = true;
    int onlineCount = 0;
    std::string sig;
    sig.reserve(256);
    for (int i = 0; i < hostCount; ++i)
    {
        auto const& h = m_snapshot.audioHosts[i];
        if (!h.online) continue;
        ++onlineCount;
        if (h.muted || h.volume <= 0) allOnlineUnmuted = false;
        sig += h.hostId;
        sig += ':';
        sig += std::to_string(h.volume);
        sig += h.muted ? 'M' : 'm';
        sig += '|';
    }

    if (m_hostsActionPillText)
    {
        m_hostsActionPillText.Text((onlineCount > 0 && allOnlineUnmuted) ? L"全关" : L"全开");
    }

    if (sig == m_lastHostsSig || !m_hostsList)
    {
        return;
    }
    m_lastHostsSig = sig;
    m_hostsList.Children().Clear();

    if (onlineCount == 0)
    {
        TextBlock empty;
        empty.Text(L"暂无在线电脑音源");
        empty.FontSize(11.5);
        empty.Foreground(Ui::Brush(m_palette.Titanium));
        empty.Margin(Thickness{ 4.0, 8.0, 4.0, 0.0 });
        m_hostsList.Children().Append(empty);
        return;
    }

    for (int i = 0; i < hostCount; ++i)
    {
        auto const& h = m_snapshot.audioHosts[i];
        if (!h.online) continue;
        std::wstring title = Utf8ToWideLocal(h.name);
        if (title.empty()) title = Utf8ToWideLocal(h.shortName);
        std::wstring osW = Utf8ToWideLocal(h.osLabel);
        std::wstring subtitle = h.muted
            ? L"音源已静音"
            : (h.isLocal ? (osW.empty() ? L"本机直出" : (osW + L" · 本机")) : osW);

        m_hostsList.Children().Append(CreateLiquidScrubTile(
            h.hostId,
            title.empty() ? L"电脑" : title,
            subtitle,
            h.volume,
            h.muted,
            /*highlightBorder=*/false,
            /*isMic=*/false,
            nullptr,
            /*showStatusDot=*/false,
            /*dotIsJade=*/false,
            TrayProtocol::AudioUiOp::ToggleHostMute,
            TrayProtocol::AudioUiOp::SetHostVolume));
    }
}

void AudioMixerDeckControl::RefreshOutputsColumn()
{
    int const outCount = std::clamp(m_snapshot.audioOutputCount, 0, TrayProtocol::MaxAudioOutputs);
    std::string const localHostId = FindLocalAudioHostId(m_snapshot);

    int activeCount = 0;
    std::string sig;
    sig.reserve(512);
    sig += localHostId;
    sig += '|';
    for (int i = 0; i < outCount; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        if (o.online && !o.muted && !o.suspendedByDisconnect)
        {
            ++activeCount;
        }
        sig += o.globalId;
        sig += '@';
        sig += o.hostId;
        sig += '/';
        sig += o.hostShortName;
        sig += ':';
        sig += std::to_string(o.volume);
        sig += o.muted ? 'M' : 'm';
        sig += o.online ? 'O' : 'o';
        sig += o.suspendedByDisconnect ? 'S' : 's';
        sig += '|';
    }

    if (m_outputsCountPillText)
    {
        m_outputsCountPillText.Text(hstring(L"多选 · " + std::to_wstring(activeCount)));
    }

    if (sig == m_lastOutputsSig || !m_outputsList)
    {
        return;
    }
    m_lastOutputsSig = sig;
    m_outputsList.Children().Clear();

    if (outCount == 0)
    {
        TextBlock empty;
        empty.Text(L"暂无可用发声设备");
        empty.FontSize(11.5);
        empty.Foreground(Ui::Brush(m_palette.Titanium));
        empty.Margin(Thickness{ 4.0, 8.0, 4.0, 0.0 });
        m_outputsList.Children().Append(empty);
        return;
    }

    std::string lastHostId;
    bool hasGroup = false;
    for (int i = 0; i < outCount; ++i)
    {
        auto const& o = m_snapshot.audioOutputs[i];
        std::string const curHostId(o.hostId);
        std::wstring hostW = Utf8ToWideLocal(o.hostShortName);
        if (!hasGroup || curHostId != lastHostId)
        {
            m_outputsList.Children().Append(CreatePhysicalHostGroupHeader(
                curHostId,
                hostW,
                localHostId,
                !hasGroup,
                m_palette));
            lastHostId = curHostId;
            hasGroup = true;
        }

        std::wstring title = Utf8ToWideLocal(o.name);
        std::wstring subtitle = o.suspendedByDisconnect
            ? L"已断连挂起"
            : (!o.online ? L"离线" : hostW);

        m_outputsList.Children().Append(CreateLiquidScrubTile(
            o.globalId,
            title.empty() ? L"扬声器" : title,
            subtitle,
            o.volume,
            o.muted || o.suspendedByDisconnect,
            /*highlightBorder=*/false,
            /*isMic=*/false,
            OutputKindGlyph(o.kind),
            /*showStatusDot=*/false,
            /*dotIsJade=*/false,
            TrayProtocol::AudioUiOp::ToggleOutputMute,
            TrayProtocol::AudioUiOp::SetOutputVolume));
    }
}

Border AudioMixerDeckControl::CreateLiquidScrubTile(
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
    TrayProtocol::AudioUiOp setVolumeOp)
{
    int const clampedVol = std::clamp(volume, 0, 100);
    bool const effectiveMuted = muted || clampedVol <= 0;

    Border tile;
    tile.MinHeight(46.0);
    tile.CornerRadius(LiquidGlass::UniformRadius(12.0));
    tile.Background(Ui::Brush(DeckTileColor(m_palette)));
    tile.BorderThickness(LiquidGlass::UniformThickness(1.0));
    tile.BorderBrush(Ui::Brush(highlightBorder ? m_palette.Ink : Ui::Rgba(0, 0, 0, 0)));
    tile.RenderTransformOrigin(winrt::Windows::Foundation::Point{ 0.5f, 0.5f });

    ScaleTransform scaleTransform;
    scaleTransform.ScaleX(1.0);
    scaleTransform.ScaleY(1.0);
    tile.RenderTransform(scaleTransform);
    AttachBoundsClip(tile);

    Grid rootGrid;
    rootGrid.HorizontalAlignment(HorizontalAlignment::Stretch);
    rootGrid.VerticalAlignment(VerticalAlignment::Stretch);

    // 液态水位填充层（从左向右生长）
    Border fillBar;
    fillBar.HorizontalAlignment(HorizontalAlignment::Left);
    fillBar.VerticalAlignment(VerticalAlignment::Stretch);
    fillBar.IsHitTestVisible(false);
    fillBar.Background(Ui::Brush(effectiveMuted ? DeckScrubFillMuted(m_palette) : DeckScrubFillActive(m_palette)));
    rootGrid.Children().Append(fillBar);

    // 内容行
    Grid contentGrid;
    contentGrid.Padding(Thickness{ 10.0, 8.0, 10.0, 8.0 });
    contentGrid.ColumnSpacing(7.0);
    contentGrid.IsHitTestVisible(false);
    AddCol(contentGrid, GridUnitType::Auto, 0.0);
    AddCol(contentGrid, GridUnitType::Star, 1.0);
    AddCol(contentGrid, GridUnitType::Auto, 0.0);

    if (showStatusDot)
    {
        LiquidGlass::Detail::XamlEllipse dot;
        dot.Width(6.0);
        dot.Height(6.0);
        dot.Fill(Ui::Brush(dotIsJade ? m_palette.Jade : m_palette.Ember));
        dot.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(dot, 0);
        contentGrid.Children().Append(dot);
    }
    else if (leadingGlyph != nullptr)
    {
        FontIcon leadIcon;
        leadIcon.FontFamily(LiquidGlass::IconFontFamily());
        leadIcon.Glyph(hstring(leadingGlyph));
        leadIcon.FontSize(12.0);
        leadIcon.Foreground(Ui::Brush(effectiveMuted ? m_palette.Titanium : m_palette.Ink));
        leadIcon.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(leadIcon, 0);
        contentGrid.Children().Append(leadIcon);
    }

    StackPanel textStack;
    textStack.Spacing(1.0);
    textStack.VerticalAlignment(VerticalAlignment::Center);

    TextBlock titleBlock;
    titleBlock.Text(hstring(title));
    titleBlock.FontSize(12.0);
    titleBlock.FontWeight(FontWeights::SemiBold());
    titleBlock.MaxLines(1);
    titleBlock.TextTrimming(TextTrimming::CharacterEllipsis);
    titleBlock.Foreground(Ui::Brush(m_palette.Ink));
    textStack.Children().Append(titleBlock);

    TextBlock subBlock;
    subBlock.Text(hstring(subtitle));
    subBlock.FontSize(10.0);
    subBlock.MaxLines(1);
    subBlock.TextTrimming(TextTrimming::CharacterEllipsis);
    subBlock.Foreground(Ui::Brush(m_palette.Titanium));
    textStack.Children().Append(subBlock);

    Grid::SetColumn(textStack, 1);
    contentGrid.Children().Append(textStack);

    TextBlock readout;
    readout.FontSize(11.5);
    readout.FontWeight(FontWeights::SemiBold());
    readout.VerticalAlignment(VerticalAlignment::Center);
    LiquidGlass::SetTabularDigits(readout);
    if (effectiveMuted)
    {
        readout.Text(isMic ? L"闭麦" : L"静音");
        readout.Foreground(Ui::Brush(m_palette.EmberText));
    }
    else
    {
        readout.Text(hstring(std::to_wstring(clampedVol) + L"%"));
        readout.Foreground(Ui::Brush(m_palette.Ink));
    }
    Grid::SetColumn(readout, 2);
    contentGrid.Children().Append(readout);

    rootGrid.Children().Append(contentGrid);
    tile.Child(rootGrid);

    // 统一零滑轨液态水位手势状态机
    struct GestureState
    {
        bool pointerDown{ false };
        bool isDragging{ false };
        double startX{ 0.0 };
        double tileWidth{ 180.0 };
        int startVolume{ 0 };
        int currentVolume{ 0 };
        bool currentMuted{ false };
        int lastSentVolume{ -1 };
        ULONGLONG lastSendTick{ 0 };
        bool trailingPending{ false };
        DispatcherQueueTimer trailingTimer{ nullptr };
    };
    auto gst = std::make_shared<GestureState>();
    gst->startVolume = clampedVol;
    gst->currentVolume = clampedVol;
    gst->currentMuted = effectiveMuted;

    auto weakTile = winrt::make_weak(tile);
    auto weakFill = winrt::make_weak(fillBar);
    auto weakReadout = winrt::make_weak(readout);
    auto weakScale = winrt::make_weak(scaleTransform);
    UiPalette const paletteCopy = m_palette;

    auto updateVisual = [weakTile, weakFill, weakReadout, paletteCopy, isMic](int vol, bool isMuted) {
        auto strongTile = weakTile.get();
        auto strongFill = weakFill.get();
        auto strongReadout = weakReadout.get();
        double const w = (strongTile && strongTile.ActualWidth() > 1.0) ? strongTile.ActualWidth() : 180.0;
        if (strongFill)
        {
            strongFill.Width(w * (static_cast<double>(std::clamp(vol, 0, 100)) / 100.0));
            strongFill.Background(Ui::Brush(isMuted ? DeckScrubFillMuted(paletteCopy) : DeckScrubFillActive(paletteCopy)));
        }
        if (strongReadout)
        {
            if (isMuted || vol <= 0)
            {
                strongReadout.Text(isMic ? L"闭麦" : L"静音");
                strongReadout.Foreground(Ui::Brush(paletteCopy.EmberText));
            }
            else
            {
                strongReadout.Text(hstring(std::to_wstring(vol) + L"%"));
                strongReadout.Foreground(Ui::Brush(paletteCopy.Ink));
            }
        }
    };

    tile.SizeChanged([gst, updateVisual](auto const&, SizeChangedEventArgs const& args) {
        double const w = static_cast<double>(args.NewSize().Width);
        if (w > 1.0)
        {
            gst->tileWidth = w;
            updateVisual(gst->currentVolume, gst->currentMuted);
        }
    });

    tile.PointerPressed([this, alive = m_alive, gst, weakTile](auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive) return;
        auto strong = weakTile.get();
        if (!strong || !LiquidGlass::Detail::IsPrimaryPointerPress(args, strong)) return;
        gst->pointerDown = true;
        gst->isDragging = false;
        gst->startX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        gst->tileWidth = std::max(100.0, strong.ActualWidth());
        gst->startVolume = gst->currentVolume;
        gst->lastSentVolume = -1;
        gst->lastSendTick = 0;
        strong.CapturePointer(args.Pointer());
        args.Handled(true);
    });

    tile.PointerMoved([this, alive = m_alive, gst, weakTile, weakScale, updateVisual, targetId, setVolumeOp, paletteCopy](
                          auto const&, PointerRoutedEventArgs const& args) {
        if (!*alive || !gst->pointerDown) return;
        auto strong = weakTile.get();
        if (!strong) return;

        double const curX = static_cast<double>(args.GetCurrentPoint(strong).Position().X);
        double const deltaX = curX - gst->startX;
        auto const sample = AudioMixer::LiquidScrubMath::ComputeMove(
            deltaX, gst->tileWidth, gst->startVolume, gst->isDragging);

        if (!sample.isDragging)
        {
            return;
        }
        if (!gst->isDragging)
        {
            gst->isDragging = true;
            m_anyTileDragging = true;
            strong.BorderBrush(Ui::Brush(paletteCopy.Ink));
            if (auto sc = weakScale.get())
            {
                sc.ScaleX(0.992);
                sc.ScaleY(0.992);
            }
        }

        gst->currentVolume = sample.nextVolume;
        gst->currentMuted = sample.muted;
        updateVisual(sample.nextVolume, sample.muted);

        // 50ms Trailing Coalesce 预览下发
        ULONGLONG const now = ::GetTickCount64();
        if (sample.nextVolume != gst->lastSentVolume && (now - gst->lastSendTick) >= 50ULL)
        {
            gst->lastSendTick = now;
            gst->lastSentVolume = sample.nextVolume;
            gst->trailingPending = false;
            EmitAudioCommand(setVolumeOp, targetId, sample.nextVolume, /*isPreview=*/true);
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
                    gst->trailingTimer.Tick([this, alive, gst, targetId, setVolumeOp](auto const&, auto const&) {
                        if (!*alive || !gst->pointerDown || !gst->trailingPending) return;
                        gst->trailingPending = false;
                        if (gst->currentVolume != gst->lastSentVolume)
                        {
                            gst->lastSendTick = ::GetTickCount64();
                            gst->lastSentVolume = gst->currentVolume;
                            EmitAudioCommand(setVolumeOp, targetId, gst->currentVolume, /*isPreview=*/true);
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

    auto finishGesture = [this, alive = m_alive, gst, weakTile, weakScale, targetId, toggleMuteOp, setVolumeOp, highlightBorder, paletteCopy](
                             bool isRelease, PointerRoutedEventArgs const* argsPtr) {
        if (!*alive || !gst->pointerDown) return;
        gst->pointerDown = false;
        gst->trailingPending = false;
        if (gst->trailingTimer)
        {
            gst->trailingTimer.Stop();
        }
        auto strong = weakTile.get();
        if (strong && argsPtr)
        {
            strong.ReleasePointerCapture(argsPtr->Pointer());
        }
        if (strong)
        {
            strong.BorderBrush(Ui::Brush(highlightBorder ? paletteCopy.Ink : Ui::Rgba(0, 0, 0, 0)));
        }
        if (auto sc = weakScale.get())
        {
            sc.ScaleX(1.0);
            sc.ScaleY(1.0);
        }

        bool const wasDragging = gst->isDragging;
        gst->isDragging = false;
        if (wasDragging)
        {
            m_anyTileDragging = false;
            EmitAudioCommand(setVolumeOp, targetId, gst->currentVolume, /*isPreview=*/false);
            if (m_pendingUpdateAfterDrag)
            {
                m_pendingUpdateAfterDrag = false;
                RefreshAllVisuals();
            }
        }
        else if (isRelease && AudioMixer::LiquidScrubMath::IsTapOnPointerUp(wasDragging))
        {
            EmitAudioCommand(toggleMuteOp, targetId, 0, /*isPreview=*/false);
        }
    };

    tile.PointerReleased([finishGesture](auto const&, PointerRoutedEventArgs const& args) {
        finishGesture(true, &args);
        args.Handled(true);
    });
    tile.PointerCaptureLost([finishGesture](auto const&, PointerRoutedEventArgs const&) {
        finishGesture(false, nullptr);
    });
    tile.PointerCanceled([finishGesture](auto const&, PointerRoutedEventArgs const&) {
        finishGesture(false, nullptr);
    });

    // 禁用磁贴滚轮调音量：滚轮事件自然交给外层 ScrollViewer 滚动设备列表，杜绝误触任何设备音量
    return tile;
}
