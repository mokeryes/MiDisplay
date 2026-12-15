#include "CursorPortalOverlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32

#pragma comment(lib, "d2d1.lib")

using Microsoft::WRL::ComPtr;

namespace SoftKvm
{
    namespace
    {
        constexpr wchar_t kHaloWindowClass[] = L"MiDisplayKvmCursorPortalHalo";
        constexpr wchar_t kSeamWindowClass[] = L"MiDisplayKvmEdgePortalSeam";

        // Option 1 Smoked Obsidian Liquid Glass 尺寸常量（DIP）
        constexpr float kHaloShadowPadDip = 8.0f;
        constexpr float kHaloBodyWidthDip = 48.0f;
        constexpr float kHaloBodyHeightDip = 24.0f;
        constexpr float kHaloTotalWidthDip = kHaloBodyWidthDip + kHaloShadowPadDip * 2.0f;
        constexpr float kHaloTotalHeightDip = kHaloBodyHeightDip + kHaloShadowPadDip * 2.0f;
        constexpr float kHaloCursorOffsetDip = 14.0f;

        // 2pt Jade Edge Portal Seam 厚度与柔和辉光留白（DIP）
        constexpr float kSeamCoreDip = 2.0f;
        constexpr float kSeamGlowDip = 6.0f;
        constexpr float kSeamTotalThicknessDip = kSeamCoreDip + kSeamGlowDip;

        D2D1_COLOR_F RgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept
        {
            return D2D1::ColorF(
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                std::clamp(a, 0.0f, 1.0f));
        }

        // DESIGN.md 严格单色 + 绿玉 #1A9E6F + 琥珀红 #D9480F（禁止任何蓝色）
        D2D1_COLOR_F ColorInk(float a) noexcept { return RgbaF(0x11, 0x11, 0x14, a); }
        D2D1_COLOR_F ColorAir(float a) noexcept { return RgbaF(0xF3, 0xF4, 0xF6, a); }
        D2D1_COLOR_F ColorWhite(float a) noexcept { return RgbaF(0xFF, 0xFF, 0xFF, a); }
        D2D1_COLOR_F ColorJade(float a) noexcept { return RgbaF(0x1A, 0x9E, 0x6F, a); }
        D2D1_COLOR_F ColorEmber(float a) noexcept { return RgbaF(0xD9, 0x48, 0x0F, a); }
    } // namespace

    CursorPortalOverlay::CursorPortalOverlay() = default;

    CursorPortalOverlay::~CursorPortalOverlay()
    {
        DestroySurface(m_halo);
        DestroySurface(m_seam);
        m_dcTarget.Reset();
        m_d2dFactory.Reset();
    }

    bool CursorPortalOverlay::IsVisible() const noexcept
    {
        return m_halo.visible || m_seam.visible;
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
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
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
            DestroyWindow(surface.hwnd);
            surface.hwnd = nullptr;
        }
        surface.visible = false;
        ReleaseSurfaceBitmap(surface);
    }

    bool CursorPortalOverlay::PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha)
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

        if (!surface.visible || IsWindowVisible(surface.hwnd) == FALSE)
        {
            ShowWindow(surface.hwnd, SW_SHOWNOACTIVATE);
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
        int offsetPx = static_cast<int>(std::lround(kHaloCursorOffsetDip * scale));
        int shadowPadPx = static_cast<int>(std::lround(kHaloShadowPadDip * scale));
        int x = cursorX + offsetPx - shadowPadPx;
        int y = cursorY + offsetPx - shadowPadPx;

        POINT pt{ cursorX, cursorY };
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (mon)
        {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi) != FALSE)
            {
                // 若靠近右边界或底边界，自动翻转到光标左/上方避免被裁切
                if (x + m_halo.width > mi.rcMonitor.right)
                {
                    x = cursorX - offsetPx - m_halo.width + shadowPadPx;
                }
                if (y + m_halo.height > mi.rcMonitor.bottom)
                {
                    y = cursorY - offsetPx - m_halo.height + shadowPadPx;
                }
                x = std::clamp(x, static_cast<int>(mi.rcMonitor.left),
                    (std::max)(static_cast<int>(mi.rcMonitor.left), static_cast<int>(mi.rcMonitor.right) - m_halo.width));
                y = std::clamp(y, static_cast<int>(mi.rcMonitor.top),
                    (std::max)(static_cast<int>(mi.rcMonitor.top), static_cast<int>(mi.rcMonitor.bottom) - m_halo.height));
            }
        }
        outX = x;
        outY = y;
    }

    bool CursorPortalOverlay::RenderHaloBitmap(PortalVisualMode mode, double scale)
    {
        if (!EnsureGraphicsResources() || !EnsureSurfaceWindow(m_halo, kHaloWindowClass))
        {
            return false;
        }
        int pxW = (std::max)(1, static_cast<int>(std::ceil(kHaloTotalWidthDip * scale)));
        int pxH = (std::max)(1, static_cast<int>(std::ceil(kHaloTotalHeightDip * scale)));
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

        m_dcTarget->BeginDraw();
        m_dcTarget->SetTransform(D2D1::Matrix3x2F::Scale(static_cast<float>(scale), static_cast<float>(scale)));
        m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        D2D1_RECT_F body = D2D1::RectF(
            kHaloShadowPadDip,
            kHaloShadowPadDip,
            kHaloShadowPadDip + kHaloBodyWidthDip,
            kHaloShadowPadDip + kHaloBodyHeightDip);
        float radius = kHaloBodyHeightDip * 0.5f;

        // 1. 柔和双层接触投影（保持低存在感但高对比度）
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

        // 2. Smoked Obsidian 液态玻璃主体 (#111114 @ 86%)
        D2D1_ROUNDED_RECT bodyRr = D2D1::RoundedRect(body, radius, radius);
        ComPtr<ID2D1SolidColorBrush> bodyBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorInk(0.86f), &bodyBrush)))
        {
            m_dcTarget->FillRoundedRectangle(bodyRr, bodyBrush.Get());
        }

        // 3. 1px 顶部高光镜面轮廓 (#FFFFFF @ 18%)
        float strokePx = static_cast<float>(1.0 / (std::max)(1.0, scale));
        D2D1_ROUNDED_RECT rimRr = D2D1::RoundedRect(
            D2D1::RectF(body.left + strokePx * 0.5f, body.top + strokePx * 0.5f,
                body.right - strokePx * 0.5f, body.bottom - strokePx * 0.5f),
            radius,
            radius);
        ComPtr<ID2D1SolidColorBrush> rimBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorWhite(0.18f), &rimBrush)))
        {
            m_dcTarget->DrawRoundedRectangle(rimRr, rimBrush.Get(), strokePx);
        }

        // 4. 左侧信号圆点（Jade #1A9E6F 或 Blocked Ember #D9480F）
        bool blocked = (mode == PortalVisualMode::BlockedEmber);
        D2D1_COLOR_F accentGlow = blocked ? ColorEmber(0.28f) : ColorJade(0.28f);
        D2D1_COLOR_F accentCore = blocked ? ColorEmber(1.0f) : ColorJade(1.0f);
        D2D1_POINT_2F dotCenter = D2D1::Point2F(body.left + 12.5f, (body.top + body.bottom) * 0.5f);

        ComPtr<ID2D1SolidColorBrush> glowBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(accentGlow, &glowBrush)))
        {
            m_dcTarget->FillEllipse(D2D1::Ellipse(dotCenter, 5.2f, 5.2f), glowBrush.Get());
        }
        ComPtr<ID2D1SolidColorBrush> dotBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(accentCore, &dotBrush)))
        {
            m_dcTarget->FillEllipse(D2D1::Ellipse(dotCenter, 3.0f, 3.0f), dotBrush.Get());
        }

        // 5. 右侧单色 Direct2D 矢量 ⇄ 跨屏箭头（Blocked 时叠加细斜杠）
        ComPtr<ID2D1SolidColorBrush> glyphBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorAir(blocked ? 0.58f : 0.94f), &glyphBrush)))
        {
            float gx0 = body.left + 23.0f;
            float gx1 = body.left + 37.5f;
            float cy = (body.top + body.bottom) * 0.5f;
            float topY = cy - 3.0f;
            float botY = cy + 3.0f;
            float sw = 1.45f;

            // 上行向右箭头 (→)
            m_dcTarget->DrawLine(D2D1::Point2F(gx0, topY), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);
            m_dcTarget->DrawLine(D2D1::Point2F(gx1 - 3.0f, topY - 2.6f), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);
            m_dcTarget->DrawLine(D2D1::Point2F(gx1 - 3.0f, topY + 2.6f), D2D1::Point2F(gx1, topY), glyphBrush.Get(), sw);

            // 下行向左箭头 (←)
            m_dcTarget->DrawLine(D2D1::Point2F(gx0, botY), D2D1::Point2F(gx1, botY), glyphBrush.Get(), sw);
            m_dcTarget->DrawLine(D2D1::Point2F(gx0 + 3.0f, botY - 2.6f), D2D1::Point2F(gx0, botY), glyphBrush.Get(), sw);
            m_dcTarget->DrawLine(D2D1::Point2F(gx0 + 3.0f, botY + 2.6f), D2D1::Point2F(gx0, botY), glyphBrush.Get(), sw);

            if (blocked)
            {
                ComPtr<ID2D1SolidColorBrush> slashBrush;
                if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorEmber(0.95f), &slashBrush)))
                {
                    m_dcTarget->DrawLine(
                        D2D1::Point2F(gx0 + 1.0f, botY + 3.0f),
                        D2D1::Point2F(gx1 - 1.0f, topY - 3.0f),
                        slashBrush.Get(),
                        1.5f);
                }
            }
        }

        m_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        HRESULT hr = m_dcTarget->EndDraw();
        if (FAILED(hr))
        {
            if (hr == D2DERR_RECREATE_TARGET)
            {
                m_dcTarget.Reset();
            }
            return false;
        }
        m_renderedHaloMode = mode;
        m_renderedHaloScale = scale;
        return true;
    }

    bool CursorPortalOverlay::RenderSeamBitmap(
        PortalVisualState const& visual,
        double scale,
        int& outX,
        int& outY,
        int& outW,
        int& outH)
    {
        if (!EnsureGraphicsResources() || !EnsureSurfaceWindow(m_seam, kSeamWindowClass))
        {
            return false;
        }

        bool vertical = (visual.seamEdge == PeerLayout::AdjacencyEdge::Left
            || visual.seamEdge == PeerLayout::AdjacencyEdge::Right);
        int thickPx = (std::max)(2, static_cast<int>(std::ceil(kSeamTotalThicknessDip * scale)));
        int spanPx = (std::max)(8, static_cast<int>(std::lround(visual.seamEndLogical - visual.seamStartLogical)));

        if (vertical)
        {
            outW = thickPx;
            outH = spanPx;
            outY = static_cast<int>(std::lround(visual.seamStartLogical));
            if (visual.seamEdge == PeerLayout::AdjacencyEdge::Right)
            {
                outX = static_cast<int>(std::lround(visual.displayBoundsX + visual.displayBoundsW)) - thickPx;
            }
            else
            {
                outX = static_cast<int>(std::lround(visual.displayBoundsX));
            }
        }
        else
        {
            outW = spanPx;
            outH = thickPx;
            outX = static_cast<int>(std::lround(visual.seamStartLogical));
            if (visual.seamEdge == PeerLayout::AdjacencyEdge::Bottom)
            {
                outY = static_cast<int>(std::lround(visual.displayBoundsY + visual.displayBoundsH)) - thickPx;
            }
            else
            {
                outY = static_cast<int>(std::lround(visual.displayBoundsY));
            }
        }

        if (!EnsureSurfaceBitmap(m_seam, outW, outH))
        {
            return false;
        }
        std::memset(m_seam.bits, 0, static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u);

        RECT bindRect{ 0, 0, outW, outH };
        if (FAILED(m_dcTarget->BindDC(m_seam.memDc, &bindRect)))
        {
            return false;
        }

        m_dcTarget->BeginDraw();
        m_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        float wF = static_cast<float>(outW);
        float hF = static_cast<float>(outH);
        float corePx = (std::max)(2.0f, static_cast<float>(kSeamCoreDip * scale));

        // 1. 向屏内柔和衰减的 Jade 辉光渐变
        D2D1_GRADIENT_STOP stops[2]{};
        stops[0].position = 0.0f;
        stops[0].color = ColorJade(0.42f);
        stops[1].position = 1.0f;
        stops[1].color = ColorJade(0.0f);

        ComPtr<ID2D1GradientStopCollection> stopColl;
        if (SUCCEEDED(m_dcTarget->CreateGradientStopCollection(stops, 2, &stopColl)) && stopColl)
        {
            D2D1_POINT_2F startPt{};
            D2D1_POINT_2F endPt{};
            switch (visual.seamEdge)
            {
            case PeerLayout::AdjacencyEdge::Right:
                startPt = D2D1::Point2F(wF, 0.0f);
                endPt = D2D1::Point2F(0.0f, 0.0f);
                break;
            case PeerLayout::AdjacencyEdge::Left:
                startPt = D2D1::Point2F(0.0f, 0.0f);
                endPt = D2D1::Point2F(wF, 0.0f);
                break;
            case PeerLayout::AdjacencyEdge::Bottom:
                startPt = D2D1::Point2F(0.0f, hF);
                endPt = D2D1::Point2F(0.0f, 0.0f);
                break;
            case PeerLayout::AdjacencyEdge::Top:
                startPt = D2D1::Point2F(0.0f, 0.0f);
                endPt = D2D1::Point2F(0.0f, hF);
                break;
            }
            ComPtr<ID2D1LinearGradientBrush> gradBrush;
            if (SUCCEEDED(m_dcTarget->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(startPt, endPt),
                    stopColl.Get(),
                    &gradBrush)) && gradBrush)
            {
                m_dcTarget->FillRectangle(D2D1::RectF(0.0f, 0.0f, wF, hF), gradBrush.Get());
            }
        }

        // 2. 紧贴物理边界的 2pt 核心 Jade 亮轨 (#1A9E6F @ 95%)
        D2D1_RECT_F coreRect{};
        switch (visual.seamEdge)
        {
        case PeerLayout::AdjacencyEdge::Right:
            coreRect = D2D1::RectF(wF - corePx, 0.0f, wF, hF);
            break;
        case PeerLayout::AdjacencyEdge::Left:
            coreRect = D2D1::RectF(0.0f, 0.0f, corePx, hF);
            break;
        case PeerLayout::AdjacencyEdge::Bottom:
            coreRect = D2D1::RectF(0.0f, hF - corePx, wF, hF);
            break;
        case PeerLayout::AdjacencyEdge::Top:
            coreRect = D2D1::RectF(0.0f, 0.0f, wF, corePx);
            break;
        }
        ComPtr<ID2D1SolidColorBrush> coreBrush;
        if (SUCCEEDED(m_dcTarget->CreateSolidColorBrush(ColorJade(0.95f), &coreBrush)))
        {
            m_dcTarget->FillRectangle(coreRect, coreBrush.Get());
        }

        HRESULT hr = m_dcTarget->EndDraw();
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

    void CursorPortalOverlay::UpdateVisual(PortalVisualState const& visual, int cursorX, int cursorY)
    {
        m_visual = visual;
        if (visual.mode == PortalVisualMode::Hidden)
        {
            HideImmediately();
            return;
        }

        double scale = static_cast<double>(QueryDpiAtPoint(cursorX, cursorY)) / 96.0;
        bool needRerenderHalo = (m_renderedHaloMode != visual.mode)
            || (std::fabs(m_renderedHaloScale - scale) > 0.05)
            || !m_halo.dib;

        if (needRerenderHalo)
        {
            RenderHaloBitmap(visual.mode, scale);
        }

        int hx = 0, hy = 0;
        ComputeHaloOrigin(cursorX, cursorY, hx, hy);
        m_lastHaloX = hx;
        m_lastHaloY = hy;
        PresentSurface(m_halo, hx, hy, 255);

        if (visual.mode == PortalVisualMode::ArmedJade && visual.showEdgeSeam)
        {
            int sx = 0, sy = 0, sw = 0, sh = 0;
            double seamScale = static_cast<double>(QueryDpiAtPoint(
                static_cast<int>(visual.displayBoundsX + visual.displayBoundsW * 0.5),
                static_cast<int>(visual.displayBoundsY + visual.displayBoundsH * 0.5))) / 96.0;
            if (RenderSeamBitmap(visual, seamScale, sx, sy, sw, sh))
            {
                PresentSurface(m_seam, sx, sy, 255);
            }
        }
        else
        {
            HideSurface(m_seam);
        }
    }

    void CursorPortalOverlay::MoveHaloToCursor(int cursorX, int cursorY)
    {
        if (!m_halo.visible || !m_halo.hwnd || m_visual.mode == PortalVisualMode::Hidden)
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
        HideSurface(m_halo);
        HideSurface(m_seam);
    }
} // namespace SoftKvm

#else

namespace SoftKvm
{
    CursorPortalOverlay::CursorPortalOverlay() = default;
    CursorPortalOverlay::~CursorPortalOverlay() = default;
    void CursorPortalOverlay::UpdateVisual(PortalVisualState const& visual, int, int) { m_visual = visual; }
    void CursorPortalOverlay::MoveHaloToCursor(int, int) {}
    void CursorPortalOverlay::HideImmediately() { m_visual = PortalVisualState{}; }
    bool CursorPortalOverlay::IsVisible() const noexcept { return m_visual.mode != PortalVisualMode::Hidden; }
} // namespace SoftKvm

#endif
