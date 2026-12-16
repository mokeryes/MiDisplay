#include "TransferCapsuleHud.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

#ifdef _WIN32

#include <windowsx.h>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using Microsoft::WRL::ComPtr;

namespace TransferHud
{
    namespace
    {
        constexpr wchar_t kCapsuleWindowClass[] = L"MiDisplayTransferCapsuleHud";
        constexpr float kShadowInsetDip = 16.0f;
        constexpr float kBodyWidthDip = 296.0f;
        constexpr float kFallbackBodyWidthDip = 352.0f;
        constexpr float kBodyHeightDip = 64.0f;
        constexpr float kBodyRadiusDip = 20.0f;
        constexpr float kMarginFromWorkEdgeDip = 16.0f;

        bool SystemUsesDarkTheme() noexcept
        {
            DWORD light = 1;
            DWORD sz = sizeof(light);
            if (RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &light,
                    &sz) != ERROR_SUCCESS)
            {
                return false;
            }
            return light == 0;
        }

        D2D1_COLOR_F RgbaF(uint8_t r, uint8_t g, uint8_t b, float a) noexcept
        {
            return D2D1::ColorF(
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                std::clamp(a, 0.0f, 1.0f));
        }

        UINT QueryMonitorDpi(HMONITOR monitor, HWND fallbackHwnd) noexcept
        {
            if (monitor)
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
                    if (SUCCEEDED(s_fn(monitor, 0, &dx, &dy)) && dx > 0) return dx;
                }
            }
            if (fallbackHwnd)
            {
                UINT wd = GetDpiForWindow(fallbackHwnd);
                if (wd > 0) return wd;
            }
            return 96U;
        }

        ComPtr<IDWriteTextFormat> CreateFormat(
            IDWriteFactory* dw,
            wchar_t const* family,
            float sizeDip,
            DWRITE_FONT_WEIGHT weight,
            DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING)
        {
            ComPtr<IDWriteTextFormat> fmt;
            if (!dw) return fmt;
            if (FAILED(dw->CreateTextFormat(
                    family,
                    nullptr,
                    weight,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    sizeDip,
                    L"zh-CN",
                    &fmt)) || !fmt)
            {
                return nullptr;
            }
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt->SetTextAlignment(align);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(fmt.Get(), &ellipsis)) && ellipsis)
            {
                DWRITE_TRIMMING trim{};
                trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                fmt->SetTrimming(&trim, ellipsis.Get());
            }
            return fmt;
        }

        ComPtr<IDWriteTextLayout> CreateTabularLayout(
            IDWriteFactory* dw,
            IDWriteTextFormat* fmt,
            std::wstring const& text,
            float maxW,
            float maxH,
            bool tabular)
        {
            ComPtr<IDWriteTextLayout> layout;
            if (!dw || !fmt) return layout;
            if (FAILED(dw->CreateTextLayout(
                    text.c_str(),
                    static_cast<UINT32>(text.size()),
                    fmt,
                    (std::max)(1.0f, maxW),
                    (std::max)(1.0f, maxH),
                    &layout)) || !layout)
            {
                return nullptr;
            }
            if (tabular && !text.empty())
            {
                ComPtr<IDWriteTypography> typo;
                if (SUCCEEDED(dw->CreateTypography(&typo)) && typo)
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
    } // namespace

    std::wstring FormatByteSizeW(uint64_t bytes)
    {
        wchar_t buf[64]{};
        if (bytes < 1024ULL)
        {
            std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(bytes));
        }
        else if (bytes < 1024ULL * 1024ULL)
        {
            std::swprintf(buf, std::size(buf), L"%.1f KB", static_cast<double>(bytes) / 1024.0);
        }
        else if (bytes < 1024ULL * 1024ULL * 1024ULL)
        {
            std::swprintf(buf, std::size(buf), L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        }
        else
        {
            std::swprintf(buf, std::size(buf), L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        }
        return buf;
    }

    std::wstring FormatSpeedW(double bytesPerSec)
    {
        if (bytesPerSec <= 1.0) return L"";
        wchar_t buf[64]{};
        if (bytesPerSec < 1024.0 * 1024.0)
        {
            std::swprintf(buf, std::size(buf), L"%.0f KB/s", bytesPerSec / 1024.0);
        }
        else if (bytesPerSec < 1024.0 * 1024.0 * 1024.0)
        {
            std::swprintf(buf, std::size(buf), L"%.1f MB/s", bytesPerSec / (1024.0 * 1024.0));
        }
        else
        {
            std::swprintf(buf, std::size(buf), L"%.2f GB/s", bytesPerSec / (1024.0 * 1024.0 * 1024.0));
        }
        return buf;
    }

    std::wstring FormatEtaW(int etaSeconds)
    {
        if (etaSeconds < 0) return L"";
        if (etaSeconds < 60)
        {
            return L"剩余 " + std::to_wstring(etaSeconds) + L"s";
        }
        int mins = etaSeconds / 60;
        int secs = etaSeconds % 60;
        return L"剩余 " + std::to_wstring(mins) + L"m" + std::to_wstring(secs) + L"s";
    }

    TransferCapsuleHud::TransferCapsuleHud() = default;

    TransferCapsuleHud::~TransferCapsuleHud()
    {
        if (m_hwnd)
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

    bool TransferCapsuleHud::IsVisible() const
    {
        return m_visible && m_hwnd != nullptr && IsWindowVisible(m_hwnd) != FALSE;
    }

    void TransferCapsuleHud::HideImmediately()
    {
        m_visible = false;
        m_hoverCancel = false;
        m_hoverOpenBtn = false;
        m_hoverBody = false;
        if (m_hwnd && IsWindowVisible(m_hwnd) != FALSE)
        {
            ShowWindow(m_hwnd, SW_HIDE);
        }
    }

    void TransferCapsuleHud::Update(CapsuleModel const& model)
    {
        m_model = model;
        if (!model.visible || model.phase == Phase::Idle || model.phase == Phase::Cancelled)
        {
            HideImmediately();
            return;
        }
        if (!EnsureWindow() || !EnsureGraphicsResources())
        {
            return;
        }
        RenderAndPresent();
    }

    bool TransferCapsuleHud::EnsureWindow()
    {
        if (m_hwnd && IsWindow(m_hwnd) != FALSE) return true;

        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(inst, kCapsuleWindowClass, &existing) == FALSE)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &TransferCapsuleHud::WindowProc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kCapsuleWindowClass;
            if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            {
                return false;
            }
        }

        // 无 WS_EX_TRANSPARENT 以支持点击 × 取消（运行中）或关闭（终态）/ 打开文件夹；MA_NOACTIVATE 保证永不抢焦点
        DWORD exStyle = WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        m_hwnd = CreateWindowExW(
            exStyle,
            kCapsuleWindowClass,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr,
            nullptr,
            inst,
            this);
        return m_hwnd != nullptr;
    }

    bool TransferCapsuleHud::EnsureGraphicsResources()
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
            if (FAILED(DWriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()))) || !m_dwriteFactory)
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
            if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, &m_dcTarget)) || !m_dcTarget)
            {
                return false;
            }
            m_dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            m_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        return true;
    }

    bool TransferCapsuleHud::EnsureBitmapBuffer(int pixelWidth, int pixelHeight)
    {
        if (m_memDc && m_dib && m_bmpWidth == pixelWidth && m_bmpHeight == pixelHeight)
        {
            return true;
        }
        ReleaseBitmapBuffer();

        HDC screenDc = GetDC(nullptr);
        m_memDc = CreateCompatibleDC(screenDc);
        ReleaseDC(nullptr, screenDc);
        if (!m_memDc) return false;

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = pixelWidth;
        bi.bmiHeader.biHeight = -pixelHeight; // Top-down 32bpp DIB
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        m_dib = CreateDIBSection(m_memDc, &bi, DIB_RGB_COLORS, &m_dibBits, nullptr, 0);
        if (!m_dib || !m_dibBits)
        {
            ReleaseBitmapBuffer();
            return false;
        }
        m_oldBmp = SelectObject(m_memDc, m_dib);
        m_bmpWidth = pixelWidth;
        m_bmpHeight = pixelHeight;
        return true;
    }

    void TransferCapsuleHud::ReleaseBitmapBuffer()
    {
        if (m_memDc && m_oldBmp)
        {
            SelectObject(m_memDc, m_oldBmp);
            m_oldBmp = nullptr;
        }
        if (m_dib)
        {
            DeleteObject(m_dib);
            m_dib = nullptr;
        }
        if (m_memDc)
        {
            DeleteDC(m_memDc);
            m_memDc = nullptr;
        }
        m_dibBits = nullptr;
        m_bmpWidth = 0;
        m_bmpHeight = 0;
    }

    bool TransferCapsuleHud::HitTestCancel(int clientX, int clientY) const noexcept
    {
        float dipX = static_cast<float>(clientX / (m_scale > 0.0 ? m_scale : 1.0));
        float dipY = static_cast<float>(clientY / (m_scale > 0.0 ? m_scale : 1.0));
        return dipX >= m_cancelRectDip.left && dipX <= m_cancelRectDip.right
            && dipY >= m_cancelRectDip.top && dipY <= m_cancelRectDip.bottom;
    }

    bool TransferCapsuleHud::HitTestOpenBtn(int clientX, int clientY) const noexcept
    {
        if (m_openBtnRectDip.right <= m_openBtnRectDip.left) return false;
        float dipX = static_cast<float>(clientX / (m_scale > 0.0 ? m_scale : 1.0));
        float dipY = static_cast<float>(clientY / (m_scale > 0.0 ? m_scale : 1.0));
        return dipX >= m_openBtnRectDip.left && dipX <= m_openBtnRectDip.right
            && dipY >= m_openBtnRectDip.top && dipY <= m_openBtnRectDip.bottom;
    }

    bool TransferCapsuleHud::HitTestBody(int clientX, int clientY) const noexcept
    {
        float dipX = static_cast<float>(clientX / (m_scale > 0.0 ? m_scale : 1.0));
        float dipY = static_cast<float>(clientY / (m_scale > 0.0 ? m_scale : 1.0));
        return dipX >= m_bodyRectDip.left && dipX <= m_bodyRectDip.right
            && dipY >= m_bodyRectDip.top && dipY <= m_bodyRectDip.bottom;
    }

    LRESULT CALLBACK TransferCapsuleHud::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            auto const* cs = reinterpret_cast<CREATESTRUCTW const*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* self = reinterpret_cast<TransferCapsuleHud*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, message, wParam, lParam);
        return self->HandleMessage(hwnd, message, wParam, lParam);
    }

    LRESULT TransferCapsuleHud::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST:
        {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);
            return HitTestBody(pt.x, pt.y) ? HTCLIENT : HTTRANSPARENT;
        }

        case WM_MOUSEMOVE:
        {
            int cx = GET_X_LPARAM(lParam);
            int cy = GET_Y_LPARAM(lParam);
            bool inCancel = HitTestCancel(cx, cy);
            bool inOpenBtn = HitTestOpenBtn(cx, cy);
            bool inBody = HitTestBody(cx, cy);
            if (!m_trackingMouse)
            {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                m_trackingMouse = true;
            }
            if (inCancel != m_hoverCancel || inOpenBtn != m_hoverOpenBtn || inBody != m_hoverBody)
            {
                m_hoverCancel = inCancel;
                m_hoverOpenBtn = inOpenBtn;
                m_hoverBody = inBody;
                if (m_visible) RenderAndPresent();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            m_trackingMouse = false;
            if (m_hoverCancel || m_hoverOpenBtn || m_hoverBody)
            {
                m_hoverCancel = false;
                m_hoverOpenBtn = false;
                m_hoverBody = false;
                if (m_visible) RenderAndPresent();
            }
            return 0;

        case WM_LBUTTONUP:
        {
            int cx = GET_X_LPARAM(lParam);
            int cy = GET_Y_LPARAM(lParam);
            if (HitTestCancel(cx, cy))
            {
                if (m_model.phase == Phase::Running)
                {
                    if (OnCancel) OnCancel();
                }
                else
                {
                    if (OnDismiss) OnDismiss();
                    HideImmediately();
                }
                return 0;
            }
            if (HitTestOpenBtn(cx, cy))
            {
                if (OnOpenFolder) OnOpenFolder(m_model.firstPath, m_model.destDir);
                if (OnDismiss) OnDismiss();
                HideImmediately();
                return 0;
            }
            if (HitTestBody(cx, cy))
            {
                if (m_model.phase == Phase::Running)
                {
                    return 0;
                }
                if (m_model.phase == Phase::Completed && m_model.direction == Direction::Receiving)
                {
                    if (OnOpenFolder) OnOpenFolder(m_model.firstPath, m_model.destDir);
                    if (OnDismiss) OnDismiss();
                    HideImmediately();
                }
                else
                {
                    if (OnDismiss) OnDismiss();
                    HideImmediately();
                }
                return 0;
            }
            return 0;
        }

        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
        }
    }

    bool TransferCapsuleHud::UpdateLayeredAlpha(uint8_t alpha)
    {
        if (!m_hwnd || !m_memDc) return false;
        POINT srcPt{ 0, 0 };
        SIZE wndSz{ m_bmpWidth, m_bmpHeight };
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = alpha;
        blend.AlphaFormat = AC_SRC_ALPHA;
        return UpdateLayeredWindow(
            m_hwnd,
            nullptr,
            &m_windowPos,
            &wndSz,
            m_memDc,
            &srcPt,
            0,
            &blend,
            ULW_ALPHA) != FALSE;
    }

    void TransferCapsuleHud::RenderAndPresent()
    {
        // 定位到主显示器右下角任务栏工作区上方
        POINT origin{ 0, 0 };
        HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        MONITORINFO mi{ sizeof(mi) };
        if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
        {
            work = mi.rcWork;
        }

        UINT dpi = QueryMonitorDpi(mon, m_hwnd);
        m_scale = static_cast<double>(dpi > 0 ? dpi : 96U) / 96.0;

        bool const isFallbackNotice = IsFallbackDefaultNoticeModel(m_model);
        float const bodyWidthDip = isFallbackNotice ? kFallbackBodyWidthDip : kBodyWidthDip;
        float totalW = bodyWidthDip + kShadowInsetDip * 2.0f;
        float totalH = kBodyHeightDip + kShadowInsetDip * 2.0f;
        int pixelW = (std::max)(1, static_cast<int>(std::lround(totalW * m_scale)));
        int pixelH = (std::max)(1, static_cast<int>(std::lround(totalH * m_scale)));
        if (!EnsureBitmapBuffer(pixelW, pixelH)) return;

        int insetPx = static_cast<int>(std::lround(kShadowInsetDip * m_scale));
        int marginPx = static_cast<int>(std::lround(kMarginFromWorkEdgeDip * m_scale));
        int bodyPxW = static_cast<int>(std::lround(bodyWidthDip * m_scale));
        int bodyPxH = static_cast<int>(std::lround(kBodyHeightDip * m_scale));

        int bodyLeft = work.right - bodyPxW - marginPx;
        int bodyTop = work.bottom - bodyPxH - marginPx;
        m_windowPos = POINT{ bodyLeft - insetPx, bodyTop - insetPx };

        m_bodyRectDip = D2D1::RectF(
            kShadowInsetDip,
            kShadowInsetDip,
            kShadowInsetDip + bodyWidthDip,
            kShadowInsetDip + kBodyHeightDip);
        m_cancelRectDip = D2D1::RectF(
            m_bodyRectDip.right - 34.0f,
            m_bodyRectDip.top + 8.0f,
            m_bodyRectDip.right - 10.0f,
            m_bodyRectDip.top + 32.0f);
        if (isFallbackNotice)
        {
            m_openBtnRectDip = D2D1::RectF(
                m_cancelRectDip.left - 62.0f,
                m_bodyRectDip.top + 14.0f,
                m_cancelRectDip.left - 6.0f,
                m_bodyRectDip.top + 38.0f);
        }
        else
        {
            m_openBtnRectDip = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        }

        std::memset(m_dibBits, 0, static_cast<size_t>(pixelW) * static_cast<size_t>(pixelH) * 4u);
        RECT bindRect{ 0, 0, pixelW, pixelH };
        if (FAILED(m_dcTarget->BindDC(m_memDc, &bindRect))) return;

        float fDpi = static_cast<float>(dpi > 0 ? dpi : 96U);
        m_dcTarget->SetDpi(fDpi, fDpi);
        m_dcTarget->BeginDraw();
        m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        DrawScene(m_dcTarget.Get(), totalW, totalH);

        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_memDc, &bindRect)))
            {
                m_dcTarget->SetDpi(fDpi, fDpi);
                m_dcTarget->BeginDraw();
                m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                DrawScene(m_dcTarget.Get(), totalW, totalH);
                m_dcTarget->EndDraw();
            }
        }

        UpdateLayeredAlpha(255);
        SetWindowPos(
            m_hwnd,
            HWND_TOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_visible = true;
    }

    void TransferCapsuleHud::DrawScene(ID2D1RenderTarget* rt, float totalW, float totalH)
    {
        if (!rt || !m_d2dFactory || !m_dwriteFactory) return;

        bool const dark = SystemUsesDarkTheme();
        bool const isFallbackNotice = IsFallbackDefaultNoticeModel(m_model);

        // DESIGN.md 严格单色 Liquid Glass 令牌（禁止 #0071E3 / #007AFF 蓝与 Emoji）
        D2D1_COLOR_F const ink = dark ? RgbaF(0xF4, 0xF4, 0xF7, 1.0f) : RgbaF(0x11, 0x11, 0x14, 1.0f);
        D2D1_COLOR_F const titanium = dark ? RgbaF(0x9C, 0x9C, 0xA5, 1.0f) : RgbaF(0x63, 0x63, 0x6A, 1.0f);
        D2D1_COLOR_F const jade = dark ? RgbaF(0x2C, 0xC2, 0x8B, 1.0f) : RgbaF(0x1A, 0x9E, 0x6F, 1.0f);
        D2D1_COLOR_F const ember = dark ? RgbaF(0xF2, 0x65, 0x38, 1.0f) : RgbaF(0xD9, 0x48, 0x0F, 1.0f);
        D2D1_COLOR_F const amber = dark ? RgbaF(0xF5, 0x9E, 0x0B, 1.0f) : RgbaF(0xC2, 0x6A, 0x08, 1.0f);
        D2D1_COLOR_F const trackBg = dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.12f) : RgbaF(0x11, 0x11, 0x14, 0.09f);

        D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(m_bodyRectDip, kBodyRadiusDip, kBodyRadiusDip);

        // 1. 胶囊外部柔和光学阴影（仅在外部绘制，保持玻璃体清透）
        ComPtr<ID2D1RoundedRectangleGeometry> bodyGeom;
        if (SUCCEEDED(m_d2dFactory->CreateRoundedRectangleGeometry(shape, &bodyGeom)) && bodyGeom)
        {
            ComPtr<ID2D1RectangleGeometry> canvasGeom;
            ComPtr<ID2D1PathGeometry> extMask;
            if (SUCCEEDED(m_d2dFactory->CreateRectangleGeometry(D2D1::RectF(0, 0, totalW, totalH), &canvasGeom))
                && SUCCEEDED(m_d2dFactory->CreatePathGeometry(&extMask)))
            {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(extMask->Open(&sink)))
                {
                    canvasGeom->CombineWithGeometry(bodyGeom.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
                    sink->Close();

                    ComPtr<ID2D1Layer> layer;
                    if (SUCCEEDED(rt->CreateLayer(nullptr, &layer)))
                    {
                        D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(D2D1::InfiniteRect(), extMask.Get());
                        rt->PushLayer(lp, layer.Get());
                        struct ShadowPass { float expand; float offsetY; float alpha; };
                        ShadowPass passes[] = {
                            { 8.0f, 6.0f, dark ? 0.14f : 0.04f },
                            { 4.5f, 3.5f, dark ? 0.20f : 0.06f },
                            { 2.0f, 1.5f, dark ? 0.24f : 0.08f },
                        };
                        for (auto const& sp : passes)
                        {
                            D2D1_RECT_F sr = D2D1::RectF(
                                m_bodyRectDip.left - sp.expand,
                                m_bodyRectDip.top - sp.expand + sp.offsetY,
                                m_bodyRectDip.right + sp.expand,
                                m_bodyRectDip.bottom + sp.expand + sp.offsetY);
                            ComPtr<ID2D1SolidColorBrush> sb;
                            rt->CreateSolidColorBrush(RgbaF(0x00, 0x00, 0x00, sp.alpha), &sb);
                            if (sb) rt->FillRoundedRectangle(D2D1::RoundedRect(sr, kBodyRadiusDip + sp.expand * 0.5f, kBodyRadiusDip + sp.expand * 0.5f), sb.Get());
                        }
                        rt->PopLayer();
                    }
                }
            }
        }

        // 2. Liquid Glass 主体基底与顶部受光 Rim Light
        {
            D2D1_GRADIENT_STOP stops[2]{};
            stops[0].position = 0.0f;
            stops[0].color = dark ? RgbaF(0x23, 0x25, 0x2C, 0.90f) : RgbaF(0xF7, 0xF8, 0xFA, 0.92f);
            stops[1].position = 1.0f;
            stops[1].color = dark ? RgbaF(0x1A, 0x1C, 0x22, 0.92f) : RgbaF(0xF3, 0xF4, 0xF6, 0.94f);
            ComPtr<ID2D1GradientStopCollection> coll;
            ComPtr<ID2D1LinearGradientBrush> fillBrush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &coll))
                && SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(m_bodyRectDip.left, m_bodyRectDip.top),
                        D2D1::Point2F(m_bodyRectDip.left, m_bodyRectDip.bottom)),
                    coll.Get(),
                    &fillBrush)))
            {
                rt->FillRoundedRectangle(shape, fillBrush.Get());
            }

            // 外缘发丝线 + 内侧顶部高光描边
            ComPtr<ID2D1SolidColorBrush> outerStroke;
            rt->CreateSolidColorBrush(dark ? RgbaF(0x00, 0x00, 0x00, 0.45f) : RgbaF(0x11, 0x11, 0x14, 0.08f), &outerStroke);
            if (outerStroke) rt->DrawRoundedRectangle(shape, outerStroke.Get(), 0.75f);

            D2D1_RECT_F innerRim = D2D1::RectF(
                m_bodyRectDip.left + 0.75f, m_bodyRectDip.top + 0.75f,
                m_bodyRectDip.right - 0.75f, m_bodyRectDip.bottom - 0.75f);
            D2D1_GRADIENT_STOP rimStops[2]{};
            rimStops[0].position = 0.0f;
            rimStops[0].color = dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.22f) : RgbaF(0xFF, 0xFF, 0xFF, 0.92f);
            rimStops[1].position = 1.0f;
            rimStops[1].color = dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.04f) : RgbaF(0xFF, 0xFF, 0xFF, 0.25f);
            ComPtr<ID2D1GradientStopCollection> rimColl;
            ComPtr<ID2D1LinearGradientBrush> rimBrush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(rimStops, 2, &rimColl))
                && SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(innerRim.left, innerRim.top),
                        D2D1::Point2F(innerRim.left, innerRim.bottom)),
                    rimColl.Get(),
                    &rimBrush)))
            {
                rt->DrawRoundedRectangle(D2D1::RoundedRect(innerRim, kBodyRadiusDip - 0.75f, kBodyRadiusDip - 0.75f), rimBrush.Get(), 1.0f);
            }
        }

        // 3. 左侧矢量图标（无 Emoji：发送向上箭头 / 接收向下箭头 / 完成勾 / 琥珀色回退文件夹 / 失败叹号）
        float iconCx = m_bodyRectDip.left + 22.0f;
        float iconCy = m_bodyRectDip.top + 25.0f;
        D2D1_COLOR_F accentColor = ink;
        if (isFallbackNotice) accentColor = amber;
        else if (m_model.phase == Phase::Completed) accentColor = jade;
        else if (m_model.phase == Phase::Failed) accentColor = ember;

        {
            ComPtr<ID2D1SolidColorBrush> wellBrush;
            D2D1_COLOR_F wellColor = isFallbackNotice
                ? RgbaF(0xD9, 0x77, 0x06, dark ? 0.24f : 0.14f)
                : ((m_model.phase == Phase::Completed)
                    ? RgbaF(0x1A, 0x9E, 0x6F, dark ? 0.22f : 0.12f)
                    : (m_model.phase == Phase::Failed
                        ? RgbaF(0xD9, 0x48, 0x0F, dark ? 0.22f : 0.12f)
                        : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.09f) : RgbaF(0x11, 0x11, 0x14, 0.06f))));
            rt->CreateSolidColorBrush(wellColor, &wellBrush);
            if (wellBrush) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconCx, iconCy), 11.0f, 11.0f), wellBrush.Get());

            ComPtr<ID2D1SolidColorBrush> glyphBrush;
            rt->CreateSolidColorBrush(accentColor, &glyphBrush);
            if (glyphBrush)
            {
                if (isFallbackNotice)
                {
                    // 琥珀色文件夹定位矢量轮廓
                    ComPtr<ID2D1PathGeometry> folderGeom;
                    if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&folderGeom)) && folderGeom)
                    {
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(folderGeom->Open(&sink)) && sink)
                        {
                            sink->BeginFigure(D2D1::Point2F(iconCx - 5.2f, iconCy - 4.0f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(iconCx - 1.4f, iconCy - 4.0f));
                            sink->AddLine(D2D1::Point2F(iconCx - 0.1f, iconCy - 2.4f));
                            sink->AddLine(D2D1::Point2F(iconCx + 5.2f, iconCy - 2.4f));
                            sink->AddLine(D2D1::Point2F(iconCx + 5.2f, iconCy + 4.2f));
                            sink->AddLine(D2D1::Point2F(iconCx - 5.2f, iconCy + 4.2f));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            rt->DrawGeometry(folderGeom.Get(), glyphBrush.Get(), 1.45f);
                        }
                    }
                }
                else if (m_model.phase == Phase::Completed)
                {
                    rt->DrawLine(D2D1::Point2F(iconCx - 4.0f, iconCy + 0.5f), D2D1::Point2F(iconCx - 1.0f, iconCy + 3.5f), glyphBrush.Get(), 1.7f);
                    rt->DrawLine(D2D1::Point2F(iconCx - 1.0f, iconCy + 3.5f), D2D1::Point2F(iconCx + 4.5f, iconCy - 3.0f), glyphBrush.Get(), 1.7f);
                }
                else if (m_model.phase == Phase::Failed)
                {
                    rt->DrawLine(D2D1::Point2F(iconCx, iconCy - 4.5f), D2D1::Point2F(iconCx, iconCy + 1.0f), glyphBrush.Get(), 1.8f);
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconCx, iconCy + 4.0f), 1.1f, 1.1f), glyphBrush.Get());
                }
                else if (m_model.direction == Direction::Sending)
                {
                    rt->DrawLine(D2D1::Point2F(iconCx, iconCy + 4.5f), D2D1::Point2F(iconCx, iconCy - 4.5f), glyphBrush.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(iconCx - 3.5f, iconCy - 1.0f), D2D1::Point2F(iconCx, iconCy - 4.5f), glyphBrush.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(iconCx + 3.5f, iconCy - 1.0f), D2D1::Point2F(iconCx, iconCy - 4.5f), glyphBrush.Get(), 1.6f);
                }
                else
                {
                    rt->DrawLine(D2D1::Point2F(iconCx, iconCy - 4.5f), D2D1::Point2F(iconCx, iconCy + 4.5f), glyphBrush.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(iconCx - 3.5f, iconCy + 1.0f), D2D1::Point2F(iconCx, iconCy + 4.5f), glyphBrush.Get(), 1.6f);
                    rt->DrawLine(D2D1::Point2F(iconCx + 3.5f, iconCy + 1.0f), D2D1::Point2F(iconCx, iconCy + 4.5f), glyphBrush.Get(), 1.6f);
                }
            }
        }

        // 4. 文本排布（回退默认目录：amber 标题 + 路径摘要 + 一键打开定位按钮；常规态：文件名 + 百分比 + 速度/ETA）
        float textLeft = m_bodyRectDip.left + 40.0f;
        float percentRight = isFallbackNotice ? (m_openBtnRectDip.left - 8.0f) : (m_cancelRectDip.left - 6.0f);
        float percentW = isFallbackNotice ? 0.0f : 46.0f;
        float titleW = (std::max)(40.0f, percentRight - percentW - textLeft - 4.0f);

        std::wstring titleText;
        std::wstring pctText;
        std::wstring subText;
        if (isFallbackNotice)
        {
            titleText = L"未识别落点目录，已存至默认目录";
            subText = FormatFallbackPathSummaryW(m_model.destDir, 30);
            if (m_model.bytesDone > 0)
            {
                subText += L" · " + FormatByteSizeW(m_model.bytesDone);
            }
        }
        else
        {
            titleText = m_model.headline.empty()
                ? (m_model.direction == Direction::Sending ? L"正在发送文件" : L"正在接收文件")
                : m_model.headline;
            if (m_model.totalFiles > 1)
            {
                titleText += L" (" + std::to_wstring(m_model.filesDone) + L"/" + std::to_wstring(m_model.totalFiles) + L")";
            }

            if (m_model.phase == Phase::Completed) pctText = L"完成";
            else if (m_model.phase == Phase::Failed) pctText = L"失败";
            else if (!m_model.manifestFinal) pctText = L"…";
            else pctText = std::to_wstring(std::clamp(m_model.percent, 0, 100)) + L"%";

            if (m_model.phase == Phase::Failed)
            {
                subText = m_model.errorMessage.empty() ? L"传输失败" : m_model.errorMessage;
            }
            else if (m_model.phase == Phase::Completed)
            {
                subText = (m_model.direction == Direction::Receiving)
                    ? (FormatByteSizeW(m_model.bytesDone) + L" · 点击打开所在文件夹")
                    : (FormatByteSizeW(m_model.bytesDone) + L" · 对端已接收");
            }
            else if (!m_model.manifestFinal)
            {
                subText = L"正在计算大小…";
                if (m_model.bytesDone > 0) subText += L" · " + FormatByteSizeW(m_model.bytesDone);
            }
            else
            {
                subText = FormatByteSizeW(m_model.bytesDone) + L" / " + FormatByteSizeW(m_model.totalBytes);
                auto spd = FormatSpeedW(m_model.ewmaBytesPerSec);
                if (!spd.empty()) subText += L" · " + spd;
                auto eta = FormatEtaW(m_model.etaSeconds);
                if (!eta.empty()) subText += L" · " + eta;
            }
        }

        auto titleFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", isFallbackNotice ? 12.0f : 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        auto pctFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        auto subFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_NORMAL);

        ComPtr<ID2D1SolidColorBrush> inkBrush, titBrush, pctBrush, subBrush;
        rt->CreateSolidColorBrush(ink, &inkBrush);
        rt->CreateSolidColorBrush(titanium, &titBrush);
        rt->CreateSolidColorBrush(
            isFallbackNotice ? amber : (m_model.phase == Phase::Completed ? jade : (m_model.phase == Phase::Failed ? ember : ink)),
            &pctBrush);
        rt->CreateSolidColorBrush(
            m_model.phase == Phase::Failed ? ember : (isFallbackNotice ? amber : titanium),
            &subBrush);

        if (auto tl = CreateTabularLayout(m_dwriteFactory.Get(), titleFmt.Get(), titleText, titleW, 18.0f, true))
        {
            rt->DrawTextLayout(D2D1::Point2F(textLeft, m_bodyRectDip.top + 10.0f), tl.Get(), inkBrush.Get());
        }
        if (!pctText.empty())
        {
            if (auto pl = CreateTabularLayout(m_dwriteFactory.Get(), pctFmt.Get(), pctText, percentW, 18.0f, true))
            {
                rt->DrawTextLayout(D2D1::Point2F(percentRight - percentW, m_bodyRectDip.top + 10.0f), pl.Get(), pctBrush.Get());
            }
        }
        float subMaxW = (isFallbackNotice ? m_openBtnRectDip.left : m_cancelRectDip.left) - textLeft - 6.0f;
        if (auto sl = CreateTabularLayout(m_dwriteFactory.Get(), subFmt.Get(), subText, (std::max)(40.0f, subMaxW), 16.0f, true))
        {
            rt->DrawTextLayout(D2D1::Point2F(textLeft, m_bodyRectDip.top + 29.0f), sl.Get(), subBrush.Get());
        }

        // 4b. 默认目录回退专用一键「打开定位」液态玻璃胶囊按钮
        if (isFallbackNotice && m_openBtnRectDip.right > m_openBtnRectDip.left)
        {
            D2D1_ROUNDED_RECT btnRr = D2D1::RoundedRect(m_openBtnRectDip, 12.0f, 12.0f);
            ComPtr<ID2D1SolidColorBrush> btnBgBrush;
            D2D1_COLOR_F btnBg = m_hoverOpenBtn
                ? RgbaF(0xD9, 0x77, 0x06, dark ? 0.34f : 0.22f)
                : RgbaF(0xD9, 0x77, 0x06, dark ? 0.22f : 0.13f);
            rt->CreateSolidColorBrush(btnBg, &btnBgBrush);
            if (btnBgBrush) rt->FillRoundedRectangle(btnRr, btnBgBrush.Get());

            ComPtr<ID2D1SolidColorBrush> btnStrokeBrush;
            rt->CreateSolidColorBrush(RgbaF(0xD9, 0x77, 0x06, dark ? 0.50f : 0.35f), &btnStrokeBrush);
            if (btnStrokeBrush) rt->DrawRoundedRectangle(btnRr, btnStrokeBrush.Get(), 0.75f);

            auto btnFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            if (auto bl = CreateTabularLayout(
                    m_dwriteFactory.Get(),
                    btnFmt.Get(),
                    L"打开定位",
                    m_openBtnRectDip.right - m_openBtnRectDip.left,
                    m_openBtnRectDip.bottom - m_openBtnRectDip.top,
                    false))
            {
                rt->DrawTextLayout(D2D1::Point2F(m_openBtnRectDip.left, m_openBtnRectDip.top), bl.Get(), pctBrush.Get());
            }
        }

        // 5. 右上角 × 按钮（运行中用于取消，完成/失败终态用于关闭）
        {
            float cx = (m_cancelRectDip.left + m_cancelRectDip.right) * 0.5f;
            float cy = (m_cancelRectDip.top + m_cancelRectDip.bottom) * 0.5f;
            if (m_hoverCancel)
            {
                ComPtr<ID2D1SolidColorBrush> hoverBg;
                rt->CreateSolidColorBrush(dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.14f) : RgbaF(0x11, 0x11, 0x14, 0.08f), &hoverBg);
                if (hoverBg) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.5f, 10.5f), hoverBg.Get());
            }
            ComPtr<ID2D1SolidColorBrush> xBrush;
            rt->CreateSolidColorBrush(m_hoverCancel ? ink : titanium, &xBrush);
            if (xBrush)
            {
                float r = 3.6f;
                rt->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), xBrush.Get(), 1.4f);
                rt->DrawLine(D2D1::Point2F(cx + r, cy - r), D2D1::Point2F(cx - r, cy + r), xBrush.Get(), 1.4f);
            }
        }

        // 6. 底部 4 DIP 圆角进度条（Jade #1A9E6F / Ember #D9480F）
        float barLeft = m_bodyRectDip.left + 16.0f;
        float barRight = m_bodyRectDip.right - 16.0f;
        float barTop = m_bodyRectDip.bottom - 11.0f;
        float barBottom = barTop + 4.0f;
        D2D1_RECT_F trackRect = D2D1::RectF(barLeft, barTop, barRight, barBottom);

        ComPtr<ID2D1SolidColorBrush> trackBrush;
        rt->CreateSolidColorBrush(trackBg, &trackBrush);
        if (trackBrush) rt->FillRoundedRectangle(D2D1::RoundedRect(trackRect, 2.0f, 2.0f), trackBrush.Get());

        float frac = 0.0f;
        if (m_model.phase == Phase::Completed || m_model.phase == Phase::Failed) frac = 1.0f;
        else if (!m_model.manifestFinal) frac = 0.28f;
        else frac = std::clamp(static_cast<float>(m_model.percent) / 100.0f, 0.02f, 1.0f);

        float fillW = (barRight - barLeft) * frac;
        D2D1_RECT_F fillRect = D2D1::RectF(barLeft, barTop, barLeft + (std::max)(4.0f, fillW), barBottom);
        ComPtr<ID2D1SolidColorBrush> fillBarBrush;
        rt->CreateSolidColorBrush(
            isFallbackNotice ? amber : (m_model.phase == Phase::Failed ? ember : jade),
            &fillBarBrush);
        if (fillBarBrush) rt->FillRoundedRectangle(D2D1::RoundedRect(fillRect, 2.0f, 2.0f), fillBarBrush.Get());
    }
} // namespace TransferHud

#else

namespace TransferHud
{
    std::wstring FormatByteSizeW(uint64_t) { return {}; }
    std::wstring FormatSpeedW(double) { return {}; }
    std::wstring FormatEtaW(int) { return {}; }
    TransferCapsuleHud::TransferCapsuleHud() = default;
    TransferCapsuleHud::~TransferCapsuleHud() = default;
    void TransferCapsuleHud::Update(CapsuleModel const&) {}
    void TransferCapsuleHud::HideImmediately() {}
    bool TransferCapsuleHud::IsVisible() const { return false; }
} // namespace TransferHud

#endif
