#include "TransferCapsuleHud.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <utility>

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

        D2D1_COLOR_F ArgbWithAlphaF(uint32_t argb, float a) noexcept
        {
            uint8_t const r = static_cast<uint8_t>((argb >> 16) & 0xFFu);
            uint8_t const g = static_cast<uint8_t>((argb >> 8) & 0xFFu);
            uint8_t const b = static_cast<uint8_t>(argb & 0xFFu);
            return RgbaF(r, g, b, a);
        }

        D2D1_RECT_F ToD2DRect(RectF const& r) noexcept
        {
            return D2D1::RectF(r.left, r.top, r.right, r.bottom);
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
        m_hover = {};
        m_pressedHit = {};
        m_layout = {};
        if (m_hwnd && IsWindowVisible(m_hwnd) != FALSE)
        {
            ShowWindow(m_hwnd, SW_HIDE);
        }
    }

    void TransferCapsuleHud::SetThemePalette(std::optional<ThemePalette> palette)
    {
        if (m_themePalette == palette) return;
        m_themePalette = std::move(palette);
        if (m_visible && m_hwnd && IsWindowVisible(m_hwnd) != FALSE)
        {
            RenderAndPresent();
        }
    }

    void TransferCapsuleHud::Update(CapsuleModel const& model)
    {
        if (!model.visible || !IsDisplayablePhase(model.phase))
        {
            UpdateStack({});
            return;
        }
        UpdateStack({ model });
    }

    void TransferCapsuleHud::Update(StackModel const& model)
    {
        UpdateStack(model.items);
    }

    void TransferCapsuleHud::UpdateStack(std::vector<CapsuleModel> const& items)
    {
        m_items = items;
        auto preview = ComputeStackLayout(m_items, 1.0);
        if (preview.visibleCount <= 0)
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

        // 无 WS_EX_TRANSPARENT 以支持暂停/继续/取消/打开目录/溢出栏交互；MA_NOACTIVATE 保证永不抢焦点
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

    bool TransferCapsuleHud::HitTestBody(int clientX, int clientY) const noexcept
    {
        float dipX = static_cast<float>(clientX / (m_scale > 0.0 ? m_scale : 1.0));
        float dipY = static_cast<float>(clientY / (m_scale > 0.0 ? m_scale : 1.0));
        return m_layout.bodyRect.Contains(dipX, dipY);
    }

    TransferCapsuleHud::HitResult TransferCapsuleHud::HitTestClient(int clientX, int clientY) const noexcept
    {
        float dipX = static_cast<float>(clientX / (m_scale > 0.0 ? m_scale : 1.0));
        float dipY = static_cast<float>(clientY / (m_scale > 0.0 ? m_scale : 1.0));
        if (!m_layout.bodyRect.Contains(dipX, dipY))
        {
            return {};
        }

        if (m_layout.overflowFooterRect.Contains(dipX, dipY))
        {
            return HitResult{ -1, HoverPart::OverflowFooter };
        }

        for (int i = 0; i < static_cast<int>(m_layout.rows.size()); ++i)
        {
            auto const& row = m_layout.rows[static_cast<size_t>(i)];
            if (!row.rowRect.Contains(dipX, dipY))
            {
                continue;
            }
            if (row.pauseResumeBtnRect.Contains(dipX, dipY))
            {
                return HitResult{ i, HoverPart::PauseResume };
            }
            if (row.cancelOrDismissBtnRect.Contains(dipX, dipY))
            {
                return HitResult{ i, HoverPart::CancelOrDismiss };
            }
            if (row.actionBtnRect.Contains(dipX, dipY))
            {
                return HitResult{ i, HoverPart::Action };
            }
            return HitResult{ i, HoverPart::RowBody };
        }
        return {};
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
            HitResult hit = HitTestClient(cx, cy);
            if (!m_trackingMouse)
            {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                m_trackingMouse = true;
            }
            if (hit != m_hover)
            {
                m_hover = hit;
                if (m_visible) RenderAndPresent();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            m_trackingMouse = false;
            if (m_hover.part != HoverPart::None)
            {
                m_hover = {};
                if (m_visible) RenderAndPresent();
            }
            return 0;

        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
            m_pressedHit = {};
            return 0;

        case WM_LBUTTONDOWN:
        {
            int cx = GET_X_LPARAM(lParam);
            int cy = GET_Y_LPARAM(lParam);
            HitResult hit = HitTestClient(cx, cy);
            m_pressedHit = {};
            if (hit.part == HoverPart::OverflowFooter)
            {
                m_pressedHit.part = hit.part;
            }
            else if (hit.part != HoverPart::None
                && hit.rowIndex >= 0
                && hit.rowIndex < static_cast<int>(m_layout.rows.size()))
            {
                auto const& row = m_layout.rows[static_cast<size_t>(hit.rowIndex)];
                m_pressedHit.part = hit.part;
                m_pressedHit.slotId = row.slotId;
                m_pressedHit.peerHostId = row.peerHostId;
                m_pressedHit.hostGeneration = row.hostGeneration;
            }
            return 0;
        }

        case WM_LBUTTONUP:
        {
            PressedHit const pressed = std::exchange(m_pressedHit, PressedHit{});
            if (pressed.part == HitPart::None)
            {
                return 0;
            }
            int cx = GET_X_LPARAM(lParam);
            int cy = GET_Y_LPARAM(lParam);
            HitResult hit = HitTestClient(cx, cy);
            if (hit.part == HoverPart::OverflowFooter)
            {
                if (pressed.part == HitPart::OverflowFooter && OnOpenMainWindow)
                {
                    OnOpenMainWindow();
                }
                return 0;
            }
            if (hit.rowIndex < 0 || hit.rowIndex >= static_cast<int>(m_layout.rows.size()))
            {
                return 0;
            }

            RowLayout const row = m_layout.rows[static_cast<size_t>(hit.rowIndex)];
            PressedHit const released{ hit.part, row.slotId, row.peerHostId, row.hostGeneration };
            if (released != pressed)
            {
                return 0;
            }

            ActionTarget const target{ row.slotId, row.peerHostId, row.hostGeneration };
            bool const isSingleRow = (m_layout.totalCount <= 1);

            auto firePause = [&] {
                if (OnPauseGuarded) OnPauseGuarded(target);
                else if (OnPause) OnPause(row.slotId);
            };
            auto fireResume = [&] {
                if (OnResumeGuarded) OnResumeGuarded(target);
                else if (OnResume) OnResume(row.slotId);
            };
            auto fireCancel = [&] {
                if (OnCancelGuarded) OnCancelGuarded(target);
                else if (OnCancel) OnCancel(row.slotId);
            };
            auto fireDismiss = [&] {
                if (OnDismissGuarded) OnDismissGuarded(target);
                else if (OnDismiss) OnDismiss(row.slotId);
            };
            auto fireOpenFolder = [&] {
                if (OnOpenFolderGuarded) OnOpenFolderGuarded(target, row.item.firstPath, row.item.destDir);
                else if (OnOpenFolder) OnOpenFolder(row.slotId, row.item.firstPath, row.item.destDir);
            };

            if (hit.part == HoverPart::PauseResume)
            {
                if (row.phase == Phase::Running && !IsPreparing(row.item) && !IsVerifying(row.item))
                {
                    firePause();
                }
                else if (row.phase == Phase::Paused)
                {
                    fireResume();
                }
                return 0;
            }
            if (hit.part == HoverPart::CancelOrDismiss)
            {
                if (row.phase == Phase::Running || row.phase == Phase::Paused)
                {
                    fireCancel();
                }
                else
                {
                    fireDismiss();
                    if (isSingleRow) HideImmediately();
                }
                return 0;
            }
            if (hit.part == HoverPart::Action)
            {
                if (row.phase == Phase::Completed && row.direction == Direction::Receiving)
                {
                    fireOpenFolder();
                    fireDismiss();
                    if (isSingleRow) HideImmediately();
                }
                return 0;
            }
            if (hit.part == HoverPart::RowBody)
            {
                if (row.phase == Phase::Running || row.phase == Phase::Paused)
                {
                    return 0;
                }
                if (row.phase == Phase::Completed && row.direction == Direction::Receiving)
                {
                    fireOpenFolder();
                    fireDismiss();
                    if (isSingleRow) HideImmediately();
                }
                else
                {
                    fireDismiss();
                    if (isSingleRow) HideImmediately();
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
        // 定位到主显示器右下角任务栏工作区上方，高度随行数动态贴合底边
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

        m_layout = ComputeStackLayout(m_items, m_scale);
        if (m_layout.visibleCount <= 0)
        {
            HideImmediately();
            return;
        }

        // 若行数缩减导致旧 hover 索引越界，自动复位
        if (m_hover.rowIndex >= m_layout.visibleCount)
        {
            m_hover = {};
        }

        int const pixelW = m_layout.pixelWidth;
        int const pixelH = m_layout.pixelHeight;
        if (!EnsureBitmapBuffer(pixelW, pixelH)) return;

        int insetPx = static_cast<int>(std::lround(kCapsuleShadowInsetDip * m_scale));
        int marginPx = static_cast<int>(std::lround(kCapsuleWorkEdgeMarginDip * m_scale));
        int bodyPxW = static_cast<int>(std::lround(static_cast<double>(m_layout.bodyWidthDip) * m_scale));
        int bodyPxH = static_cast<int>(std::lround(static_cast<double>(m_layout.bodyHeightDip) * m_scale));

        int bodyLeft = work.right - bodyPxW - marginPx;
        int bodyTop = work.bottom - bodyPxH - marginPx;
        m_windowPos = POINT{ bodyLeft - insetPx, bodyTop - insetPx };

        std::memset(m_dibBits, 0, static_cast<size_t>(pixelW) * static_cast<size_t>(pixelH) * 4u);
        RECT bindRect{ 0, 0, pixelW, pixelH };
        if (FAILED(m_dcTarget->BindDC(m_memDc, &bindRect))) return;

        float fDpi = static_cast<float>(dpi > 0 ? dpi : 96U);
        m_dcTarget->SetDpi(fDpi, fDpi);
        m_dcTarget->BeginDraw();
        m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        DrawScene(m_dcTarget.Get(), m_layout.windowWidthDip, m_layout.windowHeightDip);

        if (m_dcTarget->EndDraw() == D2DERR_RECREATE_TARGET)
        {
            m_dcTarget.Reset();
            if (EnsureGraphicsResources() && SUCCEEDED(m_dcTarget->BindDC(m_memDc, &bindRect)))
            {
                m_dcTarget->SetDpi(fDpi, fDpi);
                m_dcTarget->BeginDraw();
                m_dcTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                DrawScene(m_dcTarget.Get(), m_layout.windowWidthDip, m_layout.windowHeightDip);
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
        if (!rt || !m_d2dFactory || !m_dwriteFactory || m_layout.visibleCount <= 0) return;

        bool const hasCustomPalette = m_themePalette.has_value();
        bool const highContrast = hasCustomPalette && m_themePalette->highContrast;
        bool const opaque = hasCustomPalette && m_themePalette->opaque;
        bool const dark = hasCustomPalette ? m_themePalette->isDark : SystemUsesDarkTheme();

        // DESIGN.md 严格单色 Liquid Glass 令牌（熏黑/雾白，零 #0071E3 / #007AFF，零 Emoji）
        // File-07: When new UI injects a read-only ThemePalette, apply its colors without touching layout/focus invariants.
        D2D1_COLOR_F const ink = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->inkArgb, 1.0f)
            : (dark ? RgbaF(0xF4, 0xF4, 0xF7, 1.0f) : RgbaF(0x11, 0x11, 0x14, 1.0f));
        D2D1_COLOR_F const titanium = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->secondaryArgb, 1.0f)
            : (dark ? RgbaF(0x9C, 0x9C, 0xA5, 1.0f) : RgbaF(0x63, 0x63, 0x6A, 1.0f));
        D2D1_COLOR_F const jade = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->jadeArgb, 1.0f)
            : (dark ? RgbaF(0x2C, 0xC2, 0x8B, 1.0f) : RgbaF(0x1A, 0x9E, 0x6F, 1.0f));
        D2D1_COLOR_F const ember = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->emberArgb, 1.0f)
            : (dark ? RgbaF(0xF2, 0x65, 0x38, 1.0f) : RgbaF(0xD9, 0x48, 0x0F, 1.0f));
        D2D1_COLOR_F const amber = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->amberArgb, 1.0f)
            : (dark ? RgbaF(0xF5, 0x9E, 0x0B, 1.0f) : RgbaF(0xD9, 0x77, 0x06, 1.0f));
        D2D1_COLOR_F const trackBg = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->inkArgb, dark ? 0.12f : 0.09f)
            : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.12f) : RgbaF(0x11, 0x11, 0x14, 0.09f));
        D2D1_COLOR_F const hairlineColor = hasCustomPalette
            ? ArgbWithAlphaF(m_themePalette->hairlineArgb, dark ? 0.16f : 0.12f)
            : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.10f) : RgbaF(0x11, 0x11, 0x14, 0.08f));

        D2D1_RECT_F const bodyD2d = ToD2DRect(m_layout.bodyRect);
        D2D1_ROUNDED_RECT const shape = D2D1::RoundedRect(bodyD2d, kCapsuleRadiusDip, kCapsuleRadiusDip);

        // 1. 胶囊外部柔和光学阴影（仅在外部绘制，保持玻璃体清透）
        ComPtr<ID2D1RoundedRectangleGeometry> bodyGeom;
        if (!highContrast && SUCCEEDED(m_d2dFactory->CreateRoundedRectangleGeometry(shape, &bodyGeom)) && bodyGeom)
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
                                bodyD2d.left - sp.expand,
                                bodyD2d.top - sp.expand + sp.offsetY,
                                bodyD2d.right + sp.expand,
                                bodyD2d.bottom + sp.expand + sp.offsetY);
                            ComPtr<ID2D1SolidColorBrush> sb;
                            rt->CreateSolidColorBrush(RgbaF(0x00, 0x00, 0x00, sp.alpha), &sb);
                            if (sb)
                            {
                                rt->FillRoundedRectangle(
                                    D2D1::RoundedRect(sr, kCapsuleRadiusDip + sp.expand * 0.5f, kCapsuleRadiusDip + sp.expand * 0.5f),
                                    sb.Get());
                            }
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
            stops[0].color = hasCustomPalette
                ? ArgbWithAlphaF(m_themePalette->surfaceArgb, opaque ? 1.0f : dark ? 0.90f : 0.92f)
                : (dark ? RgbaF(0x23, 0x25, 0x2C, 0.90f) : RgbaF(0xF7, 0xF8, 0xFA, 0.92f));
            stops[1].position = 1.0f;
            stops[1].color = hasCustomPalette
                ? ArgbWithAlphaF(m_themePalette->surfaceArgb, opaque ? 1.0f : dark ? 0.94f : 0.95f)
                : (dark ? RgbaF(0x1A, 0x1C, 0x22, 0.92f) : RgbaF(0xF3, 0xF4, 0xF6, 0.94f));
            ComPtr<ID2D1GradientStopCollection> coll;
            ComPtr<ID2D1LinearGradientBrush> fillBrush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &coll))
                && SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(bodyD2d.left, bodyD2d.top),
                        D2D1::Point2F(bodyD2d.left, bodyD2d.bottom)),
                    coll.Get(),
                    &fillBrush)))
            {
                rt->FillRoundedRectangle(shape, fillBrush.Get());
            }

            ComPtr<ID2D1SolidColorBrush> outerStroke;
            rt->CreateSolidColorBrush(highContrast ? ink : hasCustomPalette ? hairlineColor
                : dark ? RgbaF(0x00, 0x00, 0x00, 0.45f) : RgbaF(0x11, 0x11, 0x14, 0.08f), &outerStroke);
            if (outerStroke) rt->DrawRoundedRectangle(shape, outerStroke.Get(), highContrast ? 1.5f : 0.75f);

            D2D1_RECT_F innerRim = D2D1::RectF(
                bodyD2d.left + 0.75f, bodyD2d.top + 0.75f,
                bodyD2d.right - 0.75f, bodyD2d.bottom - 0.75f);
            D2D1_GRADIENT_STOP rimStops[2]{};
            rimStops[0].position = 0.0f;
            rimStops[0].color = dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.22f) : RgbaF(0xFF, 0xFF, 0xFF, 0.92f);
            rimStops[1].position = 1.0f;
            rimStops[1].color = dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.04f) : RgbaF(0xFF, 0xFF, 0xFF, 0.25f);
            ComPtr<ID2D1GradientStopCollection> rimColl;
            ComPtr<ID2D1LinearGradientBrush> rimBrush;
            if (!opaque && SUCCEEDED(rt->CreateGradientStopCollection(rimStops, 2, &rimColl))
                && SUCCEEDED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(innerRim.left, innerRim.top),
                        D2D1::Point2F(innerRim.left, innerRim.bottom)),
                    rimColl.Get(),
                    &rimBrush)))
            {
                rt->DrawRoundedRectangle(
                    D2D1::RoundedRect(innerRim, kCapsuleRadiusDip - 0.75f, kCapsuleRadiusDip - 0.75f),
                    rimBrush.Get(),
                    1.0f);
            }
        }

        // 3. 逐行渲染 1~3 条传输槽位 + 行间 1px hairline 分割线
        float const hairlineWidthDip = static_cast<float>(1.0 / (m_scale > 0.0 ? m_scale : 1.0));
        ComPtr<ID2D1SolidColorBrush> hairlineBrush;
        rt->CreateSolidColorBrush(hairlineColor, &hairlineBrush);

        for (int i = 0; i < static_cast<int>(m_layout.rows.size()); ++i)
        {
            auto const& row = m_layout.rows[static_cast<size_t>(i)];
            if (i > 0 && hairlineBrush)
            {
                float const divY = row.rowRect.top;
                rt->DrawLine(
                    D2D1::Point2F(bodyD2d.left + 14.0f, divY),
                    D2D1::Point2F(bodyD2d.right - 14.0f, divY),
                    hairlineBrush.Get(),
                    hairlineWidthDip);
            }
            DrawRow(rt, i, row, dark, ink, titanium, jade, ember, amber, trackBg);
        }

        // 4. 溢出汇总栏（总条目 > 3 时追加 24 DIP，点击呼出主面板查看全部）
        if (m_layout.overflowCount > 0 && !m_layout.overflowFooterRect.Empty())
        {
            D2D1_RECT_F const footerD2d = ToD2DRect(m_layout.overflowFooterRect);
            if (hairlineBrush)
            {
                rt->DrawLine(
                    D2D1::Point2F(bodyD2d.left + 14.0f, footerD2d.top),
                    D2D1::Point2F(bodyD2d.right - 14.0f, footerD2d.top),
                    hairlineBrush.Get(),
                    hairlineWidthDip);
            }

            bool const hoverFooter = (m_hover.part == HoverPart::OverflowFooter);
            if (hoverFooter && bodyGeom)
            {
                ComPtr<ID2D1Layer> clipLayer;
                if (SUCCEEDED(rt->CreateLayer(nullptr, &clipLayer)))
                {
                    D2D1_LAYER_PARAMETERS lp = D2D1::LayerParameters(D2D1::InfiniteRect(), bodyGeom.Get());
                    rt->PushLayer(lp, clipLayer.Get());
                    ComPtr<ID2D1SolidColorBrush> hoverBrush;
                    rt->CreateSolidColorBrush(
                        dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.08f) : RgbaF(0x11, 0x11, 0x14, 0.05f),
                        &hoverBrush);
                    if (hoverBrush) rt->FillRectangle(footerD2d, hoverBrush.Get());
                    rt->PopLayer();
                }
            }

            bool hasRunning = false;
            bool hasPaused = false;
            for (auto const& item : m_items)
            {
                if (!item.visible || !IsDisplayablePhase(item.phase)) continue;
                if (item.phase == Phase::Running) hasRunning = true;
                else if (item.phase == Phase::Paused) hasPaused = true;
            }
            std::wstring footerText;
            if (hasRunning)
            {
                footerText = L"+" + std::to_wstring(m_layout.overflowCount) + L" 项进行中，点击查看全部";
            }
            else if (hasPaused)
            {
                footerText = L"+" + std::to_wstring(m_layout.overflowCount) + L" 项已暂停，点击查看全部";
            }
            else
            {
                footerText = L"+" + std::to_wstring(m_layout.overflowCount) + L" 项已结束，点击查看全部";
            }
            auto footerFmt = CreateFormat(
                m_dwriteFactory.Get(),
                L"Segoe UI Variable Text",
                11.0f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_CENTER);
            ComPtr<ID2D1SolidColorBrush> footerTextBrush;
            rt->CreateSolidColorBrush(hoverFooter ? ink : titanium, &footerTextBrush);
            if (footerTextBrush)
            {
                if (auto fl = CreateTabularLayout(
                        m_dwriteFactory.Get(),
                        footerFmt.Get(),
                        footerText,
                        footerD2d.right - footerD2d.left - 16.0f,
                        footerD2d.bottom - footerD2d.top,
                        true))
                {
                    rt->DrawTextLayout(D2D1::Point2F(footerD2d.left + 8.0f, footerD2d.top), fl.Get(), footerTextBrush.Get());
                }
            }
        }
    }

    void TransferCapsuleHud::DrawRow(
        ID2D1RenderTarget* rt,
        int rowIndex,
        RowLayout const& row,
        bool dark,
        D2D1_COLOR_F const& ink,
        D2D1_COLOR_F const& titanium,
        D2D1_COLOR_F const& jade,
        D2D1_COLOR_F const& ember,
        D2D1_COLOR_F const& amber,
        D2D1_COLOR_F const& trackBg)
    {
        auto const& item = row.item;
        bool const isFallbackNotice = row.isDropFallback;
        bool const isPaused = (row.phase == Phase::Paused);
        bool const isCompleted = (row.phase == Phase::Completed);
        bool const isFailed = (row.phase == Phase::Failed);
        bool const isVerifying = IsVerifying(item);

        bool const hoverPauseResume = (m_hover.rowIndex == rowIndex && m_hover.part == HoverPart::PauseResume);
        bool const hoverCancel = (m_hover.rowIndex == rowIndex && m_hover.part == HoverPart::CancelOrDismiss);
        bool const hoverAction = (m_hover.rowIndex == rowIndex && m_hover.part == HoverPart::Action);

        float const rowLeft = row.rowRect.left;
        float const rowTop = row.rowRect.top;
        float const rowRight = row.rowRect.right;
        float const rowBottom = row.rowRect.bottom;

        // WCAG AA 语义文字色（与 UiTheme.h / macOS DesignSystem.swift 字节级对齐）
        D2D1_COLOR_F const jadeText = m_themePalette ? ArgbWithAlphaF(m_themePalette->positiveTextArgb, 1.0f) : dark ? RgbaF(0x2C, 0xC2, 0x8B, 1.0f) : RgbaF(0x0E, 0x6F, 0x4E, 1.0f);
        D2D1_COLOR_F const emberText = m_themePalette ? ArgbWithAlphaF(m_themePalette->errorTextArgb, 1.0f) : dark ? RgbaF(0xFF, 0x7A, 0x52, 1.0f) : RgbaF(0xB3, 0x36, 0x06, 1.0f);
        D2D1_COLOR_F const amberText = m_themePalette ? ArgbWithAlphaF(m_themePalette->warningTextArgb, 1.0f) : dark ? RgbaF(0xFB, 0xBF, 0x24, 1.0f) : RgbaF(0x9A, 0x52, 0x00, 1.0f);

        // 1. 左侧矢量图标（无 Emoji：方向箭头 / 完成勾 / 琥珀文件夹 / 失败叹号；暂停态切换静默钛灰）
        float const iconCx = rowLeft + 22.0f;
        float const iconCy = rowTop + 24.0f;
        D2D1_COLOR_F accentColor = ink;
        if (isFallbackNotice) accentColor = amberText;
        else if (isCompleted) accentColor = jade;
        else if (isFailed) accentColor = ember;
        else if (isPaused) accentColor = titanium;

        {
            ComPtr<ID2D1SolidColorBrush> wellBrush;
            D2D1_COLOR_F wellColor = isFallbackNotice
                ? (dark ? RgbaF(0xF5, 0x9E, 0x0B, 0.18f) : RgbaF(0xD9, 0x77, 0x06, 0.12f))
                : (isCompleted
                    ? RgbaF(0x1A, 0x9E, 0x6F, dark ? 0.22f : 0.12f)
                    : (isFailed
                        ? RgbaF(0xD9, 0x48, 0x0F, dark ? 0.22f : 0.12f)
                        : (dark ? RgbaF(0xFF, 0xFF, 0xFF, isPaused ? 0.06f : 0.09f)
                                : RgbaF(0x11, 0x11, 0x14, isPaused ? 0.045f : 0.06f))));
            if (m_themePalette)
            {
                wellColor = accentColor;
                wellColor.a = m_themePalette->highContrast ? 0.0f : (dark ? 0.16f : 0.08f);
            }
            rt->CreateSolidColorBrush(wellColor, &wellBrush);
            if (wellBrush) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconCx, iconCy), 11.0f, 11.0f), wellBrush.Get());

            ComPtr<ID2D1SolidColorBrush> glyphBrush;
            rt->CreateSolidColorBrush(accentColor, &glyphBrush);
            if (glyphBrush)
            {
                if (isFallbackNotice)
                {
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
                else if (isCompleted)
                {
                    rt->DrawLine(D2D1::Point2F(iconCx - 4.0f, iconCy + 0.5f), D2D1::Point2F(iconCx - 1.0f, iconCy + 3.5f), glyphBrush.Get(), 1.7f);
                    rt->DrawLine(D2D1::Point2F(iconCx - 1.0f, iconCy + 3.5f), D2D1::Point2F(iconCx + 4.5f, iconCy - 3.0f), glyphBrush.Get(), 1.7f);
                }
                else if (isFailed)
                {
                    rt->DrawLine(D2D1::Point2F(iconCx, iconCy - 4.5f), D2D1::Point2F(iconCx, iconCy + 1.0f), glyphBrush.Get(), 1.8f);
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(iconCx, iconCy + 4.0f), 1.1f, 1.1f), glyphBrush.Get());
                }
                else if (row.direction == Direction::Sending)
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

        // 2. 文本排布（标题 + 百分比 + 副标题）
        float const textLeft = rowLeft + 42.0f;
        float rightControlLeft = row.cancelOrDismissBtnRect.left;
        if (!row.pauseResumeBtnRect.Empty()) rightControlLeft = row.pauseResumeBtnRect.left;
        else if (!row.actionBtnRect.Empty()) rightControlLeft = row.actionBtnRect.left;

        float const percentRight = rightControlLeft - 6.0f;
        float const percentW = isFallbackNotice ? 0.0f : 42.0f;
        float const titleW = (std::max)(40.0f, percentRight - percentW - textLeft - 4.0f);

        std::wstring titleText;
        std::wstring pctText;
        std::wstring subText;
        if (isFallbackNotice)
        {
            titleText = L"未识别落点目录，已存至默认目录";
            subText = FormatFallbackPathSummaryW(item.destDir, 30);
            if (item.bytesDone > 0)
            {
                subText += L" · " + FormatByteSizeW(item.bytesDone);
            }
        }
        else
        {
            titleText = item.headline.empty()
                ? (row.direction == Direction::Sending ? L"正在发送文件" : L"正在接收文件")
                : item.headline;
            if (item.totalFiles > 1)
            {
                titleText += L" (" + std::to_wstring(item.filesDone) + L"/" + std::to_wstring(item.totalFiles) + L")";
            }

            if (isCompleted) pctText = L"完成";
            else if (isFailed) pctText = L"失败";
            else if (isPaused) pctText = item.manifestFinal ? (std::to_wstring(std::clamp(item.percent, 0, 100)) + L"%") : L"已暂停";
            else if (isVerifying) pctText = L"校验中";
            else if (!item.manifestFinal) pctText = L"…";
            else pctText = std::to_wstring(std::clamp(item.percent, 0, 100)) + L"%";

            if (isFailed)
            {
                subText = item.errorMessage.empty() ? L"传输失败" : item.errorMessage;
            }
            else if (isPaused)
            {
                subText = L"已暂停 · " + FormatByteSizeW(item.bytesDone);
                if (item.totalBytes > 0)
                {
                    subText += L" / " + FormatByteSizeW(item.totalBytes);
                }
            }
            else if (isCompleted)
            {
                subText = (row.direction == Direction::Receiving)
                    ? (FormatByteSizeW(item.bytesDone) + L" · 接收完成")
                    : (FormatByteSizeW(item.bytesDone) + L" · 对端已接收");
            }
            else if (isVerifying)
            {
                subText = L"正在校验完整性并落盘…";
            }
            else if (!item.manifestFinal)
            {
                subText = L"正在计算大小…";
                if (item.bytesDone > 0) subText += L" · " + FormatByteSizeW(item.bytesDone);
            }
            else
            {
                subText = FormatByteSizeW(item.bytesDone) + L" / " + FormatByteSizeW(item.totalBytes);
                auto spd = FormatSpeedW(item.ewmaBytesPerSec);
                if (!spd.empty()) subText += L" · " + spd;
                auto eta = FormatEtaW(item.etaSeconds);
                if (!eta.empty()) subText += L" · " + eta;
            }
        }

        auto titleFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", isFallbackNotice ? 11.5f : 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        auto pctFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING);
        auto subFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_NORMAL);

        ComPtr<ID2D1SolidColorBrush> inkBrush, pctBrush, subBrush;
        rt->CreateSolidColorBrush(ink, &inkBrush);
        rt->CreateSolidColorBrush(
            isFallbackNotice ? amberText : (isCompleted ? jadeText : (isFailed ? emberText : (isPaused ? titanium : ink))),
            &pctBrush);
        rt->CreateSolidColorBrush(
            isFailed ? emberText : (isFallbackNotice ? amberText : titanium),
            &subBrush);

        if (inkBrush)
        {
            if (auto tl = CreateTabularLayout(m_dwriteFactory.Get(), titleFmt.Get(), titleText, titleW, 18.0f, true))
            {
                rt->DrawTextLayout(D2D1::Point2F(textLeft, rowTop + 10.0f), tl.Get(), inkBrush.Get());
            }
        }
        if (!pctText.empty() && pctBrush)
        {
            if (auto pl = CreateTabularLayout(m_dwriteFactory.Get(), pctFmt.Get(), pctText, percentW, 18.0f, true))
            {
                rt->DrawTextLayout(D2D1::Point2F(percentRight - percentW, rowTop + 10.0f), pl.Get(), pctBrush.Get());
            }
        }
        float const subMaxW = (std::max)(40.0f, rightControlLeft - textLeft - 6.0f);
        if (subBrush)
        {
            if (auto sl = CreateTabularLayout(m_dwriteFactory.Get(), subFmt.Get(), subText, subMaxW, 16.0f, true))
            {
                rt->DrawTextLayout(D2D1::Point2F(textLeft, rowTop + 29.0f), sl.Get(), subBrush.Get());
            }
        }

        // 3. 右侧暂停/继续双状态圆钮（Running -> 双竖杠 ||，Paused -> 右指三角 ▶）
        if (!row.pauseResumeBtnRect.Empty())
        {
            float const px = (row.pauseResumeBtnRect.left + row.pauseResumeBtnRect.right) * 0.5f;
            float const py = (row.pauseResumeBtnRect.top + row.pauseResumeBtnRect.bottom) * 0.5f;

            ComPtr<ID2D1SolidColorBrush> circleBg;
            D2D1_COLOR_F bgCol = hoverPauseResume
                ? (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.18f) : RgbaF(0x11, 0x11, 0x14, 0.12f))
                : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.08f) : RgbaF(0x11, 0x11, 0x14, 0.05f));
            rt->CreateSolidColorBrush(bgCol, &circleBg);
            if (circleBg) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 11.0f, 11.0f), circleBg.Get());

            ComPtr<ID2D1SolidColorBrush> iconBrush;
            rt->CreateSolidColorBrush(hoverPauseResume ? ink : (isPaused ? ink : titanium), &iconBrush);
            if (iconBrush)
            {
                if (isPaused)
                {
                    // 右指三角矢量 ▶
                    ComPtr<ID2D1PathGeometry> triGeom;
                    if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&triGeom)) && triGeom)
                    {
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(triGeom->Open(&sink)) && sink)
                        {
                            sink->BeginFigure(D2D1::Point2F(px - 2.6f, py - 4.2f), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(px + 4.4f, py));
                            sink->AddLine(D2D1::Point2F(px - 2.6f, py + 4.2f));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            rt->FillGeometry(triGeom.Get(), iconBrush.Get());
                        }
                    }
                }
                else
                {
                    // 双竖杠矢量 ||
                    rt->DrawLine(D2D1::Point2F(px - 2.5f, py - 4.0f), D2D1::Point2F(px - 2.5f, py + 4.0f), iconBrush.Get(), 1.8f);
                    rt->DrawLine(D2D1::Point2F(px + 2.5f, py - 4.0f), D2D1::Point2F(px + 2.5f, py + 4.0f), iconBrush.Get(), 1.8f);
                }
            }
        }

        // 4. 完成接收态「打开目录」/ 回退默认目录「打开定位」液态玻璃胶囊按钮
        if (!row.actionBtnRect.Empty())
        {
            D2D1_RECT_F const actionD2d = ToD2DRect(row.actionBtnRect);
            D2D1_ROUNDED_RECT const btnRr = D2D1::RoundedRect(actionD2d, 12.0f, 12.0f);

            ComPtr<ID2D1SolidColorBrush> btnBgBrush;
            D2D1_COLOR_F btnBg = isFallbackNotice
                ? (hoverAction ? (dark ? RgbaF(0xF5, 0x9E, 0x0B, 0.30f) : RgbaF(0xD9, 0x77, 0x06, 0.20f))
                               : (dark ? RgbaF(0xF5, 0x9E, 0x0B, 0.18f) : RgbaF(0xD9, 0x77, 0x06, 0.12f)))
                : (hoverAction ? (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.18f) : RgbaF(0x11, 0x11, 0x14, 0.11f))
                               : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.10f) : RgbaF(0x11, 0x11, 0x14, 0.06f)));
            rt->CreateSolidColorBrush(btnBg, &btnBgBrush);
            if (btnBgBrush) rt->FillRoundedRectangle(btnRr, btnBgBrush.Get());

            ComPtr<ID2D1SolidColorBrush> btnStrokeBrush;
            D2D1_COLOR_F btnStroke = isFallbackNotice
                ? (dark ? RgbaF(0xF5, 0x9E, 0x0B, 0.48f) : RgbaF(0xD9, 0x77, 0x06, 0.36f))
                : (dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.16f) : RgbaF(0x11, 0x11, 0x14, 0.10f));
            rt->CreateSolidColorBrush(btnStroke, &btnStrokeBrush);
            if (btnStrokeBrush) rt->DrawRoundedRectangle(btnRr, btnStrokeBrush.Get(), 0.75f);

            auto btnFmt = CreateFormat(m_dwriteFactory.Get(), L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
            ComPtr<ID2D1SolidColorBrush> btnTextBrush;
            rt->CreateSolidColorBrush(isFallbackNotice ? amberText : ink, &btnTextBrush);
            if (btnTextBrush)
            {
                std::wstring label = isFallbackNotice ? L"打开定位" : L"打开目录";
                if (auto bl = CreateTabularLayout(
                        m_dwriteFactory.Get(),
                        btnFmt.Get(),
                        label,
                        actionD2d.right - actionD2d.left,
                        actionD2d.bottom - actionD2d.top,
                        false))
                {
                    rt->DrawTextLayout(D2D1::Point2F(actionD2d.left, actionD2d.top), bl.Get(), btnTextBrush.Get());
                }
            }
        }

        // 5. 右侧 × 按钮（运行/暂停态用于取消，完成/失败终态用于关闭本行）
        {
            float const cx = (row.cancelOrDismissBtnRect.left + row.cancelOrDismissBtnRect.right) * 0.5f;
            float const cy = (row.cancelOrDismissBtnRect.top + row.cancelOrDismissBtnRect.bottom) * 0.5f;
            if (hoverCancel)
            {
                ComPtr<ID2D1SolidColorBrush> hoverBg;
                rt->CreateSolidColorBrush(dark ? RgbaF(0xFF, 0xFF, 0xFF, 0.14f) : RgbaF(0x11, 0x11, 0x14, 0.08f), &hoverBg);
                if (hoverBg) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.5f, 10.5f), hoverBg.Get());
            }
            ComPtr<ID2D1SolidColorBrush> xBrush;
            rt->CreateSolidColorBrush(hoverCancel ? ink : titanium, &xBrush);
            if (xBrush)
            {
                float const r = 3.6f;
                rt->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), xBrush.Get(), 1.4f);
                rt->DrawLine(D2D1::Point2F(cx + r, cy - r), D2D1::Point2F(cx - r, cy + r), xBrush.Get(), 1.4f);
            }
        }

        // 6. 底部 4 DIP 圆角进度条（Jade 运行/完成 / Titanium 暂停 / Amber 回退 / Ember 失败）
        float const barLeft = rowLeft + 16.0f;
        float const barRight = rowRight - 16.0f;
        float const barTop = rowBottom - 11.0f;
        float const barBottom = barTop + 4.0f;
        D2D1_RECT_F const trackRect = D2D1::RectF(barLeft, barTop, barRight, barBottom);

        ComPtr<ID2D1SolidColorBrush> trackBrush;
        rt->CreateSolidColorBrush(trackBg, &trackBrush);
        if (trackBrush) rt->FillRoundedRectangle(D2D1::RoundedRect(trackRect, 2.0f, 2.0f), trackBrush.Get());

        // A segmented track indicates unknown length or verification, never a guessed percentage.
        auto const progress = ProgressPercent(item);
        bool const segmented = !progress && !isFailed;
        float const frac = static_cast<float>(progress.value_or(0)) / 100.0f;
        ComPtr<ID2D1SolidColorBrush> fillBarBrush;
        D2D1_COLOR_F const barColor = isFallbackNotice || isVerifying
            ? amber
            : (isFailed ? ember : (isPaused ? amber : (isCompleted || !m_themePalette ? jade : ink)));
        rt->CreateSolidColorBrush(barColor, &fillBarBrush);
        if (!fillBarBrush) return;
        if (segmented)
        {
            for (float x = barLeft; x < barRight; x += 12.0f)
            {
                auto dash = D2D1::RectF(x, barTop, (std::min)(x + 7.0f, barRight), barBottom);
                rt->FillRoundedRectangle(D2D1::RoundedRect(dash, 2.0f, 2.0f), fillBarBrush.Get());
            }
        }
        else if (frac > 0)
        {
            auto fill = D2D1::RectF(barLeft, barTop, barLeft + (barRight - barLeft) * frac, barBottom);
            rt->FillRoundedRectangle(D2D1::RoundedRect(fill, 2.0f, 2.0f), fillBarBrush.Get());
        }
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
    void TransferCapsuleHud::SetThemePalette(std::optional<ThemePalette> palette) { m_themePalette = std::move(palette); }
    void TransferCapsuleHud::Update(CapsuleModel const&) {}
    void TransferCapsuleHud::Update(StackModel const&) {}
    void TransferCapsuleHud::UpdateStack(std::vector<CapsuleModel> const&) {}
    void TransferCapsuleHud::HideImmediately() {}
    bool TransferCapsuleHud::IsVisible() const { return false; }
} // namespace TransferHud

#endif
