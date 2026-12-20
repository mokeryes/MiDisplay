#include "pch.h"
#include "UIP4LayoutPage.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <winrt/Windows.System.h>

#include "Config.h"
#include "Util.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Input;

namespace P4 = UIP4DisplayLayout;

namespace
{
    constexpr double kNudgeFineMm = 1.0;
    constexpr double kNudgeCoarseMm = 10.0;
    constexpr double kDraftEpsilonMm = 0.05;
    constexpr double kMinTileDip = 24.0;
    constexpr double kCanvasPaddingDip = 20.0;
    constexpr uint32_t kShiftModifierBit = 4u;

    double ThemeFontScale(UITheme::ThemeSnapshot const& snap) noexcept
    {
        double const s = snap.environment.fontScale;
        return (std::isfinite(s) && s > 0.0) ? s : 1.0;
    }

    int ClampedUnifiedCount(TrayProtocol::Snapshot const& state) noexcept
    {
        return (std::max)(0, (std::min)(state.unifiedDisplayCount, TrayProtocol::MaxUnifiedDisplays));
    }

    int ClampedPhysicalCount(TrayProtocol::Snapshot const& state) noexcept
    {
        return (std::max)(0, (std::min)(state.physicalDisplayCount, TrayProtocol::MaxMonitors));
    }

    std::wstring RoundedMm(double value)
    {
        return std::to_wstring(static_cast<long long>(std::llround(value)));
    }

    std::wstring SigNum(double value)
    {
        return std::to_wstring(static_cast<long long>(std::llround(value * 10.0)));
    }

    std::wstring FormatInches(double value)
    {
        return UIBase::Detail::FormatNumber(value, 1);
    }

    bool TryParseInches(std::wstring const& raw, double& out)
    {
        try
        {
            size_t idx = 0;
            double const v = std::stod(raw, &idx);
            if (idx != raw.size() || !std::isfinite(v)) return false;
            out = v;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    void StyleCaptionText(TextBlock const& tb, UITheme::ThemeSnapshot const& snap)
    {
        if (!tb) return;
        UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, ThemeFontScale(snap));
        tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
    }

    void StyleLabelText(TextBlock const& tb, UITheme::ThemeSnapshot const& snap)
    {
        if (!tb) return;
        UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeBody, ThemeFontScale(snap));
        tb.FontWeight(UIThemeWin::ToFontWeight(600));
        tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
    }

    UIBase::Base02Button MakeButton(
        UITheme::ThemeSnapshot const& snap,
        std::wstring const& label,
        UIBase::Base02Variant variant,
        bool enabled,
        std::function<void()> onClick,
        std::wstring const& accessibleName = {})
    {
        UIBase::Base02ButtonOptions opts{};
        opts.label = label;
        opts.accessibleName = accessibleName.empty() ? label : accessibleName;
        opts.variant = variant;
        opts.enabled = enabled;
        opts.minHeight = 30.0;
        opts.onClick = std::move(onClick);
        return UIBase::CreateBase02ActionButton(snap, std::move(opts));
    }
}

// =============================================================================
// UIP4LayoutCanvasView (Layout-01)
// =============================================================================

struct UIP4LayoutCanvasView::Impl
{
    struct Visual
    {
        std::wstring key;
        std::wstring hostLabel;
        bool isLocal{ true };
        bool hovered{ false };
        bool focused{ false };
        Border border{ nullptr };
        TextBlock title{ nullptr };
        TextBlock caption{ nullptr };
        TextBlock detail{ nullptr };
        winrt::event_token tPressed{};
        winrt::event_token tMoved{};
        winrt::event_token tReleased{};
        winrt::event_token tCaptureLost{};
        winrt::event_token tCanceled{};
        winrt::event_token tEntered{};
        winrt::event_token tExited{};
        winrt::event_token tKeyDown{};
        winrt::event_token tGotFocus{};
        winrt::event_token tLostFocus{};
        winrt::event_token tTapped{};
    };

    Impl(
        TrayProtocol::Snapshot const& s,
        UIP3ThemeRuntime& t,
        bool ro,
        double h,
        UIP4LayoutCanvasView::Callbacks cb,
        std::shared_ptr<bool> a)
        : state(s)
        , theme(t)
        , readOnly(ro)
        , preferredHeight((std::isfinite(h) && h >= 120.0) ? h : 260.0)
        , callbacks(std::move(cb))
        , ownerAlive(std::move(a))
        , engine(ro)
    {
    }

    TrayProtocol::Snapshot const& state;
    UIP3ThemeRuntime& theme;
    bool readOnly;
    double preferredHeight;
    UIP4LayoutCanvasView::Callbacks callbacks;
    std::shared_ptr<bool> ownerAlive;

    P4::LayoutCanvasEngine engine;
    std::vector<P4::CanvasDisplayItem> baseline;
    std::vector<std::wstring> hostLabels;

    StackPanel root{ nullptr };
    Border host{ nullptr };
    Canvas canvas{ nullptr };
    TextBlock emptyText{ nullptr };
    StackPanel actionRow{ nullptr };
    TextBlock hintText{ nullptr };
    std::unique_ptr<UIBase::Base02Button> finishBtn;
    std::unique_ptr<UIBase::Base02Button> cancelBtn;
    winrt::event_token hostSizeChangedToken{};

    std::vector<Visual> visuals;
    double canvasW{ 0.0 };
    double canvasH{ 0.0 };

    std::wstring selectedKey;
    std::wstring structSig;
    std::wstring lastSig;
    std::wstring lastKeySig;
    std::wstring statusMessage;
    bool commitPending{ false };
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer commitTimeoutTimer{ nullptr };
    winrt::event_token commitTimeoutToken{};
    bool initialized{ false };
    bool shuttingDown{ false };

    // Interaction session state.
    bool draftActive{ false };
    bool frozen{ false };
    double frozenScale{ 1.0 };
    double frozenOffX{ 0.0 };
    double frozenOffY{ 0.0 };
    double dragStartPx{ 0.0 };
    double dragStartPy{ 0.0 };
    uint32_t activePointerId{ 0 };
    std::wstring dragKey;

    // ---------------------------------------------------------------- build

    void Build()
    {
        auto const& snap = theme.Snapshot();

        root = StackPanel();
        root.Orientation(Orientation::Vertical);
        root.Spacing(8.0);

        canvas = Canvas();
        canvas.HorizontalAlignment(HorizontalAlignment::Stretch);
        canvas.VerticalAlignment(VerticalAlignment::Stretch);

        emptyText = TextBlock();
        emptyText.Text(L"未检测到显示器排列信息");
        emptyText.HorizontalAlignment(HorizontalAlignment::Center);
        emptyText.VerticalAlignment(VerticalAlignment::Center);
        emptyText.TextWrapping(TextWrapping::Wrap);
        emptyText.IsHitTestVisible(false);
        emptyText.Visibility(Visibility::Collapsed);

        Grid hostGrid;
        hostGrid.HorizontalAlignment(HorizontalAlignment::Stretch);
        hostGrid.VerticalAlignment(VerticalAlignment::Stretch);
        hostGrid.Children().Append(canvas);
        hostGrid.Children().Append(emptyText);

        host = Border();
        host.HorizontalAlignment(HorizontalAlignment::Stretch);
        host.Height(preferredHeight);
        host.MinHeight(preferredHeight);
        host.Child(hostGrid);
        host.IsTabStop(false);
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            host, readOnly ? L"屏幕排列概览" : L"屏幕排列画布");
        root.Children().Append(host);

        hostSizeChangedToken = host.SizeChanged(
            [this, alive = ownerAlive](winrt::Windows::Foundation::IInspectable const&, SizeChangedEventArgs const& args) {
                if (!alive || !*alive) return;
                canvasW = static_cast<double>(args.NewSize().Width);
                canvasH = static_cast<double>(args.NewSize().Height);
                UpdateLayout();
            });

        if (!readOnly)
        {
            actionRow = StackPanel();
            actionRow.Orientation(Orientation::Horizontal);
            actionRow.Spacing(8.0);
            actionRow.Visibility(Visibility::Collapsed);

            finishBtn = std::make_unique<UIBase::Base02Button>(MakeButton(
                snap, L"完成", UIBase::Base02Variant::Prominent, true,
                [this, alive = ownerAlive] {
                    if (!alive || !*alive) return;
                    Finish();
                },
                L"完成排列并应用"));
            cancelBtn = std::make_unique<UIBase::Base02Button>(MakeButton(
                snap, L"取消", UIBase::Base02Variant::Outlined, true,
                [this, alive = ownerAlive] {
                    if (!alive || !*alive) return;
                    CancelInteractionInternal(true);
                },
                L"取消排列修改"));
            actionRow.Children().Append(finishBtn->Root());
            actionRow.Children().Append(cancelBtn->Root());
            root.Children().Append(actionRow);

            hintText = TextBlock();
            hintText.TextWrapping(TextWrapping::Wrap);
            root.Children().Append(hintText);
        }

        StyleHost();
        ReloadFromState();
        UpdateHint();
    }

    // ---------------------------------------------------------------- data

    std::vector<P4::CanvasDisplayItem> BuildItemsFromState(std::vector<std::wstring>& hostNamesOut) const
    {
        std::vector<P4::CanvasDisplayItem> items;
        hostNamesOut.clear();
        int const count = ClampedUnifiedCount(state);
        items.reserve(static_cast<size_t>(count));
        hostNamesOut.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            auto const& src = state.unifiedDisplays[i];
            items.push_back(P4::CanvasDisplayItem::FromUnifiedDisplay(src, 1.0));
            hostNamesOut.push_back(UITransition::Text(src.hostName));
        }
        return items;
    }

    static std::wstring SigOf(
        std::vector<P4::CanvasDisplayItem> const& items,
        std::vector<std::wstring> const& hostNames,
        bool includePositions)
    {
        std::wstring sig = std::to_wstring(items.size());
        for (size_t i = 0; i < items.size(); ++i)
        {
            auto const& d = items[i];
            sig += L"|";
            sig += d.key;
            sig += L"#";
            sig += d.hostId;
            sig += L"#";
            sig += d.title;
            sig += L"#";
            sig += (i < hostNames.size()) ? hostNames[i] : std::wstring();
            sig += L"#";
            sig += std::to_wstring(d.rotationDegrees);
            sig += d.isLocal ? L"L" : L"P";
            sig += d.isPrimary ? L"M" : L"-";
            sig += d.isBuiltin ? L"B" : L"-";
            sig += SigNum(d.widthMm) + L"x" + SigNum(d.heightMm);
            sig += L"@" + std::to_wstring(static_cast<long long>(std::llround(d.logicalW)))
                + L"x" + std::to_wstring(static_cast<long long>(std::llround(d.logicalH)));
            if (includePositions)
            {
                sig += L"+" + SigNum(d.xMm) + L"," + SigNum(d.yMm);
            }
        }
        return sig;
    }

    static std::wstring KeySigOf(std::vector<P4::CanvasDisplayItem> const& items)
    {
        std::vector<std::wstring> keys;
        keys.reserve(items.size());
        for (auto const& d : items) keys.push_back(d.key);
        std::sort(keys.begin(), keys.end());
        std::wstring sig;
        for (auto const& k : keys)
        {
            sig += k;
            sig += L"|";
        }
        return sig;
    }

    // Replace the engine contents with the given items (never during a live drag / draft).
    void LoadItems(std::vector<P4::CanvasDisplayItem> items, std::vector<std::wstring> hostNames)
    {
        baseline = items;
        hostLabels = std::move(hostNames);
        lastSig = SigOf(items, hostLabels, true);
        lastKeySig = KeySigOf(items);
        std::wstring const newStructSig = SigOf(items, hostLabels, false);
        engine.SetDisplays(std::move(items));

        bool const selectionStillValid = !selectedKey.empty() && engine.FindDisplay(selectedKey) != nullptr;
        if (!selectionStillValid) selectedKey.clear();

        if (!initialized || newStructSig != structSig)
        {
            structSig = newStructSig;
            RebuildVisuals();
        }
        initialized = true;

        if (emptyText)
        {
            emptyText.Visibility(engine.Displays().empty() ? Visibility::Visible : Visibility::Collapsed);
        }
        RestyleAll();
        UpdateLayout();
    }

    void ReloadFromState()
    {
        std::vector<std::wstring> hostNames;
        auto items = BuildItemsFromState(hostNames);
        LoadItems(std::move(items), std::move(hostNames));
    }

    bool DraftDiffersFromBaseline() const
    {
        auto const& cur = engine.Displays();
        if (cur.size() != baseline.size()) return false;
        for (size_t i = 0; i < cur.size(); ++i)
        {
            if (std::fabs(cur[i].xMm - baseline[i].xMm) > kDraftEpsilonMm ||
                std::fabs(cur[i].yMm - baseline[i].yMm) > kDraftEpsilonMm)
            {
                return true;
            }
        }
        return false;
    }

    bool IsInteractingNow() const
    {
        return engine.IsDragging() || draftActive;
    }

    // ---------------------------------------------------------------- visuals

    Visual* FindVisual(std::wstring const& key)
    {
        for (auto& v : visuals)
        {
            if (v.key == key) return &v;
        }
        return nullptr;
    }

    void RevokeVisual(Visual& v)
    {
        if (!v.border) return;
        try
        {
            if (v.tPressed.value)     { v.border.PointerPressed(v.tPressed);         v.tPressed = {}; }
            if (v.tMoved.value)       { v.border.PointerMoved(v.tMoved);             v.tMoved = {}; }
            if (v.tReleased.value)    { v.border.PointerReleased(v.tReleased);       v.tReleased = {}; }
            if (v.tCaptureLost.value) { v.border.PointerCaptureLost(v.tCaptureLost); v.tCaptureLost = {}; }
            if (v.tCanceled.value)    { v.border.PointerCanceled(v.tCanceled);       v.tCanceled = {}; }
            if (v.tEntered.value)     { v.border.PointerEntered(v.tEntered);         v.tEntered = {}; }
            if (v.tExited.value)      { v.border.PointerExited(v.tExited);           v.tExited = {}; }
            if (v.tKeyDown.value)     { v.border.KeyDown(v.tKeyDown);                v.tKeyDown = {}; }
            if (v.tGotFocus.value)    { v.border.GotFocus(v.tGotFocus);              v.tGotFocus = {}; }
            if (v.tLostFocus.value)   { v.border.LostFocus(v.tLostFocus);            v.tLostFocus = {}; }
            if (v.tTapped.value)      { v.border.Tapped(v.tTapped);                  v.tTapped = {}; }
        }
        catch (...) {}
    }

    void ReleaseAllCaptures()
    {
        for (auto& v : visuals)
        {
            try
            {
                if (v.border) v.border.ReleasePointerCaptures();
            }
            catch (...) {}
        }
    }

    void ClearVisuals()
    {
        ReleaseAllCaptures();
        for (auto& v : visuals)
        {
            RevokeVisual(v);
        }
        if (canvas)
        {
            try { canvas.Children().Clear(); } catch (...) {}
        }
        visuals.clear();
    }

    void AttachHandlers(Visual& v)
    {
        std::wstring const key = v.key;

        v.tEntered = v.border.PointerEntered(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const&) {
                if (!alive || !*alive) return;
                if (auto* vis = FindVisual(key))
                {
                    vis->hovered = true;
                    StyleVisual(*vis);
                }
            });
        v.tExited = v.border.PointerExited(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const&) {
                if (!alive || !*alive) return;
                if (auto* vis = FindVisual(key))
                {
                    vis->hovered = false;
                    StyleVisual(*vis);
                }
            });

        if (readOnly)
        {
            v.tTapped = v.border.Tapped(
                [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, TappedRoutedEventArgs const& args) {
                    if (!alive || !*alive) return;
                    if (callbacks.onActivateReadOnly)
                    {
                        args.Handled(true);
                        callbacks.onActivateReadOnly(key);
                    }
                });
            return;
        }

        v.tPressed = v.border.PointerPressed(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& args) {
                if (!alive || !*alive) return;
                OnPointerPressed(key, args);
            });
        v.tMoved = v.border.PointerMoved(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& args) {
                if (!alive || !*alive) return;
                OnPointerMoved(key, args);
            });
        v.tReleased = v.border.PointerReleased(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const& args) {
                if (!alive || !*alive) return;
                OnPointerReleased(key, args);
            });
        v.tCaptureLost = v.border.PointerCaptureLost(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const&) {
                if (!alive || !*alive) return;
                OnPointerLost(key);
            });
        v.tCanceled = v.border.PointerCanceled(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, PointerRoutedEventArgs const&) {
                if (!alive || !*alive) return;
                OnPointerLost(key);
            });
        v.tKeyDown = v.border.KeyDown(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, KeyRoutedEventArgs const& args) {
                if (!alive || !*alive) return;
                OnKeyDown(key, args);
            });
        v.tGotFocus = v.border.GotFocus(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&) {
                if (!alive || !*alive) return;
                if (auto* vis = FindVisual(key))
                {
                    vis->focused = true;
                }
                SelectKey(key);
                if (auto* vis = FindVisual(key))
                {
                    StyleVisual(*vis);
                }
            });
        v.tLostFocus = v.border.LostFocus(
            [this, alive = ownerAlive, key](winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&) {
                if (!alive || !*alive) return;
                if (auto* vis = FindVisual(key))
                {
                    vis->focused = false;
                    StyleVisual(*vis);
                }
            });
    }

    void RebuildVisuals()
    {
        ClearVisuals();
        if (!canvas) return;

        auto const& items = engine.Displays();
        visuals.reserve(items.size());
        for (size_t i = 0; i < items.size(); ++i)
        {
            auto const& d = items[i];
            Visual v;
            v.key = d.key;
            v.isLocal = d.isLocal;
            v.hostLabel = (i < hostLabels.size()) ? hostLabels[i] : std::wstring();

            v.border = Border();
            v.border.IsTabStop(!readOnly);
            v.border.UseSystemFocusVisuals(false);
            v.border.Padding(UIThemeWin::ToThickness(4.0));

            std::wstring const titleText = d.title.empty() ? std::wstring(L"显示器") : d.title;
            std::wstring peerLabel = v.hostLabel.empty() ? std::wstring(L"对端") : v.hostLabel;
            std::wstring caption = d.isPrimary ? std::wstring(L"主屏 · ") : std::wstring();
            caption += d.isLocal ? std::wstring(L"本机") : peerLabel;
            std::wstring detail = std::to_wstring(static_cast<long long>(std::llround(d.logicalW)))
                + L" × " + std::to_wstring(static_cast<long long>(std::llround(d.logicalH)));
            if (d.rotationDegrees != 0)
            {
                detail += L" · 旋转 " + std::to_wstring(d.rotationDegrees) + L"°";
            }

            v.title = TextBlock();
            v.title.Text(winrt::hstring(titleText));
            v.title.TextTrimming(TextTrimming::CharacterEllipsis);
            v.title.TextWrapping(TextWrapping::NoWrap);
            v.title.MaxLines(1);
            v.title.HorizontalAlignment(HorizontalAlignment::Center);
            v.title.IsHitTestVisible(false);

            v.caption = TextBlock();
            v.caption.Text(winrt::hstring(caption));
            v.caption.TextTrimming(TextTrimming::CharacterEllipsis);
            v.caption.TextWrapping(TextWrapping::NoWrap);
            v.caption.MaxLines(1);
            v.caption.HorizontalAlignment(HorizontalAlignment::Center);
            v.caption.IsHitTestVisible(false);

            v.detail = TextBlock();
            v.detail.Text(winrt::hstring(detail));
            v.detail.TextTrimming(TextTrimming::CharacterEllipsis);
            v.detail.TextWrapping(TextWrapping::NoWrap);
            v.detail.MaxLines(1);
            v.detail.HorizontalAlignment(HorizontalAlignment::Center);
            v.detail.IsHitTestVisible(false);

            StackPanel inner;
            inner.Orientation(Orientation::Vertical);
            inner.Spacing(2.0);
            inner.HorizontalAlignment(HorizontalAlignment::Center);
            inner.VerticalAlignment(VerticalAlignment::Center);
            inner.IsHitTestVisible(false);
            inner.Children().Append(v.title);
            inner.Children().Append(v.caption);
            inner.Children().Append(v.detail);
            v.border.Child(inner);

            winrt::Microsoft::UI::Xaml::Controls::ToolTipService::SetToolTip(
                v.border, winrt::box_value(winrt::hstring(titleText + L"（" + caption + L"）")));

            Canvas::SetZIndex(v.border, 1);
            canvas.Children().Append(v.border);
            visuals.push_back(std::move(v));
            AttachHandlers(visuals.back());
        }
    }

    // ---------------------------------------------------------------- layout

    void UpdateLayout()
    {
        if (!canvas) return;
        auto const& items = engine.Displays();
        if (items.empty() || visuals.size() != items.size()) return;
        if (canvasW <= 0.0 || canvasH <= 0.0) return;

        double scale = 1.0;
        double offX = 0.0;
        double offY = 0.0;
        if (frozen)
        {
            scale = frozenScale;
            offX = frozenOffX;
            offY = frozenOffY;
        }
        else
        {
            auto const proj = engine.Project(canvasW, canvasH, kCanvasPaddingDip);
            if (proj.isEmpty()) return;
            scale = proj.scale;
            offX = proj.offsetX;
            offY = proj.offsetY;
        }

        for (size_t i = 0; i < items.size(); ++i)
        {
            auto const& d = items[i];
            auto& v = visuals[i];
            if (!v.border) continue;

            double const x = d.xMm * scale + offX;
            double const y = d.yMm * scale + offY;
            double const tw = (std::max)(kMinTileDip, d.EffectiveWidthMm() * scale);
            double const th = (std::max)(kMinTileDip, d.EffectiveHeightMm() * scale);

            Canvas::SetLeft(v.border, x);
            Canvas::SetTop(v.border, y);
            v.border.Width(tw);
            v.border.Height(th);

            double const textW = (std::max)(8.0, tw - 12.0);
            v.title.MaxWidth(textW);
            v.caption.MaxWidth(textW);
            v.detail.MaxWidth(textW);
            bool const roomForCaption = (th >= 48.0 && tw >= 60.0);
            bool const roomForDetail = (th >= 64.0 && tw >= 72.0);
            v.caption.Visibility(roomForCaption ? Visibility::Visible : Visibility::Collapsed);
            v.detail.Visibility(roomForDetail ? Visibility::Visible : Visibility::Collapsed);

            std::wstring const name = (d.title.empty() ? std::wstring(L"显示器") : d.title)
                + L"，位于 " + RoundedMm(d.xMm) + L", " + RoundedMm(d.yMm) + L" 毫米";
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                v.border, winrt::hstring(name));
        }
    }

    // ---------------------------------------------------------------- styling

    void StyleHost()
    {
        if (!host) return;
        auto const& snap = theme.Snapshot();
        auto const slots = snap.ResolveComponent("Layout-01", 0);
        bool const solid = UIThemeWin::ShouldFallbackToSolid(snap);
        bool const hc = snap.environment.highContrast;

        auto tile = snap.tokens.Color("color.tile");
        if (solid) tile = tile.WithAlpha(0xFF);
        host.Background(UIThemeWin::ToBrush(tile));
        host.BorderBrush(UIThemeWin::ToBrush(hc ? UIThemeWin::FocusColor(snap) : slots.line));
        host.BorderThickness(UIThemeWin::ToThickness((std::max)(slots.stroke, 1.0)));
        host.CornerRadius(UIThemeWin::ToCornerRadius(snap.tokens.radiusWell + 4.0));

        if (emptyText)
        {
            StyleCaptionText(emptyText, snap);
        }
        if (hintText)
        {
            StyleCaptionText(hintText, snap);
        }
    }

    void StyleVisual(Visual& v)
    {
        if (!v.border) return;
        auto const& snap = theme.Snapshot();
        double const scale = ThemeFontScale(snap);
        bool const solid = UIThemeWin::ShouldFallbackToSolid(snap);
        bool const hc = snap.environment.highContrast;
        bool const selected = !selectedKey.empty() && (v.key == selectedKey);
        bool const dragging = engine.IsDragging()
            && engine.DraggingKey().has_value()
            && *engine.DraggingKey() == v.key;
        bool const locked = !readOnly && state.screenCalibrationActive;

        UITheme::StateMask mask = 0;
        if (v.hovered && !locked) mask = UITheme::AddState(mask, UITheme::ControlState::Hover);
        if (dragging)             mask = UITheme::AddState(mask, UITheme::ControlState::Dragging);
        if (selected)             mask = UITheme::AddState(mask, UITheme::ControlState::Selected);
        if (locked)               mask = UITheme::AddState(mask, UITheme::ControlState::Disabled);
        auto const slots = snap.ResolveComponent("Layout-01", mask);

        auto const ink = snap.tokens.Color("color.ink");
        auto const secondary = snap.tokens.Color("color.secondary");
        auto const surface = snap.tokens.Color("color.surface");
        auto const hover = snap.tokens.Color("color.hover");
        auto const selectedFill = snap.tokens.Color("color.selected");
        auto const onSelected = snap.tokens.Color("color.onSelected");
        auto const focusColor = snap.tokens.Color("color.focus");

        UITheme::ColorValue fill = v.isLocal ? surface : UIBase::Detail::BlendOver(ink, surface, 0.07);
        if (v.hovered && !selected && !locked) fill = hover;
        if (selected) fill = selectedFill;
        if (solid) fill = fill.WithAlpha(0xFF);

        UITheme::ColorValue border = v.isLocal ? ink.WithAlpha(static_cast<uint8_t>(hc ? 0xFF : 0xB8)) : secondary;
        double thickness = v.isLocal ? 1.6 : (std::max)(1.0, slots.stroke);
        if (selected) border = selectedFill.WithAlpha(0xFF);
        if (v.focused)
        {
            border = focusColor;
            thickness = (std::max)(thickness, snap.tokens.strokeFocus);
        }
        if (dragging) thickness = (std::max)(thickness, 2.0);
        if (hc)
        {
            if (!v.focused) border = ink;
            thickness = (std::max)(thickness, 2.0);
        }

        UITheme::ColorValue mainText = selected ? onSelected : (v.isLocal ? ink : secondary);
        UITheme::ColorValue subText = selected ? onSelected : secondary;

        v.border.Background(UIThemeWin::ToBrush(fill));
        v.border.BorderBrush(UIThemeWin::ToBrush(border));
        v.border.BorderThickness(UIThemeWin::ToThickness(thickness));
        v.border.CornerRadius(UIThemeWin::ToCornerRadius((std::max)(4.0, snap.tokens.radiusWell)));
        v.border.Opacity(locked ? 0.55 : 1.0);
        Canvas::SetZIndex(v.border, dragging ? 20 : (selected ? 5 : 1));

        UITheme::FontSpec titleFont = slots.labelFont;
        titleFont.size = (std::min)(titleFont.size, 13.0);
        titleFont.weight = 600;
        UIThemeWin::ApplyFontSpec(v.title, titleFont, scale);
        v.title.Foreground(UIThemeWin::ToBrush(mainText));
        UIThemeWin::ApplyFontSpec(v.caption, snap.tokens.typeCaption, scale);
        v.caption.Foreground(UIThemeWin::ToBrush(subText));
        UIThemeWin::ApplyFontSpec(v.detail, snap.tokens.typeCaption, scale);
        v.detail.Foreground(UIThemeWin::ToBrush(subText));
    }

    void RestyleAll()
    {
        for (auto& v : visuals)
        {
            StyleVisual(v);
        }
    }

    void UpdateHint()
    {
        if (!hintText) return;
        std::wstring text;
        if (!statusMessage.empty())
        {
            text = statusMessage;
        }
        else if (state.screenCalibrationActive)
        {
            text = L"实屏校准进行中，排列画布暂不可编辑";
        }
        else if (draftActive)
        {
            text = L"排列已修改：按「完成」应用到系统，或按 Esc 取消";
        }
        else
        {
            text = L"方向键微调 1 mm，Shift 微调 10 mm，Enter 完成，Esc 取消";
        }
        hintText.Text(winrt::hstring(text));
    }

    void UpdateToolbar()
    {
        if (actionRow)
        {
            actionRow.Visibility(draftActive ? Visibility::Visible : Visibility::Collapsed);
        }
        UpdateHint();
    }

    // ---------------------------------------------------------------- selection

    void SelectKey(std::wstring const& key)
    {
        if (selectedKey == key) return;
        selectedKey = key;
        RestyleAll();
        if (callbacks.onSelectionChanged)
        {
            callbacks.onSelectionChanged(key);
        }
    }

    // ---------------------------------------------------------------- pointer

    void OnPointerPressed(std::wstring const& key, PointerRoutedEventArgs const& args)
    {
        if (readOnly || shuttingDown) return;
        if (state.screenCalibrationActive) return;
        if (!UIBase::Detail::IsPrimaryPointerPress(args, canvas)) return;
        if (engine.IsDragging()) return;

        SelectKey(key);
        auto* v = FindVisual(key);
        if (!v || !v->border) return;

        auto const proj = engine.Project(canvasW, canvasH, kCanvasPaddingDip);
        if (proj.isEmpty() || !(proj.scale > 0.0)) return;
        if (!engine.BeginDrag(key)) return;

        auto const pt = args.GetCurrentPoint(canvas).Position();
        dragStartPx = static_cast<double>(pt.X);
        dragStartPy = static_cast<double>(pt.Y);
        frozenScale = proj.scale;
        frozenOffX = proj.offsetX;
        frozenOffY = proj.offsetY;
        frozen = true;
        dragKey = key;
        activePointerId = args.Pointer().PointerId();

        bool captured = false;
        try
        {
            captured = v->border.CapturePointer(args.Pointer());
        }
        catch (...)
        {
            captured = false;
        }
        if (!captured)
        {
            engine.CancelDrag();
            frozen = false;
            dragKey.clear();
            return;
        }

        CancelCommitTimeout();
        statusMessage.clear();
        SyncLayoutDragSafePoint(true);
        try { v->border.Focus(FocusState::Pointer); } catch (...) {}
        args.Handled(true);
        RestyleAll();
        UpdateHint();
    }

    void OnPointerMoved(std::wstring const& key, PointerRoutedEventArgs const& args)
    {
        if (!engine.IsDragging() || key != dragKey) return;
        if (args.Pointer().PointerId() != activePointerId) return;
        if (!(frozenScale > 0.0)) return;

        auto const pt = args.GetCurrentPoint(canvas).Position();
        double const dxMm = (static_cast<double>(pt.X) - dragStartPx) / frozenScale;
        double const dyMm = (static_cast<double>(pt.Y) - dragStartPy) / frozenScale;
        if (engine.PreviewDrag(dxMm, dyMm))
        {
            UpdateLayout();
        }
        args.Handled(true);
    }

    void OnPointerReleased(std::wstring const& key, PointerRoutedEventArgs const& args)
    {
        if (!engine.IsDragging() || key != dragKey) return;
        EndPointerDrag(true);
        args.Handled(true);
    }

    void OnPointerLost(std::wstring const& key)
    {
        // Capture lost / canceled while dragging: abort the in-flight drag, never auto-commit.
        if (!engine.IsDragging() || key != dragKey) return;
        EndPointerDrag(false);
    }

    void EndPointerDrag(bool commit)
    {
        std::wstring const key = dragKey;
        if (commit)
        {
            engine.CommitDrag();
        }
        else
        {
            engine.CancelDrag();
        }
        frozen = false;
        dragKey.clear();
        activePointerId = 0;
        draftActive = DraftDiffersFromBaseline();
        SyncLayoutDragSafePoint(false);

        // Engine state is final before the capture is released (CaptureLost re-enters OnPointerLost).
        if (auto* v = FindVisual(key))
        {
            try { if (v->border) v->border.ReleasePointerCaptures(); } catch (...) {}
        }
        RestyleAll();
        UpdateLayout();
        UpdateToolbar();
    }

    // ---------------------------------------------------------------- keyboard

    void OnKeyDown(std::wstring const& key, KeyRoutedEventArgs const& args)
    {
        if (readOnly || shuttingDown) return;
        using VK = winrt::Windows::System::VirtualKey;
        VK const k = args.Key();

        if (k == VK::Escape)
        {
            if (IsInteractingNow())
            {
                CancelInteractionInternal(true);
                args.Handled(true);
            }
            return;
        }
        if (k == VK::Enter)
        {
            if (IsInteractingNow())
            {
                Finish();
                args.Handled(true);
            }
            return;
        }

        double dx = 0.0;
        double dy = 0.0;
        if (k == VK::Left)       dx = -1.0;
        else if (k == VK::Right) dx = 1.0;
        else if (k == VK::Up)    dy = -1.0;
        else if (k == VK::Down)  dy = 1.0;
        else return;

        if (state.screenCalibrationActive) return;
        if (engine.IsDragging())
        {
            args.Handled(true);
            return;
        }

        double const step = ((UIBase::Detail::ReadModifierMask() & kShiftModifierBit) != 0u)
            ? kNudgeCoarseMm
            : kNudgeFineMm;
        if (engine.KeyboardNudge(key, dx, dy, step))
        {
            CancelCommitTimeout();
            statusMessage.clear();
            draftActive = DraftDiffersFromBaseline();
            UpdateLayout();
            UpdateToolbar();
            args.Handled(true);
        }
    }

    // ---------------------------------------------------------------- commit / cancel

    bool BuildPayload(TrayProtocol::PeerApplyLayoutPayload& payload) const
    {
        int const count = ClampedUnifiedCount(state);
        if (count <= 0) return false;

        payload = TrayProtocol::PeerApplyLayoutPayload{};
        payload.applyToSystem = true;
        payload.displayCount = count;
        auto const& edited = engine.Displays();
        for (int i = 0; i < count; ++i)
        {
            size_t const idx = static_cast<size_t>(i);
            payload.displays[i] = state.unifiedDisplays[i];
            std::wstring const key = P4::CanvasDisplayItem::FromUnifiedDisplay(state.unifiedDisplays[i], 1.0).key;
            P4::CanvasDisplayItem const* e = nullptr;
            if (idx < edited.size() && edited[idx].key == key)
            {
                e = &edited[idx];
            }
            else
            {
                e = engine.FindDisplay(key);
            }
            if (e)
            {
                payload.displays[i].xMm = std::round(e->xMm * 10.0) / 10.0;
                payload.displays[i].yMm = std::round(e->yMm * 10.0) / 10.0;
            }
        }
        return true;
    }

    void CancelCommitTimeout()
    {
        commitPending = false;
        try
        {
            if (commitTimeoutTimer)
            {
                commitTimeoutTimer.Stop();
                if (commitTimeoutToken.value)
                {
                    commitTimeoutTimer.Tick(commitTimeoutToken);
                    commitTimeoutToken = {};
                }
                commitTimeoutTimer = nullptr;
            }
        }
        catch (...)
        {
        }
    }

    void ArmCommitTimeout()
    {
        CancelCommitTimeout();
        commitPending = true;
        try
        {
            auto dq = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
            if (!dq)
            {
                commitPending = false;
                return;
            }
            commitTimeoutTimer = dq.CreateTimer();
            commitTimeoutTimer.Interval(std::chrono::seconds(5));
            commitTimeoutTimer.IsRepeating(false);
            commitTimeoutToken = commitTimeoutTimer.Tick([this, alive = ownerAlive](auto const&, auto const&) {
                if (!alive || !*alive || shuttingDown) return;
                if (!commitPending) return;
                CancelCommitTimeout();
                statusMessage.clear();
                ReloadFromState();
                UpdateToolbar();
            });
            commitTimeoutTimer.Start();
        }
        catch (...)
        {
            commitPending = false;
        }
    }

    void Finish()
    {
        if (readOnly) return;
        if (engine.IsDragging())
        {
            EndPointerDrag(true);
        }
        if (!draftActive) return;

        TrayProtocol::PeerApplyLayoutPayload payload{};
        bool delivered = false;
        if (BuildPayload(payload) && callbacks.onCommit)
        {
            delivered = callbacks.onCommit(payload);
        }

        draftActive = false;
        if (delivered)
        {
            // Keep the edited layout on screen until the tray publishes the applied layout
            // (lastSig still holds the pre-commit signature, so the next changed snapshot reloads).
            baseline = engine.Displays();
            statusMessage = L"排列已提交，正在应用到系统…";
            ArmCommitTimeout();
            UpdateToolbar();
        }
        else
        {
            CancelCommitTimeout();
            statusMessage = L"无法连接托盘进程，排列未应用";
            ReloadFromState();
            UpdateToolbar();
        }
    }

    bool layoutDragTokenHeld{ false };

    void SyncLayoutDragSafePoint(bool active)
    {
        if (layoutDragTokenHeld == active) return;
        layoutDragTokenHeld = active;
        if (active)
        {
            theme.BeginInteraction("layout.canvas.drag");
        }
        else
        {
            theme.EndInteraction("layout.canvas.drag");
        }
    }

    void CancelInteractionInternal(bool reload)
    {
        bool const wasActive = engine.IsDragging() || draftActive;
        if (engine.IsDragging())
        {
            engine.CancelDrag();
        }
        frozen = false;
        dragKey.clear();
        activePointerId = 0;
        draftActive = false;
        SyncLayoutDragSafePoint(false);
        ReleaseAllCaptures();
        CancelCommitTimeout();
        statusMessage.clear();
        if (wasActive && reload)
        {
            ReloadFromState();
        }
        else if (wasActive)
        {
            // Engine still holds the discarded draft: force the next sync to reload from the snapshot.
            lastSig.clear();
        }
        UpdateToolbar();
    }

    // ---------------------------------------------------------------- sync

    void Sync()
    {
        if (shuttingDown) return;

        std::vector<std::wstring> hostNames;
        auto items = BuildItemsFromState(hostNames);

        if (state.screenCalibrationActive && IsInteractingNow())
        {
            CancelInteractionInternal(false);
        }

        if (IsInteractingNow())
        {
            if (KeySigOf(items) != lastKeySig)
            {
                // Hotplug / unplug while a draft exists: discard the draft, then rebuild.
                CancelInteractionInternal(false);
            }
            else
            {
                UpdateHint();
                return;
            }
        }

        std::wstring const sig = SigOf(items, hostNames, true);
        if (initialized && sig == lastSig)
        {
            RestyleAll();
            UpdateHint();
            return;
        }
        CancelCommitTimeout();
        statusMessage.clear();
        LoadItems(std::move(items), std::move(hostNames));
        UpdateToolbar();
    }

    void ApplyTheme()
    {
        auto const& snap = theme.Snapshot();
        StyleHost();
        RestyleAll();
        if (finishBtn) finishBtn->ApplySnapshot(snap);
        if (cancelBtn) cancelBtn->ApplySnapshot(snap);
        UpdateHint();
    }

    void Shutdown()
    {
        shuttingDown = true;
        CancelCommitTimeout();
        try
        {
            if (engine.IsDragging()) engine.CancelDrag();
        }
        catch (...) {}
        SyncLayoutDragSafePoint(false);
        draftActive = false;
        frozen = false;
        dragKey.clear();
        ClearVisuals();
        try
        {
            if (host && hostSizeChangedToken.value)
            {
                host.SizeChanged(hostSizeChangedToken);
            }
        }
        catch (...) {}
        hostSizeChangedToken = {};
        finishBtn.reset();
        cancelBtn.reset();
        callbacks = {};
    }
};

UIP4LayoutCanvasView::UIP4LayoutCanvasView(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    bool readOnly,
    double preferredHeightDip,
    Callbacks callbacks)
{
    m_impl = std::make_unique<Impl>(
        state, themeRuntime, readOnly, preferredHeightDip, std::move(callbacks), m_alive);
    m_impl->Build();
    m_root = m_impl->root;
}

UIP4LayoutCanvasView::~UIP4LayoutCanvasView()
{
    if (m_alive) *m_alive = false;
    if (m_impl)
    {
        m_impl->Shutdown();
        m_impl.reset();
    }
    m_root = nullptr;
}

void UIP4LayoutCanvasView::SyncFromSnapshot()
{
    if (!m_impl) return;
    m_impl->Sync();
}

void UIP4LayoutCanvasView::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}

void UIP4LayoutCanvasView::CancelInteraction()
{
    if (!m_impl) return;
    m_impl->CancelInteractionInternal(true);
}

bool UIP4LayoutCanvasView::IsInteracting() const
{
    return m_impl && m_impl->IsInteractingNow();
}

std::wstring UIP4LayoutCanvasView::SelectedDisplayKey() const
{
    return m_impl ? m_impl->selectedKey : std::wstring();
}

// =============================================================================
// UIP4LayoutPage (Layout-01..Layout-04)
// =============================================================================

namespace
{
    enum class TextRole : uint8_t
    {
        Caption = 0,
        Label
    };

    // Text section ids (so a rebuilt section only drops its own styled texts).
    constexpr int kSecSizeDynamic = 1;
    constexpr int kSecSizeStatic = 2;
    constexpr int kSecIdentifyDynamic = 3;
    constexpr int kSecIdentifyStatic = 4;
    constexpr int kSecCalibrationDynamic = 5;
    constexpr int kSecCanvasStatic = 6;

    struct Preset
    {
        char const* id;
        wchar_t const* label;
        double inches;
    };

    constexpr Preset kPresets[] = {
        { "24", L"24 英寸", 24.0 },
        { "27", L"27 英寸", 27.0 },
        { "32", L"32 英寸", 32.0 },
        { "34", L"34 英寸", 34.0 },
    };
    constexpr char const* kCustomPresetId = "custom";

    std::string MatchPresetId(double inches)
    {
        for (auto const& p : kPresets)
        {
            if (std::fabs(p.inches - inches) < 1e-6) return p.id;
        }
        return kCustomPresetId;
    }

    double PresetInches(std::string const& id)
    {
        for (auto const& p : kPresets)
        {
            if (id == p.id) return p.inches;
        }
        return 0.0;
    }
}

struct UIP4LayoutPage::Impl
{
    struct StyledText
    {
        int section{ 0 };
        TextRole role{ TextRole::Caption };
        TextBlock block{ nullptr };
    };

    struct PhysDraft
    {
        std::string presetId;
        std::wstring text;
    };

    struct PhysRow
    {
        std::wstring key;
        bool hasError{ false };
        TextBlock statusBlock{ nullptr };
        std::optional<UIBase::Base05OptionGroup> presets;
        std::optional<UIBase::Base07EditField> field;
        std::optional<UIBase::Base02Button> applyBtn;
        std::optional<UIBase::Base02Button> resetBtn;
    };

    Impl(
        TrayProtocol::Snapshot const& s,
        UIP3ThemeRuntime& t,
        UIP3Shell::ControlCenterNavState& n,
        UIP4LayoutPage::Callbacks cb,
        std::shared_ptr<bool> a)
        : state(s)
        , theme(t)
        , navState(n)
        , callbacks(std::move(cb))
        , ownerAlive(std::move(a))
    {
    }

    TrayProtocol::Snapshot const& state;
    UIP3ThemeRuntime& theme;
    // Stored for contract parity: the Control Center shell renders the missing-target notice above all pages.
    UIP3Shell::ControlCenterNavState& navState;
    UIP4LayoutPage::Callbacks callbacks;
    std::shared_ptr<bool> ownerAlive;

    UITransition::Summary summary{};
    uint64_t revision{ 0 };
    bool shuttingDown{ false };

    StackPanel root{ nullptr };
    std::vector<StyledText> texts;

    // Layout-01 canvas.
    std::unique_ptr<UIP4LayoutCanvasView> canvasView;
    StackPanel canvasNoticeHost{ nullptr };
    std::vector<UIBase::Base10InlineNotice> canvasNotices;
    std::wstring canvasNoticeSig{ L"?" };
    std::unique_ptr<UIBase::Base01Group> canvasGroup;

    // Layout-02 physical size + seam warp.
    StackPanel physRowsHost{ nullptr };
    std::vector<std::unique_ptr<PhysRow>> physRows;
    std::map<std::wstring, PhysDraft> drafts;
    std::wstring physSig{ L"?" };
    std::optional<UIBase::Base04ToggleControl> seamToggle;
    std::optional<UIBase::Base03SettingsRow> seamRow;
    Border seamRecHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> seamRecNotice;
    std::wstring seamRecSig{ L"?" };
    ULONGLONG seamRequestedAtMs{ 0 };
    std::unique_ptr<UIBase::Base01Group> sizeGroup;

    // Layout-03 identify.
    StackPanel identifyHost{ nullptr };
    std::vector<UIBase::Base02Button> identifyButtons;
    std::vector<UIBase::Base03SettingsRow> identifyRows;
    std::optional<UIBase::Base02Button> identifyAllBtn;
    std::wstring identifySig{ L"?" };
    std::unique_ptr<UIBase::Base01Group> identifyGroup;

    // Layout-04 calibration.
    StackPanel calHost{ nullptr };
    std::optional<UIBase::Base02Button> calButton;
    std::optional<UIBase::Base10InlineNotice> calNotice;
    std::wstring calSig{ L"?" };
    std::unique_ptr<UIBase::Base01Group> calGroup;

    // ---------------------------------------------------------------- text helpers

    void StyleText(StyledText const& st)
    {
        auto const& snap = theme.Snapshot();
        if (st.role == TextRole::Label) StyleLabelText(st.block, snap);
        else StyleCaptionText(st.block, snap);
    }

    TextBlock AddText(int section, std::wstring const& text, TextRole role)
    {
        TextBlock tb;
        tb.Text(winrt::hstring(text));
        tb.TextWrapping(TextWrapping::Wrap);
        StyledText st{};
        st.section = section;
        st.role = role;
        st.block = tb;
        StyleText(st);
        texts.push_back(std::move(st));
        return tb;
    }

    void RemoveTexts(int section)
    {
        texts.erase(
            std::remove_if(texts.begin(), texts.end(), [section](StyledText const& st) {
                return st.section == section;
            }),
            texts.end());
    }

    void PostCommand(TrayProtocol::Command cmd, int value)
    {
        if (callbacks.postCommand)
        {
            callbacks.postCommand(cmd, value);
        }
    }

    // ---------------------------------------------------------------- build

    void Build()
    {
        auto const& snap = theme.Snapshot();

        root = StackPanel();
        root.Orientation(Orientation::Vertical);
        root.Spacing(14.0);

        BuildCanvasSection(snap);
        BuildSizeSection(snap);
        BuildIdentifySection(snap);
        BuildCalibrationSection(snap);
    }

    void BuildCanvasSection(UITheme::ThemeSnapshot const& snap)
    {
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        canvasNoticeHost = StackPanel();
        canvasNoticeHost.Orientation(Orientation::Vertical);
        canvasNoticeHost.Spacing(8.0);
        body.Children().Append(canvasNoticeHost);

        UIP4LayoutCanvasView::Callbacks cvCbs{};
        cvCbs.onCommit = [this, alive = ownerAlive](TrayProtocol::PeerApplyLayoutPayload const& payload) -> bool {
            if (!alive || !*alive) return false;
            if (!callbacks.applyLayout) return false;
            return callbacks.applyLayout(payload);
        };
        canvasView = std::make_unique<UIP4LayoutCanvasView>(state, theme, false, 260.0, std::move(cvCbs));
        body.Children().Append(canvasView->Root());

        body.Children().Append(AddText(
            kSecCanvasStatic,
            L"拖动屏幕可按物理毫米调整本机与对端的相对位置，靠近边缘时自动吸附；松开后点击「完成」才会应用到系统。",
            TextRole::Caption));

        UIBase::Base01GroupOptions opts{};
        opts.title = L"屏幕排列画布";
        opts.subtitle = L"按真实物理尺寸呈现所有活跃显示器";
        opts.accessibleName = L"屏幕排列画布";
        canvasGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(opts)));
        root.Children().Append(canvasGroup->Root());
    }

    void BuildSizeSection(UITheme::ThemeSnapshot const& snap)
    {
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        physRowsHost = StackPanel();
        physRowsHost.Orientation(Orientation::Vertical);
        physRowsHost.Spacing(14.0);
        body.Children().Append(physRowsHost);

        // Seam-warp toggle (local only, independent of the cross-PC keyboard / mouse toggle).
        seamToggle.emplace(snap, state.localSeamWarpEnabled, false);
        seamToggle->SetAccessibleName(L"按物理尺寸跨屏");
        seamToggle->OnRequestedValue([this, alive = ownerAlive](bool desired) {
            if (!alive || !*alive) return;
            seamRequestedAtMs = GetTickCount64();
            PostCommand(TrayProtocol::Command::SetLocalSeamWarpEnabled, desired ? 1 : 0);
        });

        UIBase::Base03RowOptions rowOpts{};
        rowOpts.title = L"按物理尺寸跨屏";
        rowOpts.summary = L"异构分辨率与尺寸拼接时按真实毫米对齐光标轨迹";
        rowOpts.iconGlyph = L"\uE7F4";
        rowOpts.mode = UIBase::Base03Mode::ReadOnly;
        rowOpts.showSeparator = false;
        rowOpts.accessibleName = L"按物理尺寸跨屏";
        rowOpts.trailingControl = seamToggle->Root();
        seamRow = UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts));
        body.Children().Append(seamRow->Root());

        seamRecHost = Border();
        seamRecHost.Visibility(Visibility::Collapsed);
        body.Children().Append(seamRecHost);

        body.Children().Append(AddText(
            kSecSizeStatic,
            L"此开关仅调整本机多块屏幕之间的光标衔接，与「跨屏键鼠」开关相互独立，不会改变对端的键鼠共享状态。",
            TextRole::Caption));

        UIBase::Base01GroupOptions opts{};
        opts.title = L"物理尺寸与按物理尺寸跨屏";
        opts.subtitle = L"修正 EDID 尺寸缺失或偏差，影响排列画布与接缝重映射";
        opts.accessibleName = L"物理尺寸与按物理尺寸跨屏";
        sizeGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(opts)));
        root.Children().Append(sizeGroup->Root());
    }

    void BuildIdentifySection(UITheme::ThemeSnapshot const& snap)
    {
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        identifyHost = StackPanel();
        identifyHost.Orientation(Orientation::Vertical);
        identifyHost.Spacing(8.0);
        body.Children().Append(identifyHost);

        body.Children().Append(AddText(
            kSecIdentifyStatic,
            L"识别卡片点击穿透、不会抢占焦点，并会自动消失。",
            TextRole::Caption));

        UIBase::Base01GroupOptions opts{};
        opts.title = L"屏幕识别";
        opts.subtitle = L"在对应物理屏幕正中央显示编号卡片";
        opts.accessibleName = L"屏幕识别";
        identifyGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(opts)));
        root.Children().Append(identifyGroup->Root());
    }

    void BuildCalibrationSection(UITheme::ThemeSnapshot const& snap)
    {
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        calHost = StackPanel();
        calHost.Orientation(Orientation::Vertical);
        calHost.Spacing(8.0);
        body.Children().Append(calHost);

        UIBase::Base01GroupOptions opts{};
        opts.title = L"实屏校准";
        opts.subtitle = L"在真实屏幕上对齐跨屏接缝，同一时间仅允许一个校准会话";
        opts.accessibleName = L"实屏校准";
        calGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(opts)));
        root.Children().Append(calGroup->Root());
    }

    // ---------------------------------------------------------------- update

    void Update(bool force)
    {
        if (shuttingDown) return;
        if (canvasView) canvasView->SyncFromSnapshot();
        UpdateCanvasNotices(force);
        UpdatePhysicalSection(force);
        UpdateSeamSection(force);
        UpdateIdentifySection(force);
        UpdateCalibrationSection(force);
    }

    void UpdateCanvasNotices(bool force)
    {
        bool const empty = ClampedUnifiedCount(state) == 0;
        bool const calibrating = state.screenCalibrationActive;
        std::wstring const sig = std::wstring(empty ? L"E" : L"-") + (calibrating ? L"C" : L"-");
        if (!force && sig == canvasNoticeSig) return;
        canvasNoticeSig = sig;

        canvasNoticeHost.Children().Clear();
        canvasNotices.clear();
        auto const& snap = theme.Snapshot();

        if (empty)
        {
            UIBase::Base10NoticeOptions opts{};
            opts.kind = UIBase::Base10NoticeKind::Empty;
            opts.title = L"未检测到显示器排列";
            opts.reason = L"托盘进程尚未上报显示器布局，连接显示器或稍后刷新后重试。";
            canvasNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(opts)));
            canvasNoticeHost.Children().Append(canvasNotices.back().Root());
        }
        if (calibrating)
        {
            UIBase::Base10NoticeOptions opts{};
            opts.kind = UIBase::Base10NoticeKind::Restricted;
            opts.title = L"实屏校准进行中";
            opts.reason = L"校准期间画布暂不可拖动，完成或退出校准后恢复编辑。";
            canvasNotices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(opts)));
            canvasNoticeHost.Children().Append(canvasNotices.back().Root());
        }
        canvasNoticeHost.Visibility((empty || calibrating) ? Visibility::Visible : Visibility::Collapsed);
    }

    // ---- Layout-02 ----

    PhysRow* FindRow(std::wstring const& key)
    {
        for (auto& r : physRows)
        {
            if (r && r->key == key) return r.get();
        }
        return nullptr;
    }

    TrayProtocol::PhysicalDisplaySlot const* FindSlot(std::wstring const& key) const
    {
        int const n = ClampedPhysicalCount(state);
        for (int i = 0; i < n; ++i)
        {
            if (UITransition::Text(state.physicalDisplays[i].stableKey) == key)
            {
                return &state.physicalDisplays[i];
            }
        }
        return nullptr;
    }

    std::wstring BuildPhysicalSignature() const
    {
        std::wstring sig;
        int const n = ClampedPhysicalCount(state);
        for (int i = 0; i < n; ++i)
        {
            auto const& s = state.physicalDisplays[i];
            std::wstring const key = UITransition::Text(s.stableKey);
            if (key.empty()) continue;
            sig += L"|" + key + L"#" + UITransition::Text(s.title)
                + L"#" + SigNum(s.manualDiagonalInches)
                + L"#" + SigNum(s.orientedWidthMm) + L"x" + SigNum(s.orientedHeightMm)
                + L"#" + std::to_wstring(static_cast<long long>(s.bounds.right - s.bounds.left))
                + L"x" + std::to_wstring(static_cast<long long>(s.bounds.bottom - s.bounds.top))
                + (s.isPortrait ? L"P" : L"-") + (s.isBuiltin ? L"B" : L"-");
        }
        return sig;
    }

    static std::wstring BuildStatusLine(TrayProtocol::PhysicalDisplaySlot const& slot)
    {
        auto const edid = P4::PhysicalSizeValidator::RestoreEdid(slot.orientedWidthMm, slot.orientedHeightMm);
        std::wstring text;
        std::wstring const dims = edid.valid
            ? (RoundedMm(edid.orientedWidthMm) + L" × " + RoundedMm(edid.orientedHeightMm) + L" mm")
            : std::wstring();
        if (slot.manualDiagonalInches > 0.0)
        {
            text = L"手动锁定 " + FormatInches(slot.manualDiagonalInches) + L" 英寸";
            if (!dims.empty()) text += L" · 当前 " + dims;
        }
        else if (edid.valid)
        {
            text = L"EDID 估算 " + FormatInches(edid.diagonalInches) + L" 英寸 · " + dims;
        }
        else
        {
            text = edid.message.empty() ? std::wstring(L"EDID 物理尺寸不可用") : edid.message;
        }
        return text;
    }

    void UpdatePhysicalSection(bool force)
    {
        std::wstring const sig = BuildPhysicalSignature();
        if (!force && sig == physSig) return;
        physSig = sig;
        RebuildPhysicalRows();
    }

    void RebuildPhysicalRows()
    {
        auto const& snap = theme.Snapshot();
        physRows.clear();
        physRowsHost.Children().Clear();
        RemoveTexts(kSecSizeDynamic);

        std::vector<std::wstring> liveKeys;
        int const n = ClampedPhysicalCount(state);
        int shown = 0;
        for (int i = 0; i < n; ++i)
        {
            auto const& slot = state.physicalDisplays[i];
            std::wstring const key = UITransition::Text(slot.stableKey);
            if (key.empty()) continue;
            ++shown;
            liveKeys.push_back(key);

            auto row = std::make_unique<PhysRow>();
            row->key = key;

            std::wstring title = UITransition::Text(slot.title);
            if (title.empty()) title = L"显示器 " + std::to_wstring(shown);
            if (slot.isBuiltin) title += L"（内置）";

            StackPanel box;
            box.Orientation(Orientation::Vertical);
            box.Spacing(6.0);
            box.Children().Append(AddText(kSecSizeDynamic, title, TextRole::Label));
            row->statusBlock = AddText(kSecSizeDynamic, BuildStatusLine(slot), TextRole::Caption);
            box.Children().Append(row->statusBlock);

            // Draft (survives rebuilds triggered by unrelated snapshot changes).
            PhysDraft draft;
            auto const found = drafts.find(key);
            if (found != drafts.end())
            {
                draft = found->second;
            }
            else if (slot.manualDiagonalInches > 0.0)
            {
                draft.text = FormatInches(slot.manualDiagonalInches);
                draft.presetId = MatchPresetId(slot.manualDiagonalInches);
            }

            UIBase::Base05OptionGroupOptions po{};
            for (auto const& p : kPresets)
            {
                UIBase::Base05OptionItem item{};
                item.id = p.id;
                item.label = p.label;
                item.accessibleName = std::wstring(L"预设对角线 ") + p.label;
                po.items.push_back(std::move(item));
            }
            {
                UIBase::Base05OptionItem custom{};
                custom.id = kCustomPresetId;
                custom.label = L"自定义";
                custom.accessibleName = L"自定义对角线尺寸";
                po.items.push_back(std::move(custom));
            }
            if (!draft.presetId.empty()) po.selectedIds.push_back(draft.presetId);
            po.selectionMode = UIBase::Base05SelectionMode::Single;
            po.accessibleName = title + L"，预设对角线尺寸";
            po.onSelectionRequested = [this, alive = ownerAlive, key](std::string const& id, bool desired) {
                if (!alive || !*alive) return;
                OnPresetRequested(key, id, desired);
            };
            row->presets = UIBase::CreateBase05OptionGroup(snap, std::move(po));
            box.Children().Append(row->presets->Root());

            UIBase::Base07EditFieldOptions fo{};
            fo.label = L"自定义对角线（英寸）";
            fo.initialText = draft.text;
            fo.placeholder = L"如 27.0";
            fo.helperText = L"范围 5.0 – 200.0 英寸；仅在点击「应用」后写入";
            fo.accessibleName = title + L"，自定义对角线英寸";
            fo.onTextChanged = [this, alive = ownerAlive, key](std::wstring const& text) {
                if (!alive || !*alive) return;
                OnFieldChanged(key, text);
            };
            fo.onCommit = [this, alive = ownerAlive, key](std::wstring const&) {
                if (!alive || !*alive) return;
                ApplyDiagonal(key);
            };
            row->field = UIBase::CreateBase07EditField(snap, std::move(fo));
            auto fieldRoot = row->field->Root();
            fieldRoot.HorizontalAlignment(HorizontalAlignment::Left);
            fieldRoot.MaxWidth(240.0);
            box.Children().Append(fieldRoot);

            StackPanel buttons;
            buttons.Orientation(Orientation::Horizontal);
            buttons.Spacing(8.0);
            row->applyBtn = MakeButton(
                snap, L"应用", UIBase::Base02Variant::Prominent, true,
                [this, alive = ownerAlive, key] {
                    if (!alive || !*alive) return;
                    ApplyDiagonal(key);
                },
                title + L"，应用对角线尺寸");
            row->resetBtn = MakeButton(
                snap, L"恢复 EDID", UIBase::Base02Variant::Outlined, true,
                [this, alive = ownerAlive, key] {
                    if (!alive || !*alive) return;
                    RestoreEdidFor(key);
                },
                title + L"，恢复 EDID 估算尺寸");
            buttons.Children().Append(row->applyBtn->Root());
            buttons.Children().Append(row->resetBtn->Root());
            box.Children().Append(buttons);

            physRowsHost.Children().Append(box);
            physRows.push_back(std::move(row));
        }

        // Drop drafts of displays that are gone.
        for (auto it = drafts.begin(); it != drafts.end();)
        {
            if (std::find(liveKeys.begin(), liveKeys.end(), it->first) == liveKeys.end())
            {
                it = drafts.erase(it);
            }
            else
            {
                ++it;
            }
        }

        if (shown == 0)
        {
            physRowsHost.Children().Append(AddText(
                kSecSizeDynamic, L"未检测到可设置物理尺寸的本机屏幕。", TextRole::Caption));
        }
    }

    void OnPresetRequested(std::wstring const& key, std::string const& id, bool desired)
    {
        if (!desired) return;
        auto* row = FindRow(key);
        if (!row || !row->presets || !row->field) return;

        auto& draft = drafts[key];
        draft.presetId = id;
        row->presets->SetSelectedIds({ id });
        if (id != kCustomPresetId)
        {
            std::wstring const text = FormatInches(PresetInches(id));
            draft.text = text;
            row->field->SetText(text);
        }
        if (row->hasError)
        {
            row->field->SetError({});
            row->hasError = false;
        }
    }

    void OnFieldChanged(std::wstring const& key, std::wstring const& text)
    {
        auto* row = FindRow(key);
        if (!row || !row->presets || !row->field) return;

        auto& draft = drafts[key];
        draft.text = text;

        std::wstring const trimmed = Util::Trim(text);
        std::vector<std::string> selected;
        if (!trimmed.empty())
        {
            double v = 0.0;
            if (TryParseInches(trimmed, v))
            {
                selected.push_back(MatchPresetId(v));
            }
            else
            {
                selected.push_back(kCustomPresetId);
            }
        }
        draft.presetId = selected.empty() ? std::string() : selected.front();
        row->presets->SetSelectedIds(std::move(selected));

        if (row->hasError)
        {
            row->field->SetError({});
            row->hasError = false;
        }
    }

    void SetRowError(PhysRow& row, std::wstring const& message)
    {
        if (!row.field) return;
        row.field->SetError(message);
        row.hasError = !message.empty();
    }

    void ApplyDiagonal(std::wstring const& key)
    {
        auto* row = FindRow(key);
        if (!row || !row->field) return;

        std::wstring const raw = Util::Trim(row->field->Text());
        if (raw.empty())
        {
            SetRowError(*row, L"请输入 5.0–200.0 之间的对角线英寸数值，或点击「恢复 EDID」");
            return;
        }
        double inches = 0.0;
        if (!TryParseInches(raw, inches))
        {
            SetRowError(*row, L"请输入有效数字（如 27.0 或 31.5）");
            return;
        }

        double pixelW = 1920.0;
        double pixelH = 1080.0;
        int rotation = 0;
        if (auto const* slot = FindSlot(key))
        {
            double const w = static_cast<double>(slot->bounds.right - slot->bounds.left);
            double const h = static_cast<double>(slot->bounds.bottom - slot->bounds.top);
            if (w > 0.0 && h > 0.0)
            {
                pixelW = w;
                pixelH = h;
            }
            rotation = slot->isPortrait ? 90 : 0;
        }

        auto const result = P4::PhysicalSizeValidator::ValidateAndApplyDiagonal(
            inches, pixelW, pixelH, rotation, true);
        if (!result.valid)
        {
            SetRowError(*row, result.message.empty() ? std::wstring(L"对角线尺寸无效") : result.message);
            return;
        }

        if (!Config::SetManualDiagonalInches(key, inches))
        {
            SetRowError(*row, L"保存失败，请稍后重试");
            return;
        }
        SetRowError(*row, {});
        drafts.erase(key);
        PostCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
        if (row->statusBlock)
        {
            row->statusBlock.Text(winrt::hstring(
                L"已锁定 " + FormatInches(inches) + L" 英寸，正在重新载入尺寸…"));
        }
    }

    void RestoreEdidFor(std::wstring const& key)
    {
        auto* row = FindRow(key);
        Config::SetManualDiagonalInches(key, 0.0);
        drafts.erase(key);
        PostCommand(TrayProtocol::Command::ReloadManualDisplaySizes, 0);
        if (!row) return;
        if (row->field)
        {
            row->field->SetText({});
            SetRowError(*row, {});
        }
        if (row->presets)
        {
            row->presets->SetSelectedIds({});
        }
        if (row->statusBlock)
        {
            row->statusBlock.Text(L"已恢复 EDID 估算尺寸，正在重新载入…");
        }
    }

    void UpdateSeamSection(bool force)
    {
        if (seamToggle)
        {
            bool const model = state.localSeamWarpEnabled;
            bool const waiting = seamToggle->IsPending()
                && model == seamToggle->Value()
                && (GetTickCount64() - seamRequestedAtMs) < 2000ULL;
            if (!waiting)
            {
                seamToggle->SetConfirmedValue(model, true, false, false);
            }
        }

        std::wstring const sig = std::wstring(state.localSeamWarpRecommended ? L"R" : L"-")
            + (state.localSeamWarpEnabled ? L"E" : L"-");
        if (!force && sig == seamRecSig) return;
        seamRecSig = sig;

        if (!state.localSeamWarpRecommended)
        {
            seamRecNotice.reset();
            seamRecHost.Child(nullptr);
            seamRecHost.Visibility(Visibility::Collapsed);
            return;
        }

        auto const& snap = theme.Snapshot();
        UIBase::Base10NoticeOptions opts{};
        opts.kind = UIBase::Base10NoticeKind::Offline;
        if (state.localSeamWarpEnabled)
        {
            opts.title = L"已按物理尺寸对齐";
            opts.reason = L"两屏像素密度差异较大，已开启按物理尺寸跨屏。";
        }
        else
        {
            opts.title = L"建议开启按物理尺寸跨屏";
            opts.reason = L"两屏像素密度差异较大，建议开启。";
        }
        seamRecNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
        seamRecHost.Child(seamRecNotice->Root());
        seamRecHost.Visibility(Visibility::Visible);
    }

    // ---- Layout-03 ----

    void UpdateIdentifySection(bool force)
    {
        std::wstring sig;
        int const n = ClampedPhysicalCount(state);
        for (int i = 0; i < n; ++i)
        {
            auto const& s = state.physicalDisplays[i];
            sig += L"|" + UITransition::Text(s.stableKey) + L"#" + UITransition::Text(s.title)
                + (s.isBuiltin ? L"B" : L"-") + (s.isPrimary ? L"M" : L"-");
        }
        if (!force && sig == identifySig) return;
        identifySig = sig;

        auto const& snap = theme.Snapshot();
        identifyHost.Children().Clear();
        identifyRows.clear();
        identifyButtons.clear();
        identifyAllBtn.reset();
        RemoveTexts(kSecIdentifyDynamic);

        bool const any = (n > 0);
        identifyAllBtn = MakeButton(
            snap, L"全部识别", UIBase::Base02Variant::Outlined, any,
            [this, alive = ownerAlive] {
                if (!alive || !*alive) return;
                PostCommand(TrayProtocol::Command::IdentifyMonitor, -1);
            },
            L"在所有屏幕上显示识别卡片");
        identifyHost.Children().Append(identifyAllBtn->Root());

        if (!any)
        {
            identifyHost.Children().Append(AddText(
                kSecIdentifyDynamic, L"未检测到本机物理屏幕，暂无可识别的屏幕。", TextRole::Caption));
            return;
        }

        identifyButtons.reserve(static_cast<size_t>(n));
        identifyRows.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
        {
            auto const& s = state.physicalDisplays[i];
            std::wstring title = UITransition::Text(s.title);
            if (title.empty()) title = L"显示器 " + std::to_wstring(i + 1);

            // Physical screens are addressed as 100 + index in Snapshot::physicalDisplays (same as SettingsWindow).
            int const commandValue = 100 + i;
            identifyButtons.push_back(MakeButton(
                snap, L"识别", UIBase::Base02Variant::Outlined, true,
                [this, alive = ownerAlive, commandValue] {
                    if (!alive || !*alive) return;
                    PostCommand(TrayProtocol::Command::IdentifyMonitor, commandValue);
                },
                L"识别 " + title));

            UIBase::Base03RowOptions rowOpts{};
            rowOpts.title = title;
            rowOpts.summary = std::wstring(s.isBuiltin ? L"内置屏" : L"外接屏")
                + (s.isPrimary ? L" · 主屏" : L"");
            rowOpts.iconGlyph = L"\uE7F4";
            rowOpts.mode = UIBase::Base03Mode::ReadOnly;
            rowOpts.showSeparator = (i + 1 < n);
            rowOpts.accessibleName = title;
            rowOpts.trailingControl = identifyButtons.back().Root();
            identifyRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));
            identifyHost.Children().Append(identifyRows.back().Root());
        }
    }

    // ---- Layout-04 ----

    void UpdateCalibrationSection(bool force)
    {
        int total = 0;
        int const phys = ClampedPhysicalCount(state);
        for (int i = 0; i < phys; ++i)
        {
            if (!state.physicalDisplays[i].isSoftDisconnected) ++total;
        }
        int const uni = ClampedUnifiedCount(state);
        for (int i = 0; i < uni; ++i)
        {
            if (!state.unifiedDisplays[i].isLocal) ++total;
        }

        bool const localActive = state.screenCalibrationActive && state.screenCalibrationIsInitiator;
        bool const peerOccupied = state.screenCalibrationActive && !state.screenCalibrationIsInitiator;
        auto const entry = P4::CalibrationEntryState::Resolve(total, localActive, peerOccupied);

        std::wstring const sig = std::to_wstring(static_cast<int>(entry.availability))
            + L"|" + std::to_wstring(entry.totalActiveScreenCount);
        if (!force && sig == calSig) return;
        calSig = sig;

        auto const& snap = theme.Snapshot();
        calHost.Children().Clear();
        calNotice.reset();
        calButton.reset();
        RemoveTexts(kSecCalibrationDynamic);

        std::wstring label = L"校准屏幕";
        bool enabled = false;
        UIBase::Base02Variant variant = UIBase::Base02Variant::Outlined;
        std::function<void()> onClick;

        switch (entry.availability)
        {
        case P4::CalibrationAvailability::InsufficientScreens:
        {
            UIBase::Base10NoticeOptions opts{};
            opts.kind = UIBase::Base10NoticeKind::Empty;
            opts.title = L"至少需要 2 块活跃屏幕";
            opts.reason = L"当前仅检测到 " + std::to_wstring(entry.totalActiveScreenCount)
                + L" 块活跃屏幕，接入第二块本机或对端屏幕后即可校准。";
            calNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
            calHost.Children().Append(calNotice->Root());
            break;
        }
        case P4::CalibrationAvailability::Ready:
            enabled = true;
            onClick = [this, alive = ownerAlive] {
                if (!alive || !*alive) return;
                PostCommand(TrayProtocol::Command::SetScreenCalibration, 1);
            };
            calHost.Children().Append(AddText(
                kSecCalibrationDynamic,
                L"启动后各屏幕会显示实屏光晕，可在排列画布中拖动对齐接缝；校准期间不可重复发起。",
                TextRole::Caption));
            break;
        case P4::CalibrationAvailability::LocalActive:
            label = L"完成校准";
            enabled = true;
            variant = UIBase::Base02Variant::Prominent;
            onClick = [this, alive = ownerAlive] {
                if (!alive || !*alive) return;
                PostCommand(TrayProtocol::Command::SetScreenCalibration, 0);
            };
            calHost.Children().Append(AddText(
                kSecCalibrationDynamic,
                L"实屏校准进行中。完成后保留已提交的排列，按 Esc 也可退出校准。",
                TextRole::Caption));
            break;
        case P4::CalibrationAvailability::PeerOccupied:
            label = L"对端校准中";
            enabled = false;
            calHost.Children().Append(AddText(
                kSecCalibrationDynamic,
                L"对端正在进行实屏校准，请等待对端完成后再发起。",
                TextRole::Caption));
            break;
        }

        calButton = MakeButton(snap, label, variant, enabled, std::move(onClick), label);
        calHost.Children().Append(calButton->Root());
    }

    // ---------------------------------------------------------------- theme

    void ApplyTheme()
    {
        auto const& snap = theme.Snapshot();
        if (canvasView) canvasView->ApplyThemeVisuals();
        if (canvasGroup) canvasGroup->ApplySnapshot(snap);
        if (sizeGroup) sizeGroup->ApplySnapshot(snap);
        if (identifyGroup) identifyGroup->ApplySnapshot(snap);
        if (calGroup) calGroup->ApplySnapshot(snap);
        for (auto& n : canvasNotices) n.ApplySnapshot(snap);
        if (seamRecNotice) seamRecNotice->ApplySnapshot(snap);
        if (calNotice) calNotice->ApplySnapshot(snap);
        if (seamToggle) seamToggle->ApplySnapshot(snap);
        if (seamRow) seamRow->ApplySnapshot(snap);
        for (auto& r : physRows)
        {
            if (!r) continue;
            if (r->presets) r->presets->ApplySnapshot(snap);
            if (r->field) r->field->ApplySnapshot(snap);
            if (r->applyBtn) r->applyBtn->ApplySnapshot(snap);
            if (r->resetBtn) r->resetBtn->ApplySnapshot(snap);
        }
        if (identifyAllBtn) identifyAllBtn->ApplySnapshot(snap);
        for (auto& b : identifyButtons) b.ApplySnapshot(snap);
        for (auto& r : identifyRows) r.ApplySnapshot(snap);
        if (calButton) calButton->ApplySnapshot(snap);
        for (auto const& st : texts) StyleText(st);
    }

    void Shutdown()
    {
        shuttingDown = true;
        if (canvasView)
        {
            canvasView->CancelInteraction();
            canvasView.reset();
        }
        physRows.clear();
        identifyRows.clear();
        identifyButtons.clear();
        identifyAllBtn.reset();
        canvasNotices.clear();
        seamRecNotice.reset();
        calNotice.reset();
        calButton.reset();
        seamRow.reset();
        seamToggle.reset();
        texts.clear();
        callbacks = {};
    }
};

UIP4LayoutPage::UIP4LayoutPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    UIP3Shell::ControlCenterNavState& navState,
    Callbacks callbacks)
{
    m_impl = std::make_unique<Impl>(state, themeRuntime, navState, std::move(callbacks), m_alive);
    m_impl->Build();
    m_root = m_impl->root;
}

UIP4LayoutPage::~UIP4LayoutPage()
{
    if (m_alive) *m_alive = false;
    if (m_impl)
    {
        m_impl->Shutdown();
        m_impl.reset();
    }
    m_root = nullptr;
}

void UIP4LayoutPage::Present(UITransition::Summary const& summary, uint64_t revision, bool force)
{
    if (!m_impl) return;
    m_impl->summary = summary;
    m_impl->revision = revision;
    m_impl->Update(force);
}

void UIP4LayoutPage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}

void UIP4LayoutPage::CancelTransientInteractions()
{
    if (!m_impl || !m_impl->canvasView) return;
    m_impl->canvasView->CancelInteraction();
}

bool UIP4LayoutPage::HasActiveInteraction() const
{
    return m_impl && m_impl->canvasView && m_impl->canvasView->IsInteracting();
}
