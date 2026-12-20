#pragma once

// Windows / WinUI 3 adapter over the pure C++20 UIThemeEngine.h.
// Translates ThemeSnapshot tokens, component slots, typography, material fallbacks,
// hybrid-neumorphism tactile relief rules, and D14 semantic tone roles into native
// WinUI 3 / Direct2D / GDI+ compatible types without mutating legacy UiTheme.h.
//
// Static compatibility target: MSVC /std:c++20 /EHsc /permissive- /utf-8 /W4.

#include "UIThemeEngine.h"
#include "UiTheme.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

namespace UIThemeWin
{
    namespace Detail
    {
        inline uint8_t ScaleAlpha(uint8_t alpha, double factor) noexcept
        {
            double clamped = (std::max)(0.0, (std::min)(1.0, factor));
            long scaled = std::lround(static_cast<double>(alpha) * clamped);
            if (scaled < 0) scaled = 0;
            if (scaled > 255) scaled = 255;
            return static_cast<uint8_t>(scaled);
        }

        inline winrt::Microsoft::UI::Xaml::Media::GradientStop MakeGradientStop(
            winrt::Windows::UI::Color const& color,
            double offset)
        {
            winrt::Microsoft::UI::Xaml::Media::GradientStop stop;
            stop.Color(color);
            stop.Offset(offset);
            return stop;
        }
    } // namespace Detail

    // =========================================================================
    // 1. Color Conversion (sRGB RGBA8 -> WinUI / GDI+ ARGB32 / Direct2D float)
    // =========================================================================

    // Windows::UI::Color field order is { A, R, G, B }.
    inline constexpr winrt::Windows::UI::Color ToWinUIColor(UITheme::ColorValue c) noexcept
    {
        return winrt::Windows::UI::Color{ c.a, c.r, c.g, c.b };
    }

    // Compatible with Gdiplus::Color(argb) and Win32 ARGB32 packing.
    inline constexpr uint32_t ToArgb32(UITheme::ColorValue c) noexcept
    {
        return c.ToArgb32();
    }

    struct D2DColorComponents
    {
        float r{ 0.0f };
        float g{ 0.0f };
        float b{ 0.0f };
        float a{ 1.0f };

        constexpr bool operator==(D2DColorComponents const&) const noexcept = default;
    };

    // Normalized [0.0f, 1.0f] sRGB channels for D2D1::ColorF(cc.r, cc.g, cc.b, cc.a).
    inline constexpr D2DColorComponents ToD2DColorComponents(UITheme::ColorValue c) noexcept
    {
        return D2DColorComponents{
            static_cast<float>(c.r) / 255.0f,
            static_cast<float>(c.g) / 255.0f,
            static_cast<float>(c.b) / 255.0f,
            static_cast<float>(c.a) / 255.0f
        };
    }

    inline winrt::Microsoft::UI::Xaml::Media::SolidColorBrush ToBrush(UITheme::ColorValue c)
    {
        return winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(ToWinUIColor(c));
    }

    // =========================================================================
    // 2. Semantic Focus & Theme Identity Helpers
    // =========================================================================

    inline bool IsHybridNeumorphism(UITheme::ThemeSnapshot const& snapshot) noexcept
    {
        return snapshot.themeId == "hybrid-neumorphism";
    }

    inline bool ShouldFallbackToSolid(UITheme::ThemeSnapshot const& snapshot) noexcept
    {
        return snapshot.environment.reduceTransparency
            || snapshot.environment.highContrast
            || !snapshot.environment.supportsGlass;
    }

    // Apply native blur once per window. Keep the gradient above the backdrop
    // and the opaque content cards above both, so text never inherits opacity.
    inline void ApplyWindowMaterial(
        winrt::Microsoft::UI::Xaml::Window const& window,
        winrt::Microsoft::UI::Xaml::Controls::Grid const& tint,
        UITheme::ThemeSnapshot const& snapshot)
    {
        using namespace winrt::Microsoft::UI::Xaml::Media;
        bool const glass = !IsHybridNeumorphism(snapshot) && !ShouldFallbackToSolid(snapshot)
            && !snapshot.isMinimalFallback && snapshot.tokens.materialFloating != UITheme::MaterialKind::Solid;
        tint.Opacity(1.0);
        try
        {
            auto const current = window.SystemBackdrop();
            if (glass)
            {
                if (!current) window.SystemBackdrop(DesktopAcrylicBackdrop());
                tint.Opacity(0.68);
            }
            else if (current) window.SystemBackdrop(nullptr);
        }
        catch (winrt::hresult_error const&)
        {
            // Unsupported composition or teardown: the fully opaque tint remains.
        }
    }

    inline UITheme::ColorValue FocusColor(UITheme::ThemeSnapshot const& snapshot) noexcept
    {
        return snapshot.tokens.Color("color.focus");
    }

    inline int EffectiveMotionMs(UITheme::ThemeSnapshot const& snapshot, int baseDurationMs) noexcept
    {
        if (snapshot.environment.reduceMotion)
        {
            return 0;
        }
        return (std::max)(0, baseDurationMs);
    }

    // =========================================================================
    // 3. Bridge ThemeSnapshot (23 Colors) -> Legacy UiPalette
    // =========================================================================

    inline UiPalette ToUiPalette(UITheme::ThemeSnapshot const& snapshot)
    {
        bool const isDark = (snapshot.effectiveMode == UITheme::ResolvedMode::Dark);
        bool const isHybrid = IsHybridNeumorphism(snapshot);
        bool const highContrast = snapshot.environment.highContrast;
        bool const useSolidGlassFallback = ShouldFallbackToSolid(snapshot)
            || snapshot.tokens.materialFloating == UITheme::MaterialKind::Solid;

        auto const& t = snapshot.tokens;
        UITheme::ColorValue const canvas        = isHybrid ? t.Color("color.canvas").WithAlpha(0xFF) : t.Color("color.canvas");
        UITheme::ColorValue const ice           = t.Color("color.ice");
        UITheme::ColorValue const silver        = t.Color("color.silver");
        UITheme::ColorValue const mint          = t.Color("color.mint");
        UITheme::ColorValue const surface       = isHybrid ? t.Color("color.surface").WithAlpha(0xFF) : t.Color("color.surface");
        UITheme::ColorValue const tile          = isHybrid ? t.Color("color.tile").WithAlpha(0xFF) : t.Color("color.tile");
        UITheme::ColorValue const hover         = isHybrid ? t.Color("color.hover").WithAlpha(0xFF) : t.Color("color.hover");
        UITheme::ColorValue const ink           = t.Color("color.ink");
        UITheme::ColorValue const secondary     = t.Color("color.secondary");
        UITheme::ColorValue const muted         = t.Color("color.muted");
        UITheme::ColorValue const selected      = t.Color("color.selected");
        UITheme::ColorValue const onSelected    = t.Color("color.onSelected");
        UITheme::ColorValue const focus         = t.Color("color.focus");
        UITheme::ColorValue const line          = t.Color("color.line");
        UITheme::ColorValue const rim           = t.Color("color.rim");
        UITheme::ColorValue const shadow        = t.Color("color.shadow");
        UITheme::ColorValue const positive      = t.Color("color.positive");
        UITheme::ColorValue const warning       = t.Color("color.warning");
        UITheme::ColorValue const error         = t.Color("color.error");
        UITheme::ColorValue const positiveText  = t.Color("color.positiveText");
        UITheme::ColorValue const warningText   = t.Color("color.warningText");
        UITheme::ColorValue const errorText     = t.Color("color.errorText");
        UITheme::ColorValue const glassFallback = t.Color("color.glassFallback");

        UITheme::ColorValue const effectiveGlassFill = useSolidGlassFallback
            ? glassFallback.WithAlpha(0xFF)
            : glassFallback;
        UITheme::ColorValue const effectiveGlassHover = useSolidGlassFallback
            ? hover.WithAlpha(0xFF)
            : hover.WithMinAlpha(isDark ? 0xEB : 0xE6);

        UiPalette p{};
        p.IsDark = isDark;
        p.HighContrast = highContrast;

        // Level 0 · Air canvas
        p.AirBase   = ToWinUIColor(canvas);
        p.AirIce    = ToWinUIColor(ice);
        p.AirSilver = ToWinUIColor(silver);
        p.AirMint   = ToWinUIColor(mint);

        // Level 1 · Content surfaces
        p.Surface   = ToWinUIColor(surface);
        p.Tile      = ToWinUIColor(tile);
        p.TileHover = ToWinUIColor(hover);

        // Monochrome Ink / Titanium text and selection pair
        p.Ink            = ToWinUIColor(ink);
        p.Titanium       = ToWinUIColor(secondary);
        p.Titanium2      = ToWinUIColor(muted);
        p.TitaniumMuted  = ToWinUIColor(muted);
        p.InkCapsuleFill = ToWinUIColor(useSolidGlassFallback ? selected.WithAlpha(0xFF) : selected);
        p.InkCapsuleText = ToWinUIColor(onSelected);

        // Hairline, top-lit rim, and soft shadow
        p.Hairline   = ToWinUIColor(line);
        p.RimTop     = ToWinUIColor(rim);
        p.RimBottom  = ToWinUIColor(rim.WithAlpha(Detail::ScaleAlpha(rim.a, isDark ? 0.18 : 0.22)));
        p.CardShadow = ToWinUIColor(shadow);

        // Semantic signals (Jade <= 2% area, Ember for errors, Amber for warnings)
        p.Jade      = ToWinUIColor(positive);
        p.JadeText  = ToWinUIColor(positiveText);
        p.JadeWash  = ToWinUIColor(positive.WithAlpha(static_cast<uint8_t>(isDark ? 41 : 28)));
        p.Ember     = ToWinUIColor(error);
        p.EmberText = ToWinUIColor(errorText);
        p.EmberWash = ToWinUIColor(error.WithAlpha(static_cast<uint8_t>(isDark ? 41 : 26)));
        p.Amber     = ToWinUIColor(warning);
        p.AmberText = ToWinUIColor(warningText);
        p.AmberWash = ToWinUIColor(warning.WithAlpha(static_cast<uint8_t>(isDark ? 46 : 31)));

        // Display seam roles
        p.SeamCrossHost = ToWinUIColor(positive);
        p.SeamIntraHost = ToWinUIColor(ink.WithAlpha(static_cast<uint8_t>(isDark ? 87 : 61)));

        // Level 2 · Floating layer (honors reduceTransparency / highContrast / !supportsGlass)
        p.GlassFill        = ToWinUIColor(effectiveGlassFill);
        p.GlassHover       = ToWinUIColor(effectiveGlassHover);
        p.GlassBorder      = ToWinUIColor(highContrast ? focus : rim);
        p.GlassOuterStroke = ToWinUIColor(highContrast ? focus : (isDark ? shadow : line));

        // Backward-compatible legacy fields (never blue; Offline maps to TitaniumMuted).
        p.PanelBackground = p.AirBase;
        p.PanelBorder     = ToWinUIColor(highContrast ? focus : line);
        p.Divider         = p.Hairline;
        p.PrimaryText     = p.Ink;
        p.SecondaryText   = p.Titanium;
        p.CardBackground  = p.Surface;
        p.CardBorder      = ToWinUIColor(highContrast ? focus : line);
        p.Accent          = p.Ink;
        p.AccentFill      = p.Tile;
        p.Online          = p.Jade;
        p.Offline         = p.TitaniumMuted;
        p.Unknown         = p.Titanium2;

        return p;
    }

    // =========================================================================
    // 4. Geometry, Typography & Material Fallbacks
    // =========================================================================

    inline constexpr winrt::Microsoft::UI::Xaml::CornerRadius ToCornerRadius(double dip) noexcept
    {
        double safe = (std::max)(0.0, dip);
        return winrt::Microsoft::UI::Xaml::CornerRadius{ safe, safe, safe, safe };
    }

    inline constexpr winrt::Microsoft::UI::Xaml::Thickness ToThickness(double dip) noexcept
    {
        double safe = (std::max)(0.0, dip);
        return winrt::Microsoft::UI::Xaml::Thickness{ safe, safe, safe, safe };
    }

    inline constexpr winrt::Microsoft::UI::Xaml::Thickness ToThickness(
        double left,
        double top,
        double right,
        double bottom) noexcept
    {
        return winrt::Microsoft::UI::Xaml::Thickness{
            (std::max)(0.0, left),
            (std::max)(0.0, top),
            (std::max)(0.0, right),
            (std::max)(0.0, bottom)
        };
    }

    inline winrt::Windows::UI::Text::FontWeight ToFontWeight(int weight)
    {
        using winrt::Windows::UI::Text::FontWeights;
        if (weight >= 700) return FontWeights::Bold();
        if (weight >= 600) return FontWeights::SemiBold();
        if (weight >= 500) return FontWeights::Medium();
        return FontWeights::Normal();
    }

    inline winrt::Microsoft::UI::Xaml::Media::FontFamily ToFontFamily(UITheme::FontFamily family)
    {
        using winrt::Microsoft::UI::Xaml::Media::FontFamily;
        switch (family)
        {
        case UITheme::FontFamily::System:
            return FontFamily(L"ms-appx:///Fonts/NotoSansSC.ttf#Noto Sans SC, Segoe UI Variable Text, Microsoft YaHei UI");
        case UITheme::FontFamily::Serif:
            return FontFamily(L"Georgia, Microsoft YaHei UI");
        case UITheme::FontFamily::Mono:
            return FontFamily(L"Cascadia Mono, Consolas");
        }
        return FontFamily(L"Segoe UI Variable Text, Microsoft YaHei UI");
    }

    inline void ApplyFontSpec(
        winrt::Microsoft::UI::Xaml::Controls::TextBlock const& textBlock,
        UITheme::FontSpec const& spec,
        double fontScale = 1.0)
    {
        if (!textBlock)
        {
            return;
        }
        double const safeScale = (std::isfinite(fontScale) && fontScale > 0.0) ? fontScale : 1.0;
        double const safeSize = (std::max)(1.0, spec.size * safeScale);

        textBlock.FontFamily(ToFontFamily(spec.family));
        textBlock.FontSize(safeSize);
        textBlock.FontWeight(ToFontWeight(spec.weight));
        if (spec.tabular)
        {
            winrt::Microsoft::UI::Xaml::Documents::Typography::SetNumeralAlignment(
                textBlock, winrt::Microsoft::UI::Xaml::FontNumeralAlignment::Tabular);
        }
    }

    // Returns opaque/fallback solid fill when reduceTransparency, highContrast,
    // !supportsGlass, or material == Solid; preserves selected semantics for InkGlass.
    inline UITheme::ColorValue EffectiveFloatingFill(
        UITheme::ThemeSnapshot const& snapshot,
        UITheme::MaterialKind material) noexcept
    {
        bool const forceSolid = ShouldFallbackToSolid(snapshot)
            || material == UITheme::MaterialKind::Solid;

        if (material == UITheme::MaterialKind::InkGlass)
        {
            UITheme::ColorValue selected = snapshot.tokens.Color("color.selected");
            return forceSolid ? selected.WithAlpha(0xFF) : selected;
        }

        if (material == UITheme::MaterialKind::Solid)
        {
            return snapshot.tokens.Color("color.surface").WithAlpha(0xFF);
        }

        UITheme::ColorValue glassFallback = snapshot.tokens.Color("color.glassFallback");
        return forceSolid ? glassFallback.WithAlpha(0xFF) : glassFallback;
    }

    // =========================================================================
    // 5. Hybrid Neumorphism Tactile Relief Descriptor
    // =========================================================================

    struct HybridReliefStyle
    {
        UITheme::ColorValue fill{};
        UITheme::ColorValue rimBorder{};
        UITheme::ColorValue shadowColor{};
        UITheme::ColorValue outlineBorder{};
        double borderThickness{ 1.0 };
        bool useTactileRelief{ false };
        bool isInsetTrack{ false };

        constexpr bool operator==(HybridReliefStyle const&) const noexcept = default;
    };

    inline HybridReliefStyle ResolveHybridRelief(
        UITheme::ThemeSnapshot const& snapshot,
        UITheme::ResolvedComponentSlots const& slots,
        bool suppressShadows = false,
        bool isInteractiveSurface = true) noexcept
    {
        bool const isDark = (snapshot.effectiveMode == UITheme::ResolvedMode::Dark);
        bool const isHybrid = IsHybridNeumorphism(snapshot);
        bool const highContrast = snapshot.environment.highContrast;
        bool const isProgress = (slots.componentId == "Base-11")
            || (slots.group == UITheme::StyleGroup::Progress);
        bool const isTrackGroup = (slots.group == UITheme::StyleGroup::Toggle)
            || (slots.group == UITheme::StyleGroup::Range);

        UITheme::ColorValue const line = snapshot.tokens.Color("color.line");
        UITheme::ColorValue const rim = snapshot.tokens.Color("color.rim");
        UITheme::ColorValue const shadow = snapshot.tokens.Color("color.shadow");
        UITheme::ColorValue const focus = snapshot.tokens.Color("color.focus");

        HybridReliefStyle style{};
        UITheme::ColorValue baseFill = isTrackGroup ? slots.track : slots.fill;
        style.fill = isHybrid ? baseFill.WithAlpha(0xFF) : baseFill;
        style.outlineBorder = highContrast
            ? focus
            : line.WithMinAlpha(static_cast<uint8_t>(isDark ? 0x38 : 0x30));
        style.borderThickness = highContrast
            ? (std::max)(slots.stroke, 1.5)
            : (std::max)(slots.stroke, 1.0);

        // Progress bars (Base-11 and progress group) are strictly flat at all times.
        if (isProgress || suppressShadows || highContrast || !isHybrid || !isInteractiveSurface)
        {
            style.useTactileRelief = false;
            style.isInsetTrack = false;
            style.rimBorder = style.outlineBorder;
            style.shadowColor = UITheme::ColorValue::FromRgba(0, 0, 0, 0);
            return style;
        }

        style.useTactileRelief = true;
        style.isInsetTrack = isTrackGroup;
        style.rimBorder = rim;
        style.shadowColor = shadow;
        style.outlineBorder = line.WithMinAlpha(static_cast<uint8_t>(isDark ? 0x26 : 0x24));
        return style;
    }

    inline winrt::Microsoft::UI::Xaml::Media::Brush CreateReliefBorderBrush(HybridReliefStyle const& style)
    {
        if (!style.useTactileRelief)
        {
            return ToBrush(style.outlineBorder);
        }

        winrt::Microsoft::UI::Xaml::Media::LinearGradientBrush brush;
        brush.StartPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
        brush.EndPoint(winrt::Windows::Foundation::Point{ 0.0f, 1.0f });

        // Inset tracks invert light direction: shadow along top inner edge, rim along bottom edge.
        if (style.isInsetTrack)
        {
            brush.GradientStops().Append(Detail::MakeGradientStop(ToWinUIColor(style.shadowColor), 0.0));
            brush.GradientStops().Append(Detail::MakeGradientStop(ToWinUIColor(style.rimBorder), 1.0));
        }
        else
        {
            brush.GradientStops().Append(Detail::MakeGradientStop(ToWinUIColor(style.rimBorder), 0.0));
            brush.GradientStops().Append(Detail::MakeGradientStop(ToWinUIColor(style.outlineBorder), 1.0));
        }
        return brush;
    }

    // =========================================================================
    // 6. D14 Forward-Looking Read-Only Badge Tone Mapping
    // =========================================================================

    struct BadgeToneColors
    {
        UITheme::ColorValue dotColor{};
        UITheme::ColorValue textColor{};
        UITheme::ColorValue surfaceColor{};

        constexpr bool operator==(BadgeToneColors const&) const noexcept = default;
    };

    inline BadgeToneColors ToneColors(
        UITheme::ThemeSnapshot const& snapshot,
        UITheme::SemanticTone tone) noexcept
    {
        auto const resolved = UITheme::ResolveSemanticTone(snapshot, tone);
        return BadgeToneColors{
            resolved.mark,
            resolved.foreground,
            resolved.surfaceFill
        };
    }
} // namespace UIThemeWin
