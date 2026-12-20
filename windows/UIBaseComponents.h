#pragma once

// WinUI 3 header-only Base-01 through Base-12 components and P2 gate sample factories.
// Consumes UIThemeEngine.h, UIThemeWinAdapter.h, and LiquidGlass.h.
// Default-unwired: does NOT modify or instantiate inside legacy MainWindow / SettingsWindow / TrayHost.
//
// Static compatibility target: MSVC /std:c++20 /EHsc /permissive- /utf-8 /W4.

#include "UIThemeEngine.h"
#include "UIThemeWinAdapter.h"
#include "LiquidGlass.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

namespace UIBase
{
    namespace Detail
    {
        // Never import the Xaml Shapes namespace globally (collides with wingdi.h).
        using XamlEllipse = winrt::Microsoft::UI::Xaml::Shapes::Ellipse;
        using XamlRectangle = winrt::Microsoft::UI::Xaml::Shapes::Rectangle;

        inline bool IsPrimaryPointerPress(
            winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& args,
            winrt::Microsoft::UI::Xaml::UIElement const& relativeTo)
        {
            auto props = args.GetCurrentPoint(relativeTo).Properties();
            return !props.IsRightButtonPressed() && !props.IsMiddleButtonPressed();
        }

        inline bool IsPointerInside(
            winrt::Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& args,
            winrt::Microsoft::UI::Xaml::FrameworkElement const& element)
        {
            auto pt = args.GetCurrentPoint(element).Position();
            double w = element.ActualWidth();
            double h = element.ActualHeight();
            return pt.X >= 0.0f && pt.Y >= 0.0f
                && pt.X <= static_cast<float>(w) && pt.Y <= static_cast<float>(h);
        }

        inline double EffectiveScale(UITheme::ThemeSnapshot const& snapshot) noexcept
        {
            double s = snapshot.environment.fontScale;
            return (std::isfinite(s) && s > 0.0) ? s : 1.0;
        }

        inline UITheme::ColorValue BlendOver(
            UITheme::ColorValue fg,
            UITheme::ColorValue bg,
            double fgWeight) noexcept
        {
            double w = (std::max)(0.0, (std::min)(1.0, fgWeight));
            auto mix = [w](uint8_t a, uint8_t b) noexcept -> uint8_t {
                long v = std::lround(static_cast<double>(a) * w + static_cast<double>(b) * (1.0 - w));
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                return static_cast<uint8_t>(v);
            };
            return UITheme::ColorValue::FromRgba(
                mix(fg.r, bg.r),
                mix(fg.g, bg.g),
                mix(fg.b, bg.b),
                255);
        }

        inline std::wstring FormatNumber(double value, int maxDecimals = 1)
        {
            if (!std::isfinite(value))
            {
                return L"\u2014";
            }
            if (std::abs(value - std::round(value)) < 1e-6)
            {
                std::wostringstream oss;
                oss << static_cast<long long>(std::llround(value));
                return oss.str();
            }
            std::wostringstream oss;
            oss << std::fixed << std::setprecision((std::max)(0, maxDecimals)) << value;
            std::wstring out = oss.str();
            while (out.size() > 1 && out.back() == L'0')
            {
                out.pop_back();
            }
            if (!out.empty() && out.back() == L'.')
            {
                out.pop_back();
            }
            return out;
        }

        inline std::vector<std::wstring> SplitShortcutTokens(std::wstring const& text)
        {
            std::vector<std::wstring> out;
            size_t start = 0;
            while (start <= text.size())
            {
                size_t plus = text.find(L'+', start);
                size_t end = (plus == std::wstring::npos) ? text.size() : plus;
                std::wstring part = text.substr(start, end - start);
                while (!part.empty() && (part.front() == L' ' || part.front() == L'\t'))
                {
                    part.erase(part.begin());
                }
                while (!part.empty() && (part.back() == L' ' || part.back() == L'\t'))
                {
                    part.pop_back();
                }
                if (!part.empty())
                {
                    out.push_back(std::move(part));
                }
                if (plus == std::wstring::npos) break;
                start = plus + 1;
            }
            return out;
        }

        inline bool IsModifierVk(uint32_t vk) noexcept
        {
            return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL
                || vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT
                || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU
                || vk == VK_LWIN || vk == VK_RWIN;
        }

        inline uint32_t ReadModifierMask() noexcept
        {
            uint32_t mods = 0;
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= 1u;
            if ((GetKeyState(VK_MENU) & 0x8000) != 0)    mods |= 2u;
            if ((GetKeyState(VK_SHIFT) & 0x8000) != 0)   mods |= 4u;
            if ((GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0)
            {
                mods |= 8u;
            }
            return mods;
        }

        inline winrt::Microsoft::UI::Xaml::Controls::Border CreateFocusRing(
            double radius,
            UITheme::ThemeSnapshot const& snapshot)
        {
            winrt::Microsoft::UI::Xaml::Controls::Border ring;
            ring.CornerRadius(UIThemeWin::ToCornerRadius(radius));
            ring.BorderThickness(UIThemeWin::ToThickness(snapshot.tokens.strokeFocus));
            ring.BorderBrush(UIThemeWin::ToBrush(UIThemeWin::FocusColor(snapshot)));
            ring.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
            ring.IsHitTestVisible(false);
            ring.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            ring.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Stretch);
            ring.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Stretch);
            return ring;
        }

        inline void UpdateFocusRing(
            winrt::Microsoft::UI::Xaml::Controls::Border const& ring,
            bool visible,
            double radius,
            UITheme::ThemeSnapshot const& snapshot)
        {
            if (!ring) return;
            ring.CornerRadius(UIThemeWin::ToCornerRadius(radius));
            ring.BorderThickness(UIThemeWin::ToThickness(snapshot.tokens.strokeFocus));
            ring.BorderBrush(UIThemeWin::ToBrush(UIThemeWin::FocusColor(snapshot)));
            ring.Visibility(visible
                ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
        }

        inline void StyleMonochromeProgressRing(
            winrt::Microsoft::UI::Xaml::Controls::ProgressRing const& ring,
            UITheme::ColorValue fg)
        {
            if (!ring) return;
            auto brush = UIThemeWin::ToBrush(fg);
            ring.Foreground(brush);
            auto res = ring.Resources();
            res.Insert(winrt::box_value(L"ProgressRingForeground"), brush);
            res.Insert(winrt::box_value(L"ProgressRingBackground"),
                UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
        }

        // WinUI owns capture, keyboard activation, and the UI Automation Invoke
        // pattern. The existing themed content owns all visible states.
        inline winrt::Microsoft::UI::Xaml::Controls::Button ActionTarget(
            winrt::Microsoft::UI::Xaml::UIElement const& content)
        {
            using namespace winrt::Microsoft::UI::Xaml;
            Controls::Button button;
            auto clear = UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0));
            button.Background(clear);
            button.BorderThickness(Thickness{});
            button.Padding(Thickness{});
            button.MinWidth(0);
            button.MinHeight(0);
            button.HorizontalAlignment(HorizontalAlignment::Stretch);
            button.VerticalAlignment(VerticalAlignment::Stretch);
            button.HorizontalContentAlignment(HorizontalAlignment::Stretch);
            button.VerticalContentAlignment(VerticalAlignment::Stretch);
            button.UseSystemFocusVisuals(false);
            for (auto name : { L"ButtonBackgroundPointerOver", L"ButtonBackgroundPressed",
                               L"ButtonBackgroundDisabled", L"ButtonBorderBrushPointerOver",
                               L"ButtonBorderBrushPressed", L"ButtonBorderBrushDisabled" })
                button.Resources().Insert(winrt::box_value(winrt::hstring(name)), clear);
            button.Content(content);
            return button;
        }

        inline void StyleMonochromeTextResources(
            winrt::Microsoft::UI::Xaml::Controls::Control const& ctrl,
            UITheme::ThemeSnapshot const& snapshot,
            UITheme::ResolvedComponentSlots const& slots,
            bool isError)
        {
            if (!ctrl) return;
            auto const tile = snapshot.tokens.Color("color.tile");
            auto const hover = snapshot.tokens.Color("color.hover");
            auto const ink = snapshot.tokens.Color("color.ink");
            auto const muted = snapshot.tokens.Color("color.muted");
            auto const borderRest = isError
                ? snapshot.tokens.Color("color.error")
                : slots.line;
            auto const borderHover = isError
                ? snapshot.tokens.Color("color.error")
                : ink.WithAlpha(snapshot.environment.highContrast ? 0xE6 : 0x48);
            auto const borderFocused = isError
                ? snapshot.tokens.Color("color.error")
                : UIThemeWin::FocusColor(snapshot);

            ctrl.Background(UIThemeWin::ToBrush(tile));
            ctrl.Foreground(UIThemeWin::ToBrush(ink));
            ctrl.BorderBrush(UIThemeWin::ToBrush(borderRest));
            ctrl.BorderThickness(UIThemeWin::ToThickness((std::max)(slots.stroke, isError ? 1.5 : 1.0)));

            auto res = ctrl.Resources();
            res.Insert(winrt::box_value(L"TextControlBackground"), UIThemeWin::ToBrush(tile));
            res.Insert(winrt::box_value(L"TextControlBackgroundPointerOver"), UIThemeWin::ToBrush(hover));
            res.Insert(winrt::box_value(L"TextControlBackgroundFocused"), UIThemeWin::ToBrush(tile));
            res.Insert(winrt::box_value(L"TextControlBackgroundDisabled"), UIThemeWin::ToBrush(tile.WithAlpha(0x99)));
            res.Insert(winrt::box_value(L"TextControlBorderBrush"), UIThemeWin::ToBrush(borderRest));
            res.Insert(winrt::box_value(L"TextControlBorderBrushPointerOver"), UIThemeWin::ToBrush(borderHover));
            res.Insert(winrt::box_value(L"TextControlBorderBrushFocused"), UIThemeWin::ToBrush(borderFocused));
            res.Insert(winrt::box_value(L"TextControlForeground"), UIThemeWin::ToBrush(ink));
            res.Insert(winrt::box_value(L"TextControlForegroundPointerOver"), UIThemeWin::ToBrush(ink));
            res.Insert(winrt::box_value(L"TextControlForegroundFocused"), UIThemeWin::ToBrush(ink));
            res.Insert(winrt::box_value(L"TextControlPlaceholderForeground"), UIThemeWin::ToBrush(muted));
            res.Insert(winrt::box_value(L"TextControlPlaceholderForegroundPointerOver"), UIThemeWin::ToBrush(muted));
            res.Insert(winrt::box_value(L"TextControlPlaceholderForegroundFocused"), UIThemeWin::ToBrush(muted));
            res.Insert(winrt::box_value(L"TextControlSelectionHighlightColor"), UIThemeWin::ToBrush(ink.WithAlpha(0x38)));
        }

        // RAII guard preventing programmatic updates from firing user callbacks.
        struct SuppressGuard
        {
            bool& flag;
            bool previous;

            explicit SuppressGuard(bool& target) noexcept
                : flag(target), previous(target)
            {
                flag = true;
            }
            ~SuppressGuard() noexcept
            {
                flag = previous;
            }
            SuppressGuard(SuppressGuard const&) = delete;
            SuppressGuard& operator=(SuppressGuard const&) = delete;
        };

        // Sets tactile bottom-right shadow bevel ONLY when hybrid relief is enabled.
        inline void ApplyReliefShell(
            winrt::Microsoft::UI::Xaml::Controls::Border const& shadowShell,
            winrt::Microsoft::UI::Xaml::Controls::Border const& face,
            UIThemeWin::HybridReliefStyle const& relief,
            double cornerRadius,
            UITheme::ColorValue borderFallback)
        {
            if (!face) return;

            face.Background(UIThemeWin::ToBrush(relief.fill));
            face.CornerRadius(UIThemeWin::ToCornerRadius(cornerRadius));
            face.BorderThickness(UIThemeWin::ToThickness(relief.borderThickness));
            if (relief.useTactileRelief)
            {
                face.BorderBrush(UIThemeWin::CreateReliefBorderBrush(relief));
            }
            else
            {
                face.BorderBrush(UIThemeWin::ToBrush(
                    relief.outlineBorder.a > 0 ? relief.outlineBorder : borderFallback));
            }

            if (!shadowShell) return;
            shadowShell.CornerRadius(UIThemeWin::ToCornerRadius(cornerRadius));
            if (relief.useTactileRelief)
            {
                if (relief.isInsetTrack)
                {
                    // Recessed track keeps outer shell clean with top shadow edge inside face border.
                    shadowShell.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
                    shadowShell.Padding(UIThemeWin::ToThickness(0.0));
                }
                else
                {
                    shadowShell.Background(UIThemeWin::ToBrush(relief.shadowColor.WithAlpha(
                        static_cast<uint8_t>((std::min)(255, static_cast<int>(relief.shadowColor.a))))));
                    shadowShell.Padding(UIThemeWin::ToThickness(0.0, 0.0, 1.0, 2.0));
                }
            }
            else
            {
                shadowShell.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
                shadowShell.Padding(UIThemeWin::ToThickness(0.0));
            }
        }
    } // namespace Detail

    // =========================================================================
    // Base-01 · Content Group (Opaque flat card, expandable/collapsible/empty)
    // =========================================================================

    struct Base01GroupOptions
    {
        std::wstring title;
        std::wstring subtitle;
        std::wstring emptyText;
        bool collapsible{ false };
        bool initiallyExpanded{ true };
        bool isEmpty{ false };
        std::wstring accessibleName;
        winrt::Microsoft::UI::Xaml::UIElement trailingAction{ nullptr };
        std::function<void(bool expanded)> onExpandedChanged;
        bool compact{ false };
    };

    struct Base01Group
    {
        winrt::Microsoft::UI::Xaml::Controls::Border Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Border{ nullptr };
        }

        void SetExpanded(bool expanded)
        {
            if (!state_) return;
            state_->expanded = expanded;
            Refresh();
        }

        void SetEmpty(bool isEmpty, std::wstring const& emptyText = {})
        {
            if (!state_) return;
            state_->isEmpty = isEmpty;
            if (!emptyText.empty())
            {
                state_->emptyText = emptyText;
            }
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            Refresh();
        }

    private:
        friend Base01Group CreateBase01Group(
            UITheme::ThemeSnapshot const& snapshot,
            winrt::Microsoft::UI::Xaml::UIElement const& content,
            Base01GroupOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            bool collapsible{ false };
            bool expanded{ true };
            bool isEmpty{ false };
            bool compact{ false };
            bool headerFocused{ false };
            std::wstring emptyText;
            std::function<void(bool)> onExpandedChanged;

            winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel layout{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border headerToggle{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border headerFocusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon chevron{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock titleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock subtitleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border contentHost{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock emptyBlock{ nullptr };
        };

        void Refresh() const
        {
            if (!state_ || !state_->root) return;
            auto const slots = state_->snapshot.ResolveComponent("Base-01", 0);
            double const scale = Detail::EffectiveScale(state_->snapshot);
            double const radius = slots.radius;

            // Content cards are always opaque/flat (never glass, never swallow child clicks).
            state_->root.Background(UIThemeWin::ToBrush(slots.fill));
            state_->root.BorderBrush(UIThemeWin::ToBrush(
                state_->snapshot.environment.highContrast
                    ? UIThemeWin::FocusColor(state_->snapshot)
                    : slots.line));
            state_->root.BorderThickness(UIThemeWin::ToThickness((std::max)(slots.stroke, 1.0)));
            state_->root.CornerRadius(UIThemeWin::ToCornerRadius(radius));
            state_->root.Padding(UIThemeWin::ToThickness(state_->compact ? (std::min)(14.0, slots.gap) : slots.gap));

            state_->layout.Spacing(state_->compact ? 7.0 : state_->snapshot.tokens.spaceRow);
            UIThemeWin::ApplyFontSpec(state_->titleBlock, state_->snapshot.tokens.typeSection, scale);
            state_->titleBlock.FontSize((state_->compact ? 14.0 : 16.0) * scale);
            state_->titleBlock.FontWeight(UIThemeWin::ToFontWeight(600));
            state_->titleBlock.Foreground(UIThemeWin::ToBrush(slots.text));
            state_->titleBlock.Opacity(state_->snapshot.environment.highContrast ? 1.0 : 0.88);
            UIThemeWin::ApplyFontSpec(state_->subtitleBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->subtitleBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
            UIThemeWin::ApplyFontSpec(state_->emptyBlock, slots.labelFont, scale);
            state_->emptyBlock.Foreground(UIThemeWin::ToBrush(slots.detail));

            if (state_->chevron)
            {
                state_->chevron.Foreground(UIThemeWin::ToBrush(slots.detail));
                state_->chevron.Glyph(state_->expanded ? L"\uE70D" : L"\uE76C");
                state_->chevron.Visibility(state_->collapsible
                    ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                    : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            }

            if (state_->headerFocusRing)
            {
                Detail::UpdateFocusRing(
                    state_->headerFocusRing,
                    state_->collapsible && state_->headerFocused,
                    UITheme::ConcentricRadius(radius, 4.0),
                    state_->snapshot);
            }

            bool const showBody = !state_->collapsible || state_->expanded;
            if (state_->contentHost)
            {
                state_->contentHost.Visibility((showBody && !state_->isEmpty)
                    ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                    : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            }
            if (state_->emptyBlock)
            {
                state_->emptyBlock.Text(winrt::hstring(state_->emptyText));
                state_->emptyBlock.Visibility((showBody && state_->isEmpty)
                    ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                    : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            }
        }

        std::shared_ptr<State> state_;
    };

    inline Base01Group CreateBase01Group(
        UITheme::ThemeSnapshot const& snapshot,
        winrt::Microsoft::UI::Xaml::UIElement const& content,
        Base01GroupOptions options = {})
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base01Group::State>();
        st->snapshot = snapshot;
        st->collapsible = options.collapsible;
        st->compact = options.compact;
        st->expanded = options.collapsible ? options.initiallyExpanded : true;
        st->isEmpty = options.isEmpty;
        st->emptyText = options.emptyText.empty() ? L"暂无内容" : options.emptyText;
        st->onExpandedChanged = std::move(options.onExpandedChanged);

        st->root = Border();
        st->layout = StackPanel();
        st->layout.Orientation(Orientation::Vertical);

        // Header row: toggle region (Column 0) and trailingAction (Column 1) are siblings
        // so clicking trailingAction never toggles collapse or swallows child clicks.
        Grid headerRow;
        ColumnDefinition titleCol;
        titleCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition actionCol;
        actionCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        headerRow.ColumnDefinitions().Append(titleCol);
        headerRow.ColumnDefinitions().Append(actionCol);
        headerRow.ColumnSpacing(snapshot.tokens.spaceInline);

        Grid headerToggleHost;
        Grid::SetColumn(headerToggleHost, 0);

        st->headerToggle = Border();
        st->headerToggle.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
        st->headerToggle.Padding(UIThemeWin::ToThickness(2.0, 2.0, 6.0, 2.0));
        st->headerToggle.IsTabStop(false);
        st->headerToggle.UseSystemFocusVisuals(false);

        StackPanel titleCluster;
        titleCluster.Orientation(Orientation::Horizontal);
        titleCluster.Spacing(snapshot.tokens.spaceInline);
        titleCluster.VerticalAlignment(VerticalAlignment::Center);

        st->chevron = FontIcon();
        st->chevron.FontFamily(LiquidGlass::IconFontFamily());
        st->chevron.FontSize(12.0);
        st->chevron.VerticalAlignment(VerticalAlignment::Center);
        titleCluster.Children().Append(st->chevron);

        StackPanel textStack;
        textStack.Orientation(Orientation::Vertical);
        textStack.Spacing(2.0);

        st->titleBlock = TextBlock();
        st->titleBlock.Text(winrt::hstring(options.title));
        st->titleBlock.TextWrapping(TextWrapping::Wrap);
        textStack.Children().Append(st->titleBlock);

        st->subtitleBlock = TextBlock();
        st->subtitleBlock.Text(winrt::hstring(options.subtitle));
        st->subtitleBlock.TextWrapping(TextWrapping::Wrap);
        st->subtitleBlock.Visibility(options.subtitle.empty() ? Visibility::Collapsed : Visibility::Visible);
        textStack.Children().Append(st->subtitleBlock);

        titleCluster.Children().Append(textStack);
        st->headerToggle.Child(titleCluster);

        st->headerFocusRing = Detail::CreateFocusRing(
            UITheme::ConcentricRadius(snapshot.tokens.radiusCard, 4.0), snapshot);

        Button expander{ nullptr };
        if (options.collapsible)
        {
            expander = Detail::ActionTarget(st->headerToggle);
            headerToggleHost.Children().Append(expander);
        }
        else headerToggleHost.Children().Append(st->headerToggle);
        headerToggleHost.Children().Append(st->headerFocusRing);
        headerRow.Children().Append(headerToggleHost);

        if (options.trailingAction)
        {
            Grid::SetColumn(options.trailingAction.as<FrameworkElement>(), 1);
            headerRow.Children().Append(options.trailingAction);
        }

        if (!options.title.empty() || !options.subtitle.empty() || options.trailingAction)
        {
            st->layout.Children().Append(headerRow);
        }

        st->contentHost = Border();
        st->contentHost.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
        if (content)
        {
            st->contentHost.Child(content);
        }
        st->layout.Children().Append(st->contentHost);

        st->emptyBlock = TextBlock();
        st->emptyBlock.TextWrapping(TextWrapping::Wrap);
        st->emptyBlock.Margin(UIThemeWin::ToThickness(0.0, 4.0, 0.0, 4.0));
        st->layout.Children().Append(st->emptyBlock);

        st->root.Child(st->layout);

        std::wstring a11yName = options.accessibleName.empty() ? options.title : options.accessibleName;
        if (!a11yName.empty())
        {
            Automation::AutomationProperties::SetName(st->root, winrt::hstring(a11yName));
            if (expander) Automation::AutomationProperties::SetName(expander, winrt::hstring(a11yName));
        }

        Base01Group group;
        group.state_ = st;

        if (options.collapsible)
        {
            std::weak_ptr<Base01Group::State> weak = st;
            auto toggleExpand = [weak]() {
                std::function<void(bool)> cb;
                bool nextExpanded = true;
                if (auto s = weak.lock())
                {
                    s->expanded = !s->expanded;
                    nextExpanded = s->expanded;
                    cb = s->onExpandedChanged;
                    Base01Group tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
                if (cb) cb(nextExpanded);
            };

            expander.Click([toggleExpand](auto const&, auto const&) { toggleExpand(); });
            expander.GotFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->headerFocused = true;
                    Base01Group tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            });
            expander.LostFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->headerFocused = false;
                    Base01Group tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            });
        }

        group.Refresh();
        return group;
    }

    // =========================================================================
    // Base-02 · Action Button (Standard / Outlined / Prominent / Destructive)
    // Backed by UITheme::BaseButtonState: fires ONLY on valid release inside bounds.
    // =========================================================================

    enum class Base02Variant : uint8_t
    {
        Standard = 0,
        Outlined,
        Prominent,
        Destructive
    };

    struct Base02ButtonOptions
    {
        std::wstring label;
        wchar_t const* leadingGlyph{ nullptr };
        Base02Variant variant{ Base02Variant::Standard };
        bool busy{ false };
        bool enabled{ true };
        bool selected{ false };
        bool suppressShadows{ false };
        double minHeight{ 34.0 };
        std::wstring accessibleName;
        std::wstring tooltip;
        std::function<void()> onClick;
        bool iconOnly{ false };
        bool navigationRow{ false };
    };

    struct Base02Button
    {
        winrt::Microsoft::UI::Xaml::Controls::Grid Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Grid{ nullptr };
        }

        void SetBusy(bool busy)
        {
            if (!state_) return;
            state_->logic.SetBusy(busy);
            Refresh();
        }

        void SetEnabled(bool enabled)
        {
            if (!state_) return;
            state_->logic.SetEnabled(enabled);
            Refresh();
        }

        void SetSelected(bool selected)
        {
            if (!state_) return;
            state_->logic.SetSelected(selected);
            Refresh();
        }

        void SetLabel(std::wstring const& label)
        {
            if (!state_) return;
            state_->label = label;
            if (state_->labelBlock)
            {
                state_->labelBlock.Text(winrt::hstring(label));
            }
            if (state_->action)
            {
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    state_->action, winrt::hstring(label));
            }
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot, bool suppressShadows = false)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            state_->suppressShadows = suppressShadows;
            Refresh();
        }

    private:
        friend Base02Button CreateBase02ActionButton(
            UITheme::ThemeSnapshot const& snapshot,
            Base02ButtonOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            UITheme::BaseButtonState logic{};
            winrt::Microsoft::UI::Xaml::Controls::Button action{ nullptr };
            bool navigationRow{ false };
            Base02Variant variant{ Base02Variant::Standard };
            bool suppressShadows{ false };
            double minHeight{ 34.0 };
            std::wstring label;
            std::function<void()> onClick;

            winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border shadowShell{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border face{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::ProgressRing busyRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon glyphIcon{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
        };

        void Refresh() const
        {
            if (!state_ || !state_->face) return;

            auto const& snap = state_->snapshot;
            auto const mask = state_->logic.ToStateMask();
            auto const slots = snap.ResolveComponent("Base-02", mask);
            auto relief = UIThemeWin::ResolveHybridRelief(snap, slots, state_->suppressShadows, true);
            double const radius = state_->navigationRow ? 11.0 : (std::max)(8.0, state_->minHeight * 0.5);
            double const scale = Detail::EffectiveScale(snap);
            bool const isHybrid = UIThemeWin::IsHybridNeumorphism(snap);

            UITheme::ColorValue bg = relief.fill;
            UITheme::ColorValue fg = slots.text;
            UITheme::ColorValue borderFallback = slots.line;

            switch (state_->variant)
            {
            case Base02Variant::Standard:
                if (!isHybrid && !state_->logic.IsSelected())
                {
                    bg = state_->logic.IsPressed()
                        ? snap.tokens.Color("color.tile")
                        : (state_->logic.IsHovered()
                            ? snap.tokens.Color("color.hover")
                            : snap.tokens.Color("color.tile"));
                }
                relief.fill = bg;
                break;
            case Base02Variant::Outlined:
                bg = state_->logic.IsSelected()
                    ? snap.tokens.Color("color.selected")
                    : (state_->logic.IsHovered()
                        ? snap.tokens.Color("color.hover")
                        : UITheme::ColorValue::FromRgba(0, 0, 0, 0));
                fg = state_->logic.IsSelected()
                    ? snap.tokens.Color("color.onSelected")
                    : slots.text;
                relief.fill = bg;
                relief.useTactileRelief = false;
                relief.outlineBorder = snap.environment.highContrast
                    ? UIThemeWin::FocusColor(snap)
                    : snap.tokens.Color("color.line").WithMinAlpha(
                        snap.effectiveMode == UITheme::ResolvedMode::Dark ? 0x55 : 0x44);
                break;
            case Base02Variant::Prominent:
                bg = UIThemeWin::EffectiveFloatingFill(snap, snap.tokens.materialPrimary);
                if (snap.tokens.materialPrimary == UITheme::MaterialKind::Solid)
                {
                    bg = snap.tokens.Color("color.selected").WithAlpha(0xFF);
                }
                fg = snap.tokens.Color("color.onSelected");
                relief.fill = bg;
                borderFallback = bg;
                if (state_->logic.IsPressed())
                {
                    relief.useTactileRelief = false;
                }
                break;
            case Base02Variant::Destructive:
                bg = state_->logic.IsHovered()
                    ? snap.tokens.Color("color.error").WithAlpha(0x28)
                    : snap.tokens.Color("color.error").WithAlpha(0x1A);
                fg = snap.tokens.Color("color.errorText");
                relief.fill = bg;
                relief.useTactileRelief = false;
                relief.outlineBorder = snap.tokens.Color("color.error").WithAlpha(
                    snap.environment.highContrast ? 0xFF : 0x66);
                break;
            }

            if (state_->logic.IsPressed() && relief.useTactileRelief)
            {
                relief.fill = snap.tokens.Color("color.tile").WithAlpha(0xFF);
                relief.isInsetTrack = true;
            }

            if (state_->navigationRow)
            {
                relief.useTactileRelief = false;
                if (!state_->logic.IsSelected())
                {
                    relief.fill = state_->logic.IsHovered() || state_->logic.IsPressed()
                        ? snap.tokens.Color("color.hover") : UITheme::ColorValue::FromRgba(0, 0, 0, 0);
                    fg = snap.tokens.Color("color.ink");
                }
                if (!snap.environment.highContrast) relief.borderThickness = 0.0;
            }
            Detail::ApplyReliefShell(state_->shadowShell, state_->face, relief, radius, borderFallback);
            state_->face.Padding(state_->glyphIcon && state_->labelBlock.Visibility() == winrt::Microsoft::UI::Xaml::Visibility::Collapsed
                ? UIThemeWin::ToThickness(0.0)
                : UIThemeWin::ToThickness(slots.gap * 2.0, 6.0, slots.gap * 2.0, 6.0));
            bool const dim = !state_->logic.IsEnabled() && !state_->logic.IsSelected()
                && !snap.environment.highContrast;
            state_->face.Opacity(dim ? 0.55 : (state_->logic.IsPressed() ? 0.84 : 1.0));
            state_->action.IsEnabled(state_->logic.IsEnabled() && !state_->logic.IsBusy());

            UIThemeWin::ApplyFontSpec(state_->labelBlock, slots.labelFont, scale);
            state_->labelBlock.FontWeight(UIThemeWin::ToFontWeight(
                state_->navigationRow && !state_->logic.IsSelected() ? 400 : 600));
            state_->labelBlock.Foreground(UIThemeWin::ToBrush(fg));
            state_->labelBlock.Opacity(snap.environment.highContrast || state_->logic.IsSelected() ? 1.0 : 0.88);

            if (state_->glyphIcon)
            {
                state_->glyphIcon.Foreground(UIThemeWin::ToBrush(fg));
                state_->glyphIcon.Visibility(state_->logic.IsBusy()
                    ? winrt::Microsoft::UI::Xaml::Visibility::Collapsed
                    : winrt::Microsoft::UI::Xaml::Visibility::Visible);
            }
            if (state_->busyRing)
            {
                Detail::StyleMonochromeProgressRing(state_->busyRing, fg);
                state_->busyRing.IsActive(state_->logic.IsBusy());
                state_->busyRing.Visibility(state_->logic.IsBusy()
                    ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                    : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            }

            Detail::UpdateFocusRing(state_->focusRing, state_->logic.IsFocused(), radius, snap);
        }

        std::shared_ptr<State> state_;
    };

    inline Base02Button CreateBase02ActionButton(
        UITheme::ThemeSnapshot const& snapshot,
        Base02ButtonOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base02Button::State>();
        st->snapshot = snapshot;
        st->variant = options.variant;
        st->navigationRow = options.navigationRow;
        st->suppressShadows = options.suppressShadows;
        st->minHeight = (std::max)(28.0, options.minHeight);
        st->label = options.label;
        st->onClick = std::move(options.onClick);
        st->logic.SetEnabled(options.enabled);
        st->logic.SetBusy(options.busy);
        st->logic.SetSelected(options.selected);
        st->logic.SetDestructive(options.variant == Base02Variant::Destructive);

        st->root = Grid();
        st->root.MinHeight(st->minHeight);
        st->root.VerticalAlignment(VerticalAlignment::Center);

        st->shadowShell = Border();
        st->shadowShell.MinHeight(st->minHeight);
        st->action = Detail::ActionTarget(st->shadowShell);
        st->root.Children().Append(st->action);

        st->face = Border();
        st->face.MinHeight(st->minHeight);
        st->face.VerticalAlignment(VerticalAlignment::Center);
        st->face.UseSystemFocusVisuals(false);

        StackPanel content;
        content.Orientation(Orientation::Horizontal);
        content.Spacing(options.navigationRow ? 10.0 : 6.0);
        content.HorizontalAlignment(options.navigationRow ? HorizontalAlignment::Left : HorizontalAlignment::Center);
        content.VerticalAlignment(VerticalAlignment::Center);
        content.IsHitTestVisible(false);

        st->busyRing = ProgressRing();
        st->busyRing.Width(13.0);
        st->busyRing.Height(13.0);
        st->busyRing.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(st->busyRing);

        if (options.leadingGlyph != nullptr && options.leadingGlyph[0] != L'\0')
        {
            st->glyphIcon = FontIcon();
            st->glyphIcon.FontFamily(LiquidGlass::IconFontFamily());
            st->glyphIcon.Glyph(winrt::hstring(options.leadingGlyph));
            st->glyphIcon.FontSize(options.iconOnly ? 19.0 : 17.0);
            st->glyphIcon.VerticalAlignment(VerticalAlignment::Center);
            content.Children().Append(st->glyphIcon);
        }

        st->labelBlock = TextBlock();
        st->labelBlock.Text(winrt::hstring(options.label));
        if (options.iconOnly && st->glyphIcon)
        {
            st->root.Width(st->minHeight);
            st->labelBlock.Visibility(Visibility::Collapsed);
        }
        st->labelBlock.MaxLines(1);
        st->labelBlock.TextTrimming(TextTrimming::CharacterEllipsis);
        st->labelBlock.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(st->labelBlock);

        st->face.Child(content);
        st->shadowShell.Child(st->face);

        st->focusRing = Detail::CreateFocusRing(st->minHeight * 0.5, snapshot);
        st->root.Children().Append(st->focusRing);

        std::wstring const a11yName = options.accessibleName.empty() ? options.label : options.accessibleName;
        Automation::AutomationProperties::SetName(st->action, winrt::hstring(a11yName));
        if (!options.tooltip.empty())
        {
            ToolTipService::SetToolTip(st->action, winrt::box_value(winrt::hstring(options.tooltip)));
        }

        std::weak_ptr<Base02Button::State> weak = st;
        auto refreshFn = [weak]() {
            if (auto s = weak.lock())
            {
                Base02Button tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
        };

        st->action.PointerEntered([weak, refreshFn](auto const&, auto const&) {
            if (auto s = weak.lock())
            {
                s->logic.SetHovered(true);
            }
            refreshFn();
        });
        st->action.PointerExited([weak, refreshFn](auto const&, auto const&) {
            if (auto s = weak.lock())
            {
                s->logic.SetHovered(false);
                s->logic.CancelPress();
            }
            refreshFn();
        });
        st->action.RegisterPropertyChangedCallback(Controls::Primitives::ButtonBase::IsPressedProperty(),
            [weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    if (s->action.IsPressed()) s->logic.PointerDown();
                    else s->logic.CancelPress();
                    refreshFn();
                }
            });
        st->action.Click([weak](auto const&, auto const&) {
            std::function<void()> callback;
            if (auto s = weak.lock(); s && s->logic.IsEnabled() && !s->logic.IsBusy())
                callback = s->onClick;
            if (callback) callback();
        });
        st->action.GotFocus([weak, refreshFn](auto const&, auto const&) {
            if (auto s = weak.lock()) s->logic.SetFocused(true);
            refreshFn();
        });
        st->action.LostFocus([weak, refreshFn](auto const&, auto const&) {
            if (auto s = weak.lock()) s->logic.SetFocused(false);
            refreshFn();
        });
        Base02Button button;
        button.state_ = st;
        button.Refresh();
        return button;
    }

    // =========================================================================
    // Base-03 · Settings Row (trailing control is a sibling so clicking it
    //           NEVER triggers whole-row activation)
    // =========================================================================

    enum class Base03Mode : uint8_t
    {
        ReadOnly = 0,
        Navigable,
        Editing
    };

    struct Base03RowOptions
    {
        std::wstring title;
        std::wstring summary;
        wchar_t const* iconGlyph{ nullptr };
        Base03Mode mode{ Base03Mode::ReadOnly };
        bool showChevron{ false };
        bool showSeparator{ false };
        std::wstring accessibleName;
        winrt::Microsoft::UI::Xaml::UIElement trailingControl{ nullptr };
        std::function<void()> onActivate;
    };

    struct Base03SettingsRow
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            Refresh();
        }

    private:
        friend Base03SettingsRow CreateBase03SettingsRow(
            UITheme::ThemeSnapshot const& snapshot,
            Base03RowOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            Base03Mode mode{ Base03Mode::ReadOnly };
            bool showChevron{ false };
            bool hovered{ false };
            bool pressed{ false };
            bool focused{ false };
            std::function<void()> onActivate;

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border bodyTrigger{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border iconWell{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon icon{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock titleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock summaryBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon chevron{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border separator{ nullptr };
        };

        void Refresh() const
        {
            if (!state_ || !state_->root) return;
            auto const mask = state_->hovered ? UITheme::StateBit(UITheme::ControlState::Hover) : 0u;
            auto const slots = state_->snapshot.ResolveComponent("Base-03", mask);
            double const scale = Detail::EffectiveScale(state_->snapshot);
            double const wellRadius = state_->snapshot.tokens.radiusWell;

            UITheme::ColorValue bodyBg = UITheme::ColorValue::FromRgba(0, 0, 0, 0);
            if (state_->mode == Base03Mode::Navigable)
            {
                if (state_->pressed) bodyBg = state_->snapshot.tokens.Color("color.tile");
                else if (state_->hovered) bodyBg = state_->snapshot.tokens.Color("color.hover");
            }
            state_->bodyTrigger.Background(UIThemeWin::ToBrush(bodyBg));
            state_->bodyTrigger.CornerRadius(UIThemeWin::ToCornerRadius(wellRadius));

            if (state_->iconWell)
            {
                state_->iconWell.Background(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.tile")));
                state_->iconWell.CornerRadius(UIThemeWin::ToCornerRadius(wellRadius));
            }
            if (state_->icon)
            {
                state_->icon.Foreground(UIThemeWin::ToBrush(slots.text));
            }

            UIThemeWin::ApplyFontSpec(state_->titleBlock, slots.labelFont, scale);
            state_->titleBlock.Foreground(UIThemeWin::ToBrush(slots.text));
            state_->titleBlock.Opacity(state_->snapshot.environment.highContrast ? 1.0 : 0.88);
            UIThemeWin::ApplyFontSpec(state_->summaryBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->summaryBlock.Foreground(UIThemeWin::ToBrush(slots.detail));

            if (state_->chevron)
            {
                state_->chevron.Foreground(UIThemeWin::ToBrush(slots.detail));
                state_->chevron.Visibility(state_->showChevron
                    ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                    : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
            }
            if (state_->separator)
            {
                state_->separator.Background(UIThemeWin::ToBrush(slots.line));
            }

            Detail::UpdateFocusRing(
                state_->focusRing,
                state_->mode == Base03Mode::Navigable && state_->focused,
                wellRadius,
                state_->snapshot);
        }

        std::shared_ptr<State> state_;
    };

    inline Base03SettingsRow CreateBase03SettingsRow(
        UITheme::ThemeSnapshot const& snapshot,
        Base03RowOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base03SettingsRow::State>();
        st->snapshot = snapshot;
        st->mode = options.mode;
        st->showChevron = options.showChevron || (options.mode == Base03Mode::Navigable);
        st->onActivate = std::move(options.onActivate);

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);

        // Two-column row: Column 0 is bodyTrigger (activatable if Navigable);
        // Column 1 is trailingControl (sibling, so trailing clicks never activate the row).
        Grid row;
        ColumnDefinition bodyCol;
        bodyCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition trailCol;
        trailCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(bodyCol);
        row.ColumnDefinitions().Append(trailCol);
        row.ColumnSpacing(snapshot.tokens.spaceRow);
        row.MinHeight(48.0);

        Grid bodyHost;
        Grid::SetColumn(bodyHost, 0);

        st->bodyTrigger = Border();
        st->bodyTrigger.Padding(UIThemeWin::ToThickness(6.0, 8.0, 6.0, 8.0));
        st->bodyTrigger.IsTabStop(options.mode == Base03Mode::Navigable);
        st->bodyTrigger.UseSystemFocusVisuals(false);

        Grid bodyGrid;
        ColumnDefinition iconCol;
        iconCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition textCol;
        textCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition chevCol;
        chevCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        bodyGrid.ColumnDefinitions().Append(iconCol);
        bodyGrid.ColumnDefinitions().Append(textCol);
        bodyGrid.ColumnDefinitions().Append(chevCol);
        bodyGrid.ColumnSpacing(snapshot.tokens.spaceRow);

        if (options.iconGlyph != nullptr && options.iconGlyph[0] != L'\0')
        {
            st->iconWell = Border();
            st->iconWell.Width(32.0);
            st->iconWell.Height(32.0);
            st->iconWell.VerticalAlignment(VerticalAlignment::Center);
            st->icon = FontIcon();
            st->icon.FontFamily(LiquidGlass::IconFontFamily());
            st->icon.Glyph(winrt::hstring(options.iconGlyph));
            st->icon.FontSize(18.0);
            st->icon.HorizontalAlignment(HorizontalAlignment::Center);
            st->icon.VerticalAlignment(VerticalAlignment::Center);
            st->iconWell.Child(st->icon);
            Grid::SetColumn(st->iconWell, 0);
            bodyGrid.Children().Append(st->iconWell);
        }

        StackPanel textStack;
        textStack.Orientation(Orientation::Vertical);
        textStack.Spacing(2.0);
        textStack.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(textStack, 1);

        st->titleBlock = TextBlock();
        st->titleBlock.Text(winrt::hstring(options.title));
        st->titleBlock.TextWrapping(TextWrapping::Wrap);
        textStack.Children().Append(st->titleBlock);

        st->summaryBlock = TextBlock();
        st->summaryBlock.Text(winrt::hstring(options.summary));
        st->summaryBlock.TextWrapping(TextWrapping::Wrap);
        st->summaryBlock.Visibility(options.summary.empty() ? Visibility::Collapsed : Visibility::Visible);
        textStack.Children().Append(st->summaryBlock);
        bodyGrid.Children().Append(textStack);

        st->chevron = FontIcon();
        st->chevron.FontFamily(LiquidGlass::IconFontFamily());
        st->chevron.Glyph(L"\uE76C");
        st->chevron.FontSize(12.0);
        st->chevron.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(st->chevron, 2);
        bodyGrid.Children().Append(st->chevron);

        st->bodyTrigger.Child(bodyGrid);
        st->focusRing = Detail::CreateFocusRing(snapshot.tokens.radiusWell, snapshot);

        bodyHost.Children().Append(st->bodyTrigger);
        bodyHost.Children().Append(st->focusRing);
        row.Children().Append(bodyHost);

        if (options.trailingControl)
        {
            Border trailHost;
            trailHost.VerticalAlignment(VerticalAlignment::Center);
            trailHost.Child(options.trailingControl);
            Grid::SetColumn(trailHost, 1);
            row.Children().Append(trailHost);
        }

        st->root.Children().Append(row);

        if (options.showSeparator)
        {
            st->separator = Border();
            st->separator.Height(1.0);
            st->separator.Margin(UIThemeWin::ToThickness(
                options.iconGlyph != nullptr ? 44.0 : 6.0, 0.0, 0.0, 0.0));
            st->root.Children().Append(st->separator);
        }

        std::wstring const a11yName = options.accessibleName.empty() ? options.title : options.accessibleName;
        Automation::AutomationProperties::SetName(st->bodyTrigger, winrt::hstring(a11yName));

        if (options.mode == Base03Mode::Navigable && st->onActivate)
        {
            std::weak_ptr<Base03SettingsRow::State> weak = st;
            auto refreshFn = [weak]() {
                if (auto s = weak.lock())
                {
                    Base03SettingsRow tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            };

            st->bodyTrigger.PointerEntered([weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock()) s->hovered = true;
                refreshFn();
            });
            st->bodyTrigger.PointerExited([weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->hovered = false;
                    s->pressed = false;
                }
                refreshFn();
            });
            st->bodyTrigger.PointerPressed([weak, refreshFn](auto const&, PointerRoutedEventArgs const& args) {
                if (auto s = weak.lock())
                {
                    if (Detail::IsPrimaryPointerPress(args, s->bodyTrigger))
                    {
                        s->pressed = true;
                        s->bodyTrigger.CapturePointer(args.Pointer());
                        args.Handled(true);
                    }
                }
                refreshFn();
            });
            st->bodyTrigger.PointerReleased([weak, refreshFn](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void()> cb;
                bool fire = false;
                if (auto s = weak.lock())
                {
                    if (s->pressed)
                    {
                        s->pressed = false;
                        fire = Detail::IsPointerInside(args, s->bodyTrigger);
                        cb = s->onActivate;
                        // Release capture AFTER clearing pressed in case PointerCaptureLost fires synchronously.
                        s->bodyTrigger.ReleasePointerCapture(args.Pointer());
                        args.Handled(true);
                    }
                }
                refreshFn();
                if (fire && cb) cb();
            });
            auto cancelFn = [weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock()) s->pressed = false;
                refreshFn();
            };
            st->bodyTrigger.PointerCanceled(cancelFn);
            st->bodyTrigger.PointerCaptureLost(cancelFn);
            st->bodyTrigger.GotFocus([weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock()) s->focused = true;
                refreshFn();
            });
            st->bodyTrigger.LostFocus([weak, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock()) s->focused = false;
                refreshFn();
            });
            st->bodyTrigger.KeyDown([weak](auto const&, KeyRoutedEventArgs const& args) {
                uint32_t const vk = static_cast<uint32_t>(args.Key());
                if (vk != VK_RETURN && vk != VK_SPACE) return;
                std::function<void()> cb;
                if (auto s = weak.lock()) cb = s->onActivate;
                if (cb)
                {
                    args.Handled(true);
                    cb();
                }
            });
        }

        Base03SettingsRow result;
        result.state_ = st;
        result.Refresh();
        return result;
    }

    // =========================================================================
    // Base-04 · Toggle Control (SetConfirmedValue suppresses user callback!)
    // =========================================================================

    class Base04ToggleControl
    {
    public:
        Base04ToggleControl() = default;

        explicit Base04ToggleControl(
            UITheme::ThemeSnapshot const& snapshot,
            bool initialConfirmedValue = false,
            bool suppressShadows = false)
            : state_(std::make_shared<State>())
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            using namespace winrt::Microsoft::UI::Xaml::Input;

            state_->snapshot = snapshot;
            state_->suppressShadows = suppressShadows;
            state_->logic.SyncFromModel(initialConfirmedValue, true, false, false);

            state_->root = Grid();
            state_->root.Height(kTargetHeight);
            state_->root.VerticalAlignment(VerticalAlignment::Center);

            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(6.0);
            row.VerticalAlignment(VerticalAlignment::Center);

            Grid trackHost;
            trackHost.Width(kWidth);
            trackHost.Height(kTargetHeight);

            state_->shadowShell = Border();
            state_->shadowShell.Width(kWidth);
            state_->shadowShell.Height(kHeight);

            state_->track = Border();
            state_->track.Width(kWidth);
            state_->track.Height(kHeight);
            state_->shadowShell.IsHitTestVisible(false);
            state_->shadowShell.VerticalAlignment(VerticalAlignment::Center);

            state_->knob = Border();
            state_->knob.Width(kKnobSize);
            state_->knob.Height(kKnobSize);
            state_->knob.CornerRadius(UIThemeWin::ToCornerRadius(kKnobSize * 0.5));
            state_->knob.VerticalAlignment(VerticalAlignment::Center);
            state_->knob.IsHitTestVisible(false);

            state_->knobGlyph = FontIcon();
            state_->knobGlyph.FontFamily(LiquidGlass::IconFontFamily());
            state_->knobGlyph.Glyph(L"\uE73E");
            state_->knobGlyph.FontSize(9.5);
            state_->knobGlyph.HorizontalAlignment(HorizontalAlignment::Center);
            state_->knobGlyph.VerticalAlignment(VerticalAlignment::Center);
            Grid knobBody;
            knobBody.Children().Append(state_->knobGlyph);
            state_->knob.Child(knobBody);

            state_->track.Child(state_->knob);
            state_->shadowShell.Child(state_->track);

            state_->focusRing = Detail::CreateFocusRing(kHeight * 0.5, snapshot);
            trackHost.Children().Append(state_->shadowShell);
            // The native toggle owns hit testing, keyboard and UI Automation.
            // The themed track underneath draws the confirmed model value.
            state_->action = Controls::Primitives::ToggleButton();
            state_->action.Width(kWidth);
            state_->action.Height(kTargetHeight);
            state_->action.MinWidth(0);
            state_->action.MinHeight(0);
            state_->action.Opacity(0.0);
            state_->action.UseSystemFocusVisuals(false);
            trackHost.Children().Append(state_->action);
            state_->focusRing.Height(kHeight);
            state_->focusRing.VerticalAlignment(VerticalAlignment::Center);
            trackHost.Children().Append(state_->focusRing);
            row.Children().Append(trackHost);

            state_->pendingRing = ProgressRing();
            state_->pendingRing.Width(13.0);
            state_->pendingRing.Height(13.0);
            // The toggle already reports pending status. Keep its decorative
            // animation out of the control view of the accessibility tree.
            Automation::AutomationProperties::SetAccessibilityView(
                state_->pendingRing, Automation::Peers::AccessibilityView::Raw);
            state_->pendingRing.VerticalAlignment(VerticalAlignment::Center);
            state_->pendingRing.Visibility(Visibility::Collapsed);
            knobBody.Children().Append(state_->pendingRing);

            state_->errorGlyph = FontIcon();
            state_->errorGlyph.FontFamily(LiquidGlass::IconFontFamily());
            state_->errorGlyph.Glyph(L"\uE783");
            state_->errorGlyph.FontSize(13.0);
            state_->errorGlyph.VerticalAlignment(VerticalAlignment::Center);
            state_->errorGlyph.Visibility(Visibility::Collapsed);
            row.Children().InsertAt(0, state_->errorGlyph);

            state_->root.Children().Append(row);

            std::weak_ptr<State> weak = state_;
            auto changed = [weak](auto const& sender, auto const&) {
                auto s = weak.lock();
                if (!s || s->suppressCallback_) return;
                auto checked = sender.template as<Controls::Primitives::ToggleButton>().IsChecked();
                if (!checked) return;
                auto callback = s->onRequestedValue;
                bool const target = checked.Value();
                bool const fire = s->logic.UserSet(target, [](bool) {});
                // Restore confirmed state until the owner responds. The nested
                // change is ignored and cannot issue a second request.
                Refresh(*s);
                if (fire && callback) callback(target);
            };
            state_->action.Checked(changed);
            state_->action.Unchecked(changed);

            state_->action.PointerEntered([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->logic.SetHovered(true);
                    Refresh(*s);
                }
            });
            state_->action.PointerExited([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->logic.SetHovered(false);
                    Refresh(*s);
                }
            });
            state_->action.GotFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->focused = true;
                    Refresh(*s);
                }
            });
            state_->action.LostFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->focused = false;
                    Refresh(*s);
                }
            });
            Refresh(*state_);
        }

        winrt::Microsoft::UI::Xaml::Controls::Grid Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Grid{ nullptr };
        }

        // Programmatic confirmation / model backfill: NEVER fires user callback.
        void SetConfirmedValue(
            bool confirmedValue,
            bool enabled = true,
            bool pending = false,
            bool failed = false)
        {
            if (!state_) return;
            Detail::SuppressGuard guard(state_->suppressCallback_);
            state_->logic.SyncFromModel(confirmedValue, enabled, pending, failed);
            Refresh(*state_);
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot, bool suppressShadows = false)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            state_->suppressShadows = suppressShadows;
            Refresh(*state_);
        }

        void SetAccessibleName(std::wstring const& name)
        {
            if (!state_ || !state_->action) return;
            state_->accessibleName = name;
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                state_->action, winrt::hstring(name));
            Refresh(*state_);
        }

        void OnRequestedValue(std::function<void(bool)> callback)
        {
            if (state_) state_->onRequestedValue = std::move(callback);
        }

        bool Value() const noexcept { return state_ && state_->logic.Value(); }
        bool IsPending() const noexcept { return state_ && state_->logic.IsPending(); }
        bool IsFailed() const noexcept { return state_ && state_->logic.IsFailed(); }
        bool IsEnabled() const noexcept { return state_ && state_->logic.IsEnabled(); }

    private:
        static constexpr double kWidth = 46.0;
        static constexpr double kTargetHeight = 32.0;
        static constexpr double kHeight = 26.0;
        static constexpr double kKnobSize = 20.0;

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            UITheme::BaseToggleState logic{};
            bool suppressShadows{ false };
            bool suppressCallback_{ false };
            bool focused{ false };
            std::wstring accessibleName;
            std::function<void(bool)> onRequestedValue;

            winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border shadowShell{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Primitives::ToggleButton action{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border track{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border knob{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon knobGlyph{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::ProgressRing pendingRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon errorGlyph{ nullptr };
        };

        static void Refresh(State& s)
        {
            using namespace winrt::Microsoft::UI::Xaml;
            if (!s.track || !s.knob) return;

            auto const mask = s.logic.ToStateMask();
            auto const slots = s.snapshot.ResolveComponent("Base-04", mask);
            auto relief = UIThemeWin::ResolveHybridRelief(s.snapshot, slots, s.suppressShadows, true);
            bool const isOn = s.logic.Value();

            UITheme::ColorValue trackFill = isOn
                ? s.snapshot.tokens.Color("color.selected")
                : slots.track;
            if (s.logic.IsFailed())
            {
                relief.useTactileRelief = false;
                relief.outlineBorder = s.snapshot.tokens.Color("color.error");
            }
            relief.fill = trackFill;

            Detail::ApplyReliefShell(s.shadowShell, s.track, relief, kHeight * 0.5, slots.line);
            s.track.Opacity(s.snapshot.environment.highContrast ? 1.0 :
                (s.logic.IsEnabled() ? (s.logic.IsPending() ? 0.72 : 1.0) : 0.45));
            {
                Detail::SuppressGuard guard(s.suppressCallback_);
                auto current = s.action.IsChecked();
                if (!current || current.Value() != isOn) s.action.IsChecked(isOn);
                s.action.IsEnabled(s.logic.IsEnabled() && !s.logic.IsPending());
            }

            UITheme::ColorValue const knobBg = isOn
                ? s.snapshot.tokens.Color("color.onSelected")
                : UITheme::ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xFF);
            s.knob.Background(UIThemeWin::ToBrush(knobBg));
            s.knob.BorderThickness(UIThemeWin::ToThickness(isOn ? 0.0 : 1.0));
            s.knob.BorderBrush(UIThemeWin::ToBrush(s.snapshot.tokens.Color("color.line")));
            s.knob.HorizontalAlignment(isOn ? HorizontalAlignment::Right : HorizontalAlignment::Left);
            s.knob.Margin(isOn
                ? UIThemeWin::ToThickness(0.0, 0.0, 2.0, 0.0)
                : UIThemeWin::ToThickness(2.0, 0.0, 0.0, 0.0));

            if (s.knobGlyph)
            {
                s.knobGlyph.Foreground(UIThemeWin::ToBrush(s.snapshot.tokens.Color("color.selected")));
                s.knobGlyph.Visibility(isOn && !s.logic.IsPending() ? Visibility::Visible : Visibility::Collapsed);
            }
            if (s.pendingRing)
            {
                Detail::StyleMonochromeProgressRing(s.pendingRing, isOn ? s.snapshot.tokens.Color("color.selected") : UITheme::ColorValue::FromRgba(0x20, 0x20, 0x20, 0xFF));
                s.pendingRing.IsActive(s.logic.IsPending());
                s.pendingRing.Visibility(s.logic.IsPending() ? Visibility::Visible : Visibility::Collapsed);
            }
            if (s.errorGlyph)
            {
                s.errorGlyph.Foreground(UIThemeWin::ToBrush(s.snapshot.tokens.Color("color.errorText")));
                s.errorGlyph.Visibility(s.logic.IsFailed() ? Visibility::Visible : Visibility::Collapsed);
            }

            Detail::UpdateFocusRing(s.focusRing, s.focused, kHeight * 0.5, s.snapshot);

            if (!s.accessibleName.empty())
            {
                std::wstring status = isOn ? L"已开启" : L"已关闭";
                if (s.logic.IsPending()) status += L"，等待确认";
                else if (s.logic.IsFailed()) status += L"，操作失败";
                else if (!s.logic.IsEnabled()) status += L"，已禁用";
                Automation::AutomationProperties::SetHelpText(s.action, winrt::hstring(status));
            }
        }

        std::shared_ptr<State> state_;
    };

    // =========================================================================
    // Base-05 · Option Group (Single segmented capsule / Explicit multi-select)
    // =========================================================================

    enum class Base05SelectionMode : uint8_t
    {
        Single = 0,
        Multiple
    };

    struct Base05OptionItem
    {
        std::string id;
        std::wstring label;
        bool enabled{ true };
        std::wstring accessibleName;
        std::wstring glyph;
    };

    struct Base05OptionGroupOptions
    {
        std::vector<Base05OptionItem> items;
        std::vector<std::string> selectedIds;
        Base05SelectionMode selectionMode{ Base05SelectionMode::Single };
        bool suppressShadows{ false };
        std::wstring accessibleName;
        std::function<void(std::string const& id, bool desiredSelected)> onSelectionRequested;
        bool equalWidths{ false };
    };

    struct Base05OptionGroup
    {
        winrt::Microsoft::UI::Xaml::Controls::Border Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Border{ nullptr };
        }

        void SetSelectedIds(std::vector<std::string> selectedIds)
        {
            if (!state_) return;
            state_->selectedIds = std::move(selectedIds);
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot, bool suppressShadows = false)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            state_->suppressShadows = suppressShadows;
            Refresh();
        }

    private:
        friend Base05OptionGroup CreateBase05OptionGroup(
            UITheme::ThemeSnapshot const& snapshot,
            Base05OptionGroupOptions options);

        struct ItemVisual
        {
            Base05OptionItem meta{};
            winrt::Microsoft::UI::Xaml::Controls::Button action{ nullptr };
            bool hovered{ false };
            bool pressed{ false };
            bool focused{ false };
            winrt::Microsoft::UI::Xaml::Controls::Grid host{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border pill{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon checkIcon{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
        };

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            Base05SelectionMode selectionMode{ Base05SelectionMode::Single };
            bool suppressShadows{ false };
            std::vector<std::string> selectedIds;
            std::vector<ItemVisual> visuals;
            std::function<void(std::string const&, bool)> onSelectionRequested;

            winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel row{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Grid columns{ nullptr };
        };

        static bool IsIdSelected(State const& s, std::string const& id)
        {
            return std::find(s.selectedIds.begin(), s.selectedIds.end(), id) != s.selectedIds.end();
        }

        void Refresh() const
        {
            if (!state_ || !state_->root) return;
            auto const& snap = state_->snapshot;
            bool const isSingle = (state_->selectionMode == Base05SelectionMode::Single);
            double const scale = Detail::EffectiveScale(snap);
            auto const baseSlots = snap.ResolveComponent("Base-05", 0);

            state_->row.Spacing(isSingle ? 2.0 : baseSlots.gap);

            if (isSingle)
            {
                UITheme::ColorValue trackBg = UIThemeWin::IsHybridNeumorphism(snap)
                    ? snap.tokens.Color("color.tile").WithAlpha(0xFF)
                    : UIThemeWin::EffectiveFloatingFill(snap, snap.tokens.materialFloating);
                state_->root.Background(UIThemeWin::ToBrush(trackBg));
                state_->root.BorderBrush(UIThemeWin::ToBrush(
                    snap.environment.highContrast ? UIThemeWin::FocusColor(snap) : baseSlots.line));
                state_->root.BorderThickness(UIThemeWin::ToThickness((std::max)(baseSlots.stroke, 1.0)));
                state_->root.CornerRadius(UIThemeWin::ToCornerRadius(19.0));
                state_->root.Padding(UIThemeWin::ToThickness(3.0));
            }
            else
            {
                state_->root.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
                state_->root.BorderThickness(UIThemeWin::ToThickness(0.0));
                state_->root.Padding(UIThemeWin::ToThickness(0.0));
            }

            for (auto const& v : state_->visuals)
            {
                bool const selected = IsIdSelected(*state_, v.meta.id);
                UITheme::StateMask mask = 0;
                if (v.hovered)       mask = UITheme::AddState(mask, UITheme::ControlState::Hover);
                if (v.pressed)       mask = UITheme::AddState(mask, UITheme::ControlState::Pressed);
                if (selected)        mask = UITheme::AddState(mask, UITheme::ControlState::Selected);
                if (!v.meta.enabled) mask = UITheme::AddState(mask, UITheme::ControlState::Disabled);

                auto const itemSlots = snap.ResolveComponent("Base-05", mask);
                double const pillRadius = isSingle ? 15.0 : 14.0;

                UITheme::ColorValue pillBg = selected
                    ? itemSlots.fill
                    : (v.hovered && v.meta.enabled
                        ? snap.tokens.Color("color.hover")
                        : (isSingle ? UITheme::ColorValue::FromRgba(0, 0, 0, 0) : snap.tokens.Color("color.tile")));
                UITheme::ColorValue pillFg = selected ? itemSlots.text : snap.tokens.Color("color.ink");

                v.pill.Background(UIThemeWin::ToBrush(pillBg));
                v.pill.CornerRadius(UIThemeWin::ToCornerRadius(pillRadius));
                v.pill.BorderThickness(UIThemeWin::ToThickness(isSingle && !selected ? 0.0 : 1.0));
                v.pill.BorderBrush(UIThemeWin::ToBrush(
                    selected
                        ? itemSlots.fill
                        : (snap.environment.highContrast ? UIThemeWin::FocusColor(snap) : itemSlots.line)));
                v.pill.Opacity(v.meta.enabled ? (v.pressed ? 0.80 : 1.0) : 0.42);
                v.action.IsEnabled(v.meta.enabled);

                UIThemeWin::ApplyFontSpec(v.labelBlock, itemSlots.labelFont, scale);
                if (state_->columns) v.labelBlock.FontSize(12.5 * scale);
                v.labelBlock.FontWeight(UIThemeWin::ToFontWeight(selected ? 600 : 500));
                v.labelBlock.Foreground(UIThemeWin::ToBrush(pillFg));
                v.labelBlock.Opacity(snap.environment.highContrast || selected ? 1.0 : 0.86);

                if (v.checkIcon)
                {
                    v.checkIcon.Foreground(UIThemeWin::ToBrush(pillFg));
                    bool const showCheck = !v.meta.glyph.empty() || (!isSingle && selected);
                    v.checkIcon.Visibility(showCheck
                        ? winrt::Microsoft::UI::Xaml::Visibility::Visible
                        : winrt::Microsoft::UI::Xaml::Visibility::Collapsed);
                }

                Detail::UpdateFocusRing(v.focusRing, v.focused, pillRadius, snap);
                std::wstring const stateText = selected ? L"已选中" : L"未选中";
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                    v.action, winrt::hstring(v.meta.enabled ? stateText : (stateText + L"，不可用")));
            }
        }

        std::shared_ptr<State> state_;
    };

    inline Base05OptionGroup CreateBase05OptionGroup(
        UITheme::ThemeSnapshot const& snapshot,
        Base05OptionGroupOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base05OptionGroup::State>();
        st->snapshot = snapshot;
        st->selectionMode = options.selectionMode;
        st->suppressShadows = options.suppressShadows;
        st->selectedIds = std::move(options.selectedIds);
        st->onSelectionRequested = std::move(options.onSelectionRequested);

        st->root = Border();
        st->row = StackPanel();
        st->row.Orientation(Orientation::Horizontal);
        if (options.equalWidths)
        {
            st->columns = Grid();
            st->columns.ColumnSpacing(3.0);
            st->columns.RowSpacing(3.0);
            auto const count = static_cast<int>(options.items.size());
            int const cols = (std::min)(count, 4);
            for (int i = 0; i < cols; ++i)
            {
                ColumnDefinition column;
                column.Width(GridLength{1.0, GridUnitType::Star});
                st->columns.ColumnDefinitions().Append(column);
            }
            for (int i = 0; i < count; i += cols)
            {
                RowDefinition row;
                row.Height(GridLength{1.0, GridUnitType::Auto});
                st->columns.RowDefinitions().Append(row);
            }
            st->root.Child(st->columns);
        }
        else st->root.Child(st->row);

        if (!options.accessibleName.empty())
        {
            Automation::AutomationProperties::SetName(st->root, winrt::hstring(options.accessibleName));
        }

        std::weak_ptr<Base05OptionGroup::State> weak = st;
        auto requestItem = [weak](size_t idx) {
            std::function<void(std::string const&, bool)> cb;
            std::string itemId;
            bool desired = true;
            if (auto s = weak.lock())
            {
                if (idx >= s->visuals.size() || !s->visuals[idx].meta.enabled) return;
                itemId = s->visuals[idx].meta.id;
                bool const wasSelected = Base05OptionGroup::IsIdSelected(*s, itemId);
                if (s->selectionMode == Base05SelectionMode::Single)
                {
                    if (wasSelected) return;
                    desired = true;
                }
                else
                {
                    desired = !wasSelected;
                }
                cb = s->onSelectionRequested;
            }
            if (cb) cb(itemId, desired);
        };

        for (size_t i = 0; i < options.items.size(); ++i)
        {
            Base05OptionGroup::ItemVisual vis;
            vis.meta = options.items[i];

            vis.host = Grid();
            vis.pill = Border();
            vis.pill.MinHeight(options.equalWidths ? 32.0 : 30.0);
            double const inset = options.equalWidths ? 6.0 : 12.0;
            vis.pill.Padding(UIThemeWin::ToThickness(inset, 0.0, inset, 0.0));
            vis.pill.UseSystemFocusVisuals(false);

            Grid inner;
            ColumnDefinition iconColumn, labelColumn;
            iconColumn.Width(GridLength{1.0, GridUnitType::Auto});
            labelColumn.Width(GridLength{1.0, GridUnitType::Star});
            inner.ColumnDefinitions().Append(iconColumn);
            inner.ColumnDefinitions().Append(labelColumn);
            inner.HorizontalAlignment(HorizontalAlignment::Center);
            inner.VerticalAlignment(VerticalAlignment::Center);
            inner.IsHitTestVisible(false);

            vis.checkIcon = FontIcon();
            vis.checkIcon.FontFamily(LiquidGlass::IconFontFamily());
            vis.checkIcon.Glyph(L"\uE73E");
            vis.checkIcon.FontSize(11.0);
            if (!vis.meta.glyph.empty())
            {
                vis.checkIcon.Glyph(winrt::hstring(vis.meta.glyph));
                vis.checkIcon.FontSize(17.0);
            }
            vis.checkIcon.VerticalAlignment(VerticalAlignment::Center);
            vis.checkIcon.Margin(UIThemeWin::ToThickness(0.0, 0.0, 5.0, 0.0));
            inner.Children().Append(vis.checkIcon);

            vis.labelBlock = TextBlock();
            Grid::SetColumn(vis.labelBlock, 1);
            vis.labelBlock.Text(winrt::hstring(vis.meta.label));
            vis.labelBlock.MaxLines(1);
            vis.labelBlock.TextTrimming(TextTrimming::CharacterEllipsis);
            vis.labelBlock.VerticalAlignment(VerticalAlignment::Center);
            inner.Children().Append(vis.labelBlock);

            vis.pill.Child(inner);
            vis.focusRing = Detail::CreateFocusRing(15.0, snapshot);

            vis.action = Detail::ActionTarget(vis.pill);
            vis.host.Children().Append(vis.action);
            vis.host.Children().Append(vis.focusRing);

            std::wstring const a11y = vis.meta.accessibleName.empty() ? vis.meta.label : vis.meta.accessibleName;
            Automation::AutomationProperties::SetName(vis.action, winrt::hstring(a11y));

            auto refreshFn = [weak]() {
                if (auto s = weak.lock())
                {
                    Base05OptionGroup tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            };

            vis.action.PointerEntered([weak, i, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock(); s && i < s->visuals.size())
                {
                    s->visuals[i].hovered = true;
                }
                refreshFn();
            });
            vis.action.PointerExited([weak, i, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock(); s && i < s->visuals.size())
                {
                    s->visuals[i].hovered = false;
                    s->visuals[i].pressed = false;
                }
                refreshFn();
            });
            vis.action.RegisterPropertyChangedCallback(Controls::Primitives::ButtonBase::IsPressedProperty(),
                [weak, i, refreshFn](auto const&, auto const&) {
                    if (auto s = weak.lock(); s && i < s->visuals.size())
                    {
                        s->visuals[i].pressed = s->visuals[i].action.IsPressed();
                        refreshFn();
                    }
                });
            // Arrows move focus without changing devices. Enter/Space activate the button.
            vis.action.KeyDown([weak, i](auto const&, KeyRoutedEventArgs const& args) {
                using Key = winrt::Windows::System::VirtualKey;
                auto const key = args.Key();
                if (key != Key::Left && key != Key::Right && key != Key::Up && key != Key::Down) return;
                auto s = weak.lock();
                if (!s || s->visuals.size() < 2) return;
                auto const n = s->visuals.size();
                bool const forward = key == Key::Right || key == Key::Down;
                for (size_t step = 1; step < n; ++step)
                {
                    auto const& next = s->visuals[(i + (forward ? step : n - step)) % n];
                    if (next.meta.enabled && next.action.Focus(FocusState::Keyboard))
                    {
                        args.Handled(true);
                        break;
                    }
                }
            });
            vis.action.Click([i, requestItem](auto const&, auto const&) { requestItem(i); });
            vis.action.GotFocus([weak, i, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock(); s && i < s->visuals.size()) s->visuals[i].focused = true;
                refreshFn();
            });
            vis.action.LostFocus([weak, i, refreshFn](auto const&, auto const&) {
                if (auto s = weak.lock(); s && i < s->visuals.size()) s->visuals[i].focused = false;
                refreshFn();
            });

            if (st->columns)
            {
                auto const columns = st->columns.ColumnDefinitions().Size();
                Grid::SetColumn(vis.host, static_cast<int>(i % columns));
                Grid::SetRow(vis.host, static_cast<int>(i / columns));
                st->columns.Children().Append(vis.host);
            }
            else st->row.Children().Append(vis.host);
            st->visuals.push_back(std::move(vis));
        }

        Base05OptionGroup group;
        group.state_ = st;
        group.Refresh();
        return group;
    }

    // =========================================================================
    // Base-06 · Numeric Range Slider Control
    // Strictly distinguishes Unsupported / Unknown / Available(0.0).
    // =========================================================================

    enum class Base06CommitReason : uint8_t
    {
        DragEnd = 0,
        Keyboard,
        Wheel,
        Cancel,
        CaptureLost
    };

    struct Base06Callbacks
    {
        std::function<void(double value)> onBegin;
        std::function<void(double value)> onPreview;
        // Invoked strictly for confirmed user commits (DragEnd / Keyboard / Wheel).
        std::function<void(double value, Base06CommitReason reason)> onCommit;
        // Invoked when an active drag is cancelled or loses pointer capture (no write).
        std::function<void(Base06CommitReason reason)> onCancel;
    };

    class Base06RangeSliderControl
    {
    public:
        Base06RangeSliderControl() = default;

        explicit Base06RangeSliderControl(
            UITheme::ThemeSnapshot const& snapshot,
            double minValue = 0.0,
            double maxValue = 100.0,
            double step = 1.0,
            std::wstring unit = L"",
            bool suppressShadows = false)
            : state_(std::make_shared<State>())
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            using namespace winrt::Microsoft::UI::Xaml::Input;

            state_->snapshot = snapshot;
            state_->minValue = minValue;
            state_->maxValue = (maxValue > minValue) ? maxValue : (minValue + 1.0);
            state_->step = (std::isfinite(step) && step > 0.0) ? step : 1.0;
            state_->unit = std::move(unit);
            state_->suppressShadows = suppressShadows;
            state_->logic.SetBounds(state_->minValue, state_->maxValue, state_->step);

            state_->root = Grid();
            ColumnDefinition trackCol;
            trackCol.Width(GridLength{ 1.0, GridUnitType::Star });
            ColumnDefinition valueCol;
            valueCol.Width(GridLength{ 0.0, GridUnitType::Auto });
            state_->root.ColumnDefinitions().Append(trackCol);
            state_->root.ColumnDefinitions().Append(valueCol);
            state_->root.ColumnSpacing(12.0);
            state_->root.Height(30.0);

            state_->trackHost = Grid();
            state_->trackHost.Height(30.0);
            state_->trackHost.HorizontalAlignment(HorizontalAlignment::Stretch);
            state_->trackHost.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
            state_->trackHost.IsTabStop(true);
            state_->trackHost.UseSystemFocusVisuals(false);
            Grid::SetColumn(state_->trackHost, 0);

            state_->shadowShell = Border();
            state_->shadowShell.Height(kTrackHeight);
            state_->shadowShell.VerticalAlignment(VerticalAlignment::Center);
            state_->shadowShell.IsHitTestVisible(false);

            state_->trackBg = Border();
            state_->trackBg.Height(kTrackHeight);
            state_->trackBg.IsHitTestVisible(false);
            state_->shadowShell.Child(state_->trackBg);
            state_->trackHost.Children().Append(state_->shadowShell);

            state_->trackFill = Border();
            state_->trackFill.Height(kTrackHeight);
            state_->trackFill.CornerRadius(UIThemeWin::ToCornerRadius(kTrackHeight * 0.5));
            state_->trackFill.HorizontalAlignment(HorizontalAlignment::Left);
            state_->trackFill.VerticalAlignment(VerticalAlignment::Center);
            state_->trackFill.IsHitTestVisible(false);
            state_->trackHost.Children().Append(state_->trackFill);

            state_->thumb = Border();
            state_->thumb.Width(kThumbIdleSize);
            state_->thumb.Height(kThumbIdleSize);
            state_->thumb.CornerRadius(UIThemeWin::ToCornerRadius(kThumbIdleSize * 0.5));
            state_->thumb.HorizontalAlignment(HorizontalAlignment::Left);
            state_->thumb.VerticalAlignment(VerticalAlignment::Center);
            state_->thumb.IsHitTestVisible(false);
            state_->trackHost.Children().Append(state_->thumb);

            state_->focusRing = Detail::CreateFocusRing(10.0, snapshot);
            state_->trackHost.Children().Append(state_->focusRing);
            state_->root.Children().Append(state_->trackHost);

            state_->readout = TextBlock();
            state_->readout.MinWidth(44.0);
            state_->readout.TextAlignment(TextAlignment::Right);
            state_->readout.VerticalAlignment(VerticalAlignment::Center);
            LiquidGlass::SetTabularDigits(state_->readout);
            Grid::SetColumn(state_->readout, 1);
            state_->root.Children().Append(state_->readout);

            std::weak_ptr<State> weak = state_;

            state_->trackHost.SizeChanged([weak](auto const&, SizeChangedEventArgs const& args) {
                if (auto s = weak.lock())
                {
                    s->trackWidth = static_cast<double>(args.NewSize().Width);
                    RefreshLayout(*s);
                }
            });

            state_->trackHost.PointerPressed([weak](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double)> beginCb;
                std::function<void(double)> previewCb;
                double val = 0.0;
                bool started = false;
                if (auto s = weak.lock())
                {
                    if (!Detail::IsPrimaryPointerPress(args, s->trackHost)) return;
                    double const x = static_cast<double>(args.GetCurrentPoint(s->trackHost).Position().X);
                    double const candidate = ValueFromX(*s, x);
                    started = s->logic.BeginDrag(candidate, [&](double v) { val = v; });
                    if (started)
                    {
                        s->trackHost.CapturePointer(args.Pointer());
                        beginCb = s->callbacks.onBegin;
                        previewCb = s->callbacks.onPreview;
                        args.Handled(true);
                        RefreshStyle(*s);
                        RefreshLayout(*s);
                    }
                }
                if (started)
                {
                    if (beginCb) beginCb(val);
                    if (previewCb) previewCb(val);
                }
            });

            state_->trackHost.PointerMoved([weak](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double)> previewCb;
                double val = 0.0;
                bool emit = false;
                if (auto s = weak.lock())
                {
                    if (!s->logic.IsDragging()) return;
                    double const x = static_cast<double>(args.GetCurrentPoint(s->trackHost).Position().X);
                    double const candidate = ValueFromX(*s, x);
                    emit = s->logic.UpdateDrag(candidate, [&](double v) {
                        val = v;
                        previewCb = s->callbacks.onPreview;
                    });
                    if (emit) RefreshLayout(*s);
                    args.Handled(true);
                }
                if (emit && previewCb) previewCb(val);
            });

            state_->trackHost.PointerReleased([weak](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double, Base06CommitReason)> commitCb;
                double finalVal = 0.0;
                bool committed = false;
                if (auto s = weak.lock())
                {
                    if (!s->logic.IsDragging()) return;
                    double const x = static_cast<double>(args.GetCurrentPoint(s->trackHost).Position().X);
                    double const candidate = ValueFromX(*s, x);
                    double ignored = 0.0;
                    s->logic.UpdateDrag(candidate, [&](double v) { ignored = v; });
                    (void)ignored;
                    // End drag commit BEFORE releasing capture so synchronous PointerCaptureLost cannot cancel it.
                    committed = s->logic.EndDrag(true, [&](double v) {
                        finalVal = v;
                        commitCb = s->callbacks.onCommit;
                    });
                    s->trackHost.ReleasePointerCapture(args.Pointer());
                    RefreshStyle(*s);
                    RefreshLayout(*s);
                    args.Handled(true);
                }
                if (committed && commitCb) commitCb(finalVal, Base06CommitReason::DragEnd);
            });

            auto endWithoutCommit = [weak](Base06CommitReason reason) {
                std::function<void(Base06CommitReason)> cancelCb;
                bool hadDrag = false;
                if (auto s = weak.lock())
                {
                    if (!s->logic.IsDragging()) return;
                    hadDrag = true;
                    s->logic.EndDrag(false, [](double) {});
                    cancelCb = s->callbacks.onCancel;
                    RefreshStyle(*s);
                    RefreshLayout(*s);
                }
                if (hadDrag && cancelCb) cancelCb(reason);
            };
            state_->trackHost.PointerCanceled([endWithoutCommit](auto const&, auto const&) {
                endWithoutCommit(Base06CommitReason::Cancel);
            });
            state_->trackHost.PointerCaptureLost([endWithoutCommit](auto const&, auto const&) {
                endWithoutCommit(Base06CommitReason::CaptureLost);
            });

            state_->trackHost.PointerWheelChanged([weak](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double, Base06CommitReason)> commitCb;
                double nextVal = 0.0;
                bool committed = false;
                if (auto s = weak.lock())
                {
                    if (!s->logic.IsWheelEnabled() || !s->logic.IsEnabled() || s->logic.IsDragging())
                    {
                        return;
                    }
                    int const rawDelta = args.GetCurrentPoint(s->trackHost).Properties().MouseWheelDelta();
                    if (rawDelta == 0) return;
                    int const accum = s->wheelRemainder + rawDelta;
                    int const detents = accum / 120;
                    s->wheelRemainder = accum % 120;
                    if (detents == 0)
                    {
                        args.Handled(true);
                        return;
                    }
                    bool const shiftHeld = (static_cast<uint32_t>(args.KeyModifiers()) &
                        static_cast<uint32_t>(winrt::Windows::System::VirtualKeyModifiers::Shift)) != 0u;
                    committed = s->logic.HandleWheel(detents, shiftHeld, [&](double v) {
                        nextVal = v;
                        commitCb = s->callbacks.onCommit;
                    });
                    if (committed)
                    {
                        RefreshStyle(*s);
                        RefreshLayout(*s);
                    }
                    args.Handled(true);
                }
                if (committed && commitCb) commitCb(nextVal, Base06CommitReason::Wheel);
            });

            state_->trackHost.KeyDown([weak](auto const&, KeyRoutedEventArgs const& args) {
                std::function<void(double, Base06CommitReason)> commitCb;
                double nextVal = 0.0;
                bool committed = false;
                if (auto s = weak.lock())
                {
                    if (!s->logic.IsEnabled()
                        || s->logic.Availability() != UITheme::RangeAvailability::Available
                        || !s->logic.ConfirmedValue().has_value())
                    {
                        return;
                    }
                    uint32_t const vk = static_cast<uint32_t>(args.Key());
                    double const current = *s->logic.ConfirmedValue();
                    double target = current;
                    bool handled = true;
                    if (vk == VK_LEFT || vk == VK_DOWN)        target = current - s->step;
                    else if (vk == VK_RIGHT || vk == VK_UP)    target = current + s->step;
                    else if (vk == VK_PRIOR)                   target = current + s->step * 5.0;
                    else if (vk == VK_NEXT)                    target = current - s->step * 5.0;
                    else if (vk == VK_HOME)                    target = s->minValue;
                    else if (vk == VK_END)                     target = s->maxValue;
                    else                                       handled = false;

                    if (!handled) return;
                    args.Handled(true);
                    target = (std::max)(s->minValue, (std::min)(s->maxValue, target));
                    if (std::abs(target - current) > 1e-9)
                    {
                        nextVal = target;
                        commitCb = s->callbacks.onCommit;
                        committed = true;
                        // Optimistic pending preview stays synced cleanly when caller confirms.
                        RefreshStyle(*s);
                        RefreshLayout(*s);
                    }
                }
                if (committed && commitCb) commitCb(nextVal, Base06CommitReason::Keyboard);
            });

            state_->trackHost.GotFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->focused = true;
                    RefreshStyle(*s);
                }
            });
            state_->trackHost.LostFocus([weak](auto const&, auto const&) {
                if (auto s = weak.lock())
                {
                    s->focused = false;
                    RefreshStyle(*s);
                }
            });

            RefreshStyle(*state_);
            RefreshLayout(*state_);
        }

        winrt::Microsoft::UI::Xaml::Controls::Grid Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Grid{ nullptr };
        }

        void SetBounds(double minVal, double maxVal, double step = 1.0, std::wstring unit = {})
        {
            if (!state_) return;
            if (!std::isfinite(minVal) || !std::isfinite(maxVal) || minVal > maxVal) return;
            state_->minValue = minVal;
            state_->maxValue = (maxVal > minVal) ? maxVal : (minVal + 1.0);
            state_->step = (std::isfinite(step) && step > 0.0) ? step : 1.0;
            if (!unit.empty()) state_->unit = std::move(unit);
            state_->logic.SetBounds(state_->minValue, state_->maxValue, state_->step);
            RefreshLayout(*state_);
        }

        void SetWheelEnabled(bool enabled)
        {
            if (state_) state_->logic.SetWheelEnabled(enabled);
        }

        void SyncUnsupported()
        {
            if (!state_) return;
            state_->logic.SyncUnsupported();
            if (state_->trackHost) state_->trackHost.ReleasePointerCaptures();
            RefreshStyle(*state_);
            RefreshLayout(*state_);
        }

        void SyncUnknown(bool enabled = true)
        {
            if (!state_) return;
            state_->logic.SyncUnknown(enabled);
            if (!enabled && state_->trackHost) state_->trackHost.ReleasePointerCaptures();
            RefreshStyle(*state_);
            RefreshLayout(*state_);
        }

        void SyncValue(double value, bool enabled = true, bool pending = false, bool failed = false)
        {
            if (!state_) return;
            state_->logic.SyncValue(value, enabled, pending, failed);
            if (!enabled && state_->trackHost) state_->trackHost.ReleasePointerCaptures();
            RefreshStyle(*state_);
            RefreshLayout(*state_);
        }

        void SetCallbacks(Base06Callbacks callbacks)
        {
            if (state_) state_->callbacks = std::move(callbacks);
        }

        void SetAccessibleName(std::wstring const& name)
        {
            if (!state_ || !state_->trackHost) return;
            state_->accessibleName = name;
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                state_->trackHost, winrt::hstring(name));
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot, bool suppressShadows = false)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            state_->suppressShadows = suppressShadows;
            RefreshStyle(*state_);
            RefreshLayout(*state_);
        }

        UITheme::RangeAvailability Availability() const noexcept
        {
            return state_ ? state_->logic.Availability() : UITheme::RangeAvailability::Unknown;
        }

        std::optional<double> DisplayValue() const noexcept
        {
            return state_ ? state_->logic.DisplayValue() : std::nullopt;
        }

    private:
        static constexpr double kTrackHeight = 6.0;
        static constexpr double kThumbIdleSize = 16.0;
        static constexpr double kThumbDragSize = 18.0;

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            UITheme::BaseRangeState logic{};
            double minValue{ 0.0 };
            double maxValue{ 100.0 };
            double step{ 1.0 };
            double trackWidth{ 0.0 };
            int wheelRemainder{ 0 };
            bool suppressShadows{ false };
            bool focused{ false };
            std::wstring unit;
            std::wstring accessibleName;
            Base06Callbacks callbacks{};

            winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Grid trackHost{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border shadowShell{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border trackBg{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border trackFill{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border thumb{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock readout{ nullptr };
        };

        static double ValueFromX(State const& s, double x) noexcept
        {
            double const w = s.trackWidth > 1.0 ? s.trackWidth : (s.trackHost ? s.trackHost.ActualWidth() : 0.0);
            double const thumbSize = s.logic.IsDragging() ? kThumbDragSize : kThumbIdleSize;
            double const usable = (std::max)(1.0, w - thumbSize);
            double const ratio = (std::max)(0.0, (std::min)(1.0, (x - thumbSize * 0.5) / usable));
            double const raw = s.minValue + ratio * (s.maxValue - s.minValue);
            double const snapped = s.minValue + std::round((raw - s.minValue) / s.step) * s.step;
            return (std::max)(s.minValue, (std::min)(s.maxValue, snapped));
        }

        static void RefreshStyle(State const& s)
        {
            if (!s.trackBg || !s.trackFill || !s.thumb || !s.readout) return;
            auto const mask = s.logic.ToStateMask();
            auto const slots = s.snapshot.ResolveComponent("Base-06", mask);
            auto const relief = UIThemeWin::ResolveHybridRelief(s.snapshot, slots, s.suppressShadows, true);
            bool const interactive = s.logic.IsEnabled()
                && s.logic.Availability() != UITheme::RangeAvailability::Unsupported;

            Detail::ApplyReliefShell(s.shadowShell, s.trackBg, relief, kTrackHeight * 0.5, slots.line);
            s.trackFill.Background(UIThemeWin::ToBrush(
                interactive ? slots.indicator : s.snapshot.tokens.Color("color.secondary")));

            s.thumb.Background(UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0xFF, 0xFF, 0xFF, 0xFF)));
            s.thumb.BorderThickness(UIThemeWin::ToThickness(s.snapshot.environment.highContrast ? 1.5 : 1.0));
            s.thumb.BorderBrush(UIThemeWin::ToBrush(
                s.snapshot.environment.highContrast
                    ? UIThemeWin::FocusColor(s.snapshot)
                    : s.snapshot.tokens.Color("color.ink").WithAlpha(0x30)));

            double const scale = Detail::EffectiveScale(s.snapshot);
            UIThemeWin::ApplyFontSpec(s.readout, slots.valueFont, scale);
            s.readout.FontSize((std::max)(12.0, s.snapshot.tokens.typeBody.size * scale));
            s.readout.Foreground(UIThemeWin::ToBrush(
                interactive ? slots.text : s.snapshot.tokens.Color("color.secondary")));

            s.trackHost.IsTabStop(interactive);
            s.root.Opacity(interactive ? 1.0 : 0.48);
            Detail::UpdateFocusRing(s.focusRing, s.focused && interactive, 10.0, s.snapshot);
        }

        static void RefreshLayout(State const& s)
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!s.trackFill || !s.thumb || !s.readout) return;

            auto const avail = s.logic.Availability();
            auto const dispVal = s.logic.DisplayValue();

            // Strictly distinguish Unsupported / Unknown / Available(0.0).
            if (avail == UITheme::RangeAvailability::Unsupported)
            {
                s.trackFill.Visibility(Visibility::Collapsed);
                s.thumb.Visibility(Visibility::Collapsed);
                s.readout.Text(L"\u2014");
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                    s.trackHost, L"不支持调节");
                return;
            }
            if (avail == UITheme::RangeAvailability::Unknown || !dispVal.has_value())
            {
                s.trackFill.Visibility(Visibility::Collapsed);
                s.thumb.Visibility(Visibility::Collapsed);
                s.readout.Text(L"\u2014");
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                    s.trackHost, L"当前数值未知");
                return;
            }

            std::wstring const valueText = Detail::FormatNumber(*dispVal, 1) + s.unit;
            s.readout.Text(winrt::hstring(valueText));
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                s.trackHost, winrt::hstring(valueText));

            s.trackFill.Visibility(Visibility::Visible);
            s.thumb.Visibility(Visibility::Visible);

            double const thumbSize = s.logic.IsDragging() ? kThumbDragSize : kThumbIdleSize;
            s.thumb.Width(thumbSize);
            s.thumb.Height(thumbSize);
            s.thumb.CornerRadius(UIThemeWin::ToCornerRadius(thumbSize * 0.5));

            double const width = s.trackWidth > 1.0 ? s.trackWidth : (s.trackHost ? s.trackHost.ActualWidth() : 0.0);
            if (width <= 1.0) return;

            double const span = s.maxValue - s.minValue;
            double const fraction = (span > 0.0)
                ? (std::max)(0.0, (std::min)(1.0, (*dispVal - s.minValue) / span))
                : 0.0;
            double const usable = (std::max)(0.0, width - thumbSize);
            double const thumbLeft = usable * fraction;
            double const fillWidth = (std::max)(kTrackHeight, (std::min)(width, thumbLeft + thumbSize * 0.5));

            s.trackFill.Width(fillWidth);
            s.thumb.Margin(UIThemeWin::ToThickness(thumbLeft, 0.0, 0.0, 0.0));
        }

        std::shared_ptr<State> state_;
    };

    // =========================================================================
    // Base-07 · Edit Field (TextBox / PasswordBox with IME & inline error)
    // =========================================================================

    struct Base07EditFieldOptions
    {
        std::wstring label;
        std::wstring initialText;
        std::wstring placeholder;
        std::wstring helperText;
        std::wstring errorText;
        bool isPassword{ false };
        bool required{ false };
        bool monospace{ false };
        bool enabled{ true };
        std::wstring accessibleName;
        std::function<void(std::wstring const&)> onTextChanged;
        std::function<void(std::wstring const&)> onCommit;
        std::function<void()> onCancel;
    };

    struct Base07EditField
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        std::wstring Text() const
        {
            if (!state_) return {};
            if (state_->isPassword && state_->passwordBox)
            {
                return std::wstring(state_->passwordBox.Password().c_str());
            }
            if (!state_->isPassword && state_->textBox)
            {
                return std::wstring(state_->textBox.Text().c_str());
            }
            return {};
        }

        // Programmatic text update: suppresses onTextChanged callback.
        void SetText(std::wstring const& text)
        {
            if (!state_) return;
            Detail::SuppressGuard guard(state_->suppressCallback_);
            state_->lastConfirmedText = text;
            if (state_->isPassword && state_->passwordBox)
            {
                state_->passwordBox.Password(winrt::hstring(text));
            }
            else if (state_->textBox)
            {
                state_->textBox.Text(winrt::hstring(text));
            }
        }

        void SetError(std::wstring const& errorText)
        {
            if (!state_) return;
            state_->errorText = errorText;
            Refresh();
        }

        void SetEnabled(bool enabled)
        {
            if (!state_) return;
            state_->enabled = enabled;
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            Refresh();
        }

    private:
        friend Base07EditField CreateBase07EditField(
            UITheme::ThemeSnapshot const& snapshot,
            Base07EditFieldOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            bool isPassword{ false };
            bool monospace{ false };
            bool enabled{ true };
            bool suppressCallback_{ false };
            std::wstring helperText;
            std::wstring errorText;
            std::wstring lastConfirmedText;
            std::function<void(std::wstring const&)> onTextChanged;
            std::function<void(std::wstring const&)> onCommit;
            std::function<void()> onCancel;

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBox textBox{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::PasswordBox passwordBox{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock helperBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel errorRow{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon errorIcon{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock errorBlock{ nullptr };
        };

        void Refresh() const
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!state_ || !state_->root) return;

            bool const hasError = !state_->errorText.empty();
            UITheme::StateMask mask = 0;
            if (hasError)         mask = UITheme::AddState(mask, UITheme::ControlState::Error);
            if (!state_->enabled) mask = UITheme::AddState(mask, UITheme::ControlState::Disabled);

            auto const slots = state_->snapshot.ResolveComponent("Base-07", mask);
            double const scale = Detail::EffectiveScale(state_->snapshot);
            double const radius = (std::min)(12.0, state_->snapshot.tokens.radiusWell + 2.0);

            UIThemeWin::ApplyFontSpec(state_->labelBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->labelBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));

            if (state_->isPassword && state_->passwordBox)
            {
                state_->passwordBox.CornerRadius(UIThemeWin::ToCornerRadius(radius));
                state_->passwordBox.IsEnabled(state_->enabled);
                Detail::StyleMonochromeTextResources(state_->passwordBox, state_->snapshot, slots, hasError);
            }
            else if (state_->textBox)
            {
                state_->textBox.CornerRadius(UIThemeWin::ToCornerRadius(radius));
                state_->textBox.IsEnabled(state_->enabled);
                state_->textBox.FontFamily(UIThemeWin::ToFontFamily(
                    state_->monospace ? UITheme::FontFamily::Mono : slots.labelFont.family));
                Detail::StyleMonochromeTextResources(state_->textBox, state_->snapshot, slots, hasError);
            }

            UIThemeWin::ApplyFontSpec(state_->helperBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->helperBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));
            state_->helperBlock.Visibility((!hasError && !state_->helperText.empty())
                ? Visibility::Visible : Visibility::Collapsed);

            state_->errorIcon.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.errorText")));
            UIThemeWin::ApplyFontSpec(state_->errorBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->errorBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.errorText")));
            state_->errorBlock.Text(winrt::hstring(state_->errorText));
            state_->errorRow.Visibility(hasError ? Visibility::Visible : Visibility::Collapsed);
        }

        std::shared_ptr<State> state_;
    };

    inline Base07EditField CreateBase07EditField(
        UITheme::ThemeSnapshot const& snapshot,
        Base07EditFieldOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base07EditField::State>();
        st->snapshot = snapshot;
        st->isPassword = options.isPassword;
        st->monospace = options.monospace;
        st->enabled = options.enabled;
        st->helperText = options.helperText;
        st->errorText = options.errorText;
        st->lastConfirmedText = options.initialText;
        st->onTextChanged = std::move(options.onTextChanged);
        st->onCommit = std::move(options.onCommit);
        st->onCancel = std::move(options.onCancel);

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);
        st->root.Spacing(6.0);

        st->labelBlock = TextBlock();
        std::wstring labelText = options.label;
        if (options.required && !labelText.empty())
        {
            labelText += L" *";
        }
        st->labelBlock.Text(winrt::hstring(labelText));
        st->labelBlock.Visibility(labelText.empty() ? Visibility::Collapsed : Visibility::Visible);
        st->root.Children().Append(st->labelBlock);

        std::wstring const a11yName = options.accessibleName.empty() ? options.label : options.accessibleName;
        std::weak_ptr<Base07EditField::State> weak = st;

        if (options.isPassword)
        {
            st->passwordBox = PasswordBox();
            st->passwordBox.Padding(UIThemeWin::ToThickness(11.0, 7.0, 11.0, 7.0));
            st->passwordBox.PlaceholderText(winrt::hstring(options.placeholder));
            st->passwordBox.Password(winrt::hstring(options.initialText));
            if (!a11yName.empty())
            {
                Automation::AutomationProperties::SetName(st->passwordBox, winrt::hstring(a11yName));
            }
            st->passwordBox.PasswordChanged([weak](auto const&, auto const&) {
                std::function<void(std::wstring const&)> cb;
                std::wstring value;
                if (auto s = weak.lock())
                {
                    if (s->suppressCallback_) return;
                    value = std::wstring(s->passwordBox.Password().c_str());
                    cb = s->onTextChanged;
                }
                if (cb) cb(value);
            });
            st->passwordBox.KeyDown([weak](auto const&, KeyRoutedEventArgs const& args) {
                uint32_t const vk = static_cast<uint32_t>(args.Key());
                if (vk == VK_RETURN)
                {
                    std::function<void(std::wstring const&)> cb;
                    std::wstring value;
                    if (auto s = weak.lock())
                    {
                        value = std::wstring(s->passwordBox.Password().c_str());
                        s->lastConfirmedText = value;
                        cb = s->onCommit;
                    }
                    args.Handled(true);
                    if (cb) cb(value);
                }
                else if (vk == VK_ESCAPE)
                {
                    std::function<void()> cb;
                    if (auto s = weak.lock())
                    {
                        Detail::SuppressGuard guard(s->suppressCallback_);
                        s->passwordBox.Password(winrt::hstring(s->lastConfirmedText));
                        cb = s->onCancel;
                    }
                    args.Handled(true);
                    if (cb) cb();
                }
            });
            st->root.Children().Append(st->passwordBox);
        }
        else
        {
            st->textBox = TextBox();
            st->textBox.Padding(UIThemeWin::ToThickness(11.0, 7.0, 11.0, 7.0));
            st->textBox.PlaceholderText(winrt::hstring(options.placeholder));
            st->textBox.Text(winrt::hstring(options.initialText));
            if (!a11yName.empty())
            {
                Automation::AutomationProperties::SetName(st->textBox, winrt::hstring(a11yName));
            }
            st->textBox.TextChanged([weak](auto const&, auto const&) {
                std::function<void(std::wstring const&)> cb;
                std::wstring value;
                if (auto s = weak.lock())
                {
                    if (s->suppressCallback_) return;
                    value = std::wstring(s->textBox.Text().c_str());
                    cb = s->onTextChanged;
                }
                if (cb) cb(value);
            });
            st->textBox.KeyDown([weak](auto const&, KeyRoutedEventArgs const& args) {
                uint32_t const vk = static_cast<uint32_t>(args.Key());
                if (vk == VK_RETURN)
                {
                    std::function<void(std::wstring const&)> cb;
                    std::wstring value;
                    if (auto s = weak.lock())
                    {
                        value = std::wstring(s->textBox.Text().c_str());
                        s->lastConfirmedText = value;
                        cb = s->onCommit;
                    }
                    args.Handled(true);
                    if (cb) cb(value);
                }
                else if (vk == VK_ESCAPE)
                {
                    std::function<void()> cb;
                    if (auto s = weak.lock())
                    {
                        Detail::SuppressGuard guard(s->suppressCallback_);
                        s->textBox.Text(winrt::hstring(s->lastConfirmedText));
                        cb = s->onCancel;
                    }
                    args.Handled(true);
                    if (cb) cb();
                }
            });
            st->root.Children().Append(st->textBox);
        }

        st->helperBlock = TextBlock();
        st->helperBlock.Text(winrt::hstring(options.helperText));
        st->helperBlock.TextWrapping(TextWrapping::Wrap);
        st->root.Children().Append(st->helperBlock);

        st->errorRow = StackPanel();
        st->errorRow.Orientation(Orientation::Horizontal);
        st->errorRow.Spacing(5.0);
        st->errorRow.VerticalAlignment(VerticalAlignment::Center);

        st->errorIcon = FontIcon();
        st->errorIcon.FontFamily(LiquidGlass::IconFontFamily());
        st->errorIcon.Glyph(L"\uE783");
        st->errorIcon.FontSize(12.0);
        st->errorIcon.VerticalAlignment(VerticalAlignment::Center);
        st->errorRow.Children().Append(st->errorIcon);

        st->errorBlock = TextBlock();
        st->errorBlock.TextWrapping(TextWrapping::Wrap);
        st->errorBlock.VerticalAlignment(VerticalAlignment::Center);
        st->errorRow.Children().Append(st->errorBlock);
        st->root.Children().Append(st->errorRow);

        Base07EditField field;
        field.state_ = st;
        field.Refresh();
        return field;
    }

    // =========================================================================
    // Base-08 · Shortcut Recorder (keycaps, conflict banner, clear/restore,
    //           single Esc cancels recording without blocking emergency policy)
    // =========================================================================

    struct Base08ShortcutOptions
    {
        std::wstring label;
        std::wstring currentShortcut;
        std::wstring defaultShortcut;
        std::wstring conflictText;
        bool clearable{ true };
        bool enabled{ true };
        std::wstring accessibleName;
        std::function<void(uint32_t vk, uint32_t mods)> onShortcutCaptured;
        std::function<void()> onCleared;
        std::function<void()> onRestored;
        std::function<void(bool recording)> onRecordingChanged;
    };

    struct Base08ShortcutRecorder
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        void SetShortcut(std::wstring const& shortcutText)
        {
            if (!state_) return;
            state_->currentShortcut = shortcutText;
            state_->recording = false;
            Refresh();
        }

        void SetConflict(std::wstring const& conflictText)
        {
            if (!state_) return;
            state_->conflictText = conflictText;
            Refresh();
        }

        void CancelRecording()
        {
            if (!state_ || !state_->recording) return;
            state_->recording = false;
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            if (state_->clearBtn) state_->clearBtn->ApplySnapshot(snapshot);
            if (state_->restoreBtn) state_->restoreBtn->ApplySnapshot(snapshot);
            Refresh();
        }

    private:
        friend Base08ShortcutRecorder CreateBase08ShortcutRecorder(
            UITheme::ThemeSnapshot const& snapshot,
            Base08ShortcutOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            std::wstring label;
            std::wstring currentShortcut;
            std::wstring defaultShortcut;
            std::wstring conflictText;
            bool clearable{ true };
            bool enabled{ true };
            bool recording{ false };
            bool focused{ false };
            std::function<void(uint32_t, uint32_t)> onShortcutCaptured;
            std::function<void()> onCleared;
            std::function<void()> onRestored;
            std::function<void(bool)> onRecordingChanged;

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border recorderPill{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border focusRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel keycapRow{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel conflictRow{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon conflictIcon{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock conflictBlock{ nullptr };
            std::unique_ptr<Base02Button> clearBtn;
            std::unique_ptr<Base02Button> restoreBtn;
        };

        void Refresh() const
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            if (!state_ || !state_->recorderPill || !state_->keycapRow) return;

            bool const hasConflict = !state_->conflictText.empty();
            UITheme::StateMask mask = 0;
            if (state_->recording) mask = UITheme::AddState(mask, UITheme::ControlState::Selected);
            if (hasConflict)       mask = UITheme::AddState(mask, UITheme::ControlState::Error);
            if (!state_->enabled)  mask = UITheme::AddState(mask, UITheme::ControlState::Disabled);

            auto const slots = state_->snapshot.ResolveComponent("Base-08", mask);
            double const scale = Detail::EffectiveScale(state_->snapshot);

            UIThemeWin::ApplyFontSpec(state_->labelBlock, slots.labelFont, scale);
            state_->labelBlock.Foreground(UIThemeWin::ToBrush(slots.text));

            UITheme::ColorValue const pillBg = state_->recording
                ? state_->snapshot.tokens.Color("color.hover")
                : state_->snapshot.tokens.Color("color.tile");
            UITheme::ColorValue const pillBorder = hasConflict
                ? state_->snapshot.tokens.Color("color.error")
                : (state_->recording
                    ? UIThemeWin::FocusColor(state_->snapshot)
                    : slots.line);

            state_->recorderPill.Background(UIThemeWin::ToBrush(pillBg));
            state_->recorderPill.BorderBrush(UIThemeWin::ToBrush(pillBorder));
            state_->recorderPill.BorderThickness(UIThemeWin::ToThickness(state_->recording || hasConflict ? 1.5 : 1.0));
            state_->recorderPill.CornerRadius(UIThemeWin::ToCornerRadius(14.0));
            state_->recorderPill.Opacity(state_->enabled ? 1.0 : 0.45);
            state_->recorderPill.IsTabStop(state_->enabled);

            state_->keycapRow.Children().Clear();
            if (state_->recording)
            {
                TextBlock hint;
                hint.Text(L"请按下组合键\u2026（Esc 取消）");
                UIThemeWin::ApplyFontSpec(hint, state_->snapshot.tokens.typeCaption, scale);
                hint.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.ink")));
                hint.VerticalAlignment(VerticalAlignment::Center);
                state_->keycapRow.Children().Append(hint);
            }
            else
            {
                auto const tokens = Detail::SplitShortcutTokens(state_->currentShortcut);
                if (tokens.empty())
                {
                    TextBlock emptyHint;
                    emptyHint.Text(L"点击录制");
                    UIThemeWin::ApplyFontSpec(emptyHint, state_->snapshot.tokens.typeCaption, scale);
                    emptyHint.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));
                    emptyHint.VerticalAlignment(VerticalAlignment::Center);
                    state_->keycapRow.Children().Append(emptyHint);
                }
                else
                {
                    for (size_t i = 0; i < tokens.size(); ++i)
                    {
                        if (i > 0)
                        {
                            TextBlock sep;
                            sep.Text(L"+");
                            UIThemeWin::ApplyFontSpec(sep, state_->snapshot.tokens.typeCaption, scale);
                            sep.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));
                            sep.VerticalAlignment(VerticalAlignment::Center);
                            state_->keycapRow.Children().Append(sep);
                        }
                        Border cap;
                        cap.Background(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.surface")));
                        cap.BorderBrush(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.line")));
                        cap.BorderThickness(UIThemeWin::ToThickness(1.0));
                        cap.CornerRadius(UIThemeWin::ToCornerRadius(6.0));
                        cap.Padding(UIThemeWin::ToThickness(6.0, 2.0, 6.0, 2.0));

                        TextBlock capText;
                        capText.Text(winrt::hstring(tokens[i]));
                        capText.FontFamily(UIThemeWin::ToFontFamily(UITheme::FontFamily::Mono));
                        capText.FontSize((std::max)(12.0, 12.0 * scale));
                        capText.FontWeight(UIThemeWin::ToFontWeight(600));
                        capText.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.ink")));
                        cap.Child(capText);
                        state_->keycapRow.Children().Append(cap);
                    }
                }
            }

            state_->conflictIcon.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.errorText")));
            UIThemeWin::ApplyFontSpec(state_->conflictBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->conflictBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.errorText")));
            state_->conflictBlock.Text(winrt::hstring(state_->conflictText));
            state_->conflictRow.Visibility(hasConflict ? Visibility::Visible : Visibility::Collapsed);

            Detail::UpdateFocusRing(state_->focusRing, state_->focused, 14.0, state_->snapshot);
        }

        std::shared_ptr<State> state_;
    };

    inline Base08ShortcutRecorder CreateBase08ShortcutRecorder(
        UITheme::ThemeSnapshot const& snapshot,
        Base08ShortcutOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base08ShortcutRecorder::State>();
        st->snapshot = snapshot;
        st->label = options.label;
        st->currentShortcut = options.currentShortcut;
        st->defaultShortcut = options.defaultShortcut;
        st->conflictText = options.conflictText;
        st->clearable = options.clearable;
        st->enabled = options.enabled;
        st->onShortcutCaptured = std::move(options.onShortcutCaptured);
        st->onCleared = std::move(options.onCleared);
        st->onRestored = std::move(options.onRestored);
        st->onRecordingChanged = std::move(options.onRecordingChanged);

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);
        st->root.Spacing(6.0);

        Grid mainRow;
        ColumnDefinition labelCol;
        labelCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition recCol;
        recCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition actCol;
        actCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        mainRow.ColumnDefinitions().Append(labelCol);
        mainRow.ColumnDefinitions().Append(recCol);
        mainRow.ColumnDefinitions().Append(actCol);
        mainRow.ColumnSpacing(8.0);

        st->labelBlock = TextBlock();
        st->labelBlock.Text(winrt::hstring(options.label));
        st->labelBlock.VerticalAlignment(VerticalAlignment::Center);
        st->labelBlock.TextWrapping(TextWrapping::Wrap);
        Grid::SetColumn(st->labelBlock, 0);
        mainRow.Children().Append(st->labelBlock);

        Grid recHost;
        Grid::SetColumn(recHost, 1);

        st->recorderPill = Border();
        st->recorderPill.MinWidth(132.0);
        st->recorderPill.MinHeight(32.0);
        st->recorderPill.Padding(UIThemeWin::ToThickness(10.0, 4.0, 10.0, 4.0));
        st->recorderPill.UseSystemFocusVisuals(false);

        st->keycapRow = StackPanel();
        st->keycapRow.Orientation(Orientation::Horizontal);
        st->keycapRow.Spacing(4.0);
        st->keycapRow.HorizontalAlignment(HorizontalAlignment::Center);
        st->keycapRow.VerticalAlignment(VerticalAlignment::Center);
        st->keycapRow.IsHitTestVisible(false);
        st->recorderPill.Child(st->keycapRow);

        st->focusRing = Detail::CreateFocusRing(14.0, snapshot);
        recHost.Children().Append(st->recorderPill);
        recHost.Children().Append(st->focusRing);
        mainRow.Children().Append(recHost);

        StackPanel actionRow;
        actionRow.Orientation(Orientation::Horizontal);
        actionRow.Spacing(6.0);
        actionRow.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(actionRow, 2);

        std::weak_ptr<Base08ShortcutRecorder::State> weak = st;

        if (options.clearable)
        {
            Base02ButtonOptions clrOpts{};
            clrOpts.label = L"清除";
            clrOpts.variant = Base02Variant::Outlined;
            clrOpts.enabled = options.enabled;
            clrOpts.minHeight = 30.0;
            clrOpts.accessibleName = options.label + L" 清除快捷键";
            clrOpts.onClick = [weak]() {
                std::function<void()> cb;
                if (auto s = weak.lock())
                {
                    s->recording = false;
                    cb = s->onCleared;
                    Base08ShortcutRecorder tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
                if (cb) cb();
            };
            st->clearBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(clrOpts)));
            actionRow.Children().Append(st->clearBtn->Root());
        }

        if (!options.defaultShortcut.empty())
        {
            Base02ButtonOptions rstOpts{};
            rstOpts.label = L"还原";
            rstOpts.variant = Base02Variant::Outlined;
            rstOpts.enabled = options.enabled;
            rstOpts.minHeight = 30.0;
            rstOpts.accessibleName = options.label + L" 还原默认快捷键";
            rstOpts.onClick = [weak]() {
                std::function<void()> cb;
                if (auto s = weak.lock())
                {
                    s->recording = false;
                    cb = s->onRestored;
                    Base08ShortcutRecorder tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
                if (cb) cb();
            };
            st->restoreBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(rstOpts)));
            actionRow.Children().Append(st->restoreBtn->Root());
        }

        if (actionRow.Children().Size() > 0)
        {
            mainRow.Children().Append(actionRow);
        }
        st->root.Children().Append(mainRow);

        st->conflictRow = StackPanel();
        st->conflictRow.Orientation(Orientation::Horizontal);
        st->conflictRow.Spacing(5.0);
        st->conflictRow.VerticalAlignment(VerticalAlignment::Center);

        st->conflictIcon = FontIcon();
        st->conflictIcon.FontFamily(LiquidGlass::IconFontFamily());
        st->conflictIcon.Glyph(L"\uE783");
        st->conflictIcon.FontSize(12.0);
        st->conflictRow.Children().Append(st->conflictIcon);

        st->conflictBlock = TextBlock();
        st->conflictBlock.TextWrapping(TextWrapping::Wrap);
        st->conflictRow.Children().Append(st->conflictBlock);
        st->root.Children().Append(st->conflictRow);

        std::wstring const a11y = options.accessibleName.empty() ? (options.label + L" 快捷键录制") : options.accessibleName;
        Automation::AutomationProperties::SetName(st->recorderPill, winrt::hstring(a11y));

        auto setRecording = [weak](bool rec) {
            std::function<void(bool)> cb;
            bool changed = false;
            if (auto s = weak.lock())
            {
                if (!s->enabled && rec) return;
                if (s->recording != rec)
                {
                    s->recording = rec;
                    changed = true;
                    cb = s->onRecordingChanged;
                    Base08ShortcutRecorder tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            }
            if (changed && cb) cb(rec);
        };

        st->recorderPill.PointerReleased([weak, setRecording](auto const&, PointerRoutedEventArgs const& args) {
            bool toggle = false;
            bool nextRec = false;
            if (auto s = weak.lock())
            {
                if (s->enabled && Detail::IsPointerInside(args, s->recorderPill))
                {
                    toggle = true;
                    nextRec = !s->recording;
                    s->recorderPill.Focus(FocusState::Programmatic);
                    args.Handled(true);
                }
            }
            if (toggle) setRecording(nextRec);
        });
        st->recorderPill.GotFocus([weak](auto const&, auto const&) {
            if (auto s = weak.lock())
            {
                s->focused = true;
                Base08ShortcutRecorder tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
        });
        st->recorderPill.LostFocus([weak, setRecording](auto const&, auto const&) {
            bool wasRecording = false;
            if (auto s = weak.lock())
            {
                s->focused = false;
                wasRecording = s->recording;
                Base08ShortcutRecorder tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
            if (wasRecording) setRecording(false);
        });
        st->recorderPill.KeyDown([weak, setRecording](auto const&, KeyRoutedEventArgs const& args) {
            uint32_t vk = static_cast<uint32_t>(args.Key());
            if (vk == 0 || vk == 0xE5u || vk == VK_MENU)
            {
                uint32_t const orig = static_cast<uint32_t>(args.OriginalKey());
                if (orig != 0) vk = orig;
            }

            bool recording = false;
            if (auto s = weak.lock()) recording = s->recording;

            if (!recording)
            {
                if (vk == VK_RETURN || vk == VK_SPACE)
                {
                    args.Handled(true);
                    setRecording(true);
                }
                return;
            }

            // Single Esc cancels recording cleanly (never swallows 3-Esc emergency reclaim).
            if (vk == VK_ESCAPE)
            {
                args.Handled(true);
                setRecording(false);
                return;
            }

            if (Detail::IsModifierVk(vk))
            {
                args.Handled(true);
                return;
            }

            uint32_t const mods = Detail::ReadModifierMask();
            std::function<void(uint32_t, uint32_t)> captureCb;
            std::function<void(bool)> recCb;
            if (auto s = weak.lock())
            {
                s->recording = false;
                captureCb = s->onShortcutCaptured;
                recCb = s->onRecordingChanged;
                Base08ShortcutRecorder tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
            args.Handled(true);
            if (recCb) recCb(false);
            if (captureCb) captureCb(vk, mods);
        });

        Base08ShortcutRecorder recorder;
        recorder.state_ = st;
        recorder.Refresh();
        return recorder;
    }

    // =========================================================================
    // Base-09 · Status & Numeric Readout (read-only, tabular numerals)
    // =========================================================================

    enum class Base09Credibility : uint8_t
    {
        Normal = 0,
        Unknown,
        Stale,
        Error
    };

    struct Base09ReadoutOptions
    {
        std::wstring label;
        std::wstring value;
        std::wstring unit;
        std::wstring reason;
        Base09Credibility credibility{ Base09Credibility::Normal };
        UITheme::SemanticTone tone{ UITheme::SemanticTone::Neutral };
        std::wstring accessibleName;
        bool compact{ false };
    };

    struct Base09StatusReadout
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        void Update(
            std::wstring const& value,
            std::wstring const& unit,
            Base09Credibility credibility,
            std::wstring const& reason = {},
            UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral)
        {
            if (!state_) return;
            state_->value = value;
            state_->unit = unit;
            state_->credibility = credibility;
            state_->reason = reason;
            state_->tone = tone;
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            Refresh();
        }

    private:
        friend Base09StatusReadout CreateBase09StatusReadout(
            UITheme::ThemeSnapshot const& snapshot,
            Base09ReadoutOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            std::wstring label;
            std::wstring value;
            std::wstring unit;
            std::wstring reason;
            std::wstring accessiblePrefix;
            std::wstring lastA11yText;
            bool compact{ false };
            Base09Credibility credibility{ Base09Credibility::Normal };
            UITheme::SemanticTone tone{ UITheme::SemanticTone::Neutral };

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            Detail::XamlEllipse dot{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock valueBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock unitBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock statusTag{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock reasonBlock{ nullptr };
        };

        void Refresh() const
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!state_ || !state_->root) return;

            UITheme::StateMask mask = 0;
            UITheme::SemanticTone effectiveTone = state_->tone;
            std::wstring displayValue = state_->value;
            std::wstring displayTag;

            switch (state_->credibility)
            {
            case Base09Credibility::Normal:
                break;
            case Base09Credibility::Unknown:
                displayValue = L"\u2014";
                effectiveTone = UITheme::SemanticTone::Neutral;
                displayTag = L"未知";
                break;
            case Base09Credibility::Stale:
                mask = UITheme::AddState(mask, UITheme::ControlState::Warning);
                effectiveTone = UITheme::SemanticTone::Warning;
                displayTag = L"已过期";
                break;
            case Base09Credibility::Error:
                mask = UITheme::AddState(mask, UITheme::ControlState::Error);
                effectiveTone = UITheme::SemanticTone::Error;
                displayTag = L"异常";
                break;
            }

            auto const slots = state_->snapshot.ResolveComponent("Base-09", mask);
            auto const toneColors = UIThemeWin::ToneColors(state_->snapshot, effectiveTone);
            double const scale = Detail::EffectiveScale(state_->snapshot);

            state_->dot.Fill(UIThemeWin::ToBrush(toneColors.dotColor));
            UIThemeWin::ApplyFontSpec(state_->labelBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->labelBlock.Foreground(UIThemeWin::ToBrush(slots.detail));

            UIThemeWin::ApplyFontSpec(state_->valueBlock, slots.valueFont, scale);
            if (state_->compact)
            {
                state_->valueBlock.FontSize(13.0 * scale);
                state_->valueBlock.FontWeight(UIThemeWin::ToFontWeight(600));
            }
            LiquidGlass::SetTabularDigits(state_->valueBlock);
            state_->valueBlock.Foreground(UIThemeWin::ToBrush(
                state_->credibility == Base09Credibility::Unknown ? slots.detail : toneColors.textColor));
            state_->valueBlock.Text(winrt::hstring(displayValue));

            UIThemeWin::ApplyFontSpec(state_->unitBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->unitBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
            state_->unitBlock.Text(winrt::hstring(state_->unit));
            state_->unitBlock.Visibility(
                (state_->credibility == Base09Credibility::Unknown || state_->unit.empty())
                    ? Visibility::Collapsed : Visibility::Visible);

            UIThemeWin::ApplyFontSpec(state_->statusTag, state_->snapshot.tokens.typeCaption, scale);
            state_->statusTag.Foreground(UIThemeWin::ToBrush(toneColors.textColor));
            state_->statusTag.Text(winrt::hstring(displayTag));
            state_->statusTag.Visibility(displayTag.empty() ? Visibility::Collapsed : Visibility::Visible);

            UIThemeWin::ApplyFontSpec(state_->reasonBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->reasonBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
            state_->reasonBlock.Text(winrt::hstring(state_->reason));
            state_->reasonBlock.Visibility(state_->reason.empty() ? Visibility::Collapsed : Visibility::Visible);

            // Avoid spamming screen readers on identical high-frequency updates.
            std::wstring a11y = state_->accessiblePrefix + L" " + displayValue;
            if (state_->credibility != Base09Credibility::Unknown && !state_->unit.empty())
            {
                a11y += L" " + state_->unit;
            }
            if (!displayTag.empty()) a11y += L"，" + displayTag;
            if (!state_->reason.empty()) a11y += L"，" + state_->reason;
            if (a11y != state_->lastA11yText)
            {
                state_->lastA11yText = a11y;
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    state_->root, winrt::hstring(a11y));
            }
        }

        std::shared_ptr<State> state_;
    };

    inline Base09StatusReadout CreateBase09StatusReadout(
        UITheme::ThemeSnapshot const& snapshot,
        Base09ReadoutOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        auto st = std::make_shared<Base09StatusReadout::State>();
        st->snapshot = snapshot;
        st->label = options.label;
        st->value = options.value;
        st->unit = options.unit;
        st->reason = options.reason;
        st->credibility = options.credibility;
        st->compact = options.compact;
        st->tone = options.tone;
        st->accessiblePrefix = options.accessibleName.empty() ? options.label : options.accessibleName;

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);
        st->root.Spacing(3.0);

        StackPanel headerRow;
        headerRow.Orientation(Orientation::Horizontal);
        headerRow.Spacing(6.0);
        headerRow.VerticalAlignment(VerticalAlignment::Center);

        st->dot = Detail::XamlEllipse();
        st->dot.Width(6.0);
        st->dot.Height(6.0);
        st->dot.VerticalAlignment(VerticalAlignment::Center);
        headerRow.Children().Append(st->dot);

        st->labelBlock = TextBlock();
        st->labelBlock.Text(winrt::hstring(options.label));
        st->labelBlock.VerticalAlignment(VerticalAlignment::Center);
        headerRow.Children().Append(st->labelBlock);

        st->statusTag = TextBlock();
        st->statusTag.VerticalAlignment(VerticalAlignment::Center);
        headerRow.Children().Append(st->statusTag);
        Grid valueRow;
        ColumnDefinition numberCol, unitCol;
        numberCol.Width(GridLength{1.0, GridUnitType::Star});
        unitCol.Width(GridLength{1.0, GridUnitType::Auto});
        valueRow.ColumnDefinitions().Append(numberCol);
        valueRow.ColumnDefinitions().Append(unitCol);
        valueRow.ColumnSpacing(3.0);
        valueRow.HorizontalAlignment(HorizontalAlignment::Left);
        valueRow.VerticalAlignment(VerticalAlignment::Bottom);

        st->valueBlock = TextBlock();
        st->valueBlock.TextWrapping(TextWrapping::Wrap);
        LiquidGlass::SetTabularDigits(st->valueBlock);
        st->valueBlock.VerticalAlignment(VerticalAlignment::Bottom);
        valueRow.Children().Append(st->valueBlock);

        st->unitBlock = TextBlock();
        st->unitBlock.Margin(UIThemeWin::ToThickness(0.0, 0.0, 0.0, 3.0));
        st->unitBlock.VerticalAlignment(VerticalAlignment::Bottom);
        Grid::SetColumn(st->unitBlock, 1);
        valueRow.Children().Append(st->unitBlock);
        if (options.compact)
        {
            Grid line;
            ColumnDefinition labelCol, valueCol;
            labelCol.Width(GridLength{1.0, GridUnitType::Auto});
            valueCol.Width(GridLength{1.0, GridUnitType::Star});
            line.ColumnDefinitions().Append(labelCol);
            line.ColumnDefinitions().Append(valueCol);
            line.ColumnSpacing(8.0);
            line.Children().Append(headerRow);
            Grid::SetColumn(valueRow, 1);
            valueRow.HorizontalAlignment(HorizontalAlignment::Right);
            line.Children().Append(valueRow);
            st->root.Children().Append(line);
        }
        else
        {
            st->root.Children().Append(headerRow);
            st->root.Children().Append(valueRow);
        }

        st->reasonBlock = TextBlock();
        st->reasonBlock.TextWrapping(TextWrapping::Wrap);
        st->root.Children().Append(st->reasonBlock);

        Base09StatusReadout readout;
        readout.state_ = st;
        readout.Refresh();
        return readout;
    }

    // =========================================================================
    // Base-10 · Inline Notice & Empty State (never steals focus)
    // =========================================================================

    enum class Base10NoticeKind : uint8_t
    {
        Loading = 0,
        Empty,
        Offline,
        Recoverable,
        Restricted
    };

    struct Base10NoticeOptions
    {
        Base10NoticeKind kind{ Base10NoticeKind::Empty };
        std::wstring title;
        std::wstring reason;
        std::wstring actionLabel;
        std::wstring accessibleName;
        std::function<void()> onAction;
    };

    struct Base10InlineNotice
    {
        winrt::Microsoft::UI::Xaml::Controls::Border Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::Border{ nullptr };
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            if (state_->actionBtn) state_->actionBtn->ApplySnapshot(snapshot);
            Refresh();
        }

    private:
        friend Base10InlineNotice CreateBase10InlineNotice(
            UITheme::ThemeSnapshot const& snapshot,
            Base10NoticeOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            Base10NoticeKind kind{ Base10NoticeKind::Empty };
            winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::ProgressRing loadingRing{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::FontIcon glyph{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock titleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock reasonBlock{ nullptr };
            std::unique_ptr<Base02Button> actionBtn;
        };

        void Refresh() const
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!state_ || !state_->root) return;

            UITheme::StateMask mask = 0;
            wchar_t const* iconGlyph = L"\uE773";
            UITheme::SemanticTone tone = UITheme::SemanticTone::Neutral;

            switch (state_->kind)
            {
            case Base10NoticeKind::Loading:
                mask = UITheme::AddState(mask, UITheme::ControlState::Busy);
                break;
            case Base10NoticeKind::Empty:
                iconGlyph = L"\uE773";
                break;
            case Base10NoticeKind::Offline:
                mask = UITheme::AddState(mask, UITheme::ControlState::Warning);
                tone = UITheme::SemanticTone::Warning;
                iconGlyph = L"\uE774";
                break;
            case Base10NoticeKind::Recoverable:
                mask = UITheme::AddState(mask, UITheme::ControlState::Error);
                tone = UITheme::SemanticTone::Error;
                iconGlyph = L"\uE72C";
                break;
            case Base10NoticeKind::Restricted:
                mask = UITheme::AddState(mask, UITheme::ControlState::Warning);
                tone = UITheme::SemanticTone::Warning;
                iconGlyph = L"\uE72E";
                break;
            }

            auto const slots = state_->snapshot.ResolveComponent("Base-10", mask);
            auto const toneColors = UIThemeWin::ToneColors(state_->snapshot, tone);
            double const scale = Detail::EffectiveScale(state_->snapshot);

            state_->root.Background(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.tile")));
            state_->root.BorderBrush(UIThemeWin::ToBrush(
                state_->snapshot.environment.highContrast
                    ? UIThemeWin::FocusColor(state_->snapshot)
                    : state_->snapshot.tokens.Color("color.line")));
            state_->root.BorderThickness(UIThemeWin::ToThickness(1.0));
            state_->root.CornerRadius(UIThemeWin::ToCornerRadius(
                (std::max)(10.0, UITheme::ConcentricRadius(state_->snapshot.tokens.radiusCard, 12.0))));
            state_->root.Padding(UIThemeWin::ToThickness(slots.gap * 1.5));

            bool const isLoading = (state_->kind == Base10NoticeKind::Loading);
            Detail::StyleMonochromeProgressRing(state_->loadingRing, state_->snapshot.tokens.Color("color.ink"));
            state_->loadingRing.IsActive(isLoading);
            state_->loadingRing.Visibility(isLoading ? Visibility::Visible : Visibility::Collapsed);

            state_->glyph.Glyph(iconGlyph);
            state_->glyph.Foreground(UIThemeWin::ToBrush(toneColors.dotColor));
            state_->glyph.Visibility(isLoading ? Visibility::Collapsed : Visibility::Visible);

            UIThemeWin::ApplyFontSpec(state_->titleBlock, slots.labelFont, scale);
            state_->titleBlock.FontWeight(UIThemeWin::ToFontWeight(600));
            state_->titleBlock.Foreground(UIThemeWin::ToBrush(toneColors.textColor));

            UIThemeWin::ApplyFontSpec(state_->reasonBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->reasonBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));
        }

        std::shared_ptr<State> state_;
    };

    inline Base10InlineNotice CreateBase10InlineNotice(
        UITheme::ThemeSnapshot const& snapshot,
        Base10NoticeOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        auto st = std::make_shared<Base10InlineNotice::State>();
        st->snapshot = snapshot;
        st->kind = options.kind;

        st->root = Border();
        st->root.IsTabStop(false);

        Grid row;
        ColumnDefinition iconCol;
        iconCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        ColumnDefinition textCol;
        textCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition actCol;
        actCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        row.ColumnDefinitions().Append(iconCol);
        row.ColumnDefinitions().Append(textCol);
        row.ColumnDefinitions().Append(actCol);
        row.ColumnSpacing(10.0);

        Grid iconHost;
        iconHost.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(iconHost, 0);

        st->loadingRing = ProgressRing();
        st->loadingRing.Width(16.0);
        st->loadingRing.Height(16.0);
        iconHost.Children().Append(st->loadingRing);

        st->glyph = FontIcon();
        st->glyph.FontFamily(LiquidGlass::IconFontFamily());
        st->glyph.FontSize(16.0);
        iconHost.Children().Append(st->glyph);
        row.Children().Append(iconHost);

        StackPanel textStack;
        textStack.Orientation(Orientation::Vertical);
        textStack.Spacing(2.0);
        textStack.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(textStack, 1);

        st->titleBlock = TextBlock();
        st->titleBlock.Text(winrt::hstring(options.title));
        st->titleBlock.TextWrapping(TextWrapping::Wrap);
        textStack.Children().Append(st->titleBlock);

        st->reasonBlock = TextBlock();
        st->reasonBlock.Text(winrt::hstring(options.reason));
        st->reasonBlock.TextWrapping(TextWrapping::Wrap);
        st->reasonBlock.Visibility(options.reason.empty() ? Visibility::Collapsed : Visibility::Visible);
        textStack.Children().Append(st->reasonBlock);
        row.Children().Append(textStack);

        if (!options.actionLabel.empty() && options.onAction)
        {
            Base02ButtonOptions btnOpts{};
            btnOpts.label = options.actionLabel;
            btnOpts.variant = Base02Variant::Outlined;
            btnOpts.minHeight = 30.0;
            btnOpts.accessibleName = options.actionLabel;
            btnOpts.onClick = std::move(options.onAction);
            st->actionBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(btnOpts)));
            Grid::SetColumn(st->actionBtn->Root(), 2);
            row.Children().Append(st->actionBtn->Root());
        }

        st->root.Child(row);
        std::wstring const a11y = options.accessibleName.empty() ? options.title : options.accessibleName;
        if (!a11y.empty())
        {
            Automation::AutomationProperties::SetName(st->root, winrt::hstring(a11y));
        }

        Base10InlineNotice notice;
        notice.state_ = st;
        notice.Refresh();
        return notice;
    }

    // =========================================================================
    // Base-11 · Progress Indicator (STRICTLY FLAT — NEVER embossed/shadowed!)
    // Unknown total never fabricates percentage; 100% does not imply Completed.
    // =========================================================================

    enum class Base11Stage : uint8_t
    {
        Indeterminate = 0,
        Determinate,
        Paused,
        Verifying,
        Completed,
        Failed
    };

    struct Base11ProgressOptions
    {
        Base11Stage stage{ Base11Stage::Indeterminate };
        std::wstring label;
        std::optional<double> completed{ std::nullopt };
        std::optional<double> total{ std::nullopt };
        std::wstring unit;
        std::wstring detail;
        std::wstring accessibleName;
    };

    struct Base11ProgressIndicator
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        void Update(
            Base11Stage stage,
            std::optional<double> completed = std::nullopt,
            std::optional<double> total = std::nullopt,
            std::wstring const& detail = {})
        {
            if (!state_) return;
            state_->stage = stage;
            state_->completed = completed;
            state_->total = total;
            state_->detail = detail;
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            Refresh();
        }

        bool UsesTactileRelief() const noexcept
        {
            if (!state_) return false;
            auto const slots = state_->snapshot.ResolveComponent("Base-11", 0);
            auto const relief = UIThemeWin::ResolveHybridRelief(state_->snapshot, slots, false, false);
            return relief.useTactileRelief;
        }

    private:
        friend Base11ProgressIndicator CreateBase11ProgressIndicator(
            UITheme::ThemeSnapshot const& snapshot,
            Base11ProgressOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            Base11Stage stage{ Base11Stage::Indeterminate };
            std::optional<double> completed{};
            std::optional<double> total{};
            std::wstring label;
            std::wstring unit;
            std::wstring detail;
            std::wstring accessiblePrefix;
            double trackWidth{ 0.0 };

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock labelBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock readoutBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border flatTrack{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border flatFill{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::ProgressBar indeterminateBar{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock detailBlock{ nullptr };
        };

        void Refresh() const
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!state_ || !state_->root) return;

            UITheme::StateMask mask = 0;
            std::wstring stageText;
            UITheme::ColorValue barColor;

            auto const slots = state_->snapshot.ResolveComponent("Base-11", mask);
            // Enforce strictly flat rendering regardless of hybrid-neumorphism or shadow settings
            // (never apply tactile/embossed neumorphic shadows to Base-11 progress bars).

            bool const hasValidTotal = state_->total.has_value()
                && std::isfinite(*state_->total) && *state_->total > 0.0;
            bool const hasValidCompleted = state_->completed.has_value()
                && std::isfinite(*state_->completed) && *state_->completed >= 0.0;

            bool showIndeterminate = false;
            double ratio = 0.0;

            switch (state_->stage)
            {
            case Base11Stage::Indeterminate:
                showIndeterminate = true;
                barColor = slots.indicator;
                stageText = L"处理中\u2026";
                break;
            case Base11Stage::Determinate:
                barColor = slots.indicator;
                if (hasValidTotal && hasValidCompleted)
                {
                    ratio = (std::max)(0.0, (std::min)(1.0, *state_->completed / *state_->total));
                    int const pct = static_cast<int>(std::lround(ratio * 100.0));
                    stageText = std::to_wstring(pct) + L"%";
                }
                else
                {
                    showIndeterminate = true;
                    stageText = L"进行中\u2026";
                }
                break;
            case Base11Stage::Paused:
                barColor = state_->snapshot.tokens.Color("color.warning");
                ratio = (hasValidTotal && hasValidCompleted)
                    ? (std::max)(0.0, (std::min)(1.0, *state_->completed / *state_->total))
                    : 0.0;
                stageText = hasValidTotal && hasValidCompleted
                    ? (L"已暂停 \u00B7 " + std::to_wstring(static_cast<int>(std::lround(ratio * 100.0))) + L"%")
                    : L"已暂停";
                break;
            case Base11Stage::Verifying:
                showIndeterminate = true;
                barColor = state_->snapshot.tokens.Color("color.warning");
                stageText = L"校验中\u2026";
                break;
            case Base11Stage::Completed:
                barColor = state_->snapshot.tokens.Color("color.positive");
                ratio = 1.0;
                stageText = L"已完成";
                break;
            case Base11Stage::Failed:
                barColor = state_->snapshot.tokens.Color("color.error");
                ratio = (hasValidTotal && hasValidCompleted)
                    ? (std::max)(0.0, (std::min)(1.0, *state_->completed / *state_->total))
                    : 0.0;
                stageText = L"失败";
                break;
            }

            double const scale = Detail::EffectiveScale(state_->snapshot);
            UIThemeWin::ApplyFontSpec(state_->labelBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->labelBlock.Foreground(UIThemeWin::ToBrush(slots.text));
            UIThemeWin::ApplyFontSpec(state_->readoutBlock, slots.valueFont, scale);
            state_->readoutBlock.FontSize((std::max)(12.0, state_->snapshot.tokens.typeCaption.size * scale));
            LiquidGlass::SetTabularDigits(state_->readoutBlock);
            state_->readoutBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
            state_->readoutBlock.Text(winrt::hstring(stageText));

            UIThemeWin::ApplyFontSpec(state_->detailBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->detailBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
            state_->detailBlock.Text(winrt::hstring(state_->detail));
            state_->detailBlock.Visibility(state_->detail.empty() ? Visibility::Collapsed : Visibility::Visible);

            // Flat monochrome track (ZERO shadow, ZERO bevel, ZERO gradient).
            state_->flatTrack.Background(UIThemeWin::ToBrush(slots.track));
            state_->flatTrack.BorderThickness(UIThemeWin::ToThickness(
                state_->snapshot.environment.highContrast ? 1.0 : 0.0));
            state_->flatTrack.BorderBrush(UIThemeWin::ToBrush(
                UIThemeWin::FocusColor(state_->snapshot)));
            state_->flatTrack.Visibility(showIndeterminate ? Visibility::Collapsed : Visibility::Visible);

            state_->flatFill.Background(UIThemeWin::ToBrush(barColor));
            double const w = state_->trackWidth > 1.0
                ? state_->trackWidth
                : (state_->flatTrack ? state_->flatTrack.ActualWidth() : 0.0);
            if (w > 1.0)
            {
                double const innerW = state_->snapshot.environment.highContrast
                    ? (std::max)(0.0, w - 2.0)
                    : w;
                state_->flatFill.Width((std::max)(0.0, (std::min)(innerW, innerW * ratio)));
            }

            auto barBrush = UIThemeWin::ToBrush(barColor);
            auto trackBrush = UIThemeWin::ToBrush(slots.track);
            auto res = state_->indeterminateBar.Resources();
            res.Insert(winrt::box_value(L"ProgressBarForeground"), barBrush);
            res.Insert(winrt::box_value(L"ProgressBarIndeterminateForeground"), barBrush);
            res.Insert(winrt::box_value(L"ProgressBarBackground"), trackBrush);
            res.Insert(winrt::box_value(L"ProgressBarBorderBrush"),
                UIThemeWin::ToBrush(UITheme::ColorValue::FromRgba(0, 0, 0, 0)));
            state_->indeterminateBar.Foreground(barBrush);
            state_->indeterminateBar.Background(trackBrush);
            state_->indeterminateBar.IsIndeterminate(showIndeterminate);
            state_->indeterminateBar.Visibility(showIndeterminate ? Visibility::Visible : Visibility::Collapsed);

            std::wstring a11y = state_->accessiblePrefix + L" " + stageText;
            if (!state_->detail.empty()) a11y += L"，" + state_->detail;
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                state_->root, winrt::hstring(a11y));
        }

        std::shared_ptr<State> state_;
    };

    inline Base11ProgressIndicator CreateBase11ProgressIndicator(
        UITheme::ThemeSnapshot const& snapshot,
        Base11ProgressOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        auto st = std::make_shared<Base11ProgressIndicator::State>();
        st->snapshot = snapshot;
        st->stage = options.stage;
        st->completed = options.completed;
        st->total = options.total;
        st->label = options.label;
        st->unit = options.unit;
        st->detail = options.detail;
        st->accessiblePrefix = options.accessibleName.empty() ? options.label : options.accessibleName;

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);
        st->root.Spacing(6.0);

        Grid header;
        ColumnDefinition labelCol;
        labelCol.Width(GridLength{ 1.0, GridUnitType::Star });
        ColumnDefinition valCol;
        valCol.Width(GridLength{ 0.0, GridUnitType::Auto });
        header.ColumnDefinitions().Append(labelCol);
        header.ColumnDefinitions().Append(valCol);

        st->labelBlock = TextBlock();
        st->labelBlock.Text(winrt::hstring(options.label));
        st->labelBlock.TextTrimming(TextTrimming::CharacterEllipsis);
        st->labelBlock.MaxLines(1);
        Grid::SetColumn(st->labelBlock, 0);
        header.Children().Append(st->labelBlock);

        st->readoutBlock = TextBlock();
        LiquidGlass::SetTabularDigits(st->readoutBlock);
        Grid::SetColumn(st->readoutBlock, 1);
        header.Children().Append(st->readoutBlock);
        st->root.Children().Append(header);

        st->flatTrack = Border();
        st->flatTrack.Height(6.0);
        st->flatTrack.CornerRadius(UIThemeWin::ToCornerRadius(3.0));
        st->flatTrack.HorizontalAlignment(HorizontalAlignment::Stretch);

        st->flatFill = Border();
        st->flatFill.Height(6.0);
        st->flatFill.CornerRadius(UIThemeWin::ToCornerRadius(3.0));
        st->flatFill.HorizontalAlignment(HorizontalAlignment::Left);
        st->flatTrack.Child(st->flatFill);
        st->root.Children().Append(st->flatTrack);

        st->indeterminateBar = ProgressBar();
        st->indeterminateBar.Height(6.0);
        st->indeterminateBar.MinHeight(0.0);
        st->indeterminateBar.CornerRadius(UIThemeWin::ToCornerRadius(3.0));
        st->indeterminateBar.HorizontalAlignment(HorizontalAlignment::Stretch);
        st->root.Children().Append(st->indeterminateBar);

        st->detailBlock = TextBlock();
        st->detailBlock.TextWrapping(TextWrapping::Wrap);
        st->root.Children().Append(st->detailBlock);

        std::weak_ptr<Base11ProgressIndicator::State> weak = st;
        st->flatTrack.SizeChanged([weak](auto const&, SizeChangedEventArgs const& args) {
            if (auto s = weak.lock())
            {
                s->trackWidth = static_cast<double>(args.NewSize().Width);
                Base11ProgressIndicator tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
        });

        Base11ProgressIndicator indicator;
        indicator.state_ = st;
        indicator.Refresh();
        return indicator;
    }

    // =========================================================================
    // Base-12 · Confirm & Native Picker Trigger
    // Only styles in-app explanation & trigger button; OS dialogs remain native.
    // =========================================================================

    struct Base12ConfirmOptions
    {
        std::wstring title;
        std::wstring impactDescription;
        std::wstring triggerLabel;
        std::wstring confirmLabel{ L"确认" };
        std::wstring cancelLabel{ L"取消" };
        bool isDestructive{ false };
        bool requireInlineConfirm{ true };
        bool isTargetStale{ false };
        std::wstring accessibleName;
        std::function<void()> onConfirmed;
        std::function<void()> onCancelled;
    };

    struct Base12ConfirmTrigger
    {
        winrt::Microsoft::UI::Xaml::Controls::StackPanel Root() const
        {
            return state_ ? state_->root : winrt::Microsoft::UI::Xaml::Controls::StackPanel{ nullptr };
        }

        void SetTargetStale(bool stale)
        {
            if (!state_) return;
            state_->isTargetStale = stale;
            if (stale) state_->awaitingDecision = false;
            Refresh();
        }

        void ApplySnapshot(UITheme::ThemeSnapshot const& snapshot)
        {
            if (!state_) return;
            state_->snapshot = snapshot;
            if (state_->triggerBtn) state_->triggerBtn->ApplySnapshot(snapshot);
            if (state_->confirmBtn) state_->confirmBtn->ApplySnapshot(snapshot);
            if (state_->cancelBtn) state_->cancelBtn->ApplySnapshot(snapshot);
            Refresh();
        }

    private:
        friend Base12ConfirmTrigger CreateBase12ConfirmTrigger(
            UITheme::ThemeSnapshot const& snapshot,
            Base12ConfirmOptions options);

        struct State
        {
            UITheme::ThemeSnapshot snapshot{};
            bool isTargetStale{ false };
            bool awaitingDecision{ false };

            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock titleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock descBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock staleBlock{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border decisionStrip{ nullptr };
            std::unique_ptr<Base02Button> triggerBtn;
            std::unique_ptr<Base02Button> confirmBtn;
            std::unique_ptr<Base02Button> cancelBtn;
        };

        void Refresh() const
        {
            using winrt::Microsoft::UI::Xaml::Visibility;
            if (!state_ || !state_->root) return;

            auto const slots = state_->snapshot.ResolveComponent("Base-12", 0);
            double const scale = Detail::EffectiveScale(state_->snapshot);

            UIThemeWin::ApplyFontSpec(state_->titleBlock, slots.labelFont, scale);
            state_->titleBlock.FontWeight(UIThemeWin::ToFontWeight(600));
            state_->titleBlock.Foreground(UIThemeWin::ToBrush(slots.text));
            state_->titleBlock.Opacity(state_->snapshot.environment.highContrast ? 1.0 : 0.88);

            UIThemeWin::ApplyFontSpec(state_->descBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->descBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.secondary")));

            UIThemeWin::ApplyFontSpec(state_->staleBlock, state_->snapshot.tokens.typeCaption, scale);
            state_->staleBlock.Foreground(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.warningText")));
            state_->staleBlock.Visibility(state_->isTargetStale ? Visibility::Visible : Visibility::Collapsed);

            if (state_->triggerBtn)
            {
                state_->triggerBtn->SetEnabled(!state_->isTargetStale);
            }
            if (state_->confirmBtn)
            {
                state_->confirmBtn->SetEnabled(!state_->isTargetStale);
            }
            if (state_->decisionStrip)
            {
                state_->decisionStrip.Background(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.tile")));
                state_->decisionStrip.BorderBrush(UIThemeWin::ToBrush(state_->snapshot.tokens.Color("color.line")));
                state_->decisionStrip.BorderThickness(UIThemeWin::ToThickness(1.0));
                state_->decisionStrip.CornerRadius(UIThemeWin::ToCornerRadius(12.0));
                state_->decisionStrip.Visibility(state_->awaitingDecision ? Visibility::Visible : Visibility::Collapsed);
            }
        }

        std::shared_ptr<State> state_;
    };

    inline Base12ConfirmTrigger CreateBase12ConfirmTrigger(
        UITheme::ThemeSnapshot const& snapshot,
        Base12ConfirmOptions options)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        auto st = std::make_shared<Base12ConfirmTrigger::State>();
        st->snapshot = snapshot;
        st->isTargetStale = options.isTargetStale;

        st->root = StackPanel();
        st->root.Orientation(Orientation::Vertical);
        st->root.Spacing(8.0);

        st->titleBlock = TextBlock();
        st->titleBlock.Text(winrt::hstring(options.title));
        st->titleBlock.TextWrapping(TextWrapping::Wrap);
        st->titleBlock.Visibility(options.title.empty() ? Visibility::Collapsed : Visibility::Visible);
        st->root.Children().Append(st->titleBlock);

        st->descBlock = TextBlock();
        st->descBlock.Text(winrt::hstring(options.impactDescription));
        st->descBlock.TextWrapping(TextWrapping::Wrap);
        st->descBlock.Visibility(options.impactDescription.empty() ? Visibility::Collapsed : Visibility::Visible);
        st->root.Children().Append(st->descBlock);

        st->staleBlock = TextBlock();
        st->staleBlock.Text(L"目标对象已过期，请刷新后重试");
        st->staleBlock.TextWrapping(TextWrapping::Wrap);
        st->root.Children().Append(st->staleBlock);

        auto onConfirmed = std::move(options.onConfirmed);
        auto onCancelled = std::move(options.onCancelled);
        bool const inlineConfirm = options.requireInlineConfirm;
        std::weak_ptr<Base12ConfirmTrigger::State> weak = st;

        Base02ButtonOptions trigOpts{};
        trigOpts.label = options.triggerLabel;
        trigOpts.variant = options.isDestructive ? Base02Variant::Destructive : Base02Variant::Outlined;
        trigOpts.enabled = !options.isTargetStale;
        trigOpts.accessibleName = options.accessibleName.empty() ? options.triggerLabel : options.accessibleName;
        trigOpts.onClick = [weak, inlineConfirm, onConfirmed]() {
            bool directConfirm = false;
            if (auto s = weak.lock())
            {
                if (s->isTargetStale) return;
                if (!inlineConfirm)
                {
                    directConfirm = true;
                }
                else
                {
                    s->awaitingDecision = true;
                    Base12ConfirmTrigger tmp;
                    tmp.state_ = s;
                    tmp.Refresh();
                }
            }
            if (directConfirm && onConfirmed) onConfirmed();
        };
        st->triggerBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(trigOpts)));
        st->root.Children().Append(st->triggerBtn->Root());

        st->decisionStrip = Border();
        st->decisionStrip.Padding(UIThemeWin::ToThickness(12.0));

        StackPanel decisionRow;
        decisionRow.Orientation(Orientation::Horizontal);
        decisionRow.Spacing(8.0);
        decisionRow.VerticalAlignment(VerticalAlignment::Center);

        Base02ButtonOptions confirmOpts{};
        confirmOpts.label = options.confirmLabel;
        confirmOpts.variant = options.isDestructive ? Base02Variant::Destructive : Base02Variant::Prominent;
        confirmOpts.enabled = !options.isTargetStale;
        confirmOpts.minHeight = 30.0;
        confirmOpts.onClick = [weak, onConfirmed]() {
            bool proceed = false;
            if (auto s = weak.lock())
            {
                if (s->isTargetStale) return;
                s->awaitingDecision = false;
                proceed = true;
                Base12ConfirmTrigger tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
            if (proceed && onConfirmed) onConfirmed();
        };
        st->confirmBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(confirmOpts)));

        Base02ButtonOptions cancelOpts{};
        cancelOpts.label = options.cancelLabel;
        cancelOpts.variant = Base02Variant::Outlined;
        cancelOpts.minHeight = 30.0;
        cancelOpts.onClick = [weak, onCancelled]() {
            if (auto s = weak.lock())
            {
                s->awaitingDecision = false;
                Base12ConfirmTrigger tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
            if (onCancelled) onCancelled();
        };
        st->cancelBtn = std::make_unique<Base02Button>(CreateBase02ActionButton(snapshot, std::move(cancelOpts)));

        decisionRow.Children().Append(st->confirmBtn->Root());
        decisionRow.Children().Append(st->cancelBtn->Root());
        st->decisionStrip.Child(decisionRow);
        st->decisionStrip.KeyDown([weak, onCancelled](auto const&, KeyRoutedEventArgs const& args) {
            if (static_cast<uint32_t>(args.Key()) != VK_ESCAPE) return;
            bool dismissed = false;
            if (auto s = weak.lock(); s && s->awaitingDecision)
            {
                s->awaitingDecision = false;
                dismissed = true;
                Base12ConfirmTrigger tmp;
                tmp.state_ = s;
                tmp.Refresh();
            }
            if (dismissed)
            {
                args.Handled(true);
                if (onCancelled) onCancelled();
            }
        });
        st->root.Children().Append(st->decisionStrip);

        Base12ConfirmTrigger trigger;
        trigger.state_ = st;
        trigger.Refresh();
        return trigger;
    }

    // =========================================================================
    // P2 Gate Four Core Sample Factories (Button / Slider / Toggle / Overlay)
    // =========================================================================

    inline Base02Button CreateSampleButton(
        UITheme::ThemeSnapshot const& snapshot,
        bool suppressShadows = false)
    {
        Base02ButtonOptions opts{};
        opts.label = L"应用外观";
        opts.variant = Base02Variant::Prominent;
        opts.suppressShadows = suppressShadows;
        opts.accessibleName = L"样件按钮：应用外观";
        return CreateBase02ActionButton(snapshot, std::move(opts));
    }

    inline Base06RangeSliderControl CreateSampleSlider(
        UITheme::ThemeSnapshot const& snapshot,
        bool suppressShadows = false)
    {
        Base06RangeSliderControl slider(snapshot, 0.0, 100.0, 1.0, L"%", suppressShadows);
        slider.SetAccessibleName(L"样件滑杆：亮度");
        slider.SyncValue(62.0, true, false, false);
        return slider;
    }

    inline Base04ToggleControl CreateSampleToggle(
        UITheme::ThemeSnapshot const& snapshot,
        bool suppressShadows = false)
    {
        Base04ToggleControl toggle(snapshot, true, suppressShadows);
        toggle.SetAccessibleName(L"样件开关：跨屏协同");
        return toggle;
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateSampleFloatingOverlay(
        UITheme::ThemeSnapshot const& snapshot,
        bool suppressShadows = false,
        std::wstring const& title = L"悬浮预览",
        std::wstring const& body = L"浮动层仅用于控制与即时反馈")
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        auto const slots = snapshot.ResolveComponent("File-07", 0);
        auto relief = UIThemeWin::ResolveHybridRelief(snapshot, slots, suppressShadows, true);
        double const radius = (std::min)(22.0, snapshot.tokens.radiusCard);
        double const scale = Detail::EffectiveScale(snapshot);

        // Enforce Liquid Glass fallback or Hybrid Neumorphism opaque entity boundary.
        relief.fill = UIThemeWin::IsHybridNeumorphism(snapshot)
            ? snapshot.tokens.Color("color.surface").WithAlpha(0xFF)
            : UIThemeWin::EffectiveFloatingFill(snapshot, slots.material);

        Border outerShadow;
        outerShadow.CornerRadius(UIThemeWin::ToCornerRadius(radius));

        Border surface;
        surface.Padding(UIThemeWin::ToThickness(snapshot.tokens.spaceCard));
        Detail::ApplyReliefShell(outerShadow, surface, relief, radius, slots.line);

        StackPanel stack;
        stack.Orientation(Orientation::Vertical);
        stack.Spacing(snapshot.tokens.spaceInline);

        TextBlock titleBlock;
        titleBlock.Text(winrt::hstring(title));
        UIThemeWin::ApplyFontSpec(titleBlock, snapshot.tokens.typeSection, scale);
        titleBlock.FontSize((std::max)(14.0, snapshot.tokens.typeBody.size * scale));
        titleBlock.Foreground(UIThemeWin::ToBrush(slots.text));
        stack.Children().Append(titleBlock);

        TextBlock bodyBlock;
        bodyBlock.Text(winrt::hstring(body));
        bodyBlock.TextWrapping(TextWrapping::Wrap);
        UIThemeWin::ApplyFontSpec(bodyBlock, snapshot.tokens.typeCaption, scale);
        bodyBlock.Foreground(UIThemeWin::ToBrush(slots.detail));
        stack.Children().Append(bodyBlock);

        Base09ReadoutOptions readoutOpts{};
        readoutOpts.label = L"当前采样";
        readoutOpts.value = L"62";
        readoutOpts.unit = L"%";
        readoutOpts.credibility = Base09Credibility::Normal;
        readoutOpts.tone = UITheme::SemanticTone::Positive;
        auto sampleReadout = CreateBase09StatusReadout(snapshot, std::move(readoutOpts));
        stack.Children().Append(sampleReadout.Root());

        surface.Child(stack);
        outerShadow.Child(surface);
        Automation::AutomationProperties::SetName(outerShadow, winrt::hstring(title));
        return outerShadow;
    }
} // namespace UIBase
