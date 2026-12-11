#pragma once

#include <windows.h>

#include <cstdint>

#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Windows.UI.h>

// 面板配色。WinUI 控件自身的配色跟随系统主题；这里只负责面板/卡片等自绘部分。
struct UiPalette
{
    winrt::Windows::UI::Color PanelBackground;
    winrt::Windows::UI::Color PanelBorder;
    winrt::Windows::UI::Color Divider;
    winrt::Windows::UI::Color PrimaryText;
    winrt::Windows::UI::Color SecondaryText;
    winrt::Windows::UI::Color CardBackground;
    winrt::Windows::UI::Color CardBorder;
    winrt::Windows::UI::Color Accent;
    winrt::Windows::UI::Color AccentFill;
    winrt::Windows::UI::Color Online;
    winrt::Windows::UI::Color Offline;
    winrt::Windows::UI::Color Unknown;
};

namespace Ui
{
    inline winrt::Windows::UI::Color Rgb(uint8_t red, uint8_t green, uint8_t blue)
    {
        return winrt::Windows::UI::Color{ 255, red, green, blue };
    }

    inline winrt::Windows::UI::Color Rgba(uint8_t alpha, uint8_t red, uint8_t green, uint8_t blue)
    {
        return winrt::Windows::UI::Color{ alpha, red, green, blue };
    }

    inline winrt::Microsoft::UI::Xaml::Media::SolidColorBrush Brush(winrt::Windows::UI::Color const& color)
    {
        return winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(color);
    }

    inline bool SystemUsesLightTheme()
    {
        DWORD light = 1;
        DWORD size = sizeof(light);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
        {
            light = 1;
        }
        return light != 0;
    }

    // DESIGN.md concentric geometry tokens (dip)
    inline constexpr double kCardRadius = 24.0;
    inline constexpr double kTileRadius = 12.0;
    inline constexpr double kCapsuleRadius = 16.0;

    inline UiPalette Palette(bool dark)
    {
        if (!dark)
        {
            return UiPalette{
                Rgb(0xF3, 0xF4, 0xF6),        // PanelBackground (Air)
                Rgba(0x12, 0x11, 0x11, 0x14), // PanelBorder (Hairline 7%)
                Rgba(0x12, 0x11, 0x11, 0x14), // Divider (Hairline 7%)
                Rgb(0x11, 0x11, 0x14),        // PrimaryText (Ink)
                Rgb(0x63, 0x63, 0x6A),        // SecondaryText (Titanium)
                Rgba(0xE6, 0xFF, 0xFF, 0xFF), // CardBackground (Surface 90%)
                Rgba(0x12, 0x11, 0x11, 0x14), // CardBorder (Hairline 7%)
                Rgb(0x11, 0x11, 0x14),        // Accent (Ink — no blue)
                Rgb(0xF4, 0xF4, 0xF6),        // AccentFill (Tile)
                Rgb(0x1A, 0x9E, 0x6F),        // Online (Jade)
                Rgb(0xD9, 0x48, 0x0F),        // Offline (Ember)
                Rgb(0x9C, 0x9C, 0xA3),        // Unknown (Titanium-2)
            };
        }
        return UiPalette{
            Rgb(0x11, 0x12, 0x15),        // PanelBackground (Dark Air)
            Rgba(0x1F, 0xFF, 0xFF, 0xFF), // PanelBorder (Dark Hairline)
            Rgba(0x1A, 0xFF, 0xFF, 0xFF), // Divider (Dark Hairline)
            Rgb(0xF4, 0xF4, 0xF7),        // PrimaryText (Dark Ink)
            Rgb(0x9C, 0x9C, 0xA5),        // SecondaryText (Dark Titanium)
            Rgba(0xE6, 0x1C, 0x1D, 0x22), // CardBackground (Dark Surface 90%)
            Rgba(0x1F, 0xFF, 0xFF, 0xFF), // CardBorder (Dark Hairline)
            Rgb(0xF4, 0xF4, 0xF7),        // Accent (Dark Ink — no blue)
            Rgb(0x26, 0x28, 0x2F),        // AccentFill (Dark Tile)
            Rgb(0x2C, 0xC2, 0x8B),        // Online (Dark Jade)
            Rgb(0xF2, 0x65, 0x38),        // Offline (Dark Ember)
            Rgb(0x6E, 0x6E, 0x76),        // Unknown (Dark Titanium-2)
        };
    }
}
