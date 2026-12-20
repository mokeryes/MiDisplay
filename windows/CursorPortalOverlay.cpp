#include "CursorPortalOverlay.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>

namespace SoftKvm
{
    namespace
    {
        std::atomic<bool> g_portalThemeActive{ false };
        std::atomic<uint32_t> g_portalSurfaceArgb{ 0 };
        std::atomic<uint32_t> g_portalInkArgb{ 0 };
        std::atomic<uint32_t> g_portalJadeArgb{ 0 };
        std::atomic<uint32_t> g_portalHairlineArgb{ 0 };
        std::atomic<uint64_t> g_portalThemeEpoch{ 1 };
    }

    void CursorPortalOverlay::SetGlobalThemeTokens(PortalThemeTokens const& tokens) noexcept
    {
        bool const changed =
            g_portalThemeActive.load(std::memory_order_acquire) != tokens.active
            || g_portalSurfaceArgb.load(std::memory_order_relaxed) != tokens.surfaceArgb
            || g_portalInkArgb.load(std::memory_order_relaxed) != tokens.inkArgb
            || g_portalJadeArgb.load(std::memory_order_relaxed) != tokens.jadeArgb
            || g_portalHairlineArgb.load(std::memory_order_relaxed) != tokens.hairlineArgb;
        g_portalSurfaceArgb.store(tokens.surfaceArgb, std::memory_order_relaxed);
        g_portalInkArgb.store(tokens.inkArgb, std::memory_order_relaxed);
        g_portalJadeArgb.store(tokens.jadeArgb, std::memory_order_relaxed);
        g_portalHairlineArgb.store(tokens.hairlineArgb, std::memory_order_relaxed);
        g_portalThemeActive.store(tokens.active, std::memory_order_release);
        if (changed)
        {
            g_portalThemeEpoch.fetch_add(1u, std::memory_order_acq_rel);
        }
    }

    void CursorPortalOverlay::SetThemeTokens(PortalThemeTokens const& tokens)
    {
        uint64_t const before = g_portalThemeEpoch.load(std::memory_order_acquire);
        SetGlobalThemeTokens(tokens);
        uint64_t const after = g_portalThemeEpoch.load(std::memory_order_acquire);
        if (after != before)
        {
            m_themeEpoch.fetch_add(1u, std::memory_order_acq_rel);
        }
    }
} // namespace SoftKvm

#ifdef _WIN32

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace SoftKvm
{
    namespace
    {
        constexpr wchar_t kHaloWindowClass[] = L"MiDisplayKvmCursorPortalHalo";
        constexpr wchar_t kSeamWindowClass[] = L"MiDisplayKvmEdgePortalSeam";
        constexpr wchar_t kToastWindowClass[] = L"MiDisplayKvmCrossingToast";

        constexpr UINT_PTR kTimerEdgeGlowFadeOut = 1;
        constexpr UINT_PTR kTimerToastHold = 2;
        constexpr UINT_PTR kTimerToastFadeOut = 3;
        constexpr UINT kFadeTimerIntervalMs = 16;
        constexpr ULONGLONG kEdgeGlowFadeOutMs = 140;
        constexpr UINT kToastHoldMs = 1500;
        constexpr ULONGLONG kToastFadeOutMs = 220;

        // 拖拽浮标与 Liquid Glass 胶囊尺寸常量（DIP）
        constexpr float kHaloShadowPadDip = 8.0f;
        constexpr float kDragBodyHeightDip = 28.0f;
        constexpr float kDragBaseBodyWidthDip = 68.0f;
        constexpr float kDragIconSizeDip = 16.0f;

        // 方案 N2 悬浮胶囊通知尺寸常量（DIP）
        constexpr float kToastShadowPadDip = 12.0f;
        constexpr float kToastMinBodyWidthDip = 176.0f;
        constexpr float kToastMaxBodyWidthDip = 420.0f;
        constexpr float kToastPadLeftDip = 16.0f;
        constexpr float kToastPadRightDip = 18.0f;
        constexpr float kToastIconBoxDip = 20.0f;
        constexpr float kToastIconTextGapDip = 10.0f;
        constexpr float kToastBottomMarginDip = 48.0f;

        // 方案 C 常态冰川青多缝边轨尺寸常量（DIP，无刻度、无滑块、无赤陶边）
        constexpr float kSeamTotalThicknessDip = 46.0f; // 容纳 38 DIP 4-stop 内晕 + 19 DIP T-stops 零裁切
        constexpr float kSeamGlowReachDip = 38.0f;
        constexpr float kSeamRailWidthDip = 5.0f;
        constexpr float kSeamCoreWidthDip = 1.5f;
        constexpr float kSeamCoreInsetDip = 1.75f;      // (5.0 - 1.5) * 0.5 居中于主轨内
        constexpr float kSeamTStopStemDip = 14.0f;      // 5.0 + 14.0 = 19.0 DIP
        constexpr float kSeamTStopCapHalfDip = 3.5f;
        constexpr float kSeamEndPadDip = 6.0f;          // 切向两端预留留白，确保 ±3.5 DIP T-stop 短横帽零裁切

        D2D1_COLOR_F RgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept
        {
            return D2D1::ColorF(
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                std::clamp(a, 0.0f, 1.0f));
        }

        // DESIGN.md 严格单色 + 方案 C 冰川青 (#2AA89A / #5EEAD4 / #ECFEFF) + 琥珀红 (#D9480F)（禁止任何蓝色与 Emoji）
        // Peer-07: When g_portalThemeActive == true, substitute read-only surface/ink/jade/hairline ARGB tokens;
        // when false (legacy UI / high contrast), 100% original constants apply.
        D2D1_COLOR_F ArgbF(uint32_t argb, float a) noexcept
        {
            uint8_t const r = static_cast<uint8_t>((argb >> 16) & 0xFFu);
            uint8_t const g = static_cast<uint8_t>((argb >> 8) & 0xFFu);
            uint8_t const b = static_cast<uint8_t>(argb & 0xFFu);
            return RgbaF(r, g, b, a);
        }

        D2D1_COLOR_F ColorInk(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                return ArgbF(g_portalSurfaceArgb.load(std::memory_order_relaxed), a);
            }
            return RgbaF(0x11, 0x11, 0x14, a);
        }
        D2D1_COLOR_F ColorAir(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                return ArgbF(g_portalInkArgb.load(std::memory_order_relaxed), a);
            }
            return RgbaF(0xF3, 0xF4, 0xF6, a);
        }
        D2D1_COLOR_F ColorWhite(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                return ArgbF(g_portalHairlineArgb.load(std::memory_order_relaxed), a);
            }
            return RgbaF(0xFF, 0xFF, 0xFF, a);
        }
        D2D1_COLOR_F ColorGlacierTeal(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                uint32_t const jade = g_portalJadeArgb.load(std::memory_order_relaxed);
                if ((jade & 0x00FFFFFFu) != 0u) return ArgbF(jade, a);
            }
            return RgbaF(0x2A, 0xA8, 0x9A, a);
        }
        D2D1_COLOR_F ColorGlacierBright(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                uint32_t const jade = g_portalJadeArgb.load(std::memory_order_relaxed);
                if ((jade & 0x00FFFFFFu) != 0u) return ArgbF(jade, a);
            }
            return RgbaF(0x5E, 0xEA, 0xD4, a);
        }
        D2D1_COLOR_F ColorIceCore(float a) noexcept
        {
            if (g_portalThemeActive.load(std::memory_order_acquire))
            {
                return ArgbF(g_portalInkArgb.load(std::memory_order_relaxed), a);
            }
            return RgbaF(0xEC, 0xFE, 0xFF, a);
        }
        D2D1_COLOR_F ColorTStopShadow(float a) noexcept { return RgbaF(0x0C, 0x0E, 0x12, a); }
        D2D1_COLOR_F ColorEmber(float a) noexcept { return RgbaF(0xD9, 0x48, 0x0F, a); }

        std::wstring FormatDragCountBadgeW(int itemCount)
        {
            if (itemCount <= 1) return {};
            if (itemCount > 99) return L"\x00D7" L"99+";
            return std::wstring(L"\x00D7") + std::to_wstring(itemCount);
        }
    } // namespace

    CursorPortalOverlay::CursorPortalOverlay() = default;

    CursorPortalOverlay::~CursorPortalOverlay()
    {
        DestroySurface(m_halo);
        DestroySurface(m_glowSeam.surface);
        DestroySurface(m_toast);
        m_dcTarget.Reset();
        m_dwriteFactory.Reset();
        m_d2dFactory.Reset();
    }

    bool CursorPortalOverlay::IsVisible() const noexcept
    {
        return m_halo.visible || m_glowSeam.surface.visible || m_toast.visible;
    }

    bool CursorPortalOverlay::IsDragBadgeActive() const noexcept
    {
        return m_dragBadgeActive && m_halo.visible;
    }

    LRESULT CALLBACK CursorPortalOverlay::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
        {
            auto* self = reinterpret_cast<CursorPortalOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self)
            {
                self->HandleSurfaceTimer(hwnd, static_cast<UINT_PTR>(wParam));
            }
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    void CursorPortalOverlay::HandleSurfaceTimer(HWND hwnd, UINT_PTR timerId)
    {
        if (hwnd == m_glowSeam.surface.hwnd && timerId == kTimerEdgeGlowFadeOut)
        {
            if (!m_glowFadingOut || !m_glowSeam.surface.visible)
            {
                KillTimer(hwnd, kTimerEdgeGlowFadeOut);
                m_glowFadingOut = false;
                return;
            }
            ULONGLONG const elapsed = GetTickCount64() - m_glowFadeStartTickMs;
            if (elapsed >= kEdgeGlowFadeOutMs)
            {
                KillTimer(hwnd, kTimerEdgeGlowFadeOut);
                m_glowFadingOut = false;
                m_glowCurrentAlpha = 0;
                HideSurface(m_glowSeam.surface);
                return;
            }
            double const remain = 1.0 - static_cast<double>(elapsed) / static_cast<double>(kEdgeGlowFadeOutMs);
            uint8_t const nextAlpha = static_cast<uint8_t>(std::clamp(
                std::lround(static_cast<double>(m_glowFadeStartAlpha) * remain * remain),
                0L,
                255L));
            if (nextAlpha == 0)
            {
                KillTimer(hwnd, kTimerEdgeGlowFadeOut);
                m_glowFadingOut = false;
                m_glowCurrentAlpha = 0;
                HideSurface(m_glowSeam.surface);
                return;
            }
            if (nextAlpha != m_glowCurrentAlpha)
            {
                m_glowCurrentAlpha = nextAlpha;
                PresentSurface(m_glowSeam.surface, m_glowSeam.renderedX, m_glowSeam.renderedY, nextAlpha);
            }
            return;
        }

        if (hwnd == m_toast.hwnd && timerId == kTimerToastHold)
        {
            KillTimer(hwnd, kTimerToastHold);
            if (!m_toast.visible)
            {
                return;
            }
            m_toastFadingOut = true;
            m_toastFadeStartTickMs = GetTickCount64();
            SetTimer(hwnd, kTimerToastFadeOut, kFadeTimerIntervalMs, nullptr);
            return;
        }

        if (hwnd == m_toast.hwnd && timerId == kTimerToastFadeOut)
        {
            if (!m_toastFadingOut || !m_toast.visible)
            {
                KillTimer(hwnd, kTimerToastFadeOut);
                m_toastFadingOut = false;
                return;
            }
            ULONGLONG const elapsed = GetTickCount64() - m_toastFadeStartTickMs;
            if (elapsed >= kToastFadeOutMs)
            {
                KillTimer(hwnd, kTimerToastFadeOut);
                m_toastFadingOut = false;
                HideSurface(m_toast);
                return;
            }
            double const remain = 1.0 - static_cast<double>(elapsed) / static_cast<double>(kToastFadeOutMs);
            uint8_t const nextAlpha = static_cast<uint8_t>(std::clamp(
                std::lround(255.0 * remain * remain),
                0L,
                255L));
            if (nextAlpha == 0)
            {
                KillTimer(hwnd, kTimerToastFadeOut);
                m_toastFadingOut = false;
                HideSurface(m_toast);
                return;
            }
            PresentSurface(m_toast, m_toastX, m_toastY, nextAlpha);
        }
    }

    UINT CursorPortalOverlay::QueryDpiAtPoint(int x, int y) noexcept
    {
        POINT pt{ x, y };
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (mon)
        {
            using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            static GetDpiForMonitorFn s_fn = []() -> GetDpiForMonitorFn {
                HMODULE shcore = GetModuleHandleW(L"Shcore.dll");
                if (!shcore) shcore = LoadLibraryW(L"Shcore.dll");
                if (!shcore) return nullptr;
                return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
            }();
            if (s_fn)
            {
                UINT dx = 96, dy = 96;
                if (SUCCEEDED(s_fn(mon, 0, &dx, &dy)) && dx > 0)
                {
                    return dx;
                }
            }
        }
        return 96U;
    }

    bool CursorPortalOverlay::EnsureGraphicsResources()
    {
        if (!m_d2dFactory)
        {
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf())) || !m_d2dFactory)
            {
                return false;
            }
        }
        if (!m_dwriteFactory)
        {
            DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()));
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
            if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, m_dcTarget.GetAddressOf())) || !m_dcTarget)
            {
                return false;
            }
            m_dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        return true;
    }

    bool CursorPortalOverlay::EnsureSurfaceWindow(LayeredSurface& surface, wchar_t const* className)
    {
        if (surface.hwnd && IsWindow(surface.hwnd) != FALSE)
        {
            return true;
        }
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(inst, className, &existing) == FALSE)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &CursorPortalOverlay::WindowProc;
            wc.hInstance = inst;
            wc.lpszClassName = className;
            if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            {
                return false;
            }
        }
        // 严禁注册 IDropTarget；100% OLE 拖拽点击穿透
        DWORD const exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        surface.hwnd = CreateWindowExW(
            exStyle,
            className,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            inst,
            nullptr);
        if (surface.hwnd != nullptr)
        {
            SetWindowLongPtrW(surface.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        }
        return surface.hwnd != nullptr;
    }

    bool CursorPortalOverlay::EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight)
    {
        if (pixelWidth <= 0 || pixelHeight <= 0) return false;
        if (surface.memDc && surface.dib && surface.width == pixelWidth && surface.height == pixelHeight)
        {
            return true;
        }
        ReleaseSurfaceBitmap(surface);

        HDC screenDc = GetDC(nullptr);
        surface.memDc = CreateCompatibleDC(screenDc);
        ReleaseDC(nullptr, screenDc);
        if (!surface.memDc) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = pixelWidth;
        bmi.bmiHeader.biHeight = -pixelHeight; // top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        surface.dib = CreateDIBSection(surface.memDc, &bmi, DIB_RGB_COLORS, &surface.bits, nullptr, 0);
        if (!surface.dib || !surface.bits)
        {
            ReleaseSurfaceBitmap(surface);
            return false;
        }
        surface.oldBmp = SelectObject(surface.memDc, surface.dib);
        surface.width = pixelWidth;
        surface.height = pixelHeight;
        return true;
    }

    void CursorPortalOverlay::ReleaseSurfaceBitmap(LayeredSurface& surface)
    {
        if (surface.memDc && surface.oldBmp)
        {
            SelectObject(surface.memDc, surface.oldBmp);
            surface.oldBmp = nullptr;
        }
        if (surface.dib)
        {
            DeleteObject(surface.dib);
            surface.dib = nullptr;
        }
        if (surface.memDc)
        {
            DeleteDC(surface.memDc);
            surface.memDc = nullptr;
        }
        surface.bits = nullptr;
        surface.width = 0;
        surface.height = 0;
    }

    void CursorPortalOverlay::DestroySurface(LayeredSurface& surface)
    {
        if (surface.hwnd)
        {
            KillTimer(surface.hwnd, kTimerEdgeGlowFadeOut);
            KillTimer(surface.hwnd, kTimerToastHold);
            KillTimer(surface.hwnd, kTimerToastFadeOut);
            SetWindowLongPtrW(surface.hwnd, GWLP_USERDATA, 0);
            DestroyWindow(surface.hwnd);
            surface.hwnd = nullptr;
        }
        surface.visible = false;
        ReleaseSurfaceBitmap(surface);
    }

    bool CursorPortalOverlay::PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha, bool forceTopmost)
    {
        if (!surface.hwnd || !surface.memDc || surface.width <= 0 || surface.height <= 0)
        {
            return false;
        }
        POINT dstPos{ x, y };
        SIZE wndSize{ surface.width, surface.height };
        POINT srcPos{ 0, 0 };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = alpha;
        blend.AlphaFormat = AC_SRC_ALPHA;

        BOOL ok = UpdateLayeredWindow(
            surface.hwnd,
            nullptr,
            &dstPos,
            &wndSize,
            surface.memDc,
            &srcPos,
            0,
            &blend,
            ULW_ALPHA);
        if (!ok) return false;

        bool const needShow = (!surface.visible || IsWindowVisible(surface.hwnd) == FALSE);
        if (needShow || forceTopmost)
        {
            if (needShow)
            {
                ShowWindow(surface.hwnd, SW_SHOWNOACTIVATE);
            }
            SetWindowPos(
                surface.hwnd,
                HWND_TOPMOST,
                x,
                y,
                0,
                0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            surface.visible = true;
        }
        return true;
    }

    void CursorPortalOverlay::HideSurface(LayeredSurface& surface)
    {
        if (surface.hwnd && (surface.visible || IsWindowVisible(surface.hwnd) != FALSE))
        {
            ShowWindow(surface.hwnd, SW_HIDE);
        }
        surface.visible = false;
    }

    void CursorPortalOverlay::ComputeHaloOrigin(int cursorX, int cursorY, int& outX, int& outY) const noexcept
    {
        double scale = m_renderedHaloScale > 0.1 ? m_renderedHaloScale : 1.0;

        POINT pt{ cursorX, cursorY };
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        bool hasMon = (mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE);

        HaloRectPx rect = ComputeArmedDragBadgeRect(
            cursorX,
            cursorY,
            m_halo.width,
            m_halo.height,
            hasMon ? static_cast<int>(mi.rcMonitor.left) : 0,
            hasMon ? static_cast<int>(mi.rcMonitor.top) : 0,
            hasMon ? static_cast<int>(mi.rcMonitor.right) : 0,
            hasMon ? static_cast<int>(mi.rcMonitor.bottom) : 0,
            scale);
        outX = rect.left;
        outY = rect.top;
    }

    void CursorPortalOverlay::DrawDragFileVectorIcon(
        ID2D1RenderTarget* rt,
        ClipboardSync::DragFileIconKind iconKind,
        float left,
        float top,
        ID2D1Brush* strokeBrush) const
    {
        if (!rt || !strokeBrush) return;
        float const sw = 1.35f;
        float const x = left;
        float const y = top;

        auto drawFoldedPage = [&](float px, float py, float pw, float ph, float fold) {
            if (!m_d2dFactory) return;
            ComPtr<ID2D1PathGeometry> geom;
            if (FAILED(m_d2dFactory->CreatePathGeometry(&geom)) || !geom) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geom->Open(&sink)) || !sink) return;
            sink->BeginFigure(D2D1::Point2F(px, py + 1.2f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(px + pw - fold, py + 1.2f));
            sink->AddLine(D2D1::Point2F(px + pw, py + 1.2f + fold));
            sink->AddLine(D2D1::Point2F(px + pw, py + ph));
            sink->AddLine(D2D1::Point2F(px, py + ph));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->DrawGeometry(geom.Get(), strokeBrush, sw);
            // 折角内折线
            rt->DrawLine(
                D2D1::Point2F(px + pw - fold, py + 1.2f),
                D2D1::Point2F(px + pw - fold, py + 1.2f + fold),
                strokeBrush,
                1.1f);
            rt->DrawLine(
                D2D1::Point2F(px + pw - fold, py + 1.2f + fold),
                D2D1::Point2F(px + pw, py + 1.2f + fold),
                strokeBrush,
                1.1f);
        };

        switch (iconKind)
        {
        case ClipboardSync::DragFileIconKind::Folder:
        {
            if (m_d2dFactory)
            {
                ComPtr<ID2D1PathGeometry> geom;
                if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&geom)) && geom)
                {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(geom->Open(&sink)) && sink)
                    {
                        sink->BeginFigure(D2D1::Point2F(x + 1.5f, y + 3.0f), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddLine(D2D1::Point2F(x + 6.2f, y + 3.0f));
                        sink->AddLine(D2D1::Point2F(x + 7.8f, y + 4.8f));
                        sink->AddLine(D2D1::Point2F(x + 14.5f, y + 4.8f));
                        sink->AddLine(D2D1::Point2F(x + 14.5f, y + 13.4f));
                        sink->AddLine(D2D1::Point2F(x + 1.5f, y + 13.4f));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        rt->DrawGeometry(geom.Get(), strokeBrush, sw);
                    }
                }
            }
            break;
        }
        case ClipboardSync::DragFileIconKind::Multi:
        {
            // 双页叠放矢量图标
            D2D1_ROUNDED_RECT backCard = D2D1::RoundedRect(
                D2D1::RectF(x + 4.8f, y + 1.5f, x + 14.2f, y + 11.8f), 1.6f, 1.6f);
            rt->DrawRoundedRectangle(backCard, strokeBrush, 1.15f);

            ComPtr<ID2D1SolidColorBrush> maskBrush;
            if (SUCCEEDED(rt->CreateSolidColorBrush(ColorInk(0.92f), &maskBrush)) && maskBrush)
            {
                D2D1_ROUNDED_RECT frontFill = D2D1::RoundedRect(
                    D2D1::RectF(x + 1.8f, y + 4.2f, x + 11.2f, y + 14.5f), 1.6f, 1.6f);
                rt->FillRoundedRectangle(frontFill, maskBrush.Get());
            }
            D2D1_ROUNDED_RECT frontCard = D2D1::RoundedRect(
                D2D1::RectF(x + 1.8f, y + 4.2f, x + 11.2f, y + 14.5f), 1.6f, 1.6f);
            rt->DrawRoundedRectangle(frontCard, strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 4.0f, y + 8.0f), D2D1::Point2F(x + 9.0f, y + 8.0f), strokeBrush, 1.1f);
            rt->DrawLine(D2D1::Point2F(x + 4.0f, y + 10.8f), D2D1::Point2F(x + 8.0f, y + 10.8f), strokeBrush, 1.1f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Image:
        {
            D2D1_ROUNDED_RECT frame = D2D1::RoundedRect(
                D2D1::RectF(x + 1.5f, y + 2.5f, x + 14.5f, y + 13.5f), 2.0f, 2.0f);
            rt->DrawRoundedRectangle(frame, strokeBrush, sw);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 5.2f, y + 5.8f), 1.2f, 1.2f), strokeBrush);
            rt->DrawLine(D2D1::Point2F(x + 2.6f, y + 12.2f), D2D1::Point2F(x + 6.4f, y + 8.4f), strokeBrush, 1.2f);
            rt->DrawLine(D2D1::Point2F(x + 6.4f, y + 8.4f), D2D1::Point2F(x + 8.8f, y + 10.8f), strokeBrush, 1.2f);
            rt->DrawLine(D2D1::Point2F(x + 8.8f, y + 10.8f), D2D1::Point2F(x + 11.2f, y + 7.6f), strokeBrush, 1.2f);
            rt->DrawLine(D2D1::Point2F(x + 11.2f, y + 7.6f), D2D1::Point2F(x + 13.6f, y + 12.2f), strokeBrush, 1.2f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Video:
        {
            D2D1_ROUNDED_RECT frame = D2D1::RoundedRect(
                D2D1::RectF(x + 1.5f, y + 2.5f, x + 14.5f, y + 13.5f), 2.2f, 2.2f);
            rt->DrawRoundedRectangle(frame, strokeBrush, sw);
            if (m_d2dFactory)
            {
                ComPtr<ID2D1PathGeometry> tri;
                if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&tri)) && tri)
                {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(tri->Open(&sink)) && sink)
                    {
                        sink->BeginFigure(D2D1::Point2F(x + 6.4f, y + 5.3f), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(x + 11.4f, y + 8.0f));
                        sink->AddLine(D2D1::Point2F(x + 6.4f, y + 10.7f));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        rt->FillGeometry(tri.Get(), strokeBrush);
                    }
                }
            }
            break;
        }
        case ClipboardSync::DragFileIconKind::Audio:
        {
            // 双八分音符
            rt->DrawLine(D2D1::Point2F(x + 6.2f, y + 11.2f), D2D1::Point2F(x + 6.2f, y + 3.6f), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 12.8f, y + 10.0f), D2D1::Point2F(x + 12.8f, y + 2.4f), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 6.2f, y + 3.6f), D2D1::Point2F(x + 12.8f, y + 2.4f), strokeBrush, 1.6f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 4.7f, y + 11.8f), 2.1f, 1.7f), strokeBrush);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 11.3f, y + 10.6f), 2.1f, 1.7f), strokeBrush);
            break;
        }
        case ClipboardSync::DragFileIconKind::Archive:
        {
            D2D1_ROUNDED_RECT box = D2D1::RoundedRect(
                D2D1::RectF(x + 2.2f, y + 1.8f, x + 13.8f, y + 14.2f), 2.0f, 2.0f);
            rt->DrawRoundedRectangle(box, strokeBrush, sw);
            // 拉链齿柱
            float cx = x + 8.0f;
            rt->DrawLine(D2D1::Point2F(cx - 1.3f, y + 4.0f), D2D1::Point2F(cx + 0.3f, y + 4.0f), strokeBrush, 1.25f);
            rt->DrawLine(D2D1::Point2F(cx - 0.3f, y + 6.2f), D2D1::Point2F(cx + 1.3f, y + 6.2f), strokeBrush, 1.25f);
            rt->DrawLine(D2D1::Point2F(cx - 1.3f, y + 8.4f), D2D1::Point2F(cx + 0.3f, y + 8.4f), strokeBrush, 1.25f);
            D2D1_ROUNDED_RECT pull = D2D1::RoundedRect(
                D2D1::RectF(cx - 1.5f, y + 9.8f, cx + 1.5f, y + 12.6f), 0.8f, 0.8f);
            rt->DrawRoundedRectangle(pull, strokeBrush, 1.15f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Pdf:
        {
            drawFoldedPage(x + 2.4f, y + 0.6f, 11.2f, 14.0f, 3.4f);
            // 简洁 PDF 标记带 + 高对比横杠（纯矢量，100% DPI 依然锐利）
            D2D1_ROUNDED_RECT tag = D2D1::RoundedRect(
                D2D1::RectF(x + 4.2f, y + 8.6f, x + 11.8f, y + 12.2f), 1.0f, 1.0f);
            rt->FillRoundedRectangle(tag, strokeBrush);
            rt->DrawLine(D2D1::Point2F(x + 4.6f, y + 6.2f), D2D1::Point2F(x + 8.6f, y + 6.2f), strokeBrush, 1.15f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Doc:
        {
            drawFoldedPage(x + 2.4f, y + 0.6f, 11.2f, 14.0f, 3.4f);
            rt->DrawLine(D2D1::Point2F(x + 4.5f, y + 6.6f), D2D1::Point2F(x + 11.2f, y + 6.6f), strokeBrush, 1.15f);
            rt->DrawLine(D2D1::Point2F(x + 4.5f, y + 9.2f), D2D1::Point2F(x + 11.2f, y + 9.2f), strokeBrush, 1.15f);
            rt->DrawLine(D2D1::Point2F(x + 4.5f, y + 11.8f), D2D1::Point2F(x + 9.2f, y + 11.8f), strokeBrush, 1.15f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Code:
        {
            // </> 单色矢量代码括弧
            float cy = y + 8.0f;
            rt->DrawLine(D2D1::Point2F(x + 5.2f, cy - 3.6f), D2D1::Point2F(x + 1.8f, cy), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 1.8f, cy), D2D1::Point2F(x + 5.2f, cy + 3.6f), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 10.8f, cy - 3.6f), D2D1::Point2F(x + 14.2f, cy), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 14.2f, cy), D2D1::Point2F(x + 10.8f, cy + 3.6f), strokeBrush, sw);
            rt->DrawLine(D2D1::Point2F(x + 9.2f, cy - 4.4f), D2D1::Point2F(x + 6.8f, cy + 4.4f), strokeBrush, 1.25f);
            break;
        }
        case ClipboardSync::DragFileIconKind::Generic:
        default:
        {
            drawFoldedPage(x + 2.4f, y + 0.6f, 11.2f, 14.0f, 3.4f);
            break;
        }
        }
    }

    bool CursorPortalOverlay::RenderNotificationBitmap(
        std::wstring const& title,
        std::wstring const& subtitle,
        bool active,
        bool isWarning,
        double scale)
    {
        if (!EnsureGraphicsResources() || !EnsureSurfaceWindow(m_toast, kToastWindowClass))
        {
            return false;
        }

        double const s = (scale > 0.1) ? scale : 1.0;
        float const fScale = static_cast<float>(s);
        bool const hasSub = !subtitle.empty();

        float const maxTextW = kToastMaxBodyWidthDip - kToastPadLeftDip - kToastPadRightDip - kToastIconBoxDip - kToastIconTextGapDip;
        float titleW = 140.0f;
        float titleH = 18.0f;
        float subW = 0.0f;
        float subH = 0.0f;

        ComPtr<IDWriteTextFormat> titleFmt;
        ComPtr<IDWriteTextFormat> subFmt;
        ComPtr<IDWriteTextLayout> titleLayout;
        ComPtr<IDWriteTextLayout> subLayout;

        if (m_dwriteFactory)
        {
            if (SUCCEEDED(m_dwriteFactory->CreateTextFormat(
                    L"Segoe UI Variable Display",
                    nullptr,
                    DWRITE_FONT_WEIGHT_SEMI_BOLD,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    13.5f,
                    L"zh-CN",
                    &titleFmt)) && titleFmt)
            {
                titleFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                titleFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                titleFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                        title.c_str(),
                        static_cast<UINT32>(title.size()),
                        titleFmt.Get(),
                        maxTextW,
                        24.0f,
                        &titleLayout)) && titleLayout)
                {
                    DWRITE_TEXT_METRICS m{};
                    if (SUCCEEDED(titleLayout->GetMetrics(&m)))
                    {
                        titleW = std::ceil((std::min)(maxTextW, m.widthIncludingTrailingWhitespace));
                        titleH = std::ceil((std::max)(16.0f, m.height));
                    }
                }
            }

            if (hasSub
                && SUCCEEDED(m_dwriteFactory->CreateTextFormat(
                    L"Segoe UI Variable Text",
                    nullptr,
                    DWRITE_FONT_WEIGHT_REGULAR,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    11.5f,
                    L"zh-CN",
                    &subFmt)) && subFmt)
            {
                subFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                subFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                        subtitle.c_str(),
                        static_cast<UINT32>(subtitle.size()),
                        subFmt.Get(),
                        maxTextW,
                        20.0f,
                        &subLayout)) && subLayout)
                {
                    DWRITE_TEXT_METRICS m{};
                    if (SUCCEEDED(subLayout->GetMetrics(&m)))
                    {
                        subW = std::ceil((std::min)(maxTextW, m.widthIncludingTrailingWhitespace));
                        subH = std::ceil((std::max)(14.0f, m.height));
                    }
                }
            }
        }

        float const textW = (std::max)(titleW, subW);
        float const bodyW = std::clamp(
            kToastPadLeftDip + kToastIconBoxDip + kToastIconTextGapDip + textW + kToastPadRightDip,
            kToastMinBodyWidthDip,
            kToastMaxBodyWidthDip);
        float const lineGap = hasSub ? 2.5f : 0.0f;
        float const padV = hasSub ? 10.0f : 11.0f;
        float const bodyH = (std::max)(hasSub ? 48.0f : 40.0f, padV * 2.0f + titleH + lineGap + subH);
        float const totalW = bodyW + kToastShadowPadDip * 2.0f;
        float const totalH = bodyH + kToastShadowPadDip * 2.0f;

        int const pxW = (std::max)(1, static_cast<int>(std::ceil(totalW * s)));
        int const pxH = (std::max)(1, static_cast<int>(std::ceil(totalH * s)));
        if (!EnsureSurfaceBitmap(m_toast, pxW, pxH))
        {
            return false;
        }
        std::memset(m_toast.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);

        RECT bindRect{ 0, 0, pxW, pxH };
        if (FAILED(m_dcTarget->BindDC(m_toast.memDc, &bindRect)))
        {
            return false;
        }

        auto drawToast = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            D2D1_RECT_F const body = D2D1::RectF(
                kToastShadowPadDip,
                kToastShadowPadDip,
                kToastShadowPadDip + bodyW,
                kToastShadowPadDip + bodyH);
            float const radius = bodyH * 0.5f;
            float const cy = (body.top + body.bottom) * 0.5f;

            // 1. 柔和双层接触投影（Smoked Obsidian Liquid Glass）
            for (int i = 0; i < 2; ++i)
            {
                float const spread = (i == 0) ? 5.0f : 2.0f;
                float const alpha = (i == 0) ? 0.14f : 0.24f;
                D2D1_ROUNDED_RECT const shRr = D2D1::RoundedRect(
                    D2D1::RectF(body.left - spread, body.top - spread + 2.5f, body.right + spread, body.bottom + spread + 2.5f),
                    radius + spread,
                    radius + spread);
                ComPtr<ID2D1SolidColorBrush> shBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorInk(alpha), &shBrush)) && shBrush)
                {
                    m_dcTarget->FillRoundedRectangle(shRr, shBrush.Get());
                }
            }

            // 2. 深黑曜石液态玻璃主体 (#111114 @ 88%)
            D2D1_ROUNDED_RECT const bodyRr = D2D1::RoundedRect(body, radius, radius);
            ComPtr<ID2D1SolidColorBrush> bodyBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorInk(0.88f), &bodyBrush)) && bodyBrush)
            {
                m_dcTarget->FillRoundedRectangle(bodyRr, bodyBrush.Get());
            }

            // 3. 1px 高光描边 (#FFFFFF @ 18%，严禁蓝色与 Emoji)
            float const strokeDip = static_cast<float>(1.0 / (std::max)(1.0, s));
            D2D1_ROUNDED_RECT const rimRr = D2D1::RoundedRect(
                D2D1::RectF(
                    body.left + strokeDip * 0.5f,
                    body.top + strokeDip * 0.5f,
                    body.right - strokeDip * 0.5f,
                    body.bottom - strokeDip * 0.5f),
                radius,
                radius);
            ComPtr<ID2D1SolidColorBrush> rimBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorWhite(0.18f), &rimBrush)) && rimBrush)
            {
                m_dcTarget->DrawRoundedRectangle(rimRr, rimBrush.Get(), strokeDip);
            }

            // 4. 左侧单色 ↔ 双向矢量图标（激活全亮白、关闭克制低饱和、告警带琥珀红细斜杠，零蓝色）
            float const iconCx = body.left + kToastPadLeftDip + kToastIconBoxDip * 0.5f;
            float const shaftHalf = 6.2f;
            float const wing = 2.9f;
            D2D1_COLOR_F const iconColor = isWarning
                ? ColorEmber(0.96f)
                : (active ? ColorWhite(0.96f) : ColorAir(0.62f));
            ComPtr<ID2D1SolidColorBrush> iconBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(iconColor, &iconBrush)) && iconBrush)
            {
                ComPtr<ID2D1StrokeStyle> roundStroke;
                D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND,
                    D2D1_CAP_STYLE_ROUND,
                    D2D1_CAP_STYLE_ROUND,
                    D2D1_LINE_JOIN_ROUND);
                if (m_d2dFactory)
                {
                    m_d2dFactory->CreateStrokeStyle(strokeProps, nullptr, 0, &roundStroke);
                }
                float const x0 = iconCx - shaftHalf;
                float const x1 = iconCx + shaftHalf;
                float const sw = 1.6f;
                // 主轴
                m_dcTarget->DrawLine(D2D1::Point2F(x0, cy), D2D1::Point2F(x1, cy), iconBrush.Get(), sw, roundStroke.Get());
                // 左箭头翼
                m_dcTarget->DrawLine(D2D1::Point2F(x0 + wing, cy - wing), D2D1::Point2F(x0, cy), iconBrush.Get(), sw, roundStroke.Get());
                m_dcTarget->DrawLine(D2D1::Point2F(x0 + wing, cy + wing), D2D1::Point2F(x0, cy), iconBrush.Get(), sw, roundStroke.Get());
                // 右箭头翼
                m_dcTarget->DrawLine(D2D1::Point2F(x1 - wing, cy - wing), D2D1::Point2F(x1, cy), iconBrush.Get(), sw, roundStroke.Get());
                m_dcTarget->DrawLine(D2D1::Point2F(x1 - wing, cy + wing), D2D1::Point2F(x1, cy), iconBrush.Get(), sw, roundStroke.Get());
            }

            // 5. 主标题与可选副标题
            float const textLeft = body.left + kToastPadLeftDip + kToastIconBoxDip + kToastIconTextGapDip;
            float const totalTextH = hasSub ? (titleH + lineGap + subH) : titleH;
            float const textTop = cy - totalTextH * 0.5f;

            if (titleLayout)
            {
                ComPtr<ID2D1SolidColorBrush> titleBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorWhite(0.96f), &titleBrush)) && titleBrush)
                {
                    m_dcTarget->DrawTextLayout(D2D1::Point2F(textLeft, textTop), titleLayout.Get(), titleBrush.Get());
                }
            }
            if (subLayout)
            {
                ComPtr<ID2D1SolidColorBrush> subBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorAir(0.74f), &subBrush)) && subBrush)
                {
                    m_dcTarget->DrawTextLayout(
                        D2D1::Point2F(textLeft, textTop + titleH + lineGap),
                        subLayout.Get(),
                        subBrush.Get());
                }
            }

            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        };

        drawToast();
        HRESULT hr = m_dcTarget->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_toast.memDc, &bindRect)))
            {
                std::memset(m_toast.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);
                drawToast();
                hr = m_dcTarget->EndDraw();
            }
        }
        if (FAILED(hr))
        {
            if (hr == D2DERR_RECREATE_TARGET)
            {
                m_dcTarget.Reset();
            }
            return false;
        }
        return true;
    }

    bool CursorPortalOverlay::RenderDragBadgeBitmap(
        ClipboardSync::DragFileIconKind iconKind,
        int itemCount,
        double scale)
    {
        if (!EnsureGraphicsResources() || !EnsureSurfaceWindow(m_halo, kHaloWindowClass))
        {
            return false;
        }

        int const clampedCount = (std::max)(1, itemCount);
        bool const showMultiBadge = (iconKind == ClipboardSync::DragFileIconKind::Multi) || (clampedCount > 1);
        std::wstring countBadge = showMultiBadge ? FormatDragCountBadgeW(clampedCount) : std::wstring{};

        float extraBadgeW = 0.0f;
        if (!countBadge.empty())
        {
            extraBadgeW = (countBadge.size() >= 4) ? 30.0f : (countBadge.size() == 3 ? 25.0f : 20.0f);
        }
        float const bodyW = kDragBaseBodyWidthDip + extraBadgeW;
        float const bodyH = kDragBodyHeightDip;
        float const totalW = bodyW + kHaloShadowPadDip * 2.0f;
        float const totalH = bodyH + kHaloShadowPadDip * 2.0f;

        int pxW = (std::max)(1, static_cast<int>(std::ceil(totalW * scale)));
        int pxH = (std::max)(1, static_cast<int>(std::ceil(totalH * scale)));
        if (!EnsureSurfaceBitmap(m_halo, pxW, pxH))
        {
            return false;
        }
        std::memset(m_halo.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);

        RECT bindRect{ 0, 0, pxW, pxH };
        if (FAILED(m_dcTarget->BindDC(m_halo.memDc, &bindRect)))
        {
            return false;
        }

        auto drawBadge = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(static_cast<float>(scale), static_cast<float>(scale)));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            D2D1_RECT_F body = D2D1::RectF(
                kHaloShadowPadDip,
                kHaloShadowPadDip,
                kHaloShadowPadDip + bodyW,
                kHaloShadowPadDip + bodyH);
            float const radius = bodyH * 0.5f;
            float const cy = (body.top + body.bottom) * 0.5f;

            // 1. 双层接触阴影
            for (int i = 0; i < 2; ++i)
            {
                float spread = (i == 0) ? 3.5f : 1.5f;
                float alpha = (i == 0) ? 0.14f : 0.22f;
                D2D1_ROUNDED_RECT shadowRr = D2D1::RoundedRect(
                    D2D1::RectF(body.left - spread, body.top - spread + 1.5f, body.right + spread, body.bottom + spread + 1.5f),
                    radius + spread,
                    radius + spread);
                ComPtr<ID2D1SolidColorBrush> shBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorInk(alpha), &shBrush)))
                {
                    m_dcTarget->FillRoundedRectangle(shadowRr, shBrush.Get());
                }
            }

            // 2. Smoked Obsidian Liquid Glass 胶囊主体 (#111114 @ 86%)
            D2D1_ROUNDED_RECT bodyRr = D2D1::RoundedRect(body, radius, radius);
            ComPtr<ID2D1SolidColorBrush> bodyBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorInk(0.86f), &bodyBrush)))
            {
                m_dcTarget->FillRoundedRectangle(bodyRr, bodyBrush.Get());
            }

            // 3. 1DIP 高光描边 (#FFFFFF @ 18%)
            float const rimStroke = 1.0f;
            D2D1_ROUNDED_RECT rimRr = D2D1::RoundedRect(
                D2D1::RectF(body.left + 0.5f, body.top + 0.5f, body.right - 0.5f, body.bottom - 0.5f),
                radius,
                radius);
            ComPtr<ID2D1SolidColorBrush> rimBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorWhite(0.18f), &rimBrush)))
            {
                m_dcTarget->DrawRoundedRectangle(rimRr, rimBrush.Get(), rimStroke);
            }

            // 4. 左侧方案 C 冰川青 #5EEAD4 / #2AA89A 信号圆点
            D2D1_POINT_2F dotCenter = D2D1::Point2F(body.left + 12.0f, cy);
            ComPtr<ID2D1SolidColorBrush> glowBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorGlacierTeal(0.32f), &glowBrush)))
            {
                m_dcTarget->FillEllipse(D2D1::Ellipse(dotCenter, 5.0f, 5.0f), glowBrush.Get());
            }
            ComPtr<ID2D1SolidColorBrush> dotBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(1.0f), &dotBrush)))
            {
                m_dcTarget->FillEllipse(D2D1::Ellipse(dotCenter, 2.9f, 2.9f), dotBrush.Get());
            }

            // 5. 单色 ⇄ 跨屏矢量箭头
            ComPtr<ID2D1SolidColorBrush> glyphBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorAir(0.94f), &glyphBrush)) && glyphBrush)
            {
                float const gx0 = body.left + 21.0f;
                float const gx1 = body.left + 33.5f;
                float const topY = cy - 2.8f;
                float const botY = cy + 2.8f;
                float const sw = 1.35f;

                m_dcTarget->DrawLine(D2D1::Point2F(gx0, topY), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);
                m_dcTarget->DrawLine(D2D1::Point2F(gx1 - 2.7f, topY - 2.3f), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);
                m_dcTarget->DrawLine(D2D1::Point2F(gx1 - 2.7f, topY + 2.3f), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);

                m_dcTarget->DrawLine(D2D1::Point2F(gx0, botY), D2D1::Point2F(gx1, botY), glyphBrush.Get(), sw);
                m_dcTarget->DrawLine(D2D1::Point2F(gx0 + 2.7f, botY - 2.3f), D2D1::Point2F(gx0, botY), glyphBrush.Get(), sw);
                m_dcTarget->DrawLine(D2D1::Point2F(gx0 + 2.7f, botY + 2.3f), D2D1::Point2F(gx0, botY), glyphBrush.Get(), sw);

                // 微发丝分隔线
                ComPtr<ID2D1SolidColorBrush> divBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorWhite(0.16f), &divBrush)) && divBrush)
                {
                    float const divX = body.left + 38.0f;
                    m_dcTarget->DrawLine(
                        D2D1::Point2F(divX, body.top + 7.0f),
                        D2D1::Point2F(divX, body.bottom - 7.0f),
                        divBrush.Get(),
                        0.75f);
                }

                // 6. 10 类 16×16 纯 Direct2D 几何矢量文件图标
                float const iconLeft = body.left + 42.5f;
                float const iconTop = cy - kDragIconSizeDip * 0.5f;
                DrawDragFileVectorIcon(m_dcTarget.Get(), iconKind, iconLeft, iconTop, glyphBrush.Get());

                // 7. Multi 等宽数字 ×N 角标
                if (!countBadge.empty() && m_dwriteFactory)
                {
                    ComPtr<IDWriteTextFormat> fmt;
                    if (SUCCEEDED(m_dwriteFactory->CreateTextFormat(
                            L"Segoe UI Variable Text",
                            nullptr,
                            DWRITE_FONT_WEIGHT_SEMI_BOLD,
                            DWRITE_FONT_STYLE_NORMAL,
                            DWRITE_FONT_STRETCH_NORMAL,
                            11.5f,
                            L"en-US",
                            &fmt)) && fmt)
                    {
                        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

                        ComPtr<IDWriteTextLayout> layout;
                        float const badgeX = iconLeft + kDragIconSizeDip + 3.5f;
                        float const badgeW = (std::max)(12.0f, body.right - badgeX - 6.0f);
                        if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(
                                countBadge.c_str(),
                                static_cast<UINT32>(countBadge.size()),
                                fmt.Get(),
                                badgeW,
                                bodyH,
                                &layout)) && layout)
                        {
                            ComPtr<IDWriteTypography> typo;
                            if (SUCCEEDED(m_dwriteFactory->CreateTypography(&typo)) && typo)
                            {
                                DWRITE_FONT_FEATURE feat{};
                                feat.nameTag = DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES;
                                feat.parameter = 1;
                                typo->AddFontFeature(feat);
                                DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(countBadge.size()) };
                                layout->SetTypography(typo.Get(), range);
                            }
                            m_dcTarget->DrawTextLayout(
                                D2D1::Point2F(badgeX, body.top),
                                layout.Get(),
                                glyphBrush.Get());
                        }
                    }
                }
            }

            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        };

        drawBadge();
        HRESULT hr = m_dcTarget->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_halo.memDc, &bindRect)))
            {
                std::memset(m_halo.bits, 0, static_cast<size_t>(pxW) * static_cast<size_t>(pxH) * 4u);
                drawBadge();
                hr = m_dcTarget->EndDraw();
            }
        }
        if (FAILED(hr))
        {
            if (hr == D2DERR_RECREATE_TARGET)
            {
                m_dcTarget.Reset();
            }
            return false;
        }
        m_renderedDragBadge = true;
        m_renderedDragIcon = iconKind;
        m_renderedDragCount = clampedCount;
        m_renderedHaloScale = scale;
        m_renderedDragThemeEpoch = g_portalThemeEpoch.load(std::memory_order_acquire)
            + m_themeEpoch.load(std::memory_order_acquire);
        return true;
    }

    bool CursorPortalOverlay::RenderSeamBitmap(
        LayeredSurface& surface,
        PortalEdgeSeam const& seam,
        double scale,
        int& outX,
        int& outY,
        int& outW,
        int& outH)
    {
        if (!EnsureGraphicsResources() || !EnsureSurfaceWindow(surface, kSeamWindowClass))
        {
            return false;
        }

        double const s = (scale > 0.1) ? scale : 1.0;
        float const fScale = static_cast<float>(s);
        bool const vertical = (seam.edge == PeerLayout::AdjacencyEdge::Left
            || seam.edge == PeerLayout::AdjacencyEdge::Right);

        int const thickPx = (std::max)(2, static_cast<int>(std::ceil(kSeamTotalThicknessDip * s)));
        int const padPx = static_cast<int>(std::ceil(kSeamEndPadDip * s));
        double const rawStart = (std::min)(seam.seamStartLogical, seam.seamEndLogical);
        double const rawEnd = (std::max)(seam.seamStartLogical, seam.seamEndLogical);
        if (rawEnd - rawStart < 1.0)
        {
            return false;
        }

        int const dispMin = vertical ? seam.displayBoundsY : seam.displayBoundsX;
        int const dispMax = vertical
            ? (seam.displayBoundsY + seam.displayBoundsH)
            : (seam.displayBoundsX + seam.displayBoundsW);

        int winSpanStart = static_cast<int>(std::floor(rawStart)) - padPx;
        int winSpanEnd = static_cast<int>(std::ceil(rawEnd)) + padPx;
        if (dispMax > dispMin)
        {
            winSpanStart = std::clamp(winSpanStart, dispMin, dispMax);
            winSpanEnd = std::clamp(winSpanEnd, winSpanStart, dispMax);
        }
        int const spanPx = (std::max)(8, winSpanEnd - winSpanStart);

        if (vertical)
        {
            outW = thickPx;
            outH = spanPx;
            outY = winSpanStart;
            if (seam.edge == PeerLayout::AdjacencyEdge::Right)
            {
                outX = seam.displayBoundsX + seam.displayBoundsW - thickPx;
            }
            else
            {
                outX = seam.displayBoundsX;
            }
        }
        else
        {
            outW = spanPx;
            outH = thickPx;
            outX = winSpanStart;
            if (seam.edge == PeerLayout::AdjacencyEdge::Bottom)
            {
                outY = seam.displayBoundsY + seam.displayBoundsH - thickPx;
            }
            else
            {
                outY = seam.displayBoundsY;
            }
        }

        if (!EnsureSurfaceBitmap(surface, outW, outH))
        {
            return false;
        }
        std::memset(surface.bits, 0, static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u);

        RECT bindRect{ 0, 0, outW, outH };
        if (FAILED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
        {
            return false;
        }

        float const thickDip = static_cast<float>(thickPx) / fScale;
        float const winSpanDip = static_cast<float>(spanPx) / fScale;
        float const sDip = std::clamp(static_cast<float>((rawStart - static_cast<double>(winSpanStart)) / s), 0.0f, winSpanDip);
        float const eDip = std::clamp(static_cast<float>((rawEnd - static_cast<double>(winSpanStart)) / s), sDip, winSpanDip);
        if (eDip - sDip < 0.5f)
        {
            return false;
        }

        auto drawSeam = [&]() {
            m_dcTarget->BeginDraw();
            m_dcTarget->SetDpi(96.0f, 96.0f);
            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(fScale, fScale));
            m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            D2D1_RECT_F glowRect{};
            D2D1_RECT_F railRect{};
            D2D1_RECT_F coreRect{};
            D2D1_POINT_2F gradStart{};
            D2D1_POINT_2F gradEnd{};

            switch (seam.edge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                glowRect = D2D1::RectF(0.0f, sDip, kSeamGlowReachDip, eDip);
                railRect = D2D1::RectF(0.0f, sDip, kSeamRailWidthDip, eDip);
                coreRect = D2D1::RectF(kSeamCoreInsetDip, sDip, kSeamCoreInsetDip + kSeamCoreWidthDip, eDip);
                gradStart = D2D1::Point2F(0.0f, sDip);
                gradEnd = D2D1::Point2F(kSeamGlowReachDip, sDip);
                break;
            case PeerLayout::AdjacencyEdge::Right:
                glowRect = D2D1::RectF(thickDip - kSeamGlowReachDip, sDip, thickDip, eDip);
                railRect = D2D1::RectF(thickDip - kSeamRailWidthDip, sDip, thickDip, eDip);
                coreRect = D2D1::RectF(
                    thickDip - kSeamCoreInsetDip - kSeamCoreWidthDip,
                    sDip,
                    thickDip - kSeamCoreInsetDip,
                    eDip);
                gradStart = D2D1::Point2F(thickDip, sDip);
                gradEnd = D2D1::Point2F(thickDip - kSeamGlowReachDip, sDip);
                break;
            case PeerLayout::AdjacencyEdge::Top:
                glowRect = D2D1::RectF(sDip, 0.0f, eDip, kSeamGlowReachDip);
                railRect = D2D1::RectF(sDip, 0.0f, eDip, kSeamRailWidthDip);
                coreRect = D2D1::RectF(sDip, kSeamCoreInsetDip, eDip, kSeamCoreInsetDip + kSeamCoreWidthDip);
                gradStart = D2D1::Point2F(sDip, 0.0f);
                gradEnd = D2D1::Point2F(sDip, kSeamGlowReachDip);
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                glowRect = D2D1::RectF(sDip, thickDip - kSeamGlowReachDip, eDip, thickDip);
                railRect = D2D1::RectF(sDip, thickDip - kSeamRailWidthDip, eDip, thickDip);
                coreRect = D2D1::RectF(
                    sDip,
                    thickDip - kSeamCoreInsetDip - kSeamCoreWidthDip,
                    eDip,
                    thickDip - kSeamCoreInsetDip);
                gradStart = D2D1::Point2F(sDip, thickDip);
                gradEnd = D2D1::Point2F(sDip, thickDip - kSeamGlowReachDip);
                break;
            }

            // 1. 4-stop 指数感高斯内晕（深度 38 DIP，#2AA89A）
            D2D1_GRADIENT_STOP const stops[4] = {
                { 0.00f, ColorGlacierTeal(0.46f) },
                { 0.32f, ColorGlacierTeal(0.14f) },
                { 0.70f, ColorGlacierTeal(0.035f) },
                { 1.00f, ColorGlacierTeal(0.00f) },
            };
            ComPtr<ID2D1GradientStopCollection> stopColl;
            ComPtr<ID2D1LinearGradientBrush> gradBrush;
            if (SUCCEEDED(m_dcTarget->CreateGradientStopCollection(stops, 4, &stopColl)) && stopColl
                && SUCCEEDED(m_dcTarget->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(gradStart, gradEnd),
                    stopColl.Get(),
                    &gradBrush)) && gradBrush)
            {
                m_dcTarget->FillRectangle(glowRect, gradBrush.Get());
            }

            // 2. 冰川青主轨（深度 5.0 DIP，#2AA89A @ 0.96）
            ComPtr<ID2D1SolidColorBrush> railBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorGlacierTeal(0.96f), &railBrush)) && railBrush)
            {
                m_dcTarget->FillRectangle(railRect, railBrush.Get());
            }

            // 3. 中央光学冰白亮芯（深度 1.5 DIP，inset 1.75 DIP，#ECFEFF @ 0.94）
            ComPtr<ID2D1SolidColorBrush> coreBrush;
            if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorIceCore(0.94f), &coreBrush)) && coreBrush)
            {
                m_dcTarget->FillRectangle(coreRect, coreBrush.Get());
            }

            // 4. 建筑制图 T 形端点止点（5.0 + 14.0 = 19.0 DIP 主干 + 内端 ±3.5 DIP 短横帽，无刻度/滑块/赤陶边）
            float const tReach = kSeamRailWidthDip + kSeamTStopStemDip;
            ComPtr<ID2D1SolidColorBrush> tStopShadowBrush;
            ComPtr<ID2D1SolidColorBrush> tStopFgBrush;
            m_dcTarget->CreateSolidColorBrush(ColorTStopShadow(0.55f), &tStopShadowBrush);
            m_dcTarget->CreateSolidColorBrush(ColorGlacierBright(1.00f), &tStopFgBrush);

            std::array<float, 2> const endPositions = {
                std::clamp(sDip, 1.5f, (std::max)(1.5f, winSpanDip - 1.5f)),
                std::clamp(eDip, 1.5f, (std::max)(1.5f, winSpanDip - 1.5f)),
            };
            for (float const endPos : endPositions)
            {
                float const capMin = (std::max)(1.0f, endPos - kSeamTStopCapHalfDip);
                float const capMax = (std::min)(winSpanDip - 1.0f, endPos + kSeamTStopCapHalfDip);
                D2D1_POINT_2F stem0{};
                D2D1_POINT_2F stem1{};
                D2D1_POINT_2F cap0{};
                D2D1_POINT_2F cap1{};
                switch (seam.edge)
                {
                case PeerLayout::AdjacencyEdge::Left:
                    stem0 = D2D1::Point2F(0.0f, endPos);
                    stem1 = D2D1::Point2F(tReach, endPos);
                    cap0 = D2D1::Point2F(tReach, capMin);
                    cap1 = D2D1::Point2F(tReach, capMax);
                    break;
                case PeerLayout::AdjacencyEdge::Right:
                    stem0 = D2D1::Point2F(thickDip, endPos);
                    stem1 = D2D1::Point2F(thickDip - tReach, endPos);
                    cap0 = D2D1::Point2F(thickDip - tReach, capMin);
                    cap1 = D2D1::Point2F(thickDip - tReach, capMax);
                    break;
                case PeerLayout::AdjacencyEdge::Top:
                    stem0 = D2D1::Point2F(endPos, 0.0f);
                    stem1 = D2D1::Point2F(endPos, tReach);
                    cap0 = D2D1::Point2F(capMin, tReach);
                    cap1 = D2D1::Point2F(capMax, tReach);
                    break;
                case PeerLayout::AdjacencyEdge::Bottom:
                    stem0 = D2D1::Point2F(endPos, thickDip);
                    stem1 = D2D1::Point2F(endPos, thickDip - tReach);
                    cap0 = D2D1::Point2F(capMin, thickDip - tReach);
                    cap1 = D2D1::Point2F(capMax, thickDip - tReach);
                    break;
                }
                if (tStopShadowBrush)
                {
                    m_dcTarget->DrawLine(stem0, stem1, tStopShadowBrush.Get(), 3.2f);
                    m_dcTarget->DrawLine(cap0, cap1, tStopShadowBrush.Get(), 3.2f);
                }
                if (tStopFgBrush)
                {
                    m_dcTarget->DrawLine(stem0, stem1, tStopFgBrush.Get(), 1.5f);
                    m_dcTarget->DrawLine(cap0, cap1, tStopFgBrush.Get(), 1.5f);
                }
            }

            m_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        };

        drawSeam();
        HRESULT hr = m_dcTarget->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(surface.memDc, &bindRect)))
            {
                drawSeam();
                hr = m_dcTarget->EndDraw();
            }
        }
        return SUCCEEDED(hr);
    }

    void CursorPortalOverlay::HideAllSeams()
    {
        if (m_glowSeam.surface.hwnd)
        {
            KillTimer(m_glowSeam.surface.hwnd, kTimerEdgeGlowFadeOut);
        }
        m_glowFadingOut = false;
        m_glowCurrentAlpha = 0;
        m_edgeGlow = EdgeGlowVisual{};
        HideSurface(m_glowSeam.surface);
    }

    void CursorPortalOverlay::HideEdgeGlowImmediately()
    {
        HideAllSeams();
    }

    void CursorPortalOverlay::UpdateEdgeGlow(EdgeGlowVisual const& glow, bool immediateHide)
    {
        if (!glow.visible || glow.alpha <= 0.001f)
        {
            m_edgeGlow = EdgeGlowVisual{};
            if (immediateHide || !m_glowSeam.surface.visible || m_glowCurrentAlpha == 0)
            {
                HideAllSeams();
                return;
            }
            if (!m_glowFadingOut && m_glowSeam.surface.hwnd)
            {
                m_glowFadeStartAlpha = m_glowCurrentAlpha;
                m_glowFadeStartTickMs = GetTickCount64();
                m_glowFadingOut = true;
                SetTimer(m_glowSeam.surface.hwnd, kTimerEdgeGlowFadeOut, kFadeTimerIntervalMs, nullptr);
            }
            return;
        }

        if (m_glowSeam.surface.hwnd)
        {
            KillTimer(m_glowSeam.surface.hwnd, kTimerEdgeGlowFadeOut);
        }
        m_glowFadingOut = false;
        m_edgeGlow = glow;

        double const seamScale = static_cast<double>(QueryDpiAtPoint(
            glow.seam.displayBoundsX + glow.seam.displayBoundsW / 2,
            glow.seam.displayBoundsY + glow.seam.displayBoundsH / 2)) / 96.0;

        uint64_t const themeEpoch = g_portalThemeEpoch.load(std::memory_order_acquire)
            + m_themeEpoch.load(std::memory_order_acquire);
        bool const needRender = !m_glowSeam.hasRenderedSnapshot
            || !m_glowSeam.surface.dib
            || m_glowSeam.renderedSeam != glow.seam
            || std::fabs(m_glowSeam.renderedScale - seamScale) > 0.02
            || m_glowSeam.renderedThemeEpoch != themeEpoch;

        if (needRender)
        {
            int sx = 0, sy = 0, sw = 0, sh = 0;
            if (!RenderSeamBitmap(m_glowSeam.surface, glow.seam, seamScale, sx, sy, sw, sh))
            {
                HideAllSeams();
                return;
            }
            m_glowSeam.renderedSeam = glow.seam;
            m_glowSeam.renderedScale = seamScale;
            m_glowSeam.renderedX = sx;
            m_glowSeam.renderedY = sy;
            m_glowSeam.renderedThemeEpoch = themeEpoch;
            m_glowSeam.hasRenderedSnapshot = true;
        }

        uint8_t const targetAlpha = static_cast<uint8_t>(std::clamp(
            std::lround(static_cast<double>(glow.alpha) * 255.0),
            1L,
            255L));

        if (!m_glowSeam.surface.visible || needRender || m_glowCurrentAlpha != targetAlpha)
        {
            if (PresentSurface(m_glowSeam.surface, m_glowSeam.renderedX, m_glowSeam.renderedY, targetAlpha))
            {
                m_glowCurrentAlpha = targetAlpha;
            }
        }
    }

    void CursorPortalOverlay::ShowCrossingNotification(
        std::wstring const& title,
        std::wstring const& subtitle,
        bool active,
        bool isWarning)
    {
        if (title.empty())
        {
            return;
        }

        POINT cursor{};
        GetCursorPos(&cursor);
        double const scale = static_cast<double>(QueryDpiAtPoint(cursor.x, cursor.y)) / 96.0;

        if (!RenderNotificationBitmap(title, subtitle, active, isWarning, scale))
        {
            return;
        }

        HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
        {
            work = mi.rcWork;
        }

        int const marginPx = static_cast<int>(std::lround(kToastBottomMarginDip * scale));
        int const x = work.left + ((work.right - work.left) - m_toast.width) / 2;
        int const y = work.bottom - m_toast.height - marginPx;
        m_toastX = std::clamp(x, static_cast<int>(work.left), (std::max)(static_cast<int>(work.left), static_cast<int>(work.right) - m_toast.width));
        m_toastY = std::clamp(y, static_cast<int>(work.top), (std::max)(static_cast<int>(work.top), static_cast<int>(work.bottom) - m_toast.height));

        // 连续触发原地刷新并重置定时器，绝不堆叠多个胶囊窗口
        if (m_toast.hwnd)
        {
            KillTimer(m_toast.hwnd, kTimerToastHold);
            KillTimer(m_toast.hwnd, kTimerToastFadeOut);
        }
        m_toastFadingOut = false;

        if (PresentSurface(m_toast, m_toastX, m_toastY, 255, /*forceTopmost=*/true) && m_toast.hwnd)
        {
            SetTimer(m_toast.hwnd, kTimerToastHold, kToastHoldMs, nullptr);
        }
    }

    void CursorPortalOverlay::HideNotificationImmediately()
    {
        if (m_toast.hwnd)
        {
            KillTimer(m_toast.hwnd, kTimerToastHold);
            KillTimer(m_toast.hwnd, kTimerToastFadeOut);
        }
        m_toastFadingOut = false;
        HideSurface(m_toast);
    }

    void CursorPortalOverlay::UpdateVisual(PortalVisualState const& visual, int /*cursorX*/, int /*cursorY*/)
    {
        // Toggle 模式彻底移除常态跟手药丸与常驻边缘条：
        // - 拖拽徽标由 ShowArmedDrag* 独立驱动；
        // - 窄带近边辉光由 UpdateEdgeGlow 独立驱动；
        // - 当状态机转为 Hidden 时立即隐藏拖拽浮标与边缘辉光（保留正在展示的 Liquid Glass 通知胶囊）。
        m_visual = visual;
        m_dragBadgeActive = false;
        HideSurface(m_halo);
        if (visual.mode == PortalVisualMode::Hidden)
        {
            HideAllSeams();
        }
    }

    void CursorPortalOverlay::ShowArmedDrag(
        int cursorX,
        int cursorY,
        ClipboardSync::DragFileIconKind iconKind,
        int itemCount)
    {
        PortalVisualState noSeam{};
        noSeam.mode = PortalVisualMode::ArmedJade;
        noSeam.showEdgeSeam = false;
        ShowArmedDragWithSeam(noSeam, cursorX, cursorY, iconKind, itemCount);
    }

    void CursorPortalOverlay::ShowArmedDragWithSeam(
        PortalVisualState const& seamVisual,
        int cursorX,
        int cursorY,
        ClipboardSync::DragFileIconKind iconKind,
        int itemCount)
    {
        bool const wasDragBadge = m_dragBadgeActive;
        bool const wasVisible = m_halo.visible;
        m_visual = seamVisual;
        if (m_visual.mode == PortalVisualMode::Hidden)
        {
            m_visual.mode = PortalVisualMode::ArmedJade;
        }
        m_dragBadgeActive = true;

        int const clampedCount = (std::max)(1, itemCount);
        double scale = static_cast<double>(QueryDpiAtPoint(cursorX, cursorY)) / 96.0;
        uint64_t const themeEpoch = g_portalThemeEpoch.load(std::memory_order_acquire)
            + m_themeEpoch.load(std::memory_order_acquire);
        bool needRerender = !m_renderedDragBadge
            || (m_renderedDragIcon != iconKind)
            || (m_renderedDragCount != clampedCount)
            || (std::fabs(m_renderedHaloScale - scale) > 0.05)
            || (m_renderedDragThemeEpoch != themeEpoch)
            || !m_halo.dib;

        if (needRerender)
        {
            if (!RenderDragBadgeBitmap(iconKind, clampedCount, scale))
            {
                return;
            }
        }

        int hx = 0, hy = 0;
        ComputeHaloOrigin(cursorX, cursorY, hx, hy);
        m_lastHaloX = hx;
        m_lastHaloY = hy;
        // 切入拖拽徽标或重绘徽标时重申 HWND_TOPMOST，确保压过 Explorer 的 SysDragImage 窗口
        bool const forceTopmost = !wasDragBadge || !wasVisible || needRerender;
        PresentSurface(m_halo, hx, hy, 255, forceTopmost);
    }

    void CursorPortalOverlay::MoveHaloToCursor(int cursorX, int cursorY)
    {
        if (!m_dragBadgeActive || !m_halo.visible || !m_halo.hwnd)
        {
            return;
        }
        int hx = 0, hy = 0;
        ComputeHaloOrigin(cursorX, cursorY, hx, hy);
        if (hx == m_lastHaloX && hy == m_lastHaloY)
        {
            return;
        }
        m_lastHaloX = hx;
        m_lastHaloY = hy;
        // 120/160Hz 零重绘快路径：仅更新分层窗口屏幕坐标
        SetWindowPos(
            m_halo.hwnd,
            HWND_TOPMOST,
            hx,
            hy,
            0,
            0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }

    void CursorPortalOverlay::HideImmediately()
    {
        m_visual = PortalVisualState{};
        m_dragBadgeActive = false;
        HideSurface(m_halo);
        HideAllSeams();
    }
} // namespace SoftKvm

#else

namespace SoftKvm
{
    CursorPortalOverlay::CursorPortalOverlay() = default;
    CursorPortalOverlay::~CursorPortalOverlay() = default;
    void CursorPortalOverlay::UpdateVisual(PortalVisualState const& visual, int, int)
    {
        m_visual = visual;
        m_dragBadgeActive = false;
        if (visual.mode == PortalVisualMode::Hidden)
        {
            m_edgeGlow = EdgeGlowVisual{};
        }
    }
    void CursorPortalOverlay::UpdateEdgeGlow(EdgeGlowVisual const& glow, bool)
    {
        m_edgeGlow = glow;
    }
    void CursorPortalOverlay::HideEdgeGlowImmediately()
    {
        m_edgeGlow = EdgeGlowVisual{};
    }
    void CursorPortalOverlay::ShowCrossingNotification(std::wstring const&, std::wstring const&, bool, bool) {}
    void CursorPortalOverlay::HideNotificationImmediately() {}
    void CursorPortalOverlay::ShowArmedDrag(int, int, ClipboardSync::DragFileIconKind iconKind, int itemCount)
    {
        m_dragBadgeActive = true;
        m_dragIcon = iconKind;
        m_dragCount = itemCount;
    }
    void CursorPortalOverlay::ShowArmedDragWithSeam(
        PortalVisualState const& seamVisual,
        int,
        int,
        ClipboardSync::DragFileIconKind iconKind,
        int itemCount)
    {
        m_visual = seamVisual;
        m_dragBadgeActive = true;
        m_dragIcon = iconKind;
        m_dragCount = itemCount;
    }
    void CursorPortalOverlay::MoveHaloToCursor(int, int) {}
    void CursorPortalOverlay::HideImmediately()
    {
        m_visual = PortalVisualState{};
        m_edgeGlow = EdgeGlowVisual{};
        m_dragBadgeActive = false;
        m_dragCount = 0;
    }
    bool CursorPortalOverlay::IsVisible() const noexcept
    {
        return m_dragBadgeActive || m_edgeGlow.visible;
    }
    bool CursorPortalOverlay::IsDragBadgeActive() const noexcept
    {
        return m_dragBadgeActive;
    }
} // namespace SoftKvm

#endif
