#pragma once

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "UiTheme.h"

// 逐像素 Alpha 分层透明（WS_EX_LAYERED + Direct2D/DirectWrite + UpdateLayeredWindow）的
// Liquid Glass 悬浮胶囊 HUD 与物理屏幕识别浮标。
// 胶囊外部像素 100% 纯透明（RGBA = 0），彻底杜绝 WinUI/DWM 8px 圆角矩形底框残留，自带柔和光学投影与淡出动画。
class VolumeHud
{
public:
    VolumeHud();
    ~VolumeHud();

    VolumeHud(VolumeHud const&) = delete;
    VolumeHud& operator=(VolumeHud const&) = delete;

    // 向后兼容旧版签名（App.cpp 零改动可编译）
    void Show(int volume, int maximum, bool muted, wchar_t const* monitorName = nullptr);

    // 多模态 HUD 接口（targetMonitorRect 非空有效时定位到该物理屏幕，否则回退鼠标所在屏幕）
    void ShowVolume(int volume, int maximum, bool muted, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowBrightness(int brightness, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowHoldToScreenOff(int remainingSeconds, double progress, wchar_t const* monitorName = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowInputSwitch(wchar_t const* headline, wchar_t const* subtitle = nullptr,
        RECT const* targetMonitorRect = nullptr);
    void ShowDisplayIdentify(int screenIndex, wchar_t const* title, wchar_t const* subtitle,
        wchar_t const* badgeText, bool isPortrait, RECT const* targetMonitorRect = nullptr);

    // P4a Layout-03：新 UI 激活时可选的主题色板（识别卡片 / HUD 共用）；传 std::nullopt 恢复旧版固定配色。
    void SetThemePalette(std::optional<UiPalette> const& palette);

    void HideImmediately();
    bool IsVisible() const { return m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE && m_currentAlpha > 0; }

private:
    enum class Mode
    {
        Volume,
        Brightness,
        HoldToScreenOff,
        InputSwitch,
        DisplayIdentify
    };

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    bool EnsureWindow();
    bool EnsureGraphicsResources();
    bool EnsureBitmapBuffer(int pixelWidth, int pixelHeight);
    void ReleaseBitmapBuffer();

    void RenderAndPresent(
        double bodyWidthDip,
        double bodyHeightDip,
        bool centerOnMonitor,
        RECT const* targetMonitorRect,
        bool autoHide,
        int autoHideMs);

    void DrawScene(ID2D1RenderTarget* rt, float totalWidthDip, float totalHeightDip, float bodyWidthDip, float bodyHeightDip);
    void DrawLiquidGlassSurface(ID2D1RenderTarget* rt, D2D1_ROUNDED_RECT const& shape, float totalW, float totalH);
    void DrawCapsuleContent(ID2D1RenderTarget* rt, D2D1_RECT_F const& bodyRect);
    void DrawIdentifyContent(ID2D1RenderTarget* rt, D2D1_RECT_F const& bodyRect);
    void DrawMonitorOrientationGraphic(
        ID2D1RenderTarget* rt,
        D2D1_RECT_F const& box,
        bool isBuiltin,
        bool isPortrait,
        D2D1_COLOR_F const& strokeColor,
        D2D1_COLOR_F const& fillColor);

    bool UpdateWindowAlpha(std::uint8_t alpha);
    void StartAutoHideTimer(int holdMs);
    void StopTimers();

    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    std::wstring m_iconFontName{ L"Segoe Fluent Icons" };

    HWND m_hwnd{ nullptr };
    HDC m_memDc{ nullptr };
    HBITMAP m_dib{ nullptr };
    HGDIOBJ m_oldBmp{ nullptr };
    void* m_dibBits{ nullptr };
    int m_bmpWidth{ 0 };
    int m_bmpHeight{ 0 };
    POINT m_windowPos{ 0, 0 };
    std::uint8_t m_currentAlpha{ 0 };
    bool m_fadingOut{ false };
    bool m_preview{ false };
    bool m_timedPreview{ false };

    UiPalette m_palette{};
    std::optional<UiPalette> m_themePalette{};
    Mode m_mode{ Mode::Volume };
    bool m_muted{ false };
    double m_progress{ 0.0 };

    // 胶囊模式展示模型
    wchar_t m_iconGlyph{ L'\uE994' };
    bool m_showMonitorGlyph{ true };
    std::wstring m_headline{ L"Redmi G Pro 27U" };
    std::wstring m_subtitle{};
    bool m_showProgress{ true };
    bool m_showMetric{ true };
    std::wstring m_valueText{};
    std::wstring m_unitText{};
    bool m_valueIsWord{ false };

    // 屏幕识别浮标展示模型
    int m_identifyScreenIndex{ 0 };
    bool m_identifyIsPortrait{ false };
    std::wstring m_identifyTitle{};
    std::wstring m_identifySubtitle{};
    std::wstring m_identifyBadgeText{};
};
