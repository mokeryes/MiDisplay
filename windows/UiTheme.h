#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Windows.UI.h>

// Liquid Glass 光学色彩令牌（对标根目录 DESIGN.md 与 macOS DesignSystem.swift）。
// 彻底禁用 #0071E3 / #007AFF 系统蓝与纯黑 #000000，并完整保留旧字段以兼容现有调用方。
struct UiPalette
{
    // 既有向后兼容字段（供 MainWindow / SettingsWindow 现有逻辑直接使用）
    winrt::Windows::UI::Color PanelBackground{};
    winrt::Windows::UI::Color PanelBorder{};
    winrt::Windows::UI::Color Divider{};
    winrt::Windows::UI::Color PrimaryText{};
    winrt::Windows::UI::Color SecondaryText{};
    winrt::Windows::UI::Color CardBackground{};
    winrt::Windows::UI::Color CardBorder{};
    winrt::Windows::UI::Color Accent{};
    winrt::Windows::UI::Color AccentFill{};
    winrt::Windows::UI::Color Online{};
    winrt::Windows::UI::Color Offline{};
    winrt::Windows::UI::Color Unknown{};

    // 主题上下文标记
    bool IsDark{ false };
    bool HighContrast{ false };

    // Level 0 · Air 微光画布色阶（ΔL 极轻，避免纯白与死灰）
    winrt::Windows::UI::Color AirBase{};
    winrt::Windows::UI::Color AirIce{};
    winrt::Windows::UI::Color AirSilver{};
    winrt::Windows::UI::Color AirMint{};

    // Level 1 · Content 卡片与同心内嵌区块（内容层绝不模糊成玻璃）
    winrt::Windows::UI::Color Surface{};
    winrt::Windows::UI::Color Tile{};
    winrt::Windows::UI::Color TileHover{};

    // 文字与墨黑主色（Ink / Titanium 体系）
    winrt::Windows::UI::Color Ink{};
    winrt::Windows::UI::Color Titanium{};
    winrt::Windows::UI::Color Titanium2{};
    winrt::Windows::UI::Color TitaniumMuted{};
    winrt::Windows::UI::Color InkCapsuleFill{};
    winrt::Windows::UI::Color InkCapsuleText{};

    // 细分割线、顶部受光 Rim Light 与柔和阴影
    winrt::Windows::UI::Color Hairline{};
    winrt::Windows::UI::Color RimTop{};
    winrt::Windows::UI::Color RimBottom{};
    winrt::Windows::UI::Color CardShadow{};

    // 语义信号色（严格 ≤ 2% 面积：Jade 仅用于在线/健康信号，Ember 仅用于告警/删除，Amber 用于路径回退提醒）
    winrt::Windows::UI::Color Jade{};
    winrt::Windows::UI::Color JadeText{};
    winrt::Windows::UI::Color JadeWash{};
    winrt::Windows::UI::Color Ember{};
    winrt::Windows::UI::Color EmberText{};
    winrt::Windows::UI::Color EmberWash{};
    winrt::Windows::UI::Color Amber{};
    winrt::Windows::UI::Color AmberText{};
    winrt::Windows::UI::Color AmberWash{};

    // 双屏接缝语义色（跨机翡翠通道 / 本机单色微缝）
    winrt::Windows::UI::Color SeamCrossHost{};
    winrt::Windows::UI::Color SeamIntraHost{};

    // Level 2 · 悬浮光学玻璃层（顶部圆钮、分段胶囊、HUD 胶囊）
    winrt::Windows::UI::Color GlassFill{};
    winrt::Windows::UI::Color GlassHover{};
    winrt::Windows::UI::Color GlassBorder{};
    winrt::Windows::UI::Color GlassOuterStroke{};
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

    inline winrt::Windows::UI::Color WithAlpha(winrt::Windows::UI::Color const& color, double opacity)
    {
        double clamped = std::clamp(opacity, 0.0, 1.0);
        uint8_t alpha = static_cast<uint8_t>(std::lround(clamped * 255.0));
        return winrt::Windows::UI::Color{ alpha, color.R, color.G, color.B };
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

    inline bool SystemHighContrast()
    {
        HIGHCONTRASTW hc{};
        hc.cbSize = sizeof(hc);
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE)
        {
            return (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
        }
        return false;
    }

    // DESIGN.md 同心圆角几何令牌（DIP）：内圆角 = 外圆角 - 内边距
    inline constexpr double kCardRadius = 26.0;
    inline constexpr double kHeroCardRadius = 28.0;
    inline constexpr double kCardPadding = 14.0;
    inline constexpr double kHeroCardPadding = 20.0;
    inline constexpr double kTileRadius = 12.0;
    inline constexpr double kInnerTileRadius = 12.0;      // 26 - 14
    inline constexpr double kLargeInnerTileRadius = 16.0; // 26 - 10 / 28 - 12
    inline constexpr double kIconWellRadius = 9.0;
    inline constexpr double kCapsuleRadius = 19.0;        // 38 DIP 胶囊半高

    inline constexpr double ConcentricRadius(double outer, double inset) noexcept
    {
        return (outer - inset) > 6.0 ? (outer - inset) : 6.0;
    }

    inline UiPalette Palette(bool dark, bool highContrast)
    {
        UiPalette p{};
        p.IsDark = dark;
        p.HighContrast = highContrast;

        if (!dark)
        {
            // Level 0 · Air 微光层
            p.AirBase = Rgb(0xF3, 0xF4, 0xF6);
            p.AirIce = Rgb(0xE4, 0xEC, 0xF4);
            p.AirSilver = Rgb(0xF1, 0xEE, 0xEA);
            p.AirMint = Rgb(0xE3, 0xF0, 0xEA);

            // Level 1 · Content 层
            p.Surface = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.96 : 0.90);
            p.Tile = Rgb(0xF4, 0xF4, 0xF6);
            p.TileHover = Rgb(0xEC, 0xEE, 0xF2);

            // 文字与墨黑主色（禁用 #000000 与蓝色）
            p.Ink = Rgb(0x11, 0x11, 0x14);
            p.Titanium = Rgb(0x63, 0x63, 0x6A);
            p.Titanium2 = Rgb(0x6E, 0x6E, 0x77);
            p.TitaniumMuted = Rgb(0x9C, 0x9C, 0xA3);
            p.InkCapsuleFill = WithAlpha(p.Ink, highContrast ? 0.98 : 0.92);
            p.InkCapsuleText = Rgb(0xFF, 0xFF, 0xFF);

            // Rim Light 与分割线
            p.Hairline = WithAlpha(p.Ink, highContrast ? 0.22 : 0.07);
            p.RimTop = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), 0.90);
            p.RimBottom = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), 0.20);
            p.CardShadow = WithAlpha(Rgb(0x00, 0x00, 0x00), 0.05);

            // 语义色
            p.Jade = Rgb(0x1A, 0x9E, 0x6F);
            p.JadeText = Rgb(0x0E, 0x6F, 0x4E);
            p.JadeWash = WithAlpha(p.Jade, 0.11);
            p.Ember = Rgb(0xD9, 0x48, 0x0F);
            p.EmberText = Rgb(0xB3, 0x36, 0x06);
            p.EmberWash = WithAlpha(p.Ember, 0.10);
            p.Amber = Rgb(0xD9, 0x77, 0x06);
            p.AmberText = Rgb(0x9A, 0x52, 0x00);
            p.AmberWash = WithAlpha(p.Amber, 0.12);

            // 双屏接缝语义色
            p.SeamCrossHost = Rgb(0x1A, 0x9E, 0x6F);
            p.SeamIntraHost = WithAlpha(p.Ink, 0.24);

            // Level 2 · 悬浮玻璃层
            p.GlassFill = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.92 : 0.76);
            p.GlassHover = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.98 : 0.90);
            p.GlassBorder = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 1.00 : 0.90);
            p.GlassOuterStroke = WithAlpha(p.Ink, highContrast ? 0.20 : 0.06);
        }
        else
        {
            // Level 0 · Air 微光层（深色曜石）
            p.AirBase = Rgb(0x11, 0x12, 0x15);
            p.AirIce = Rgb(0x17, 0x20, 0x2B);
            p.AirSilver = Rgb(0x1B, 0x19, 0x17);
            p.AirMint = Rgb(0x12, 0x1F, 0x1B);

            // Level 1 · Content 层
            p.Surface = WithAlpha(Rgb(0x1C, 0x1D, 0x22), highContrast ? 0.98 : 0.92);
            p.Tile = Rgb(0x26, 0x28, 0x2F);
            p.TileHover = Rgb(0x2E, 0x30, 0x39);

            // 文字与反相墨黑胶囊
            p.Ink = Rgb(0xF4, 0xF4, 0xF7);
            p.Titanium = Rgb(0x9C, 0x9C, 0xA5);
            p.Titanium2 = Rgb(0x8E, 0x8E, 0x98);
            p.TitaniumMuted = Rgb(0x6E, 0x6E, 0x76);
            p.InkCapsuleFill = WithAlpha(p.Ink, highContrast ? 0.98 : 0.95);
            p.InkCapsuleText = Rgb(0x11, 0x11, 0x14);

            // Rim Light 与分割线
            p.Hairline = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.20 : 0.08);
            p.RimTop = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.28 : 0.16);
            p.RimBottom = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), 0.03);
            p.CardShadow = WithAlpha(Rgb(0x00, 0x00, 0x00), 0.36);

            // 语义色
            p.Jade = Rgb(0x2C, 0xC2, 0x8B);
            p.JadeText = Rgb(0x2C, 0xC2, 0x8B);
            p.JadeWash = WithAlpha(p.Jade, 0.16);
            p.Ember = Rgb(0xF2, 0x65, 0x38);
            p.EmberText = Rgb(0xFF, 0x7A, 0x52);
            p.EmberWash = WithAlpha(p.Ember, 0.16);
            p.Amber = Rgb(0xF5, 0x9E, 0x0B);
            p.AmberText = Rgb(0xFB, 0xBF, 0x24);
            p.AmberWash = WithAlpha(p.Amber, 0.18);

            // 双屏接缝语义色
            p.SeamCrossHost = Rgb(0x2C, 0xC2, 0x8B);
            p.SeamIntraHost = WithAlpha(p.Ink, 0.34);

            // Level 2 · 悬浮玻璃层
            p.GlassFill = WithAlpha(Rgb(0x23, 0x25, 0x2C), highContrast ? 0.95 : 0.84);
            p.GlassHover = WithAlpha(Rgb(0x2E, 0x31, 0x3A), highContrast ? 0.98 : 0.92);
            p.GlassBorder = WithAlpha(Rgb(0xFF, 0xFF, 0xFF), highContrast ? 0.28 : 0.14);
            p.GlassOuterStroke = WithAlpha(Rgb(0x00, 0x00, 0x00), highContrast ? 0.50 : 0.35);
        }

        // 同步填充向后兼容字段
        p.PanelBackground = p.AirBase;
        p.PanelBorder = p.Hairline;
        p.Divider = p.Hairline;
        p.PrimaryText = p.Ink;
        p.SecondaryText = p.Titanium;
        p.CardBackground = p.Surface;
        p.CardBorder = p.Hairline;
        p.Accent = p.Ink;
        p.AccentFill = p.Tile;
        p.Online = p.Jade;
        p.Offline = p.Ember;
        p.Unknown = p.Titanium2;

        return p;
    }

    inline UiPalette Palette(bool dark)
    {
        return Palette(dark, SystemHighContrast());
    }

    // 显式将 EXE 内嵌的 IDI_APPICON (101) 绑定到 WinUI 3 顶层窗口（任务栏 / Alt-Tab / 标题栏同步最新图标）
    inline void ApplyAppWindowIcon(HWND hwnd)
    {
        if (hwnd == nullptr) return;
        HINSTANCE const hInst = GetModuleHandleW(nullptr);
        constexpr WORD kAppIconResourceId = 101;
        HICON const hBig = static_cast<HICON>(LoadImageW(
            hInst, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
        HICON const hSmall = static_cast<HICON>(LoadImageW(
            hInst, MAKEINTRESOURCEW(kAppIconResourceId), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        if (hBig != nullptr)
        {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBig));
        }
        if (hSmall != nullptr)
        {
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmall));
        }
    }
}
