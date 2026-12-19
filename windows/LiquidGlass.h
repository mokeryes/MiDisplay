#pragma once

#include "UiTheme.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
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
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>

// WinUI 3 (C++/WinRT 纯代码 XAML) Liquid Glass 设计系统原语库。
// 严格遵循根目录 DESIGN.md（"iOS 26 Liquid Glass"）与 macOS DesignSystem.swift：
// - Level 0 Air 画布 / Level 1 不透明内容卡 / Level 2 悬浮光学玻璃三层永不混用；
// - 严格同心圆角（内圆角 = 外圆角 - 内边距）；
// - 彻底禁用系统蓝（#0071E3 / #007AFF）与纯黑（#000000），单色 Ink/Titanium 为主，Jade 仅作 ≤ 2% 语义信号。
namespace LiquidGlass
{
    namespace Detail
    {
        // 严格隔离 wingdi.h 的 Rectangle / Ellipse 宏与全局函数，严禁 using namespace Shapes！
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
            return pt.X >= 0.0f && pt.Y >= 0.0f &&
                   pt.X <= static_cast<float>(w) && pt.Y <= static_cast<float>(h);
        }

        inline winrt::Microsoft::UI::Xaml::Media::GradientStop MakeStop(
            winrt::Windows::UI::Color const& color, double offset)
        {
            winrt::Microsoft::UI::Xaml::Media::GradientStop stop;
            stop.Color(color);
            stop.Offset(offset);
            return stop;
        }
    }

    inline winrt::Microsoft::UI::Xaml::CornerRadius UniformRadius(double radius)
    {
        return winrt::Microsoft::UI::Xaml::CornerRadius{ radius, radius, radius, radius };
    }

    inline winrt::Microsoft::UI::Xaml::Thickness UniformThickness(double value)
    {
        return winrt::Microsoft::UI::Xaml::Thickness{ value, value, value, value };
    }

    inline winrt::Microsoft::UI::Xaml::Media::FontFamily IconFontFamily()
    {
        return winrt::Microsoft::UI::Xaml::Media::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets");
    }

    inline void SetTabularDigits(winrt::Microsoft::UI::Xaml::Controls::TextBlock const& textBlock)
    {
        if (textBlock)
        {
            winrt::Microsoft::UI::Xaml::Documents::Typography::SetNumeralAlignment(
                textBlock, winrt::Microsoft::UI::Xaml::FontNumeralAlignment::Tabular);
        }
    }

    // 顶部受光 Rim Light（供 Level 1 内容卡片描边）
    inline winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush CreateRimBrush(UiPalette const& p)
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush brush;
        brush.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
        brush.EndPoint(winrt::Windows::Foundation::Point{ 0.0f, 1.0f });
        brush.GradientStops().Append(Detail::MakeStop(p.RimTop, 0.0));
        brush.GradientStops().Append(Detail::MakeStop(p.RimBottom, 1.0));
        return brush;
    }

    // Level 2 玻璃边缘高光（顶部强受光，底部柔化过渡）
    inline winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush CreateGlassRimBrush(UiPalette const& p)
    {
        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush brush;
        brush.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
        brush.EndPoint(winrt::Windows::Foundation::Point{ 0.0f, 1.0f });
        brush.GradientStops().Append(Detail::MakeStop(p.GlassBorder, 0.0));
        brush.GradientStops().Append(Detail::MakeStop(
            Ui::WithAlpha(p.GlassBorder, p.IsDark ? 0.04 : 0.35), 1.0));
        return brush;
    }

    // =========================================================================
    // 1. Level 0 · Air 微光画布（ΔL 极轻，绝非纯白或死灰）
    // =========================================================================

    inline void ApplyAirBackdrop(
        winrt::Microsoft::UI::Xaml::Controls::Grid const& backdrop,
        UiPalette const& p,
        bool showAmbientGlow = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Media;

        if (!backdrop)
        {
            return;
        }

        backdrop.IsHitTestVisible(false);
        backdrop.HorizontalAlignment(HorizontalAlignment::Stretch);
        backdrop.VerticalAlignment(VerticalAlignment::Stretch);
        backdrop.Background(Ui::Brush(p.AirBase));
        backdrop.Children().Clear();

        // 主对角微光场：AirIce → AirBase → AirSilver → AirMint
        LinearGradientBrush meshBrush;
        meshBrush.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
        meshBrush.EndPoint(winrt::Windows::Foundation::Point{ 1.0f, 1.0f });
        meshBrush.GradientStops().Append(Detail::MakeStop(Ui::WithAlpha(p.AirIce, 0.90), 0.0));
        meshBrush.GradientStops().Append(Detail::MakeStop(Ui::WithAlpha(p.AirBase, 0.72), 0.38));
        meshBrush.GradientStops().Append(Detail::MakeStop(Ui::WithAlpha(p.AirSilver, 0.82), 0.72));
        meshBrush.GradientStops().Append(Detail::MakeStop(
            Ui::WithAlpha(p.AirMint, showAmbientGlow ? 0.92 : 0.68), 1.0));

        Border primaryMesh;
        primaryMesh.IsHitTestVisible(false);
        primaryMesh.Background(meshBrush);
        backdrop.Children().Append(primaryMesh);

        // 右上暖银极轻补光，避免冷蓝偏色
        LinearGradientBrush silverLift;
        silverLift.StartPoint(winrt::Windows::Foundation::Point{ 1.0f, 0.0f });
        silverLift.EndPoint(winrt::Windows::Foundation::Point{ 0.25f, 0.75f });
        silverLift.GradientStops().Append(Detail::MakeStop(Ui::WithAlpha(p.AirSilver, 0.50), 0.0));
        silverLift.GradientStops().Append(Detail::MakeStop(Ui::WithAlpha(p.AirSilver, 0.0), 1.0));

        Border silverOverlay;
        silverOverlay.IsHitTestVisible(false);
        silverOverlay.Background(silverLift);
        backdrop.Children().Append(silverOverlay);

        // 可选右下角空气薄荷微光（空态/引导页氛围）
        if (showAmbientGlow)
        {
            Detail::XamlEllipse outerGlow;
            outerGlow.Width(280.0);
            outerGlow.Height(280.0);
            outerGlow.HorizontalAlignment(HorizontalAlignment::Right);
            outerGlow.VerticalAlignment(VerticalAlignment::Bottom);
            outerGlow.Margin(Thickness{ 0.0, 0.0, -90.0, -90.0 });
            outerGlow.IsHitTestVisible(false);
            outerGlow.Fill(Ui::Brush(Ui::WithAlpha(p.AirMint, p.IsDark ? 0.28 : 0.38)));
            backdrop.Children().Append(outerGlow);

            Detail::XamlEllipse innerGlow;
            innerGlow.Width(170.0);
            innerGlow.Height(170.0);
            innerGlow.HorizontalAlignment(HorizontalAlignment::Right);
            innerGlow.VerticalAlignment(VerticalAlignment::Bottom);
            innerGlow.Margin(Thickness{ 0.0, 0.0, -40.0, -40.0 });
            innerGlow.IsHitTestVisible(false);
            innerGlow.Fill(Ui::Brush(Ui::WithAlpha(p.AirMint, p.IsDark ? 0.36 : 0.48)));
            backdrop.Children().Append(innerGlow);
        }
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Grid CreateAirBackdrop(
        UiPalette const& p,
        bool showAmbientGlow = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Media;

        Grid backdrop;
        ApplyAirBackdrop(backdrop, p, showAmbientGlow);

        auto weakBackdrop = winrt::make_weak(backdrop);
        backdrop.SizeChanged([weakBackdrop](auto const&, SizeChangedEventArgs const& args) {
            if (auto strong = weakBackdrop.get())
            {
                RectangleGeometry clip;
                clip.Rect(winrt::Windows::Foundation::Rect{
                    0.0f, 0.0f, args.NewSize().Width, args.NewSize().Height });
                strong.Clip(clip);
            }
        });

        return backdrop;
    }

    // =========================================================================
    // 2. Level 1 · Content 内容卡片（近不透明表面 + 顶部受光 Rim Light）
    // =========================================================================

    inline void ApplyAirCardPalette(
        winrt::Microsoft::UI::Xaml::Controls::Border const& card,
        UiPalette const& p)
    {
        if (!card)
        {
            return;
        }
        card.Background(Ui::Brush(p.Surface));
        card.BorderBrush(CreateRimBrush(p));
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateAirCard(
        winrt::Microsoft::UI::Xaml::UIElement const& child,
        UiPalette const& p,
        double radius = Ui::kCardRadius,
        double padding = Ui::kCardPadding)
    {
        winrt::Microsoft::UI::Xaml::Controls::Border card;
        card.CornerRadius(UniformRadius(radius));
        card.Padding(UniformThickness(padding));
        card.BorderThickness(UniformThickness(1.0));
        ApplyAirCardPalette(card, p);
        if (child)
        {
            card.Child(child);
        }
        return card;
    }

    // =========================================================================
    // 3. Level 1 · 同心内嵌区块（26 - 14 = 12 DIP）
    // =========================================================================

    inline void ApplyAirInnerTileStyle(
        winrt::Microsoft::UI::Xaml::Controls::Border const& tile,
        UiPalette const& p,
        bool selected = false,
        bool hovered = false)
    {
        if (!tile)
        {
            return;
        }
        tile.Background(Ui::Brush(hovered && !selected ? p.TileHover : p.Tile));
        tile.BorderThickness(UniformThickness(1.0));
        if (selected)
        {
            tile.BorderBrush(Ui::Brush(Ui::WithAlpha(p.Ink, p.HighContrast ? 0.90 : 0.48)));
        }
        else
        {
            tile.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        }
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateAirInnerTile(
        winrt::Microsoft::UI::Xaml::UIElement const& child,
        UiPalette const& p,
        double radius = Ui::kInnerTileRadius,
        double padding = 10.0,
        bool selected = false,
        bool interactiveHover = false)
    {
        winrt::Microsoft::UI::Xaml::Controls::Border tile;
        tile.CornerRadius(UniformRadius(radius));
        tile.Padding(UniformThickness(padding));
        ApplyAirInnerTileStyle(tile, p, selected, false);
        if (child)
        {
            tile.Child(child);
        }

        if (interactiveHover)
        {
            auto weakTile = winrt::make_weak(tile);
            auto normalBg = p.Tile;
            auto hoverBg = p.TileHover;
            tile.PointerEntered([weakTile, selected, hoverBg](auto const&, auto const&) {
                if (selected)
                {
                    return;
                }
                if (auto strong = weakTile.get())
                {
                    strong.Background(Ui::Brush(hoverBg));
                }
            });
            tile.PointerExited([weakTile, selected, normalBg](auto const&, auto const&) {
                if (selected)
                {
                    return;
                }
                if (auto strong = weakTile.get())
                {
                    strong.Background(Ui::Brush(normalBg));
                }
            });
        }

        return tile;
    }

    // =========================================================================
    // 4. Level 1 · 图标小井（32×32，9 DIP 圆角，Tile 底 + 居中墨色符号）
    // =========================================================================

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateAirIconWell(
        wchar_t const* glyph,
        UiPalette const& p,
        double size = 32.0,
        double iconSize = 15.0,
        double radius = Ui::kIconWellRadius)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        Border well;
        well.Width(size);
        well.Height(size);
        well.CornerRadius(UniformRadius(radius));
        well.Background(Ui::Brush(p.Tile));

        FontIcon icon;
        icon.FontFamily(IconFontFamily());
        icon.Glyph(glyph ? winrt::hstring(glyph) : winrt::hstring{});
        icon.FontSize(iconSize);
        icon.Foreground(Ui::Brush(p.Ink));
        icon.HorizontalAlignment(HorizontalAlignment::Center);
        icon.VerticalAlignment(VerticalAlignment::Center);
        well.Child(icon);

        return well;
    }

    // =========================================================================
    // 5. 物理屏幕方向几何图标（1:1 复刻 MonitorOrientationIcon.swift）
    //    - 内置屏：笔记本图标（\uE7F8）
    //    - 外接横屏：16:10 宽屏框 + 同心内芯 + 垂直立柱 + 水平底座
    //    - 外接竖屏：10:16 竖屏框 + 同心内芯 + 垂直立柱 + 稳稳朝下的水平底座（绝不旋转整图标！）
    // =========================================================================

    inline winrt::Microsoft::UI::Xaml::FrameworkElement CreateMonitorOrientationIcon(
        bool isBuiltin,
        bool isPortrait,
        bool isActive,
        UiPalette const& p,
        double boxSize = 32.0)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        Grid container;
        container.Width(boxSize);
        container.Height(boxSize);
        container.HorizontalAlignment(HorizontalAlignment::Center);
        container.VerticalAlignment(VerticalAlignment::Center);
        container.IsHitTestVisible(false);

        auto frameColor = Ui::WithAlpha(p.Ink, isActive ? 1.0 : 0.62);
        auto innerColor = Ui::WithAlpha(p.Ink, isActive ? 0.13 : 0.05);

        if (isBuiltin)
        {
            FontIcon laptop;
            laptop.FontFamily(IconFontFamily());
            laptop.Glyph(L"\uE7F8");
            laptop.FontSize(std::max(12.0, boxSize * 0.56));
            laptop.Foreground(Ui::Brush(frameColor));
            laptop.HorizontalAlignment(HorizontalAlignment::Center);
            laptop.VerticalAlignment(VerticalAlignment::Center);
            container.Children().Append(laptop);
            return container;
        }

        (void)isPortrait;
        double const s = std::max(0.45, boxSize / 32.0);
        double const stroke = std::max(1.2, 1.75 * s);

        // 外接显示器统一使用经典横向 16:10 (24.0 × 15.0) 造型（已弃用竖向图标造型）
        double const panelW = 24.0 * s;
        double const panelH = 15.0 * s;
        double const outerR = 3.2 * s;
        double const innerInset = std::max(1.0, 1.2 * s);
        double const innerR = std::max(0.8, outerR - stroke * 0.75);
        double const pillarH = 3.6 * s;
        double const baseW = 10.6 * s;

        StackPanel assembly;
        assembly.Orientation(Orientation::Vertical);
        assembly.HorizontalAlignment(HorizontalAlignment::Center);
        assembly.VerticalAlignment(VerticalAlignment::Center);
        assembly.Spacing(0.0);

        Border screenFrame;
        screenFrame.Width(panelW);
        screenFrame.Height(panelH);
        screenFrame.CornerRadius(UniformRadius(outerR));
        screenFrame.BorderThickness(UniformThickness(stroke));
        screenFrame.BorderBrush(Ui::Brush(frameColor));
        screenFrame.Padding(UniformThickness(innerInset));
        screenFrame.HorizontalAlignment(HorizontalAlignment::Center);

        Border innerCore;
        innerCore.CornerRadius(UniformRadius(innerR));
        innerCore.Background(Ui::Brush(innerColor));
        screenFrame.Child(innerCore);
        assembly.Children().Append(screenFrame);

        // 竖立居中支架立柱（无论横屏还是竖屏都垂直向下）
        Border pillar;
        pillar.Width(stroke);
        pillar.Height(pillarH);
        pillar.Background(Ui::Brush(frameColor));
        pillar.HorizontalAlignment(HorizontalAlignment::Center);
        assembly.Children().Append(pillar);

        // 水平底座横线（稳稳平放底部，绝不侧翻）
        Border base;
        base.Width(baseW);
        base.Height(stroke);
        base.CornerRadius(UniformRadius(stroke * 0.5));
        base.Background(Ui::Brush(frameColor));
        base.HorizontalAlignment(HorizontalAlignment::Center);
        assembly.Children().Append(base);

        container.Children().Append(assembly);
        return container;
    }

    // =========================================================================
    // 6. Level 2 · 悬浮光学圆形按钮（右上角刷新 / 设置等）
    // =========================================================================

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateGlassCircleButton(
        wchar_t const* glyph,
        std::wstring const& tooltip,
        UiPalette const& p,
        std::function<void()> onClick,
        double size = 34.0,
        bool isActive = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;

        struct ButtonState
        {
            UiPalette palette;
            bool active{ false };
            bool hovering{ false };
            bool pressed{ false };
            std::function<void()> onClick;
        };

        auto state = std::make_shared<ButtonState>();
        state->palette = p;
        state->active = isActive;
        state->onClick = std::move(onClick);

        Border button;
        button.Width(size);
        button.Height(size);
        button.CornerRadius(UniformRadius(size * 0.5));
        button.BorderThickness(UniformThickness(1.0));
        button.Background(Ui::Brush(isActive ? p.InkCapsuleFill : p.GlassFill));
        if (isActive)
        {
            button.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
        }
        else
        {
            button.BorderBrush(CreateGlassRimBrush(p));
        }

        FontIcon icon;
        icon.FontFamily(IconFontFamily());
        icon.Glyph(glyph ? winrt::hstring(glyph) : winrt::hstring{});
        icon.FontSize(std::max(12.0, size * 0.42));
        icon.Foreground(Ui::Brush(isActive ? p.InkCapsuleText : p.Ink));
        icon.HorizontalAlignment(HorizontalAlignment::Center);
        icon.VerticalAlignment(VerticalAlignment::Center);
        button.Child(icon);

        if (!tooltip.empty())
        {
            Automation::AutomationProperties::SetName(button, winrt::hstring(tooltip));
            ToolTipService::SetToolTip(button, winrt::box_value(winrt::hstring(tooltip)));
        }

        auto updateVisual = [state](Border const& target) {
            if (!target)
            {
                return;
            }
            if (state->active)
            {
                double alpha = state->pressed ? 0.78 : (state->hovering ? 0.96 : 1.0);
                target.Background(Ui::Brush(state->palette.InkCapsuleFill));
                target.Opacity(alpha);
            }
            else
            {
                target.Background(Ui::Brush(state->hovering ? state->palette.GlassHover : state->palette.GlassFill));
                target.Opacity(state->pressed ? 0.80 : 1.0);
            }
        };

        auto weakButton = winrt::make_weak(button);

        button.PointerEntered([state, weakButton, updateVisual](auto const&, auto const&) {
            state->hovering = true;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        });

        button.PointerExited([state, weakButton, updateVisual](auto const&, auto const&) {
            state->hovering = false;
            state->pressed = false;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        });

        button.PointerPressed([state, weakButton, updateVisual](auto const&, PointerRoutedEventArgs const& args) {
            auto strong = weakButton.get();
            if (!strong || !Detail::IsPrimaryPointerPress(args, strong))
            {
                return;
            }
            state->pressed = true;
            strong.CapturePointer(args.Pointer());
            updateVisual(strong);
            args.Handled(true);
        });

        button.PointerReleased([state, weakButton, updateVisual](auto const&, PointerRoutedEventArgs const& args) {
            auto strong = weakButton.get();
            if (!strong || !state->pressed)
            {
                return;
            }
            state->pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool inside = Detail::IsPointerInside(args, strong);
            updateVisual(strong);
            args.Handled(true);
            if (inside && state->onClick)
            {
                state->onClick();
            }
        });

        auto cancelPress = [state, weakButton, updateVisual](auto const&, auto const&) {
            if (!state->pressed)
            {
                return;
            }
            state->pressed = false;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        };
        button.PointerCanceled(cancelPress);
        button.PointerCaptureLost(cancelPress);

        return button;
    }

    // =========================================================================
    // 7. Level 2 · 玻璃分段胶囊（外层 Glass 轨道 + 选中项实心墨胶囊，绝无 glass-in-glass）
    // =========================================================================

    struct SegmentedCapsule
    {
        struct Item
        {
            std::wstring label;
            bool showStatusDot{ false };
            bool isOnline{ false };
            std::wstring tooltip{};
        };

        SegmentedCapsule() = default;

        explicit SegmentedCapsule(UiPalette const& palette, double height = 38.0, bool equalWidth = true)
            : m_state(std::make_shared<State>())
        {
            m_state->palette = palette;
            m_state->height = std::max(28.0, height);
            m_state->equalWidth = equalWidth;

            m_state->root = winrt::Microsoft::UI::Xaml::Controls::Border();
            m_state->root.Height(m_state->height);
            m_state->root.CornerRadius(UniformRadius(m_state->height * 0.5));
            m_state->root.Padding(UniformThickness(kTrackInset));
            m_state->root.BorderThickness(UniformThickness(1.0));

            double pillHeight = std::max(20.0, m_state->height - kTrackInset * 2.0 - 2.0);
            m_state->indicator = winrt::Microsoft::UI::Xaml::Controls::Border();
            m_state->indicator.Height(pillHeight);
            m_state->indicator.CornerRadius(UniformRadius(pillHeight * 0.5));
            m_state->indicator.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
            m_state->indicator.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
            m_state->indicator.IsHitTestVisible(false);
            m_state->indicator.Visibility(winrt::Microsoft::UI::Xaml::Visibility::Collapsed);

            m_state->grid = winrt::Microsoft::UI::Xaml::Controls::Grid();
            m_state->grid.ColumnSpacing(2.0);

            std::weak_ptr<State> weakState = m_state;
            m_state->grid.SizeChanged([weakState](auto const&, auto const&) {
                if (auto s = weakState.lock())
                {
                    UpdateIndicator(*s, false);
                }
            });

            m_state->hostGrid = winrt::Microsoft::UI::Xaml::Controls::Grid();
            m_state->hostGrid.Children().Append(m_state->indicator);
            m_state->hostGrid.Children().Append(m_state->grid);
            m_state->root.Child(m_state->hostGrid);

            ApplyPalette(palette);
        }

        winrt::Microsoft::UI::Xaml::Controls::Border Root() const
        {
            return m_state ? m_state->root : winrt::Microsoft::UI::Xaml::Controls::Border{ nullptr };
        }

        void SetItems(std::vector<Item> items, int selectedIndex = 0)
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            using namespace winrt::Microsoft::UI::Xaml::Input;

            if (!m_state || !m_state->grid)
            {
                return;
            }

            m_state->items = std::move(items);
            m_state->slots.clear();
            m_state->grid.Children().Clear();
            m_state->grid.ColumnDefinitions().Clear();

            int count = static_cast<int>(m_state->items.size());
            if (count == 0)
            {
                m_state->selectedIndex = -1;
                return;
            }

            m_state->selectedIndex = std::clamp(selectedIndex, 0, count - 1);
            double pillHeight = std::max(20.0, m_state->height - kTrackInset * 2.0 - 2.0);
            double pillRadius = pillHeight * 0.5;

            std::weak_ptr<State> weakState = m_state;

            for (int i = 0; i < count; ++i)
            {
                auto const& item = m_state->items[static_cast<size_t>(i)];

                ColumnDefinition col;
                col.Width(m_state->equalWidth
                    ? GridLength{ 1.0, GridUnitType::Star }
                    : GridLength{ 0.0, GridUnitType::Auto });
                m_state->grid.ColumnDefinitions().Append(col);

                Border pill;
                pill.Height(pillHeight);
                pill.CornerRadius(UniformRadius(pillRadius));
                pill.Padding(Thickness{ 12.0, 0.0, 12.0, 0.0 });
                pill.HorizontalAlignment(HorizontalAlignment::Stretch);
                pill.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(pill, i);

                StackPanel inner;
                inner.Orientation(Orientation::Horizontal);
                inner.Spacing(6.0);
                inner.HorizontalAlignment(HorizontalAlignment::Center);
                inner.VerticalAlignment(VerticalAlignment::Center);
                inner.IsHitTestVisible(false);

                Detail::XamlEllipse dot;
                dot.Width(6.0);
                dot.Height(6.0);
                dot.VerticalAlignment(VerticalAlignment::Center);
                dot.Visibility(item.showStatusDot ? Visibility::Visible : Visibility::Collapsed);
                inner.Children().Append(dot);

                TextBlock text;
                text.Text(winrt::hstring(item.label));
                text.FontSize(13.0);
                text.TextTrimming(TextTrimming::CharacterEllipsis);
                text.MaxLines(1);
                text.VerticalAlignment(VerticalAlignment::Center);
                inner.Children().Append(text);

                pill.Child(inner);

                std::wstring tip = item.tooltip.empty() ? item.label : item.tooltip;
                Automation::AutomationProperties::SetName(pill, winrt::hstring(tip));
                if (!item.tooltip.empty())
                {
                    ToolTipService::SetToolTip(pill, winrt::box_value(winrt::hstring(item.tooltip)));
                }

                Slot slot;
                slot.pill = pill;
                slot.dot = dot;
                slot.label = text;
                m_state->slots.push_back(slot);

                pill.PointerEntered([weakState, i](auto const&, auto const&) {
                    if (auto s = weakState.lock())
                    {
                        if (i >= 0 && i < static_cast<int>(s->slots.size()))
                        {
                            s->slots[static_cast<size_t>(i)].hovered = true;
                            RefreshSlotVisuals(*s);
                        }
                    }
                });

                pill.PointerExited([weakState, i](auto const&, auto const&) {
                    if (auto s = weakState.lock())
                    {
                        if (i >= 0 && i < static_cast<int>(s->slots.size()))
                        {
                            s->slots[static_cast<size_t>(i)].hovered = false;
                            s->slots[static_cast<size_t>(i)].pressed = false;
                            RefreshSlotVisuals(*s);
                        }
                    }
                });

                pill.PointerPressed([weakState, i](auto const&, PointerRoutedEventArgs const& args) {
                    if (auto s = weakState.lock())
                    {
                        if (i < 0 || i >= static_cast<int>(s->slots.size()))
                        {
                            return;
                        }
                        auto& slotRef = s->slots[static_cast<size_t>(i)];
                        if (!Detail::IsPrimaryPointerPress(args, slotRef.pill))
                        {
                            return;
                        }
                        slotRef.pressed = true;
                        slotRef.pill.CapturePointer(args.Pointer());
                        args.Handled(true);
                    }
                });

                pill.PointerReleased([weakState, i](auto const&, PointerRoutedEventArgs const& args) {
                    std::function<void(int)> callback;
                    bool shouldNotify = false;
                    if (auto s = weakState.lock())
                    {
                        if (i < 0 || i >= static_cast<int>(s->slots.size()))
                        {
                            return;
                        }
                        auto& slotRef = s->slots[static_cast<size_t>(i)];
                        if (!slotRef.pressed)
                        {
                            return;
                        }
                        slotRef.pressed = false;
                        slotRef.pill.ReleasePointerCapture(args.Pointer());
                        bool inside = Detail::IsPointerInside(args, slotRef.pill);
                        args.Handled(true);
                        if (inside && s->selectedIndex != i)
                        {
                            s->selectedIndex = i;
                            RefreshSlotVisuals(*s);
                            UpdateIndicator(*s, true);
                            callback = s->onSelectionChanged;
                            shouldNotify = static_cast<bool>(callback);
                        }
                    }
                    if (shouldNotify)
                    {
                        callback(i);
                    }
                });

                auto cancelSlot = [weakState, i](auto const&, auto const&) {
                    if (auto s = weakState.lock())
                    {
                        if (i >= 0 && i < static_cast<int>(s->slots.size()))
                        {
                            s->slots[static_cast<size_t>(i)].pressed = false;
                        }
                    }
                };
                pill.PointerCanceled(cancelSlot);
                pill.PointerCaptureLost(cancelSlot);

                m_state->grid.Children().Append(pill);
            }

            m_state->hasLaidOut = false;
            RefreshSlotVisuals(*m_state);
            UpdateIndicator(*m_state, false);
        }

        void SetLabels(std::vector<std::wstring> const& labels, int selectedIndex = 0)
        {
            std::vector<Item> items;
            items.reserve(labels.size());
            for (auto const& l : labels)
            {
                items.push_back(Item{ l, false, false, {} });
            }
            SetItems(std::move(items), selectedIndex);
        }

        void SetSelectedIndex(int index, bool notify = false)
        {
            if (!m_state || m_state->items.empty())
            {
                return;
            }
            int clamped = std::clamp(index, 0, static_cast<int>(m_state->items.size()) - 1);
            bool changed = (clamped != m_state->selectedIndex);
            m_state->selectedIndex = clamped;
            RefreshSlotVisuals(*m_state);
            UpdateIndicator(*m_state, changed);
            if (notify && changed && m_state->onSelectionChanged)
            {
                m_state->onSelectionChanged(clamped);
            }
        }

        int SelectedIndex() const
        {
            return m_state ? m_state->selectedIndex : -1;
        }

        void ApplyPalette(UiPalette const& palette)
        {
            if (!m_state || !m_state->root)
            {
                return;
            }
            m_state->palette = palette;
            m_state->root.Background(Ui::Brush(palette.GlassFill));
            m_state->root.BorderBrush(CreateGlassRimBrush(palette));
            if (m_state->indicator)
            {
                m_state->indicator.Background(Ui::Brush(palette.InkCapsuleFill));
            }
            RefreshSlotVisuals(*m_state);
        }

        void OnSelectionChanged(std::function<void(int)> callback)
        {
            if (m_state)
            {
                m_state->onSelectionChanged = std::move(callback);
            }
        }

    private:
        static constexpr double kTrackInset = 3.0;

        struct Slot
        {
            winrt::Microsoft::UI::Xaml::Controls::Border pill{ nullptr };
            Detail::XamlEllipse dot{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock label{ nullptr };
            bool hovered{ false };
            bool pressed{ false };
        };

        struct State
        {
            UiPalette palette{};
            double height{ 38.0 };
            bool equalWidth{ true };
            bool hasLaidOut{ false };
            int selectedIndex{ -1 };
            std::vector<Item> items;
            std::vector<Slot> slots;
            winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Grid hostGrid{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border indicator{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Grid grid{ nullptr };
            std::function<void(int)> onSelectionChanged;
        };

        static void UpdateIndicator(State& s, bool animate)
        {
            using namespace winrt::Microsoft::UI::Xaml;

            if (!s.indicator || !s.grid)
            {
                return;
            }
            int count = static_cast<int>(s.slots.size());
            if (count <= 0 || s.selectedIndex < 0 || s.selectedIndex >= count)
            {
                s.indicator.Visibility(Visibility::Collapsed);
                return;
            }

            double targetWidth = 0.0;
            double targetX = 0.0;
            auto const& slot = s.slots[static_cast<size_t>(s.selectedIndex)];
            double slotW = slot.pill ? slot.pill.ActualWidth() : 0.0;
            if (slotW > 0.5)
            {
                targetWidth = slotW;
                targetX = static_cast<double>(slot.pill.ActualOffset().x);
            }
            else if (s.equalWidth && s.grid.ActualWidth() > 0.5)
            {
                double spacing = 2.0;
                targetWidth = std::max(0.0, (s.grid.ActualWidth() - spacing * (count - 1)) / static_cast<double>(count));
                targetX = static_cast<double>(s.selectedIndex) * (targetWidth + spacing);
            }
            else
            {
                return;
            }

            if (animate && s.hasLaidOut)
            {
                Vector3Transition trans;
                trans.Duration(std::chrono::milliseconds(220));
                trans.Components(Vector3TransitionComponents::X);
                s.indicator.TranslationTransition(trans);
            }
            else
            {
                s.indicator.TranslationTransition(nullptr);
            }

            s.indicator.Width(targetWidth);
            s.indicator.Translation({ static_cast<float>(targetX), 0.0f, 0.0f });
            s.indicator.Visibility(Visibility::Visible);
            s.hasLaidOut = true;
        }

        static void RefreshSlotVisuals(State const& s)
        {
            using winrt::Windows::UI::Text::FontWeights;

            auto const& p = s.palette;
            auto hoverWash = Ui::WithAlpha(p.Ink, p.IsDark ? 0.08 : 0.05);
            auto transparent = Ui::Rgba(0, 0, 0, 0);

            for (size_t i = 0; i < s.slots.size() && i < s.items.size(); ++i)
            {
                bool selected = (static_cast<int>(i) == s.selectedIndex);
                auto const& slot = s.slots[i];
                auto const& item = s.items[i];

                if (selected)
                {
                    slot.pill.Background(Ui::Brush(transparent));
                    slot.label.Foreground(Ui::Brush(p.InkCapsuleText));
                    slot.label.FontWeight(FontWeights::SemiBold());
                }
                else
                {
                    slot.pill.Background(Ui::Brush(slot.hovered ? hoverWash : transparent));
                    slot.label.Foreground(Ui::Brush(p.Titanium));
                    slot.label.FontWeight(FontWeights::Medium());
                }

                if (item.showStatusDot)
                {
                    slot.dot.Fill(Ui::Brush(item.isOnline ? p.Jade : p.Titanium2));
                }
            }
        }

        std::shared_ptr<State> m_state;
    };

    // =========================================================================
    // 8. 自绘精密单色光学滑块（1:1 复刻 DesignSystem.swift PrecisionSlider，彻底替代蓝色 Slider）
    // =========================================================================

    class PrecisionSlider
    {
    public:
        PrecisionSlider() = default;

        explicit PrecisionSlider(UiPalette const& palette, double minValue = 0.0, double maxValue = 100.0)
            : m_state(std::make_shared<State>())
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            using namespace winrt::Microsoft::UI::Xaml::Input;

            m_state->palette = palette;
            m_state->minValue = minValue;
            m_state->maxValue = (maxValue > minValue) ? maxValue : (minValue + 1.0);
            m_state->value = m_state->minValue;

            // 外层透明热区 Grid（高 26 DIP，非空透明刷确保空白区命中指针事件）
            m_state->root = Grid();
            m_state->root.Height(26.0);
            m_state->root.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_state->root.Background(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));

            // 1. 背景胶囊轨道（高 6 DIP，圆角 3）
            m_state->trackBg = Border();
            m_state->trackBg.Height(kTrackHeight);
            m_state->trackBg.CornerRadius(UniformRadius(kTrackHeight * 0.5));
            m_state->trackBg.BorderThickness(UniformThickness(1.0));
            m_state->trackBg.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_state->trackBg.VerticalAlignment(VerticalAlignment::Center);
            m_state->trackBg.IsHitTestVisible(false);
            m_state->root.Children().Append(m_state->trackBg);

            // 2. 左侧激活进度胶囊（高 6 DIP，圆角 3）
            m_state->trackFill = Border();
            m_state->trackFill.Height(kTrackHeight);
            m_state->trackFill.CornerRadius(UniformRadius(kTrackHeight * 0.5));
            m_state->trackFill.HorizontalAlignment(HorizontalAlignment::Left);
            m_state->trackFill.VerticalAlignment(VerticalAlignment::Center);
            m_state->trackFill.IsHitTestVisible(false);
            m_state->root.Children().Append(m_state->trackFill);

            // 3. 纯白圆形滑块 Thumb（空闲 16×16 → 按住拖拽微放大 18×18）
            m_state->thumb = Border();
            m_state->thumb.Width(kThumbIdleSize);
            m_state->thumb.Height(kThumbIdleSize);
            m_state->thumb.CornerRadius(UniformRadius(kThumbIdleSize * 0.5));
            m_state->thumb.BorderThickness(UniformThickness(1.0));
            m_state->thumb.HorizontalAlignment(HorizontalAlignment::Left);
            m_state->thumb.VerticalAlignment(VerticalAlignment::Center);
            m_state->thumb.IsHitTestVisible(false);
            m_state->root.Children().Append(m_state->thumb);

            std::weak_ptr<State> weakState = m_state;

            m_state->root.SizeChanged([weakState](auto const&, SizeChangedEventArgs const& args) {
                if (auto s = weakState.lock())
                {
                    s->trackWidth = static_cast<double>(args.NewSize().Width);
                    UpdateLayout(*s);
                }
            });

            m_state->root.PointerPressed([weakState](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(bool)> editCb;
                std::function<void(double)> valueCb;
                double newVal = 0.0;
                {
                    auto s = weakState.lock();
                    if (!s || !s->enabled || !Detail::IsPrimaryPointerPress(args, s->root))
                    {
                        return;
                    }
                    s->root.CapturePointer(args.Pointer());
                    s->dragging = true;
                    double x = static_cast<double>(args.GetCurrentPoint(s->root).Position().X);
                    newVal = ValueFromX(*s, x);
                    s->value = newVal;
                    UpdateLayout(*s);
                    editCb = s->onEditingChanged;
                    valueCb = s->onValueChanged;
                    args.Handled(true);
                }
                if (editCb)
                {
                    editCb(true);
                }
                if (valueCb)
                {
                    valueCb(newVal);
                }
            });

            m_state->root.PointerMoved([weakState](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double)> valueCb;
                double newVal = 0.0;
                bool emit = false;
                {
                    auto s = weakState.lock();
                    if (!s || !s->dragging || !s->enabled)
                    {
                        return;
                    }
                    double x = static_cast<double>(args.GetCurrentPoint(s->root).Position().X);
                    newVal = ValueFromX(*s, x);
                    if (std::abs(newVal - s->value) > 1e-6)
                    {
                        s->value = newVal;
                        UpdateLayout(*s);
                        valueCb = s->onValueChanged;
                        emit = static_cast<bool>(valueCb);
                    }
                    args.Handled(true);
                }
                if (emit)
                {
                    valueCb(newVal);
                }
            });

            m_state->root.PointerReleased([weakState](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double)> valueCb;
                std::function<void(bool)> editCb;
                double finalVal = 0.0;
                bool emitValue = false;
                {
                    auto s = weakState.lock();
                    if (!s || !s->dragging)
                    {
                        return;
                    }
                    if (s->enabled)
                    {
                        double x = static_cast<double>(args.GetCurrentPoint(s->root).Position().X);
                        finalVal = ValueFromX(*s, x);
                        if (std::abs(finalVal - s->value) > 1e-6)
                        {
                            s->value = finalVal;
                            valueCb = s->onValueChanged;
                            emitValue = static_cast<bool>(valueCb);
                        }
                    }
                    s->dragging = false;
                    s->root.ReleasePointerCapture(args.Pointer());
                    UpdateLayout(*s);
                    editCb = s->onEditingChanged;
                    args.Handled(true);
                }
                if (emitValue)
                {
                    valueCb(finalVal);
                }
                if (editCb)
                {
                    editCb(false);
                }
            });

            auto finishDragOnCancel = [weakState](auto const&, auto const&) {
                std::function<void(bool)> editCb;
                {
                    auto s = weakState.lock();
                    if (!s || !s->dragging)
                    {
                        return;
                    }
                    s->dragging = false;
                    UpdateLayout(*s);
                    editCb = s->onEditingChanged;
                }
                if (editCb)
                {
                    editCb(false);
                }
            };
            m_state->root.PointerCanceled(finishDragOnCancel);
            m_state->root.PointerCaptureLost(finishDragOnCancel);

            m_state->root.PointerWheelChanged([weakState](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(double)> valueCb;
                std::function<void(bool)> editCb;
                double newVal = 0.0;
                bool changed = false;
                {
                    auto s = weakState.lock();
                    if (!s || !s->enabled || !s->wheelEnabled || s->dragging)
                    {
                        return;
                    }
                    int delta = args.GetCurrentPoint(s->root).Properties().MouseWheelDelta();
                    if (delta == 0)
                    {
                        return;
                    }
                    bool shiftDown = (static_cast<uint32_t>(args.KeyModifiers()) &
                        static_cast<uint32_t>(winrt::Windows::System::VirtualKeyModifiers::Shift)) != 0;
                    double stepPerNotch = shiftDown ? 1.0 : 2.0;
                    double deltaVal = (static_cast<double>(delta) / 120.0) * stepPerNotch;
                    newVal = std::clamp(s->value + deltaVal, s->minValue, s->maxValue);
                    if (std::abs(newVal - s->value) > 1e-6)
                    {
                        s->value = newVal;
                        UpdateLayout(*s);
                        valueCb = s->onValueChanged;
                        editCb = s->onEditingChanged;
                        changed = true;
                    }
                    args.Handled(true);
                }
                if (changed)
                {
                    if (valueCb)
                    {
                        valueCb(newVal);
                    }
                    if (editCb)
                    {
                        editCb(false);
                    }
                }
            });

            ApplyPalette(palette);
        }

        winrt::Microsoft::UI::Xaml::Controls::Grid Root() const
        {
            return m_state ? m_state->root : winrt::Microsoft::UI::Xaml::Controls::Grid{ nullptr };
        }

        void SetValue(double value)
        {
            if (!m_state)
            {
                return;
            }
            m_state->value = std::clamp(value, m_state->minValue, m_state->maxValue);
            UpdateLayout(*m_state);
        }

        double Value() const
        {
            return m_state ? m_state->value : 0.0;
        }

        void SetRange(double minValue, double maxValue)
        {
            if (!m_state)
            {
                return;
            }
            m_state->minValue = minValue;
            m_state->maxValue = (maxValue > minValue) ? maxValue : (minValue + 1.0);
            m_state->value = std::clamp(m_state->value, m_state->minValue, m_state->maxValue);
            UpdateLayout(*m_state);
        }

        void SetEnabled(bool enabled)
        {
            if (!m_state)
            {
                return;
            }
            m_state->enabled = enabled;
            if (!enabled)
            {
                m_state->dragging = false;
            }
            ApplyPalette(m_state->palette);
            UpdateLayout(*m_state);
        }

        void SetWheelEnabled(bool enabled)
        {
            if (!m_state)
            {
                return;
            }
            m_state->wheelEnabled = enabled;
        }

        bool IsEnabled() const
        {
            return m_state && m_state->enabled;
        }

        bool IsDragging() const
        {
            return m_state && m_state->dragging;
        }

        void ApplyPalette(UiPalette const& palette)
        {
            if (!m_state || !m_state->root)
            {
                return;
            }
            m_state->palette = palette;
            bool enabled = m_state->enabled;

            m_state->root.Opacity(enabled ? 1.0 : 0.55);
            m_state->trackBg.Background(Ui::Brush(palette.Tile));
            m_state->trackBg.BorderBrush(Ui::Brush(palette.Hairline));
            m_state->trackFill.Background(Ui::Brush(
                enabled ? palette.Ink : Ui::WithAlpha(palette.Titanium2, 0.45)));
            m_state->thumb.Background(Ui::Brush(Ui::Rgb(0xFF, 0xFF, 0xFF)));
            m_state->thumb.BorderBrush(Ui::Brush(
                Ui::WithAlpha(palette.Ink, enabled ? 0.18 : 0.08)));
        }

        void SetAccessibleName(std::wstring const& name)
        {
            if (m_state && m_state->root)
            {
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    m_state->root, winrt::hstring(name));
            }
        }

        void OnValueChanged(std::function<void(double)> callback)
        {
            if (m_state)
            {
                m_state->onValueChanged = std::move(callback);
            }
        }

        void OnEditingChanged(std::function<void(bool)> callback)
        {
            if (m_state)
            {
                m_state->onEditingChanged = std::move(callback);
            }
        }

    private:
        static constexpr double kTrackHeight = 6.0;
        static constexpr double kThumbIdleSize = 16.0;
        static constexpr double kThumbDragSize = 18.0;

        struct State
        {
            UiPalette palette{};
            double minValue{ 0.0 };
            double maxValue{ 100.0 };
            double value{ 0.0 };
            double trackWidth{ 0.0 };
            bool enabled{ true };
            bool wheelEnabled{ true };
            bool dragging{ false };
            winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border trackBg{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border trackFill{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border thumb{ nullptr };
            std::function<void(double)> onValueChanged;
            std::function<void(bool)> onEditingChanged;
        };

        static double CurrentWidth(State const& s)
        {
            if (s.trackWidth > 1.0)
            {
                return s.trackWidth;
            }
            return s.root ? s.root.ActualWidth() : 0.0;
        }

        static double ValueFromX(State const& s, double x)
        {
            double width = CurrentWidth(s);
            double thumbSize = s.dragging ? kThumbDragSize : kThumbIdleSize;
            double usable = std::max(1.0, width - thumbSize);
            double ratio = std::clamp((x - thumbSize * 0.5) / usable, 0.0, 1.0);
            return s.minValue + ratio * (s.maxValue - s.minValue);
        }

        static void UpdateLayout(State const& s)
        {
            if (!s.trackFill || !s.thumb)
            {
                return;
            }

            double thumbSize = s.dragging ? kThumbDragSize : kThumbIdleSize;
            s.thumb.Width(thumbSize);
            s.thumb.Height(thumbSize);
            s.thumb.CornerRadius(UniformRadius(thumbSize * 0.5));

            double width = CurrentWidth(s);
            if (width <= 1.0)
            {
                return;
            }

            double span = s.maxValue - s.minValue;
            double fraction = (span > 0.0)
                ? std::clamp((s.value - s.minValue) / span, 0.0, 1.0)
                : 0.0;

            double usable = std::max(0.0, width - thumbSize);
            double thumbLeft = usable * fraction;
            double thumbCenterX = thumbLeft + thumbSize * 0.5;
            double fillWidth = std::clamp(thumbCenterX, kTrackHeight, width);

            s.trackFill.Width(fillWidth);
            s.thumb.Margin(winrt::Microsoft::UI::Xaml::Thickness{ thumbLeft, 0.0, 0.0, 0.0 });
        }

        std::shared_ptr<State> m_state;
    };

    // =========================================================================
    // 9. 自绘 40×24 单色胶囊开关（彻底替代 WinUI 蓝色 ToggleSwitch）
    // =========================================================================

    class InkToggle
    {
    public:
        InkToggle() = default;

        explicit InkToggle(UiPalette const& palette, bool initialOn = false, bool useJadeWhenOn = false)
            : m_state(std::make_shared<State>())
        {
            using namespace winrt::Microsoft::UI::Xaml;
            using namespace winrt::Microsoft::UI::Xaml::Controls;
            using namespace winrt::Microsoft::UI::Xaml::Input;

            m_state->palette = palette;
            m_state->isOn = initialOn;
            m_state->useJadeWhenOn = useJadeWhenOn;

            m_state->root = Border();
            m_state->root.Width(kWidth);
            m_state->root.Height(kHeight);
            m_state->root.CornerRadius(UniformRadius(kHeight * 0.5));
            m_state->root.BorderThickness(UniformThickness(1.0));
            m_state->root.VerticalAlignment(VerticalAlignment::Center);

            m_state->knob = Border();
            m_state->knob.Width(kKnobSize);
            m_state->knob.Height(kKnobSize);
            m_state->knob.CornerRadius(UniformRadius(kKnobSize * 0.5));
            m_state->knob.VerticalAlignment(VerticalAlignment::Center);
            m_state->knob.IsHitTestVisible(false);
            m_state->root.Child(m_state->knob);

            std::weak_ptr<State> weakState = m_state;

            m_state->root.PointerPressed([weakState](auto const&, PointerRoutedEventArgs const& args) {
                if (auto s = weakState.lock())
                {
                    if (!s->enabled || !Detail::IsPrimaryPointerPress(args, s->root))
                    {
                        return;
                    }
                    s->pressed = true;
                    s->root.CapturePointer(args.Pointer());
                    args.Handled(true);
                }
            });

            m_state->root.PointerReleased([weakState](auto const&, PointerRoutedEventArgs const& args) {
                std::function<void(bool)> cb;
                bool toggledState = false;
                bool emit = false;
                {
                    auto s = weakState.lock();
                    if (!s || !s->pressed)
                    {
                        return;
                    }
                    s->pressed = false;
                    s->root.ReleasePointerCapture(args.Pointer());
                    bool inside = s->enabled && Detail::IsPointerInside(args, s->root);
                    args.Handled(true);
                    if (inside)
                    {
                        s->isOn = !s->isOn;
                        toggledState = s->isOn;
                        RefreshVisuals(*s);
                        cb = s->onToggled;
                        emit = static_cast<bool>(cb);
                    }
                }
                if (emit)
                {
                    cb(toggledState);
                }
            });

            auto cancelPress = [weakState](auto const&, auto const&) {
                if (auto s = weakState.lock())
                {
                    s->pressed = false;
                }
            };
            m_state->root.PointerCanceled(cancelPress);
            m_state->root.PointerCaptureLost(cancelPress);

            RefreshVisuals(*m_state);
        }

        winrt::Microsoft::UI::Xaml::Controls::Border Root() const
        {
            return m_state ? m_state->root : winrt::Microsoft::UI::Xaml::Controls::Border{ nullptr };
        }

        void SetIsOn(bool isOn, bool notify = false)
        {
            if (!m_state)
            {
                return;
            }
            bool changed = (m_state->isOn != isOn);
            m_state->isOn = isOn;
            RefreshVisuals(*m_state);
            if (notify && changed && m_state->onToggled)
            {
                m_state->onToggled(isOn);
            }
        }

        bool IsOn() const
        {
            return m_state && m_state->isOn;
        }

        void SetEnabled(bool enabled)
        {
            if (!m_state)
            {
                return;
            }
            m_state->enabled = enabled;
            if (!enabled)
            {
                m_state->pressed = false;
            }
            RefreshVisuals(*m_state);
        }

        bool IsEnabled() const
        {
            return m_state && m_state->enabled;
        }

        void SetUseJadeWhenOn(bool useJade)
        {
            if (!m_state)
            {
                return;
            }
            m_state->useJadeWhenOn = useJade;
            RefreshVisuals(*m_state);
        }

        void SetAccessibleName(std::wstring const& name)
        {
            if (m_state && m_state->root)
            {
                winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                    m_state->root, winrt::hstring(name));
            }
        }

        void OnToggled(std::function<void(bool)> callback)
        {
            if (m_state)
            {
                m_state->onToggled = std::move(callback);
            }
        }

        void ApplyPalette(UiPalette const& palette)
        {
            if (!m_state)
            {
                return;
            }
            m_state->palette = palette;
            RefreshVisuals(*m_state);
        }

    private:
        static constexpr double kWidth = 40.0;
        static constexpr double kHeight = 24.0;
        static constexpr double kKnobSize = 18.0;

        struct State
        {
            UiPalette palette{};
            bool isOn{ false };
            bool useJadeWhenOn{ false };
            bool enabled{ true };
            bool pressed{ false };
            winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::Border knob{ nullptr };
            std::function<void(bool)> onToggled;
        };

        static void RefreshVisuals(State const& s)
        {
            using namespace winrt::Microsoft::UI::Xaml;

            if (!s.root || !s.knob)
            {
                return;
            }

            auto const& p = s.palette;
            s.root.Opacity(s.enabled ? 1.0 : 0.45);

            if (!s.isOn)
            {
                s.root.Background(Ui::Brush(p.Tile));
                s.root.BorderBrush(Ui::Brush(p.Hairline));
                s.knob.Background(Ui::Brush(Ui::Rgb(0xFF, 0xFF, 0xFF)));
                s.knob.HorizontalAlignment(HorizontalAlignment::Left);
                // 1px 描边 + 2px 外边距 = 距胶囊外边缘精确 3px
                s.knob.Margin(Thickness{ 2.0, 0.0, 0.0, 0.0 });
            }
            else
            {
                auto trackColor = s.useJadeWhenOn ? p.Jade : p.InkCapsuleFill;
                auto knobColor = s.useJadeWhenOn ? Ui::Rgb(0xFF, 0xFF, 0xFF) : p.InkCapsuleText;
                s.root.Background(Ui::Brush(trackColor));
                s.root.BorderBrush(Ui::Brush(Ui::Rgba(0, 0, 0, 0)));
                s.knob.Background(Ui::Brush(knobColor));
                s.knob.HorizontalAlignment(HorizontalAlignment::Right);
                s.knob.Margin(Thickness{ 0.0, 0.0, 2.0, 0.0 });
            }
        }

        std::shared_ptr<State> m_state;
    };

    // =========================================================================
    // 10. 墨黑主胶囊按钮 & 语义状态胶囊（StatusPill）
    // =========================================================================

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateInkCapsuleButton(
        std::wstring const& label,
        UiPalette const& p,
        std::function<void()> onClick,
        bool prominent = true,
        double height = 34.0,
        wchar_t const* leadingGlyph = nullptr)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using namespace winrt::Microsoft::UI::Xaml::Input;
        using winrt::Windows::UI::Text::FontWeights;

        struct CapsuleButtonState
        {
            UiPalette palette;
            bool prominent{ true };
            bool hovering{ false };
            bool pressed{ false };
            std::function<void()> onClick;
        };

        auto state = std::make_shared<CapsuleButtonState>();
        state->palette = p;
        state->prominent = prominent;
        state->onClick = std::move(onClick);

        Border button;
        button.Height(height);
        button.CornerRadius(UniformRadius(height * 0.5));
        button.Padding(Thickness{ 16.0, 0.0, 16.0, 0.0 });
        button.BorderThickness(UniformThickness(1.0));
        button.VerticalAlignment(VerticalAlignment::Center);
        button.Background(Ui::Brush(prominent ? p.InkCapsuleFill : p.Tile));
        button.BorderBrush(Ui::Brush(prominent ? Ui::Rgba(0, 0, 0, 0) : p.Hairline));

        StackPanel content;
        content.Orientation(Orientation::Horizontal);
        content.Spacing(6.0);
        content.HorizontalAlignment(HorizontalAlignment::Center);
        content.VerticalAlignment(VerticalAlignment::Center);
        content.IsHitTestVisible(false);

        auto fgBrush = Ui::Brush(prominent ? p.InkCapsuleText : p.Ink);

        if (leadingGlyph != nullptr && leadingGlyph[0] != L'\0')
        {
            FontIcon icon;
            icon.FontFamily(IconFontFamily());
            icon.Glyph(winrt::hstring(leadingGlyph));
            icon.FontSize(13.0);
            icon.Foreground(fgBrush);
            icon.VerticalAlignment(VerticalAlignment::Center);
            content.Children().Append(icon);
        }

        TextBlock text;
        text.Text(winrt::hstring(label));
        text.FontSize(13.0);
        text.FontWeight(FontWeights::SemiBold());
        text.Foreground(fgBrush);
        text.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(text);

        button.Child(content);
        Automation::AutomationProperties::SetName(button, winrt::hstring(label));

        auto updateVisual = [state](Border const& target) {
            if (!target)
            {
                return;
            }
            if (state->prominent)
            {
                target.Background(Ui::Brush(state->palette.InkCapsuleFill));
                target.Opacity(state->pressed ? 0.78 : (state->hovering ? 0.94 : 1.0));
            }
            else
            {
                target.Background(Ui::Brush(state->hovering ? state->palette.TileHover : state->palette.Tile));
                target.Opacity(state->pressed ? 0.80 : 1.0);
            }
        };

        auto weakButton = winrt::make_weak(button);

        button.PointerEntered([state, weakButton, updateVisual](auto const&, auto const&) {
            state->hovering = true;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        });

        button.PointerExited([state, weakButton, updateVisual](auto const&, auto const&) {
            state->hovering = false;
            state->pressed = false;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        });

        button.PointerPressed([state, weakButton, updateVisual](auto const&, PointerRoutedEventArgs const& args) {
            auto strong = weakButton.get();
            if (!strong || !Detail::IsPrimaryPointerPress(args, strong))
            {
                return;
            }
            state->pressed = true;
            strong.CapturePointer(args.Pointer());
            updateVisual(strong);
            args.Handled(true);
        });

        button.PointerReleased([state, weakButton, updateVisual](auto const&, PointerRoutedEventArgs const& args) {
            auto strong = weakButton.get();
            if (!strong || !state->pressed)
            {
                return;
            }
            state->pressed = false;
            strong.ReleasePointerCapture(args.Pointer());
            bool inside = Detail::IsPointerInside(args, strong);
            updateVisual(strong);
            args.Handled(true);
            if (inside && state->onClick)
            {
                state->onClick();
            }
        });

        auto cancelPress = [state, weakButton, updateVisual](auto const&, auto const&) {
            if (!state->pressed)
            {
                return;
            }
            state->pressed = false;
            if (auto strong = weakButton.get())
            {
                updateVisual(strong);
            }
        };
        button.PointerCanceled(cancelPress);
        button.PointerCaptureLost(cancelPress);

        return button;
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateStatusPill(
        std::wstring const& text,
        bool isOnline,
        UiPalette const& p,
        bool isError = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;
        using winrt::Windows::UI::Text::FontWeights;

        winrt::Windows::UI::Color bgColor{};
        winrt::Windows::UI::Color dotColor{};
        winrt::Windows::UI::Color fgColor{};

        if (isError)
        {
            bgColor = p.EmberWash;
            dotColor = p.Ember;
            fgColor = p.EmberText;
        }
        else if (isOnline)
        {
            bgColor = p.JadeWash;
            dotColor = p.Jade;
            fgColor = p.JadeText;
        }
        else
        {
            bgColor = p.Tile;
            dotColor = p.Titanium2;
            fgColor = p.Titanium;
        }

        Border pill;
        pill.CornerRadius(UniformRadius(14.0));
        pill.Padding(Thickness{ 9.0, 4.0, 9.0, 4.0 });
        pill.Background(Ui::Brush(bgColor));
        pill.HorizontalAlignment(HorizontalAlignment::Left);
        pill.VerticalAlignment(VerticalAlignment::Center);

        StackPanel row;
        row.Orientation(Orientation::Horizontal);
        row.Spacing(5.0);
        row.VerticalAlignment(VerticalAlignment::Center);

        Detail::XamlEllipse dot;
        dot.Width(6.0);
        dot.Height(6.0);
        dot.Fill(Ui::Brush(dotColor));
        dot.VerticalAlignment(VerticalAlignment::Center);
        row.Children().Append(dot);

        TextBlock label;
        label.Text(winrt::hstring(text));
        label.FontSize(11.5);
        label.FontWeight(FontWeights::SemiBold());
        label.Foreground(Ui::Brush(fgColor));
        label.MaxLines(1);
        label.TextTrimming(TextTrimming::CharacterEllipsis);
        label.VerticalAlignment(VerticalAlignment::Center);
        SetTabularDigits(label);
        row.Children().Append(label);

        pill.Child(row);
        return pill;
    }

    // -------------------------------------------------------------------------
    // 主机系统桌面布局剪影（方案 A · 精工线框，与 macOS HostOSLogo.swift 像素对齐）
    // - macOS：外框顶部通栏菜单栏 + 底部居中悬浮 Dock 胶囊
    // - Windows：外框顶部留空 + 底部贯穿左右边缘的实心任务栏
    // 100% 纯 Border + Grid 布局原语，零第三方商标、零 XamlReader、零 wingdi 宏冲突。
    // -------------------------------------------------------------------------
    struct DesktopSilhouetteElements
    {
        winrt::Microsoft::UI::Xaml::Controls::Border root{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border macMenuBar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border macDockBar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border winTaskBar{ nullptr };
    };

    inline void UpdateDesktopSilhouette(
        DesktopSilhouetteElements& el,
        double widthDip,
        bool isMac,
        winrt::Windows::UI::Color const& tint)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        if (!el.root) return;

        double const w = std::max(14.0, widthDip);
        double const h = w * 0.75;
        double const smallFactor = (w <= 20.0) ? 1.20 : ((w <= 26.0) ? 1.12 : ((w <= 36.0) ? 1.04 : 0.96));
        double const strokeW = std::max(1.25, w * ((w <= 20.0) ? 0.072 : ((w <= 26.0) ? 0.064 : 0.056)));
        double const outerR = std::max(2.6, w * ((w <= 22.0) ? 0.135 : 0.120));
        double const innerR = std::max(1.0, outerR - strokeW);
        double const inW = std::max(2.0, w - strokeW * 2.0);
        double const inH = std::max(2.0, h - strokeW * 2.0);

        double const baseAlpha = static_cast<double>(tint.A) / 255.0;
        auto scaledAlpha = [&](double factor) {
            return Ui::WithAlpha(tint, baseAlpha * factor);
        };

        el.root.Width(w);
        el.root.Height(h);
        el.root.CornerRadius(UniformRadius(outerR));
        el.root.BorderThickness(UniformThickness(strokeW));
        el.root.BorderBrush(Ui::Brush(scaledAlpha(0.92)));
        el.root.Background(Ui::Brush(scaledAlpha(0.04)));

        if (isMac)
        {
            double const menuH = std::min(inH * 0.27, std::max(2.0, inH * 0.175 * smallFactor));
            double const dockH = std::min(inH * 0.28, std::max(2.2, inH * 0.185 * smallFactor));
            double const dockW = std::min(inW * 0.66, std::max(7.0, inW * 0.60));
            double const dockGap = std::max(1.3, std::min(3.2, inH * 0.115));

            if (el.macMenuBar)
            {
                el.macMenuBar.Height(menuH);
                el.macMenuBar.CornerRadius(CornerRadius{ innerR, innerR, 0.0, 0.0 });
                el.macMenuBar.Background(Ui::Brush(scaledAlpha(0.78)));
                el.macMenuBar.Visibility(Visibility::Visible);
            }
            if (el.macDockBar)
            {
                el.macDockBar.Width(dockW);
                el.macDockBar.Height(dockH);
                el.macDockBar.CornerRadius(UniformRadius(dockH * 0.5));
                el.macDockBar.Margin(Thickness{ 0.0, 0.0, 0.0, dockGap });
                el.macDockBar.Background(Ui::Brush(scaledAlpha(0.98)));
                el.macDockBar.Visibility(Visibility::Visible);
            }
            if (el.winTaskBar)
            {
                el.winTaskBar.Visibility(Visibility::Collapsed);
            }
        }
        else
        {
            double const taskH = std::min(inH * 0.38, std::max(3.4, inH * 0.295 * smallFactor));

            if (el.macMenuBar) el.macMenuBar.Visibility(Visibility::Collapsed);
            if (el.macDockBar) el.macDockBar.Visibility(Visibility::Collapsed);
            if (el.winTaskBar)
            {
                el.winTaskBar.Height(taskH);
                el.winTaskBar.CornerRadius(CornerRadius{ 0.0, 0.0, innerR, innerR });
                el.winTaskBar.Background(Ui::Brush(scaledAlpha(0.96)));
                el.winTaskBar.Visibility(Visibility::Visible);
            }
        }
    }

    inline DesktopSilhouetteElements CreateDesktopSilhouette(
        double widthDip,
        bool isMac,
        winrt::Windows::UI::Color const& tint)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        DesktopSilhouetteElements el;
        el.root = Border();
        el.root.Padding(Thickness{ 0.0, 0.0, 0.0, 0.0 });
        el.root.VerticalAlignment(VerticalAlignment::Center);
        el.root.HorizontalAlignment(HorizontalAlignment::Center);
        el.root.IsHitTestVisible(false);

        Grid inner;
        inner.HorizontalAlignment(HorizontalAlignment::Stretch);
        inner.VerticalAlignment(VerticalAlignment::Stretch);
        inner.IsHitTestVisible(false);

        el.macMenuBar = Border();
        el.macMenuBar.HorizontalAlignment(HorizontalAlignment::Stretch);
        el.macMenuBar.VerticalAlignment(VerticalAlignment::Top);
        el.macMenuBar.IsHitTestVisible(false);
        inner.Children().Append(el.macMenuBar);

        el.macDockBar = Border();
        el.macDockBar.HorizontalAlignment(HorizontalAlignment::Center);
        el.macDockBar.VerticalAlignment(VerticalAlignment::Bottom);
        el.macDockBar.IsHitTestVisible(false);
        inner.Children().Append(el.macDockBar);

        el.winTaskBar = Border();
        el.winTaskBar.HorizontalAlignment(HorizontalAlignment::Stretch);
        el.winTaskBar.VerticalAlignment(VerticalAlignment::Bottom);
        el.winTaskBar.IsHitTestVisible(false);
        inner.Children().Append(el.winTaskBar);

        el.root.Child(inner);
        UpdateDesktopSilhouette(el, widthDip, isMac, tint);
        return el;
    }

    inline winrt::Microsoft::UI::Xaml::Controls::Border CreateDesktopSilhouetteWell(
        bool isMac,
        UiPalette const& p,
        double wellSizeDip = 38.0,
        double iconWidthDip = 24.0,
        double radiusDip = 11.0,
        bool useSurfaceFill = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        Border well;
        well.Width(wellSizeDip);
        well.Height(wellSizeDip);
        well.CornerRadius(UniformRadius(radiusDip));
        well.Background(Ui::Brush(useSurfaceFill ? p.Surface : p.Tile));
        well.BorderThickness(UniformThickness(1.0));
        well.BorderBrush(Ui::Brush(p.Hairline));
        well.VerticalAlignment(VerticalAlignment::Center);
        well.HorizontalAlignment(HorizontalAlignment::Center);
        well.IsHitTestVisible(false);

        auto glyph = CreateDesktopSilhouette(iconWidthDip, isMac, Ui::WithAlpha(p.Ink, 0.90));
        well.Child(glyph.root);
        return well;
    }

    // 融合式屏幕排列画布桌面骨架叠加层（4A 方案，与 macOS DisplayDesktopSkeletonOverlay 对齐）
    inline winrt::Microsoft::UI::Xaml::Controls::Grid CreateDisplayDesktopSkeletonLayer(
        bool isMac,
        double screenWidthDip,
        double screenHeightDip,
        double cornerRadiusDip,
        double borderWidthDip,
        winrt::Windows::UI::Color const& tint,
        bool isInverted = false)
    {
        using namespace winrt::Microsoft::UI::Xaml;
        using namespace winrt::Microsoft::UI::Xaml::Controls;

        double const inW = std::max(8.0, screenWidthDip - borderWidthDip * 2.0);
        double const inH = std::max(8.0, screenHeightDip - borderWidthDip * 2.0);
        double const innerR = std::max(1.5, cornerRadiusDip - borderWidthDip);

        Grid layer;
        layer.HorizontalAlignment(HorizontalAlignment::Stretch);
        layer.VerticalAlignment(VerticalAlignment::Stretch);
        layer.IsHitTestVisible(false);

        if (isMac)
        {
            double const menuH = std::clamp(inH * 0.092, 4.0, 8.0);
            double const dockH = std::clamp(inH * 0.098, 4.2, 8.0);
            double const dockW = std::min(inW * 0.62, std::max(18.0, inW * 0.54));
            double const dockGap = std::clamp(inH * 0.060, 3.0, 5.5);

            Border menuBar;
            menuBar.Height(menuH);
            menuBar.HorizontalAlignment(HorizontalAlignment::Stretch);
            menuBar.VerticalAlignment(VerticalAlignment::Top);
            menuBar.CornerRadius(CornerRadius{ innerR, innerR, 0.0, 0.0 });
            menuBar.Background(Ui::Brush(Ui::WithAlpha(tint, isInverted ? 0.78 : 0.72)));
            menuBar.IsHitTestVisible(false);
            layer.Children().Append(menuBar);

            Border dockBar;
            dockBar.Width(dockW);
            dockBar.Height(dockH);
            dockBar.HorizontalAlignment(HorizontalAlignment::Center);
            dockBar.VerticalAlignment(VerticalAlignment::Bottom);
            dockBar.Margin(Thickness{ 0.0, 0.0, 0.0, dockGap });
            dockBar.CornerRadius(UniformRadius(dockH * 0.5));
            dockBar.Background(Ui::Brush(Ui::WithAlpha(tint, isInverted ? 0.94 : 0.88)));
            dockBar.IsHitTestVisible(false);
            layer.Children().Append(dockBar);
        }
        else
        {
            double const taskH = std::clamp(inH * 0.155, 6.5, 13.0);

            Border taskBar;
            taskBar.Height(taskH);
            taskBar.HorizontalAlignment(HorizontalAlignment::Stretch);
            taskBar.VerticalAlignment(VerticalAlignment::Bottom);
            taskBar.CornerRadius(CornerRadius{ 0.0, 0.0, innerR, innerR });
            taskBar.Background(Ui::Brush(Ui::WithAlpha(tint, isInverted ? 0.94 : 0.88)));
            taskBar.IsHitTestVisible(false);
            layer.Children().Append(taskBar);
        }

        return layer;
    }
}
