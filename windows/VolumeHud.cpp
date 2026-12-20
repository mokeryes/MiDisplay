#include "pch.h"
#include "VolumeHud.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <memory>
#include <unordered_map>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr wchar_t kHudWindowClassName[] = L"MiDisplayLayeredLiquidGlassHud";

    // 四周预留 20 DIP 纯透明阴影羽化边距，确保底部偏移投影在位图边界前衰减至 0 Alpha，绝不出现硬切边
    constexpr float kShadowInsetDip = 20.0f;

    // 1:1 对齐 macOS VolumeHUD.swift (288 × 68 pt, r = 34 pt 半圆胶囊)
    constexpr double kCapsuleWidthDip = 288.0;
    constexpr double kCapsuleHeightDip = 68.0;
    constexpr double kIdentifyWidthDip = 360.0;
    constexpr double kIdentifyHeightDip = 118.0;
    constexpr float kProgressHeightDip = 5.0f;

    constexpr int kDefaultAutoHideMs = 1200;
    // 持续按住熄屏倒计时 HUD 的保底看门狗：外层状态机异常中断、不再刷新超过该时长即自动淡出，防永久置顶残留
    constexpr int kHoldToScreenOffWatchdogMs = 2500;
    constexpr int kInputSwitchAutoHideMs = 1250;
    constexpr int kDisplayIdentifyAutoHideMs = 1500;

    constexpr UINT_PTR kTimerHold = 1;
    constexpr UINT_PTR kTimerFade = 2;
    constexpr UINT kFadeIntervalMs = 15;
    constexpr int kFadeStepAlpha = 34; // ~120ms 丝滑淡出

    bool ColorEquals(winrt::Windows::UI::Color const& a, winrt::Windows::UI::Color const& b) noexcept
    {
        return a.A == b.A && a.R == b.R && a.G == b.G && a.B == b.B;
    }

    bool PaletteEquals(UiPalette const& a, UiPalette const& b) noexcept
    {
        return a.IsDark == b.IsDark
            && a.HighContrast == b.HighContrast
            && ColorEquals(a.PanelBackground, b.PanelBackground)
            && ColorEquals(a.PanelBorder, b.PanelBorder)
            && ColorEquals(a.Divider, b.Divider)
            && ColorEquals(a.PrimaryText, b.PrimaryText)
            && ColorEquals(a.SecondaryText, b.SecondaryText)
            && ColorEquals(a.CardBackground, b.CardBackground)
            && ColorEquals(a.CardBorder, b.CardBorder)
            && ColorEquals(a.Accent, b.Accent)
            && ColorEquals(a.AccentFill, b.AccentFill)
            && ColorEquals(a.Online, b.Online)
            && ColorEquals(a.Offline, b.Offline)
            && ColorEquals(a.Unknown, b.Unknown)
            && ColorEquals(a.AirBase, b.AirBase)
            && ColorEquals(a.AirIce, b.AirIce)
            && ColorEquals(a.AirSilver, b.AirSilver)
            && ColorEquals(a.AirMint, b.AirMint)
            && ColorEquals(a.Surface, b.Surface)
            && ColorEquals(a.Tile, b.Tile)
            && ColorEquals(a.TileHover, b.TileHover)
            && ColorEquals(a.Ink, b.Ink)
            && ColorEquals(a.Titanium, b.Titanium)
            && ColorEquals(a.Titanium2, b.Titanium2)
            && ColorEquals(a.TitaniumMuted, b.TitaniumMuted)
            && ColorEquals(a.InkCapsuleFill, b.InkCapsuleFill)
            && ColorEquals(a.InkCapsuleText, b.InkCapsuleText)
            && ColorEquals(a.Hairline, b.Hairline)
            && ColorEquals(a.RimTop, b.RimTop)
            && ColorEquals(a.RimBottom, b.RimBottom)
            && ColorEquals(a.CardShadow, b.CardShadow)
            && ColorEquals(a.Jade, b.Jade)
            && ColorEquals(a.JadeText, b.JadeText)
            && ColorEquals(a.JadeWash, b.JadeWash)
            && ColorEquals(a.Ember, b.Ember)
            && ColorEquals(a.EmberText, b.EmberText)
            && ColorEquals(a.EmberWash, b.EmberWash)
            && ColorEquals(a.Amber, b.Amber)
            && ColorEquals(a.AmberText, b.AmberText)
            && ColorEquals(a.AmberWash, b.AmberWash)
            && ColorEquals(a.SeamCrossHost, b.SeamCrossHost)
            && ColorEquals(a.SeamIntraHost, b.SeamIntraHost)
            && ColorEquals(a.GlassFill, b.GlassFill)
            && ColorEquals(a.GlassHover, b.GlassHover)
            && ColorEquals(a.GlassBorder, b.GlassBorder)
            && ColorEquals(a.GlassOuterStroke, b.GlassOuterStroke);
    }

    bool OptionalPaletteEquals(std::optional<UiPalette> const& a, std::optional<UiPalette> const& b) noexcept
    {
        if (a.has_value() != b.has_value()) return false;
        if (!a.has_value()) return true;
        return PaletteEquals(*a, *b);
    }

    bool IsValidRect(RECT const* rect) noexcept
    {
        return rect != nullptr && (rect->right > rect->left) && (rect->bottom > rect->top);
    }

    bool IsPositiveBadgeText(std::wstring const& badge)
    {
        return badge.rfind(L"已绑定", 0) == 0 ||
               badge.find(L"在线") != std::wstring::npos ||
               badge.find(L"已连接") != std::wstring::npos;
    }

    bool IsErrorBadgeText(std::wstring const& badge)
    {
        return badge.find(L"失败") != std::wstring::npos ||
               badge.find(L"错误") != std::wstring::npos;
    }

    D2D1_COLOR_F ToD2DColor(winrt::Windows::UI::Color const& c, float extraAlphaScale = 1.0f) noexcept
    {
        float a = (static_cast<float>(c.A) / 255.0f) * std::clamp(extraAlphaScale, 0.0f, 1.0f);
        return D2D1::ColorF(
            static_cast<float>(c.R) / 255.0f,
            static_cast<float>(c.G) / 255.0f,
            static_cast<float>(c.B) / 255.0f,
            a);
    }

    D2D1_COLOR_F RgbaF(std::uint8_t r, std::uint8_t g, std::uint8_t b, float a) noexcept
    {
        return D2D1::ColorF(
            static_cast<float>(r) / 255.0f,
            static_cast<float>(g) / 255.0f,
            static_cast<float>(b) / 255.0f,
            std::clamp(a, 0.0f, 1.0f));
    }

    UINT QueryMonitorDpi(HMONITOR monitor, HWND fallbackHwnd) noexcept
    {
        if (monitor != nullptr)
        {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            static GetDpiForMonitorFn s_fn = []() -> GetDpiForMonitorFn {
                HMODULE shcore = GetModuleHandleW(L"Shcore.dll");
                if (shcore == nullptr)
                {
                    shcore = LoadLibraryW(L"Shcore.dll");
                }
                if (shcore == nullptr)
                {
                    return nullptr;
                }
                return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
            }();
            if (s_fn != nullptr)
            {
                UINT dpiX = 96;
                UINT dpiY = 96;
                if (SUCCEEDED(s_fn(monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX > 0)
                {
                    return dpiX;
                }
            }
        }
        if (fallbackHwnd != nullptr)
        {
            UINT wndDpi = GetDpiForWindow(fallbackHwnd);
            if (wndDpi > 0)
            {
                return wndDpi;
            }
        }
        return 96U;
    }

    bool FontFamilyExists(IDWriteFactory* dwrite, wchar_t const* familyName)
    {
        if (!dwrite || !familyName) return false;
        ComPtr<IDWriteFontCollection> collection;
        if (FAILED(dwrite->GetSystemFontCollection(&collection, FALSE)) || !collection)
        {
            return false;
        }
        UINT32 index = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(collection->FindFamilyName(familyName, &index, &exists)) && exists != FALSE;
    }

    ComPtr<IDWriteTextFormat> CreateTextFormat(
        IDWriteFactory* dwrite,
        wchar_t const* familyName,
        float fontSizeDip,
        DWRITE_FONT_WEIGHT weight,
        DWRITE_TEXT_ALIGNMENT textAlign = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT paraAlign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR)
    {
        ComPtr<IDWriteTextFormat> fmt;
        if (!dwrite) return fmt;
        if (FAILED(dwrite->CreateTextFormat(
                familyName,
                nullptr,
                weight,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                fontSizeDip,
                L"zh-CN",
                &fmt)))
        {
            return nullptr;
        }
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fmt->SetTextAlignment(textAlign);
        fmt->SetParagraphAlignment(paraAlign);

        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt.Get(), &ellipsis)) && ellipsis)
        {
            DWRITE_TRIMMING trimming{};
            trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            fmt->SetTrimming(&trimming, ellipsis.Get());
        }
        return fmt;
    }

    ComPtr<IDWriteTextLayout> CreateSingleLineLayout(
        IDWriteFactory* dwrite,
        IDWriteTextFormat* fmt,
        std::wstring const& text,
        float maxWidth,
        float maxHeight,
        bool tabularDigits = false)
    {
        ComPtr<IDWriteTextLayout> layout;
        if (!dwrite || !fmt) return layout;
        if (FAILED(dwrite->CreateTextLayout(
                text.c_str(),
                static_cast<UINT32>(text.size()),
                fmt,
                std::max(1.0f, maxWidth),
                std::max(1.0f, maxHeight),
                &layout)) || !layout)
        {
            return nullptr;
        }
        if (tabularDigits && !text.empty())
        {
            ComPtr<IDWriteTypography> typo;
            if (SUCCEEDED(dwrite->CreateTypography(&typo)) && typo)
            {
                DWRITE_FONT_FEATURE feat{};
                feat.nameTag = DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES;
                feat.parameter = 1;
                typo->AddFontFeature(feat);
                DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(text.size()) };
                layout->SetTypography(typo.Get(), range);
            }
        }
        return layout;
    }

    constexpr wchar_t kIdentifyCardClassName[] = L"MiDisplayIdentifyCardHud";

    // 每块物理屏幕独立的屏幕识别卡窗口实例（支持多屏同时弹出独立识别卡，互不覆盖，独立超时淡出）
    struct IdentifyCardInstance
    {
        HWND hwnd{ nullptr };
        HDC memDc{ nullptr };
        HBITMAP dib{ nullptr };
        HGDIOBJ oldBmp{ nullptr };
        void* dibBits{ nullptr };
        int bmpWidth{ 0 };
        int bmpHeight{ 0 };
        POINT windowPos{ 0, 0 };
        std::uint8_t currentAlpha{ 0 };
        bool fadingOut{ false };
        int screenIndex{ 0 };
        bool isPortrait{ false };
        std::wstring title{};
        std::wstring subtitle{};
        std::wstring badgeText{};
        RECT targetBounds{ 0, 0, 0, 0 };
        UINT dpi{ 96U };

        bool IsVisible() const noexcept
        {
            return hwnd != nullptr && IsWindow(hwnd) != FALSE && IsWindowVisible(hwnd) != FALSE && currentAlpha > 0;
        }

        ~IdentifyCardInstance()
        {
            Destroy();
        }

        static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (msg == WM_NCCREATE)
            {
                auto const* cs = reinterpret_cast<CREATESTRUCTW const*>(lp);
                auto* self = static_cast<IdentifyCardInstance*>(cs->lpCreateParams);
                if (self) self->hwnd = h;
                SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
                return DefWindowProcW(h, msg, wp, lp);
            }
            auto* self = reinterpret_cast<IdentifyCardInstance*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            if (!self) return DefWindowProcW(h, msg, wp, lp);

            if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
            if (msg == WM_NCHITTEST) return HTTRANSPARENT;
            if (msg == WM_ERASEBKGND) return 1;
            if (msg == WM_TIMER)
            {
                if (wp == kTimerHold)
                {
                    KillTimer(h, kTimerHold);
                    self->fadingOut = true;
                    SetTimer(h, kTimerFade, kFadeIntervalMs, nullptr);
                    return 0;
                }
                if (wp == kTimerFade)
                {
                    int nextAlpha = static_cast<int>(self->currentAlpha) - kFadeStepAlpha;
                    if (nextAlpha <= 0)
                    {
                        self->Hide();
                    }
                    else
                    {
                        self->UpdateAlpha(static_cast<std::uint8_t>(nextAlpha));
                    }
                    return 0;
                }
            }
            return DefWindowProcW(h, msg, wp, lp);
        }

        bool EnsureWindow(bool previewMode)
        {
            if (hwnd != nullptr && IsWindow(hwnd) != FALSE) return true;
            HINSTANCE inst = GetModuleHandleW(nullptr);
            WNDCLASSEXW existing{};
            existing.cbSize = sizeof(existing);
            if (GetClassInfoExW(inst, kIdentifyCardClassName, &existing) == FALSE)
            {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = &IdentifyCardInstance::WndProc;
                wc.hInstance = inst;
                wc.lpszClassName = kIdentifyCardClassName;
                if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
                {
                    return false;
                }
            }
            DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
            exStyle |= previewMode ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW;
            hwnd = CreateWindowExW(
                exStyle,
                kIdentifyCardClassName,
                L"MiDisplay Screen Identify",
                WS_POPUP,
                0, 0, 1, 1,
                nullptr,
                nullptr,
                inst,
                this);
            return hwnd != nullptr;
        }

        bool EnsureBitmap(int w, int h)
        {
            if (w <= 0 || h <= 0) return false;
            if (memDc != nullptr && dib != nullptr && bmpWidth == w && bmpHeight == h) return true;
            ReleaseBitmap();
            HDC screenDc = GetDC(nullptr);
            memDc = CreateCompatibleDC(screenDc);
            if (!memDc)
            {
                if (screenDc) ReleaseDC(nullptr, screenDc);
                return false;
            }
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
            if (screenDc) ReleaseDC(nullptr, screenDc);
            if (!dib || !dibBits)
            {
                ReleaseBitmap();
                return false;
            }
            oldBmp = SelectObject(memDc, dib);
            bmpWidth = w;
            bmpHeight = h;
            return true;
        }

        void ReleaseBitmap()
        {
            if (memDc)
            {
                if (oldBmp)
                {
                    SelectObject(memDc, oldBmp);
                    oldBmp = nullptr;
                }
                DeleteDC(memDc);
                memDc = nullptr;
            }
            if (dib)
            {
                DeleteObject(dib);
                dib = nullptr;
            }
            dibBits = nullptr;
            bmpWidth = 0;
            bmpHeight = 0;
        }

        void StopTimers()
        {
            if (hwnd)
            {
                KillTimer(hwnd, kTimerHold);
                KillTimer(hwnd, kTimerFade);
            }
            fadingOut = false;
        }

        bool UpdateAlpha(std::uint8_t alpha)
        {
            if (!hwnd || !memDc || bmpWidth <= 0 || bmpHeight <= 0) return false;
            HDC screenDc = GetDC(nullptr);
            POINT srcOrigin{ 0, 0 };
            SIZE wndSize{ bmpWidth, bmpHeight };
            BLENDFUNCTION blend{};
            blend.BlendOp = AC_SRC_OVER;
            blend.SourceConstantAlpha = alpha;
            blend.AlphaFormat = AC_SRC_ALPHA;
            BOOL ok = UpdateLayeredWindow(
                hwnd, screenDc, &windowPos, &wndSize, memDc, &srcOrigin, 0, &blend, ULW_ALPHA);
            if (screenDc) ReleaseDC(nullptr, screenDc);
            if (ok != FALSE) currentAlpha = alpha;
            return ok != FALSE;
        }

        void Hide()
        {
            StopTimers();
            currentAlpha = 0;
            if (hwnd && IsWindow(hwnd) != FALSE)
            {
                ShowWindow(hwnd, SW_HIDE);
            }
        }

        void Destroy()
        {
            StopTimers();
            if (hwnd)
            {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (IsWindow(hwnd) != FALSE) DestroyWindow(hwnd);
                hwnd = nullptr;
            }
            ReleaseBitmap();
        }
    };

    std::unordered_map<VolumeHud const*, std::unordered_map<std::wstring, std::unique_ptr<IdentifyCardInstance>>>&
    IdentifyCardPools()
    {
        static std::unordered_map<VolumeHud const*, std::unordered_map<std::wstring, std::unique_ptr<IdentifyCardInstance>>> s_pools;
        return s_pools;
    }

    std::wstring BuildIdentifyPoolKey(int screenIndex, RECT const& bounds)
    {
        return std::to_wstring(bounds.left) + L"," + std::to_wstring(bounds.top)
            + L"," + std::to_wstring(bounds.right) + L"," + std::to_wstring(bounds.bottom)
            + L"#" + std::to_wstring(screenIndex);
    }
} // namespace

VolumeHud::VolumeHud()
{
    wchar_t preview[8]{};
    DWORD n1 = GetEnvironmentVariableW(L"MIDISPLAY_PREVIEW_HUD", preview, 8);
    wchar_t modeCh = (n1 > 0) ? preview[0] : L'\0';
    if (modeCh == L'\0')
    {
        DWORD n2 = GetEnvironmentVariableW(L"MONITORSWITCH_PREVIEW_HUD", preview, 8);
        if (n2 > 0) modeCh = preview[0];
    }
    m_preview = (modeCh == L'1');
    m_timedPreview = (modeCh == L'2');

    EnsureWindow();
    EnsureGraphicsResources();
}

VolumeHud::~VolumeHud()
{
    IdentifyCardPools().erase(this);
    StopTimers();
    if (m_hwnd != nullptr)
    {
        SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_dcTarget.Reset();
    ReleaseBitmapBuffer();
    m_dwriteFactory.Reset();
    m_d2dFactory.Reset();
}

bool VolumeHud::EnsureWindow()
{
    if (m_hwnd != nullptr && IsWindow(m_hwnd) != FALSE)
    {
        return true;
    }

    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW existing{};
    existing.cbSize = sizeof(existing);
    if (GetClassInfoExW(instance, kHudWindowClassName, &existing) == FALSE)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &VolumeHud::WindowProc;
        wc.hInstance = instance;
        wc.lpszClassName = kHudWindowClassName;
        if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
    }

    DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
    exStyle |= m_preview ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW;

    m_hwnd = CreateWindowExW(
        exStyle,
        kHudWindowClassName,
        L"MiDisplay HUD",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr,
        nullptr,
        instance,
        this);
    if (m_hwnd != nullptr)
    {
        SetWindowTextW(m_hwnd, L"MiDisplay HUD");
    }
    return m_hwnd != nullptr;
}

bool VolumeHud::EnsureGraphicsResources()
{
    if (!m_d2dFactory)
    {
        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts,
                reinterpret_cast<void**>(m_d2dFactory.ReleaseAndGetAddressOf()))))
        {
            return false;
        }
    }

    if (!m_dwriteFactory)
    {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(m_dwriteFactory.ReleaseAndGetAddressOf()))))
        {
            return false;
        }
        m_iconFontName = FontFamilyExists(m_dwriteFactory.Get(), L"Segoe Fluent Icons")
            ? L"Segoe Fluent Icons"
            : L"Segoe MDL2 Assets";
    }

    if (!m_dcTarget)
    {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f,
            D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, m_dcTarget.ReleaseAndGetAddressOf())) || !m_dcTarget)
        {
            return false;
        }
        m_dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        // 透明预乘 Alpha 图层上必须使用灰度抗锯齿，避免 ClearType 亚像素色边污染 Alpha 通道
        m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }
    return true;
}

bool VolumeHud::EnsureBitmapBuffer(int pixelWidth, int pixelHeight)
{
    if (pixelWidth <= 0 || pixelHeight <= 0)
    {
        return false;
    }
    if (m_memDc != nullptr && m_dib != nullptr && m_bmpWidth == pixelWidth && m_bmpHeight == pixelHeight)
    {
        return true;
    }

    ReleaseBitmapBuffer();

    HDC screenDc = GetDC(nullptr);
    m_memDc = CreateCompatibleDC(screenDc);
    if (m_memDc == nullptr)
    {
        if (screenDc) ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = pixelWidth;
    bmi.bmiHeader.biHeight = -pixelHeight; // top-down 32-bit premultiplied BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    m_dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &m_dibBits, nullptr, 0);
    if (screenDc)
    {
        ReleaseDC(nullptr, screenDc);
    }
    if (m_dib == nullptr || m_dibBits == nullptr)
    {
        ReleaseBitmapBuffer();
        return false;
    }

    m_oldBmp = SelectObject(m_memDc, m_dib);
    m_bmpWidth = pixelWidth;
    m_bmpHeight = pixelHeight;
    return true;
}

void VolumeHud::ReleaseBitmapBuffer()
{
    if (m_memDc != nullptr)
    {
        if (m_oldBmp != nullptr)
        {
            SelectObject(m_memDc, m_oldBmp);
            m_oldBmp = nullptr;
        }
        DeleteDC(m_memDc);
        m_memDc = nullptr;
    }
    if (m_dib != nullptr)
    {
        DeleteObject(m_dib);
        m_dib = nullptr;
    }
    m_dibBits = nullptr;
    m_bmpWidth = 0;
    m_bmpHeight = 0;
}

LRESULT CALLBACK VolumeHud::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE)
    {
        auto const* cs = reinterpret_cast<CREATESTRUCTW const*>(lParam);
        auto* self = static_cast<VolumeHud*>(cs->lpCreateParams);
        if (self != nullptr)
        {
            self->m_hwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    auto* self = reinterpret_cast<VolumeHud*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr)
    {
        return self->HandleMessage(hwnd, message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT VolumeHud::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_MOUSEACTIVATE)
    {
        return MA_NOACTIVATE;
    }
    if (message == WM_NCHITTEST)
    {
        return HTTRANSPARENT;
    }
    if (message == WM_ERASEBKGND)
    {
        return 1;
    }
    if (message == WM_TIMER)
    {
        if (wParam == kTimerHold)
        {
            KillTimer(m_hwnd, kTimerHold);
            m_fadingOut = true;
            SetTimer(m_hwnd, kTimerFade, kFadeIntervalMs, nullptr);
            return 0;
        }
        if (wParam == kTimerFade)
        {
            int nextAlpha = static_cast<int>(m_currentAlpha) - kFadeStepAlpha;
            if (nextAlpha <= 0)
            {
                HideImmediately();
            }
            else
            {
                UpdateWindowAlpha(static_cast<std::uint8_t>(nextAlpha));
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void VolumeHud::StopTimers()
{
    if (m_hwnd != nullptr)
    {
        KillTimer(m_hwnd, kTimerHold);
        KillTimer(m_hwnd, kTimerFade);
    }
    m_fadingOut = false;
}

void VolumeHud::StartAutoHideTimer(int holdMs)
{
    StopTimers();
    if (m_hwnd != nullptr && !m_preview && holdMs > 0)
    {
        SetTimer(m_hwnd, kTimerHold, static_cast<UINT>(holdMs), nullptr);
    }
}

bool VolumeHud::UpdateWindowAlpha(std::uint8_t alpha)
{
    if (m_hwnd == nullptr || m_memDc == nullptr || m_bmpWidth <= 0 || m_bmpHeight <= 0)
    {
        return false;
    }

    HDC screenDc = GetDC(nullptr);
    POINT srcOrigin{ 0, 0 };
    SIZE wndSize{ m_bmpWidth, m_bmpHeight };
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = alpha;
    blend.AlphaFormat = AC_SRC_ALPHA;

    BOOL ok = UpdateLayeredWindow(
        m_hwnd,
        screenDc,
        &m_windowPos,
        &wndSize,
        m_memDc,
        &srcOrigin,
        0,
        &blend,
        ULW_ALPHA);

    if (screenDc != nullptr)
    {
        ReleaseDC(nullptr, screenDc);
    }
    if (ok != FALSE)
    {
        m_currentAlpha = alpha;
    }
    return ok != FALSE;
}

void VolumeHud::RenderAndPresent(
    double bodyWidthDip,
    double bodyHeightDip,
    bool centerOnMonitor,
    RECT const* targetMonitorRect,
    bool autoHide,
    int autoHideMs)
{
    if (!EnsureWindow() || !EnsureGraphicsResources())
    {
        return;
    }

    bool dark = !Ui::SystemUsesLightTheme();
    m_palette = m_themePalette.has_value() ? *m_themePalette : Ui::Palette(dark, Ui::SystemHighContrast());

    // 切换源提示若包含多显示器副标题，自适应加宽胶囊以避免截断
    if (m_mode == Mode::InputSwitch && m_dwriteFactory)
    {
        auto titleFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        auto subFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
        float maxTextW = 0.0f;
        if (auto tl = CreateSingleLineLayout(m_dwriteFactory.Get(), titleFmt.Get(), m_headline, 480.0f, 32.0f))
        {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) maxTextW = std::max(maxTextW, tm.widthIncludingTrailingWhitespace);
        }
        if (!m_subtitle.empty())
        {
            if (auto sl = CreateSingleLineLayout(m_dwriteFactory.Get(), subFmt.Get(), m_subtitle, 480.0f, 32.0f))
            {
                DWRITE_TEXT_METRICS sm{};
                if (SUCCEEDED(sl->GetMetrics(&sm))) maxTextW = std::max(maxTextW, sm.widthIncludingTrailingWhitespace);
            }
        }
        // 左侧 16 padding + 40 图标井 + 12 间距 + 文案宽度 + 18 右边距
        bodyWidthDip = std::clamp(static_cast<double>(maxTextW) + 86.0, 248.0, 356.0);
    }

    bool hasValidTarget = IsValidRect(targetMonitorRect);
    HMONITOR monitor = nullptr;
    if (hasValidTarget)
    {
        monitor = MonitorFromRect(targetMonitorRect, MONITOR_DEFAULTTONEAREST);
    }
    else
    {
        POINT cursor{};
        if (GetCursorPos(&cursor) != FALSE)
        {
            monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        }
        if (monitor == nullptr)
        {
            monitor = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
        }
    }

    RECT bounds{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE)
    {
        bounds = centerOnMonitor
            ? (hasValidTarget ? *targetMonitorRect : info.rcMonitor)
            : info.rcWork;
    }
    else if (hasValidTarget)
    {
        bounds = *targetMonitorRect;
    }

    UINT dpi = QueryMonitorDpi(monitor, m_hwnd);
    double scale = static_cast<double>(dpi > 0 ? dpi : 96U) / 96.0;

    float totalWidthDip = static_cast<float>(bodyWidthDip) + kShadowInsetDip * 2.0f;
    float totalHeightDip = static_cast<float>(bodyHeightDip) + kShadowInsetDip * 2.0f;
    int pixelW = std::max(1, static_cast<int>(std::lround(static_cast<double>(totalWidthDip) * scale)));
    int pixelH = std::max(1, static_cast<int>(std::lround(static_cast<double>(totalHeightDip) * scale)));

    if (!EnsureBitmapBuffer(pixelW, pixelH))
    {
        return;
    }

    int boundsW = bounds.right - bounds.left;
    int boundsH = bounds.bottom - bounds.top;
    int x = bounds.left + (boundsW - pixelW) / 2;
    int y = 0;
    if (centerOnMonitor)
    {
        y = bounds.top + (boundsH - pixelH) / 2;
    }
    else
    {
        int insetPx = static_cast<int>(std::lround(static_cast<double>(kShadowInsetDip) * scale));
        int bodyPixelH = std::max(1, static_cast<int>(std::lround(bodyHeightDip * scale)));
        int bottomOffset = std::max(
            static_cast<int>(std::lround(36.0 * scale)),
            static_cast<int>(std::lround(boundsH * 0.08)));
        int bodyTopY = bounds.bottom - bodyPixelH - bottomOffset;
        if (bodyTopY < bounds.top + insetPx)
        {
            bodyTopY = bounds.top + insetPx;
        }
        y = bodyTopY - insetPx;
    }
    m_windowPos = POINT{ x, y };

    // 绑定内存位图并使用物理屏幕真实 DPI 绘制全抗锯齿矢量胶囊（胶囊外 100% Alpha = 0）
    std::memset(m_dibBits, 0, static_cast<size_t>(pixelW) * static_cast<size_t>(pixelH) * 4u);
    RECT bindRect{ 0, 0, pixelW, pixelH };
    if (FAILED(m_dcTarget->BindDC(m_memDc, &bindRect)))
    {
        return;
    }

    float fDpi = static_cast<float>(dpi > 0 ? dpi : 96U);
    m_dcTarget->SetDpi(fDpi, fDpi);
    m_dcTarget->BeginDraw();
    m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    DrawScene(
        m_dcTarget.Get(),
        totalWidthDip,
        totalHeightDip,
        static_cast<float>(bodyWidthDip),
        static_cast<float>(bodyHeightDip));

    if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
    {
        m_dcTarget.Reset();
        if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_memDc, &bindRect)))
        {
            m_dcTarget->SetDpi(fDpi, fDpi);
            m_dcTarget->BeginDraw();
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            DrawScene(
                m_dcTarget.Get(),
                totalWidthDip,
                totalHeightDip,
                static_cast<float>(bodyWidthDip),
                static_cast<float>(bodyHeightDip));
            m_dcTarget->EndDraw();
        }
    }

    StopTimers();
    UpdateWindowAlpha(255);
    SetWindowPos(
        m_hwnd,
        HWND_TOPMOST,
        0,
        0,
        0,
        0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    if (autoHide && autoHideMs > 0)
    {
        StartAutoHideTimer(m_timedPreview ? std::max(autoHideMs, 2400) : autoHideMs);
    }
}

void VolumeHud::DrawScene(
    ID2D1RenderTarget* rt,
    float totalWidthDip,
    float totalHeightDip,
    float bodyWidthDip,
    float bodyHeightDip)
{
    D2D1_RECT_F bodyRect = D2D1::RectF(
        kShadowInsetDip,
        kShadowInsetDip,
        kShadowInsetDip + bodyWidthDip,
        kShadowInsetDip + bodyHeightDip);

    float radius = (m_mode == Mode::DisplayIdentify)
        ? static_cast<float>(Ui::kCardRadius)
        : (bodyHeightDip * 0.5f); // 完美半圆胶囊端头 (r = 34 DIP)

    D2D1_ROUNDED_RECT glassShape = D2D1::RoundedRect(bodyRect, radius, radius);
    DrawLiquidGlassSurface(rt, glassShape, totalWidthDip, totalHeightDip);

    if (m_mode == Mode::DisplayIdentify)
    {
        DrawIdentifyContent(rt, bodyRect);
    }
    else
    {
        DrawCapsuleContent(rt, bodyRect);
    }
}

void VolumeHud::DrawLiquidGlassSurface(
    ID2D1RenderTarget* rt,
    D2D1_ROUNDED_RECT const& shape,
    float totalW,
    float totalH)
{
    if (!rt || !m_d2dFactory) return;

    bool const dark = m_palette.IsDark;
    bool const hc = m_palette.HighContrast;

    ComPtr<ID2D1RoundedRectangleGeometry> bodyGeom;
    m_d2dFactory->CreateRoundedRectangleGeometry(shape, &bodyGeom);

    // 1. 仅在胶囊外部绘制多级羽化光学投影（通过 Exclude 几何遮罩彻底隔离胶囊内部，保持玻璃纯净透亮）
    if (!hc && bodyGeom)
    {
        ComPtr<ID2D1RectangleGeometry> canvasGeom;
        ComPtr<ID2D1PathGeometry> exteriorMask;
        if (SUCCEEDED(m_d2dFactory->CreateRectangleGeometry(D2D1::RectF(0.0f, 0.0f, totalW, totalH), &canvasGeom)) &&
            SUCCEEDED(m_d2dFactory->CreatePathGeometry(&exteriorMask)))
        {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(exteriorMask->Open(&sink)))
            {
                canvasGeom->CombineWithGeometry(
                    bodyGeom.Get(),
                    D2D1_COMBINE_MODE_EXCLUDE,
                    nullptr,
                    D2D1_DEFAULT_FLATTENING_TOLERANCE,
                    sink.Get());
                sink->Close();

                ComPtr<ID2D1Layer> shadowLayer;
                if (SUCCEEDED(rt->CreateLayer(nullptr, &shadowLayer)))
                {
                    rt->PushLayer(
                        D2D1::LayerParameters(D2D1::InfiniteRect(), exteriorMask.Get()),
                        shadowLayer.Get());

                    ComPtr<ID2D1SolidColorBrush> shadowBrush;
                    rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &shadowBrush);
                    if (shadowBrush)
                    {
                        constexpr int kRings = 12;
                        float const ringBaseAlpha = dark ? 0.055f : 0.022f;
                        for (int i = kRings; i >= 1; --i)
                        {
                            float t = static_cast<float>(i) / static_cast<float>(kRings);
                            float expand = 1.15f * static_cast<float>(i);
                            float yShift = 0.8f + 3.4f * t;
                            float falloff = std::pow(1.0f - (t - 1.0f / kRings) * 0.92f, 2.35f);
                            shadowBrush->SetOpacity(ringBaseAlpha * falloff);

                            D2D1_ROUNDED_RECT ring{};
                            ring.rect = D2D1::RectF(
                                shape.rect.left - expand,
                                shape.rect.top - expand * 0.78f + yShift,
                                shape.rect.right + expand,
                                shape.rect.bottom + expand + yShift);
                            ring.radiusX = shape.radiusX + expand;
                            ring.radiusY = shape.radiusY + expand;
                            rt->FillRoundedRectangle(ring, shadowBrush.Get());
                        }
                    }

                    rt->PopLayer();
                }
            }
        }
    }

    // 2. Level 2 悬浮光学玻璃主体（细腻瓷白/曜石半透明渐变，彻底告别蓝色偏色与死白底框）
    {
        D2D1_GRADIENT_STOP stops[3]{};
        if (!dark)
        {
            float topA = hc ? 0.98f : 0.92f;
            float midA = hc ? 0.97f : 0.90f;
            float botA = hc ? 0.97f : 0.88f;
            stops[0] = { 0.0f, RgbaF(0xFA, 0xFB, 0xFD, topA) };
            stops[1] = { 0.52f, RgbaF(0xF5, 0xF6, 0xFA, midA) };
            stops[2] = { 1.0f, RgbaF(0xEF, 0xF1, 0xF5, botA) };
        }
        else
        {
            float topA = hc ? 0.98f : 0.91f;
            float midA = hc ? 0.97f : 0.89f;
            float botA = hc ? 0.97f : 0.88f;
            stops[0] = { 0.0f, RgbaF(0x25, 0x28, 0x30, topA) };
            stops[1] = { 0.52f, RgbaF(0x1E, 0x20, 0x27, midA) };
            stops[2] = { 1.0f, RgbaF(0x18, 0x1A, 0x20, botA) };
        }

        ComPtr<ID2D1GradientStopCollection> stopCol;
        ComPtr<ID2D1LinearGradientBrush> fillBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &stopCol)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(shape.rect.left, shape.rect.top),
                    D2D1::Point2F(shape.rect.left, shape.rect.bottom)),
                stopCol.Get(),
                &fillBrush)))
        {
            rt->FillRoundedRectangle(shape, fillBrush.Get());
        }
    }

    // 3. 顶部微折射光泽层（仅覆于上半部并严格裁剪在胶囊几何内部）
    if (!hc && bodyGeom)
    {
        ComPtr<ID2D1Layer> sheenLayer;
        if (SUCCEEDED(rt->CreateLayer(nullptr, &sheenLayer)))
        {
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), bodyGeom.Get()), sheenLayer.Get());

            D2D1_GRADIENT_STOP sheenStops[2] = {
                { 0.0f, RgbaF(0xFF, 0xFF, 0xFF, dark ? 0.07f : 0.34f) },
                { 1.0f, RgbaF(0xFF, 0xFF, 0xFF, 0.0f) }
            };
            ComPtr<ID2D1GradientStopCollection> sheenCol;
            ComPtr<ID2D1LinearGradientBrush> sheenBrush;
            float midY = shape.rect.top + (shape.rect.bottom - shape.rect.top) * 0.48f;
            if (SUCCEEDED(rt->CreateGradientStopCollection(sheenStops, 2, &sheenCol)) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(shape.rect.left, shape.rect.top),
                        D2D1::Point2F(shape.rect.left, midY)),
                    sheenCol.Get(),
                    &sheenBrush)))
            {
                rt->FillRectangle(
                    D2D1::RectF(shape.rect.left, shape.rect.top, shape.rect.right, midY),
                    sheenBrush.Get());
            }

            rt->PopLayer();
        }
    }

    // 4. 内侧顶部受光高光边（Rim Light）+ 外沿极细轮廓定界线（纯白壁纸上同样边界清晰）
    {
        D2D1_ROUNDED_RECT innerRim = shape;
        innerRim.rect.left += 0.5f;
        innerRim.rect.top += 0.5f;
        innerRim.rect.right -= 0.5f;
        innerRim.rect.bottom -= 0.5f;
        innerRim.radiusX = std::max(1.0f, shape.radiusX - 0.5f);
        innerRim.radiusY = std::max(1.0f, shape.radiusY - 0.5f);

        D2D1_GRADIENT_STOP rimStops[2] = {
            { 0.0f, dark ? RgbaF(0xFF, 0xFF, 0xFF, hc ? 0.35f : 0.22f)
                         : RgbaF(0xFF, 0xFF, 0xFF, hc ? 1.00f : 0.94f) },
            { 1.0f, dark ? RgbaF(0xFF, 0xFF, 0xFF, hc ? 0.14f : 0.05f)
                         : RgbaF(0xFF, 0xFF, 0xFF, hc ? 0.55f : 0.36f) }
        };
        ComPtr<ID2D1GradientStopCollection> rimCol;
        ComPtr<ID2D1LinearGradientBrush> rimBrush;
        if (SUCCEEDED(rt->CreateGradientStopCollection(rimStops, 2, &rimCol)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(innerRim.rect.left, innerRim.rect.top),
                    D2D1::Point2F(innerRim.rect.left, innerRim.rect.bottom)),
                rimCol.Get(),
                &rimBrush)))
        {
            rt->DrawRoundedRectangle(innerRim, rimBrush.Get(), 1.0f);
        }

        ComPtr<ID2D1SolidColorBrush> outerStroke;
        rt->CreateSolidColorBrush(
            dark ? RgbaF(0x00, 0x00, 0x00, hc ? 0.60f : 0.40f)
                 : RgbaF(0x11, 0x11, 0x14, hc ? 0.24f : 0.08f),
            &outerStroke);
        if (outerStroke)
        {
            rt->DrawRoundedRectangle(shape, outerStroke.Get(), 0.6f);
        }
    }
}

void VolumeHud::DrawCapsuleContent(ID2D1RenderTarget* rt, D2D1_RECT_F const& bodyRect)
{
    if (!rt || !m_dwriteFactory) return;

    float const leftPad = 14.0f;
    float const rightPad = 16.0f;
    float const midY = (bodyRect.top + bodyRect.bottom) * 0.5f;

    bool const dimmed = (m_mode == Mode::Volume && m_muted);
    bool const invertedWell = (m_mode == Mode::InputSwitch);

    // 1. 左侧 40×40 圆形图标井
    float const wellRadius = 20.0f;
    D2D1_POINT_2F wellCenter = D2D1::Point2F(bodyRect.left + leftPad + wellRadius, midY);
    {
        ComPtr<ID2D1SolidColorBrush> wellBrush;
        D2D1_COLOR_F wellColor = invertedWell
            ? ToD2DColor(m_palette.InkCapsuleFill)
            : ToD2DColor(m_palette.Tile, m_palette.IsDark ? 0.82f : 0.85f);
        if (SUCCEEDED(rt->CreateSolidColorBrush(wellColor, &wellBrush)))
        {
            rt->FillEllipse(D2D1::Ellipse(wellCenter, wellRadius, wellRadius), wellBrush.Get());
        }

        auto iconFmt = CreateTextFormat(
            m_dwriteFactory.Get(),
            m_iconFontName.c_str(),
            invertedWell ? 16.0f : 17.5f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ComPtr<ID2D1SolidColorBrush> iconBrush;
        D2D1_COLOR_F iconColor = invertedWell
            ? ToD2DColor(m_palette.InkCapsuleText)
            : ToD2DColor(dimmed ? m_palette.Titanium2 : m_palette.Ink);
        if (iconFmt && SUCCEEDED(rt->CreateSolidColorBrush(iconColor, &iconBrush)))
        {
            wchar_t glyphStr[2] = { m_iconGlyph, L'\0' };
            D2D1_RECT_F iconBox = D2D1::RectF(
                wellCenter.x - wellRadius,
                wellCenter.y - wellRadius,
                wellCenter.x + wellRadius,
                wellCenter.y + wellRadius);
            rt->DrawText(glyphStr, 1, iconFmt.Get(), iconBox, iconBrush.Get());
        }
    }

    // 2. 右侧数值区（24 DIP 等宽数字 + 基线对齐单位，或 "静音"）
    float rightOccupiedWidth = 0.0f;
    float const metricRightX = bodyRect.right - rightPad;
    if (m_showMetric && !m_valueText.empty())
    {
        ComPtr<ID2D1SolidColorBrush> valBrush;
        ComPtr<ID2D1SolidColorBrush> unitBrush;
        rt->CreateSolidColorBrush(ToD2DColor(dimmed ? m_palette.Titanium : m_palette.Ink), &valBrush);
        rt->CreateSolidColorBrush(ToD2DColor(m_palette.Titanium), &unitBrush);

        if (m_valueIsWord)
        {
            auto wordFmt = CreateTextFormat(
                m_dwriteFactory.Get(),
                L"Segoe UI",
                14.0f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_TRAILING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto layout = CreateSingleLineLayout(m_dwriteFactory.Get(), wordFmt.Get(), m_valueText, 64.0f, 36.0f))
            {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                rightOccupiedWidth = std::max(44.0f, std::ceil(tm.width) + 4.0f);
                if (valBrush)
                {
                    rt->DrawTextLayout(D2D1::Point2F(metricRightX - 64.0f, midY - 18.0f), layout.Get(), valBrush.Get());
                }
            }
        }
        else
        {
            auto valFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 24.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            auto unitFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
            auto valLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), valFmt.Get(), m_valueText, 96.0f, 40.0f, true);

            if (valLayout)
            {
                DWRITE_TEXT_METRICS valMetrics{};
                valLayout->GetMetrics(&valMetrics);
                DWRITE_LINE_METRICS valLine{};
                UINT32 lineCount = 0;
                valLayout->GetLineMetrics(&valLine, 1, &lineCount);

                float unitW = 0.0f;
                float unitBaseline = 0.0f;
                ComPtr<IDWriteTextLayout> unitLayout;
                if (!m_unitText.empty() && unitFmt)
                {
                    unitLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), unitFmt.Get(), m_unitText, 32.0f, 24.0f, false);
                    if (unitLayout)
                    {
                        DWRITE_TEXT_METRICS um{};
                        unitLayout->GetMetrics(&um);
                        unitW = um.widthIncludingTrailingWhitespace;
                        DWRITE_LINE_METRICS ul{};
                        UINT32 ulc = 0;
                        unitLayout->GetLineMetrics(&ul, 1, &ulc);
                        unitBaseline = ul.baseline;
                    }
                }

                float gap = (unitW > 0.0f) ? 1.5f : 0.0f;
                float totalMetricW = valMetrics.width + gap + unitW;
                rightOccupiedWidth = std::max(46.0f, std::ceil(totalMetricW) + 2.0f);

                float valX = metricRightX - totalMetricW;
                float valY = midY - valMetrics.height * 0.5f - 0.5f;
                if (valBrush)
                {
                    rt->DrawTextLayout(D2D1::Point2F(valX, valY), valLayout.Get(), valBrush.Get());
                }
                if (unitLayout && unitBrush)
                {
                    float unitX = valX + valMetrics.width + gap;
                    float unitY = valY + (valLine.baseline - unitBaseline);
                    rt->DrawTextLayout(D2D1::Point2F(unitX, unitY), unitLayout.Get(), unitBrush.Get());
                }
            }
        }
    }

    // 3. 中间信息与 5 DIP 单色墨黑胶囊进度条
    float const centerLeft = wellCenter.x + wellRadius + 13.0f;
    float const centerRight = (rightOccupiedWidth > 0.0f)
        ? (metricRightX - rightOccupiedWidth - 12.0f)
        : (bodyRect.right - rightPad);
    float const centerWidth = std::max(40.0f, centerRight - centerLeft);

    ComPtr<ID2D1SolidColorBrush> inkBrush;
    ComPtr<ID2D1SolidColorBrush> titaniumBrush;
    rt->CreateSolidColorBrush(ToD2DColor(m_palette.Ink), &inkBrush);
    rt->CreateSolidColorBrush(ToD2DColor(m_palette.Titanium), &titaniumBrush);

    if (m_showProgress)
    {
        bool prominentHeadline = (m_mode == Mode::HoldToScreenOff);
        float titleFontSize = prominentHeadline ? 13.0f : 12.0f;
        auto titleFmt = CreateTextFormat(
            m_dwriteFactory.Get(),
            L"Segoe UI",
            titleFontSize,
            prominentHeadline ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_MEDIUM);

        float const blockTop = midY - 13.75f;
        float textLeft = centerLeft;

        if (m_showMonitorGlyph && titaniumBrush)
        {
            auto miniGlyphFmt = CreateTextFormat(
                m_dwriteFactory.Get(),
                m_iconFontName.c_str(),
                10.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (miniGlyphFmt)
            {
                wchar_t monStr[2] = { L'\uE7F4', L'\0' };
                rt->DrawText(
                    monStr,
                    1,
                    miniGlyphFmt.Get(),
                    D2D1::RectF(centerLeft, blockTop, centerLeft + 13.0f, blockTop + 16.0f),
                    titaniumBrush.Get());
                textLeft += 15.5f;
            }
        }

        if (auto headLayout = CreateSingleLineLayout(
                m_dwriteFactory.Get(),
                titleFmt.Get(),
                m_headline,
                std::max(24.0f, centerRight - textLeft),
                18.0f))
        {
            ID2D1SolidColorBrush* hb = prominentHeadline ? inkBrush.Get() : titaniumBrush.Get();
            if (hb)
            {
                rt->DrawTextLayout(D2D1::Point2F(textLeft, blockTop), headLayout.Get(), hb);
            }
        }

        // Preserve the legacy geometry. The themed meter has a stronger, flat track.
        bool const themed = m_themePalette.has_value();
        float const barHeight = themed ? (m_palette.HighContrast ? 8.0f : 6.0f) : kProgressHeightDip;
        float const barTop = blockTop + 22.5f - (barHeight - kProgressHeightDip) * 0.5f;
        float const barRadius = barHeight * 0.5f;
        D2D1_ROUNDED_RECT trackRect = D2D1::RoundedRect(
            D2D1::RectF(centerLeft, barTop, centerLeft + centerWidth, barTop + barHeight),
            barRadius,
            barRadius);

        ComPtr<ID2D1SolidColorBrush> trackBgBrush;
        rt->CreateSolidColorBrush(
            ToD2DColor(m_palette.Ink, themed ? (m_palette.IsDark ? 0.23f : 0.15f) : (m_palette.IsDark ? 0.16f : 0.10f)),
            &trackBgBrush);
        if (trackBgBrush)
        {
            rt->FillRoundedRectangle(trackRect, trackBgBrush.Get());
            if (themed && m_palette.HighContrast && inkBrush)
                rt->DrawRoundedRectangle(trackRect, inkBrush.Get(), 1.0f);
        }

        float clamped = static_cast<float>(std::clamp(m_progress, 0.0, 1.0));
        if (clamped > 0.0f)
        {
            float fillW = std::min(centerWidth, std::max(barHeight, centerWidth * clamped));
            D2D1_ROUNDED_RECT fillRect = D2D1::RoundedRect(
                D2D1::RectF(centerLeft, barTop, centerLeft + fillW, barTop + barHeight),
                barRadius,
                barRadius);
            ComPtr<ID2D1SolidColorBrush> fillBrush;
            D2D1_COLOR_F fillCol = dimmed
                ? ToD2DColor(m_palette.Titanium2, 0.45f)
                : ToD2DColor(m_palette.Ink);
            if (SUCCEEDED(rt->CreateSolidColorBrush(fillCol, &fillBrush)))
            {
                rt->FillRoundedRectangle(fillRect, fillBrush.Get());
            }
        }
    }
    else
    {
        // InputSwitch 双行/单行居中排布
        auto headFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        auto headLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), headFmt.Get(), m_headline, centerWidth, 22.0f, true);
        if (!m_subtitle.empty())
        {
            auto subFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 12.0f, DWRITE_FONT_WEIGHT_MEDIUM);
            auto subLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), subFmt.Get(), m_subtitle, centerWidth, 20.0f, true);
            float topY = midY - 18.0f;
            if (headLayout && inkBrush)
            {
                rt->DrawTextLayout(D2D1::Point2F(centerLeft, topY), headLayout.Get(), inkBrush.Get());
            }
            if (subLayout && titaniumBrush)
            {
                rt->DrawTextLayout(D2D1::Point2F(centerLeft, topY + 19.5f), subLayout.Get(), titaniumBrush.Get());
            }
        }
        else if (headLayout && inkBrush)
        {
            DWRITE_TEXT_METRICS hm{};
            headLayout->GetMetrics(&hm);
            rt->DrawTextLayout(D2D1::Point2F(centerLeft, midY - hm.height * 0.5f), headLayout.Get(), inkBrush.Get());
        }
    }
}

void VolumeHud::DrawMonitorOrientationGraphic(
    ID2D1RenderTarget* rt,
    D2D1_RECT_F const& box,
    bool isBuiltin,
    bool isPortrait,
    D2D1_COLOR_F const& strokeColor,
    D2D1_COLOR_F const& fillColor)
{
    if (!rt) return;

    float const boxSize = std::min(box.right - box.left, box.bottom - box.top);
    float const cx = (box.left + box.right) * 0.5f;
    float const cy = (box.top + box.bottom) * 0.5f;

    ComPtr<ID2D1SolidColorBrush> strokeBrush;
    ComPtr<ID2D1SolidColorBrush> fillBrush;
    rt->CreateSolidColorBrush(strokeColor, &strokeBrush);
    rt->CreateSolidColorBrush(fillColor, &fillBrush);
    if (!strokeBrush) return;

    if (isBuiltin && m_dwriteFactory)
    {
        auto laptopFmt = CreateTextFormat(
            m_dwriteFactory.Get(),
            m_iconFontName.c_str(),
            std::max(12.0f, boxSize * 0.58f),
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (laptopFmt)
        {
            wchar_t glyph[2] = { L'\uE7F8', L'\0' };
            rt->DrawText(glyph, 1, laptopFmt.Get(), box, strokeBrush.Get());
        }
        return;
    }

    // 统一横向 16:10 显示器图形 + 稳稳朝下的立柱与底座（已弃用竖向显示器图标造型）
    (void)isPortrait;
    float const s = std::max(0.45f, boxSize / 32.0f);
    float const stroke = std::max(1.2f, 1.75f * s);
    float const panelW = 24.0f * s;
    float const panelH = 15.0f * s;
    float const outerR = 3.2f * s;
    float const standH = 3.2f * s;
    float const baseW = 10.6f * s;

    float const totalH = panelH + standH + stroke;
    float const topY = cy - totalH * 0.5f;

    D2D1_RECT_F panelRect = D2D1::RectF(
        cx - panelW * 0.5f,
        topY,
        cx + panelW * 0.5f,
        topY + panelH);
    D2D1_ROUNDED_RECT outerRr = D2D1::RoundedRect(panelRect, outerR, outerR);
    if (fillBrush)
    {
        rt->FillRoundedRectangle(outerRr, fillBrush.Get());
    }
    rt->DrawRoundedRectangle(outerRr, strokeBrush.Get(), stroke);

    float const neckTop = panelRect.bottom;
    float const neckBot = neckTop + standH;
    rt->DrawLine(D2D1::Point2F(cx, neckTop), D2D1::Point2F(cx, neckBot), strokeBrush.Get(), stroke);
    rt->DrawLine(
        D2D1::Point2F(cx - baseW * 0.5f, neckBot),
        D2D1::Point2F(cx + baseW * 0.5f, neckBot),
        strokeBrush.Get(),
        stroke);
}

void VolumeHud::DrawIdentifyContent(ID2D1RenderTarget* rt, D2D1_RECT_F const& bodyRect)
{
    if (!rt || !m_dwriteFactory) return;

    float const pad = 18.0f;
    float const midY = (bodyRect.top + bodyRect.bottom) * 0.5f;

    // 左侧 56×56 同心圆角井（ConcentricRadius(26, 14) = 12 DIP）
    float const wellSize = 56.0f;
    float const wellR = static_cast<float>(Ui::ConcentricRadius(Ui::kCardRadius, 14.0));
    D2D1_RECT_F wellRect = D2D1::RectF(
        bodyRect.left + pad,
        midY - wellSize * 0.5f,
        bodyRect.left + pad + wellSize,
        midY + wellSize * 0.5f);

    ComPtr<ID2D1SolidColorBrush> wellBrush;
    rt->CreateSolidColorBrush(ToD2DColor(m_palette.Tile, m_palette.IsDark ? 0.82f : 0.86f), &wellBrush);
    if (wellBrush)
    {
        rt->FillRoundedRectangle(D2D1::RoundedRect(wellRect, wellR, wellR), wellBrush.Get());
    }

    ComPtr<ID2D1SolidColorBrush> inkBrush;
    ComPtr<ID2D1SolidColorBrush> titaniumBrush;
    rt->CreateSolidColorBrush(ToD2DColor(m_palette.Ink), &inkBrush);
    rt->CreateSolidColorBrush(ToD2DColor(m_palette.Titanium), &titaniumBrush);

    if (m_identifyScreenIndex > 0)
    {
        std::wstring idxStr = std::to_wstring(m_identifyScreenIndex);
        auto idxFmt = CreateTextFormat(
            m_dwriteFactory.Get(),
            L"Segoe UI",
            28.0f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (auto idxLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), idxFmt.Get(), idxStr, wellSize, wellSize, true))
        {
            if (inkBrush)
            {
                rt->DrawTextLayout(D2D1::Point2F(wellRect.left, wellRect.top), idxLayout.Get(), inkBrush.Get());
            }
        }
    }
    else
    {
        bool isBuiltin = (m_identifyScreenIndex < 0);
        D2D1_RECT_F iconBox = D2D1::RectF(
            wellRect.left + 12.0f,
            wellRect.top + 12.0f,
            wellRect.right - 12.0f,
            wellRect.bottom - 12.0f);
        DrawMonitorOrientationGraphic(
            rt,
            iconBox,
            isBuiltin,
            m_identifyIsPortrait,
            ToD2DColor(m_palette.Ink),
            ToD2DColor(m_palette.Ink, 0.12f));
    }

    // 右侧标题 + 分辨率刷新率 + 状态胶囊
    float const infoLeft = wellRect.right + 16.0f;
    float const infoRight = bodyRect.right - pad;
    float const infoWidth = std::max(60.0f, infoRight - infoLeft);

    bool const hasSub = !m_identifySubtitle.empty();
    bool const hasBadge = !m_identifyBadgeText.empty();
    float totalStackH = 24.0f + (hasSub ? 20.0f : 0.0f) + (hasBadge ? 26.0f : 0.0f);
    float curY = midY - totalStackH * 0.5f;

    float titleX = infoLeft;
    if (m_identifyScreenIndex > 0)
    {
        D2D1_RECT_F miniBox = D2D1::RectF(infoLeft, curY + 3.0f, infoLeft + 18.0f, curY + 21.0f);
        DrawMonitorOrientationGraphic(
            rt,
            miniBox,
            false,
            m_identifyIsPortrait,
            ToD2DColor(m_palette.Ink),
            ToD2DColor(m_palette.Ink, 0.12f));
        titleX += 24.0f;
    }

    auto titleFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 17.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (auto titleLayout = CreateSingleLineLayout(
            m_dwriteFactory.Get(),
            titleFmt.Get(),
            m_identifyTitle,
            std::max(40.0f, infoRight - titleX),
            24.0f))
    {
        if (inkBrush)
        {
            rt->DrawTextLayout(D2D1::Point2F(titleX, curY), titleLayout.Get(), inkBrush.Get());
        }
    }
    curY += 24.5f;

    if (hasSub)
    {
        auto subFmt = CreateTextFormat(m_dwriteFactory.Get(), L"Segoe UI", 12.5f, DWRITE_FONT_WEIGHT_MEDIUM);
        if (auto subLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), subFmt.Get(), m_identifySubtitle, infoWidth, 18.0f, true))
        {
            if (titaniumBrush)
            {
                rt->DrawTextLayout(D2D1::Point2F(infoLeft, curY), subLayout.Get(), titaniumBrush.Get());
            }
        }
        curY += 21.0f;
    }

    if (hasBadge)
    {
        bool isOnline = IsPositiveBadgeText(m_identifyBadgeText);
        bool isError = IsErrorBadgeText(m_identifyBadgeText);
        D2D1_COLOR_F dotColor = isError
            ? ToD2DColor(m_palette.Ember)
            : (isOnline ? ToD2DColor(m_palette.Jade) : ToD2DColor(m_palette.Titanium2));
        D2D1_COLOR_F pillBg = isError
            ? ToD2DColor(m_palette.EmberWash)
            : (isOnline ? ToD2DColor(m_palette.JadeWash) : ToD2DColor(m_palette.Tile, 0.90f));
        D2D1_COLOR_F textColor = isError
            ? ToD2DColor(m_palette.Ember)
            : (isOnline ? ToD2DColor(m_palette.Jade) : ToD2DColor(m_palette.Titanium));

        auto badgeFmt = CreateTextFormat(
            m_dwriteFactory.Get(),
            L"Segoe UI",
            11.5f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (auto badgeLayout = CreateSingleLineLayout(m_dwriteFactory.Get(), badgeFmt.Get(), m_identifyBadgeText, infoWidth - 26.0f, 22.0f, true))
        {
            DWRITE_TEXT_METRICS bm{};
            badgeLayout->GetMetrics(&bm);
            float pillH = 22.0f;
            float pillW = std::min(infoWidth, bm.widthIncludingTrailingWhitespace + 25.0f);
            D2D1_ROUNDED_RECT pillRr = D2D1::RoundedRect(
                D2D1::RectF(infoLeft, curY + 1.0f, infoLeft + pillW, curY + 1.0f + pillH),
                pillH * 0.5f,
                pillH * 0.5f);

            ComPtr<ID2D1SolidColorBrush> bgB;
            ComPtr<ID2D1SolidColorBrush> dotB;
            ComPtr<ID2D1SolidColorBrush> txtB;
            rt->CreateSolidColorBrush(pillBg, &bgB);
            rt->CreateSolidColorBrush(dotColor, &dotB);
            rt->CreateSolidColorBrush(textColor, &txtB);

            if (bgB) rt->FillRoundedRectangle(pillRr, bgB.Get());
            if (dotB)
            {
                rt->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(infoLeft + 10.5f, curY + 1.0f + pillH * 0.5f), 3.0f, 3.0f),
                    dotB.Get());
            }
            if (txtB)
            {
                rt->DrawTextLayout(D2D1::Point2F(infoLeft + 18.0f, curY + 1.0f), badgeLayout.Get(), txtB.Get());
            }
        }
    }
}

void VolumeHud::Show(int volume, int maximum, bool muted, wchar_t const* monitorName)
{
    ShowVolume(volume, maximum, muted, monitorName, nullptr);
}

void VolumeHud::ShowVolume(
    int volume,
    int maximum,
    bool muted,
    wchar_t const* monitorName,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::Volume;
    m_muted = muted;

    int safeMax = std::max(1, maximum);
    int clampedVol = std::clamp(volume, 0, safeMax);
    double ratio = static_cast<double>(clampedVol) / static_cast<double>(safeMax);
    m_progress = muted ? 0.0 : ratio;

    m_iconGlyph = (muted || clampedVol <= 0)
        ? L'\uE74F'
        : (ratio < 0.34 ? L'\uE993' : (ratio < 0.67 ? L'\uE994' : L'\uE995'));
    m_showMonitorGlyph = true;
    m_headline = (monitorName && monitorName[0] != L'\0')
        ? std::wstring(monitorName)
        : std::wstring(L"Redmi G Pro 27U");
    m_subtitle.clear();
    m_showProgress = true;
    m_showMetric = true;

    if (muted)
    {
        m_valueText = L"静音";
        m_unitText.clear();
        m_valueIsWord = true;
    }
    else
    {
        m_valueText = std::to_wstring(clampedVol);
        m_unitText.clear();
        m_valueIsWord = false;
    }

    RenderAndPresent(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kDefaultAutoHideMs);
}

void VolumeHud::ShowBrightness(int brightness, wchar_t const* monitorName, RECT const* targetMonitorRect)
{
    m_mode = Mode::Brightness;
    m_muted = false;

    int clamped = std::clamp(brightness, 0, 100);
    m_progress = static_cast<double>(clamped) / 100.0;

    m_iconGlyph = L'\uE706';
    m_showMonitorGlyph = true;
    m_headline = (monitorName && monitorName[0] != L'\0')
        ? std::wstring(monitorName)
        : std::wstring(L"Redmi G Pro 27U");
    m_subtitle.clear();
    m_showProgress = true;
    m_showMetric = true;
    m_valueText = std::to_wstring(clamped);
    m_unitText = L"%";
    m_valueIsWord = false;

    RenderAndPresent(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kDefaultAutoHideMs);
}

void VolumeHud::ShowHoldToScreenOff(
    int remainingSeconds,
    double progress,
    wchar_t const* /*monitorName*/,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::HoldToScreenOff;
    m_muted = false;
    m_progress = std::clamp(progress, 0.0, 1.0);

    m_iconGlyph = L'\uE708';
    m_showMonitorGlyph = false;
    m_headline = L"继续按住以熄屏";
    m_subtitle.clear();
    m_showProgress = true;
    m_showMetric = true;
    m_valueText = std::to_wstring(std::max(1, remainingSeconds));
    m_unitText = L"s";
    m_valueIsWord = false;

    // 持续按住倒计时不按常规时长自动隐藏（外部 HideImmediately() 或后续 Show* 会替换它），
    // 但仍挂一个 2.5s 保底看门狗：每次刷新进度都会重置（RenderAndPresent 先 StopTimers 再重新计时），
    // 一旦停止刷新超过 2.5s 即自动淡出，避免状态机异常中断时 HUD 永久置顶残留。
    RenderAndPresent(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kHoldToScreenOffWatchdogMs);
}

void VolumeHud::ShowInputSwitch(
    wchar_t const* headline,
    wchar_t const* subtitle,
    RECT const* targetMonitorRect)
{
    m_mode = Mode::InputSwitch;
    m_muted = false;
    m_progress = 0.0;

    m_iconGlyph = L'\uE7F4';
    m_showMonitorGlyph = false;
    m_headline = (headline && headline[0] != L'\0')
        ? std::wstring(headline)
        : std::wstring(L"切换信号源");
    m_subtitle = (subtitle && subtitle[0] != L'\0')
        ? std::wstring(subtitle)
        : std::wstring{};
    m_showProgress = false;
    m_showMetric = false;
    m_valueText.clear();
    m_unitText.clear();
    m_valueIsWord = false;

    RenderAndPresent(kCapsuleWidthDip, kCapsuleHeightDip, false, targetMonitorRect, true, kInputSwitchAutoHideMs);
}

void VolumeHud::ShowDisplayIdentify(
    int screenIndex,
    wchar_t const* title,
    wchar_t const* subtitle,
    wchar_t const* badgeText,
    bool isPortrait,
    RECT const* targetMonitorRect)
{
    if (!EnsureGraphicsResources())
    {
        return;
    }

    struct ModeRestoreGuard
    {
        Mode& modeRef;
        bool& mutedRef;
        Mode savedMode;
        bool savedMuted;
        ~ModeRestoreGuard()
        {
            modeRef = savedMode;
            mutedRef = savedMuted;
        }
    } modeGuard{ m_mode, m_muted, m_mode, m_muted };

    m_mode = Mode::DisplayIdentify;
    m_muted = false;
    m_identifyScreenIndex = screenIndex;
    m_identifyIsPortrait = isPortrait;
    m_identifyTitle = (title && title[0] != L'\0')
        ? std::wstring(title)
        : std::wstring(L"显示器");
    m_identifySubtitle = (subtitle && subtitle[0] != L'\0')
        ? std::wstring(subtitle)
        : std::wstring{};
    m_identifyBadgeText = (badgeText && badgeText[0] != L'\0')
        ? std::wstring(badgeText)
        : std::wstring{};

    bool const dark = !Ui::SystemUsesLightTheme();
    m_palette = m_themePalette.has_value() ? *m_themePalette : Ui::Palette(dark, Ui::SystemHighContrast());

    bool const hasValidTarget = IsValidRect(targetMonitorRect);
    HMONITOR monitor = nullptr;
    if (hasValidTarget)
    {
        monitor = MonitorFromRect(targetMonitorRect, MONITOR_DEFAULTTONEAREST);
    }
    else
    {
        POINT cursor{};
        if (GetCursorPos(&cursor) != FALSE)
        {
            monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        }
        if (monitor == nullptr)
        {
            monitor = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
        }
    }

    RECT bounds{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (hasValidTarget)
    {
        bounds = *targetMonitorRect;
    }
    else if (monitor != nullptr && GetMonitorInfoW(monitor, &info) != FALSE)
    {
        bounds = info.rcMonitor;
    }

    std::wstring const poolKey = BuildIdentifyPoolKey(screenIndex, bounds);
    auto& pool = IdentifyCardPools()[this];
    if (pool.size() > 16)
    {
        for (auto it = pool.begin(); it != pool.end(); )
        {
            if (it->first != poolKey && it->second && it->second->currentAlpha == 0 && !it->second->fadingOut)
            {
                it = pool.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
    auto& slotPtr = pool[poolKey];
    if (!slotPtr)
    {
        slotPtr = std::make_unique<IdentifyCardInstance>();
    }
    IdentifyCardInstance& card = *slotPtr;
    if (!card.EnsureWindow(m_preview))
    {
        return;
    }

    UINT const dpi = QueryMonitorDpi(monitor, card.hwnd);
    card.screenIndex = screenIndex;
    card.isPortrait = isPortrait;
    card.title = m_identifyTitle;
    card.subtitle = m_identifySubtitle;
    card.badgeText = m_identifyBadgeText;
    card.targetBounds = bounds;
    card.dpi = dpi > 0 ? dpi : 96U;
    double const scale = static_cast<double>(card.dpi) / 96.0;
    float const totalWidthDip = static_cast<float>(kIdentifyWidthDip) + kShadowInsetDip * 2.0f;
    float const totalHeightDip = static_cast<float>(kIdentifyHeightDip) + kShadowInsetDip * 2.0f;
    int const pixelW = std::max(1, static_cast<int>(std::lround(static_cast<double>(totalWidthDip) * scale)));
    int const pixelH = std::max(1, static_cast<int>(std::lround(static_cast<double>(totalHeightDip) * scale)));

    if (!card.EnsureBitmap(pixelW, pixelH))
    {
        return;
    }

    int const boundsW = bounds.right - bounds.left;
    int const boundsH = bounds.bottom - bounds.top;
    card.windowPos = POINT{
        bounds.left + (boundsW - pixelW) / 2,
        bounds.top + (boundsH - pixelH) / 2
    };

    std::memset(card.dibBits, 0, static_cast<size_t>(pixelW) * static_cast<size_t>(pixelH) * 4u);
    RECT bindRect{ 0, 0, pixelW, pixelH };
    if (FAILED(m_dcTarget->BindDC(card.memDc, &bindRect)))
    {
        return;
    }

    float const fDpi = static_cast<float>(dpi > 0 ? dpi : 96U);
    m_dcTarget->SetDpi(fDpi, fDpi);
    m_dcTarget->BeginDraw();
    m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawScene(
        m_dcTarget.Get(),
        totalWidthDip,
        totalHeightDip,
        static_cast<float>(kIdentifyWidthDip),
        static_cast<float>(kIdentifyHeightDip));

    if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
    {
        m_dcTarget.Reset();
        if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(card.memDc, &bindRect)))
        {
            m_dcTarget->SetDpi(fDpi, fDpi);
            m_dcTarget->BeginDraw();
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            DrawScene(
                m_dcTarget.Get(),
                totalWidthDip,
                totalHeightDip,
                static_cast<float>(kIdentifyWidthDip),
                static_cast<float>(kIdentifyHeightDip));
            m_dcTarget->EndDraw();
        }
    }

    card.StopTimers();
    card.UpdateAlpha(255);
    SetWindowPos(
        card.hwnd,
        HWND_TOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    if (!m_preview)
    {
        int const holdMs = m_timedPreview ? std::max(kDisplayIdentifyAutoHideMs, 2400) : kDisplayIdentifyAutoHideMs;
        SetTimer(card.hwnd, kTimerHold, static_cast<UINT>(holdMs), nullptr);
    }
}

void VolumeHud::SetThemePalette(std::optional<UiPalette> const& palette)
{
    if (OptionalPaletteEquals(m_themePalette, palette))
    {
        if (m_themePalette.has_value())
        {
            return;
        }
        UiPalette const sysPalette = Ui::Palette(!Ui::SystemUsesLightTheme(), Ui::SystemHighContrast());
        if (PaletteEquals(m_palette, sysPalette))
        {
            return;
        }
    }
    m_themePalette = palette;

    bool const mainVisible = IsVisible()
        && m_hwnd != nullptr
        && m_memDc != nullptr
        && m_dibBits != nullptr
        && m_bmpWidth > 0
        && m_bmpHeight > 0;

    auto poolIt = IdentifyCardPools().find(this);
    bool anyIdentifyVisible = false;
    if (poolIt != IdentifyCardPools().end())
    {
        for (auto const& [_, card] : poolIt->second)
        {
            if (card && card->IsVisible() && card->memDc != nullptr && card->dibBits != nullptr
                && card->bmpWidth > 0 && card->bmpHeight > 0)
            {
                anyIdentifyVisible = true;
                break;
            }
        }
    }

    if (!mainVisible && !anyIdentifyVisible)
    {
        return;
    }
    if (!EnsureGraphicsResources() || !m_dcTarget)
    {
        return;
    }

    bool const dark = !Ui::SystemUsesLightTheme();
    m_palette = m_themePalette.has_value() ? *m_themePalette : Ui::Palette(dark, Ui::SystemHighContrast());

    if (mainVisible)
    {
        HMONITOR monitor = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
        UINT const dpi = QueryMonitorDpi(monitor, m_hwnd);
        double const scale = static_cast<double>(dpi > 0 ? dpi : 96U) / 96.0;
        float const totalWidthDip = static_cast<float>(static_cast<double>(m_bmpWidth) / scale);
        float const totalHeightDip = static_cast<float>(static_cast<double>(m_bmpHeight) / scale);
        float const bodyWidthDip = (std::max)(1.0f, totalWidthDip - kShadowInsetDip * 2.0f);
        float const bodyHeightDip = (std::max)(1.0f, totalHeightDip - kShadowInsetDip * 2.0f);

        std::memset(m_dibBits, 0, static_cast<size_t>(m_bmpWidth) * static_cast<size_t>(m_bmpHeight) * 4u);
        RECT bindRect{ 0, 0, m_bmpWidth, m_bmpHeight };
        if (SUCCEEDED(m_dcTarget->BindDC(m_memDc, &bindRect)))
        {
            float const fDpi = static_cast<float>(dpi > 0 ? dpi : 96U);
            m_dcTarget->SetDpi(fDpi, fDpi);
            m_dcTarget->BeginDraw();
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            DrawScene(m_dcTarget.Get(), totalWidthDip, totalHeightDip, bodyWidthDip, bodyHeightDip);

            if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
            {
                m_dcTarget.Reset();
                if (EnsureGraphicsResources() && m_dcTarget && SUCCEEDED(m_dcTarget->BindDC(m_memDc, &bindRect)))
                {
                    m_dcTarget->SetDpi(fDpi, fDpi);
                    m_dcTarget->BeginDraw();
                    m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                    DrawScene(m_dcTarget.Get(), totalWidthDip, totalHeightDip, bodyWidthDip, bodyHeightDip);
                    m_dcTarget->EndDraw();
                }
            }
            UpdateWindowAlpha(m_currentAlpha);
        }
    }

    if (anyIdentifyVisible && poolIt != IdentifyCardPools().end())
    {
        struct IdentifyRepaintGuard
        {
            Mode& modeRef;
            bool& mutedRef;
            int& screenIdxRef;
            bool& portraitRef;
            std::wstring& titleRef;
            std::wstring& subRef;
            std::wstring& badgeRef;
            Mode savedMode;
            bool savedMuted;
            int savedScreenIdx;
            bool savedPortrait;
            std::wstring savedTitle;
            std::wstring savedSub;
            std::wstring savedBadge;
            ~IdentifyRepaintGuard()
            {
                modeRef = savedMode;
                mutedRef = savedMuted;
                screenIdxRef = savedScreenIdx;
                portraitRef = savedPortrait;
                titleRef = std::move(savedTitle);
                subRef = std::move(savedSub);
                badgeRef = std::move(savedBadge);
            }
        } guard{
            m_mode,
            m_muted,
            m_identifyScreenIndex,
            m_identifyIsPortrait,
            m_identifyTitle,
            m_identifySubtitle,
            m_identifyBadgeText,
            m_mode,
            m_muted,
            m_identifyScreenIndex,
            m_identifyIsPortrait,
            m_identifyTitle,
            m_identifySubtitle,
            m_identifyBadgeText
        };

        m_mode = Mode::DisplayIdentify;
        m_muted = false;
        float const totalWidthDip = static_cast<float>(kIdentifyWidthDip) + kShadowInsetDip * 2.0f;
        float const totalHeightDip = static_cast<float>(kIdentifyHeightDip) + kShadowInsetDip * 2.0f;

        for (auto& [_, card] : poolIt->second)
        {
            if (!card || !card->IsVisible() || card->memDc == nullptr || card->dibBits == nullptr
                || card->bmpWidth <= 0 || card->bmpHeight <= 0)
            {
                continue;
            }
            if (!EnsureGraphicsResources() || !m_dcTarget) break;

            m_identifyScreenIndex = card->screenIndex;
            m_identifyIsPortrait = card->isPortrait;
            m_identifyTitle = card->title;
            m_identifySubtitle = card->subtitle;
            m_identifyBadgeText = card->badgeText;

            HMONITOR cardMon = IsValidRect(&card->targetBounds)
                ? MonitorFromRect(&card->targetBounds, MONITOR_DEFAULTTONEAREST)
                : MonitorFromWindow(card->hwnd, MONITOR_DEFAULTTONEAREST);
            UINT const cardDpi = cardMon ? QueryMonitorDpi(cardMon, card->hwnd) : card->dpi;
            float const fDpi = static_cast<float>(cardDpi > 0 ? cardDpi : 96U);

            std::memset(card->dibBits, 0, static_cast<size_t>(card->bmpWidth) * static_cast<size_t>(card->bmpHeight) * 4u);
            RECT bindRect{ 0, 0, card->bmpWidth, card->bmpHeight };
            if (FAILED(m_dcTarget->BindDC(card->memDc, &bindRect)))
            {
                continue;
            }

            m_dcTarget->SetDpi(fDpi, fDpi);
            m_dcTarget->BeginDraw();
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            DrawScene(
                m_dcTarget.Get(),
                totalWidthDip,
                totalHeightDip,
                static_cast<float>(kIdentifyWidthDip),
                static_cast<float>(kIdentifyHeightDip));

            if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
            {
                m_dcTarget.Reset();
                if (EnsureGraphicsResources() && m_dcTarget && SUCCEEDED(m_dcTarget->BindDC(card->memDc, &bindRect)))
                {
                    m_dcTarget->SetDpi(fDpi, fDpi);
                    m_dcTarget->BeginDraw();
                    m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                    DrawScene(
                        m_dcTarget.Get(),
                        totalWidthDip,
                        totalHeightDip,
                        static_cast<float>(kIdentifyWidthDip),
                        static_cast<float>(kIdentifyHeightDip));
                    m_dcTarget->EndDraw();
                }
            }
            card->UpdateAlpha(card->currentAlpha);
        }
    }
}

void VolumeHud::HideImmediately()
{
    StopTimers();
    m_currentAlpha = 0;
    if (m_hwnd != nullptr)
    {
        ShowWindow(m_hwnd, SW_HIDE);
    }
    if (auto it = IdentifyCardPools().find(this); it != IdentifyCardPools().end())
    {
        for (auto& [_, card] : it->second)
        {
            if (card) card->Hide();
        }
    }
}
