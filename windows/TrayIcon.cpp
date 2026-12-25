#include "pch.h"

#include "TrayIcon.h"

#include <algorithm>
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")

namespace
{
    UINT g_taskbarCreatedMessage = 0;
    ULONG_PTR g_gdiplusToken = 0;

    bool EnsureGdiplus()
    {
        if (g_gdiplusToken != 0)
        {
            return true;
        }
        Gdiplus::GdiplusStartupInput input;
        return Gdiplus::GdiplusStartup(&g_gdiplusToken, &input, nullptr) == Gdiplus::Ok;
    }

    void AddRoundedRect(Gdiplus::GraphicsPath& path, Gdiplus::RectF const& rect, float radius)
    {
        float diameter = radius * 2.0f;
        path.AddArc(rect.X, rect.Y, diameter, diameter, 180.0f, 90.0f);
        path.AddArc(rect.GetRight() - diameter, rect.Y, diameter, diameter, 270.0f, 90.0f);
        path.AddArc(rect.GetRight() - diameter, rect.GetBottom() - diameter, diameter, diameter, 0.0f, 90.0f);
        path.AddArc(rect.X, rect.GetBottom() - diameter, diameter, diameter, 90.0f, 90.0f);
        path.CloseFigure();
    }

    HBITMAP CopyToDib(Gdiplus::Bitmap& bitmap, int size)
    {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = size;
        info.bmiHeader.biHeight = -size;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP handle = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (handle == nullptr)
        {
            return nullptr;
        }

        Gdiplus::Rect rect(0, 0, size, size);
        Gdiplus::BitmapData data{};
        if (bitmap.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok)
        {
            DeleteObject(handle);
            return nullptr;
        }
        for (int y = 0; y < size; ++y)
        {
            memcpy(static_cast<BYTE*>(bits) + static_cast<size_t>(y) * size * 4,
                static_cast<BYTE*>(data.Scan0) + static_cast<size_t>(y) * data.Stride, static_cast<size_t>(size) * 4);
        }
        bitmap.UnlockBits(&data);
        return handle;
    }
}

TrayIcon::~TrayIcon()
{
    Remove();
}

bool TrayIcon::Install(std::function<void()> onActivate, std::function<void(int)> onCommand)
{
    m_onActivate = std::move(onActivate);
    m_onCommand = std::move(onCommand);

    static bool classRegistered = false;
    if (!classRegistered)
    {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &TrayIcon::WndProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = kTrayWindowClass;
        if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            return false;
        }
        classRegistered = true;
    }

    if (g_taskbarCreatedMessage == 0)
    {
        g_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
    }

    m_window = CreateWindowExW(WS_EX_TOOLWINDOW, kTrayWindowClass, L"MiDisplay", 0, 0, 0, 0, 0, nullptr, nullptr,
        GetModuleHandleW(nullptr), this);
    if (m_window == nullptr)
    {
        return false;
    }
    SetWindowLongPtrW(m_window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

    UpdateTheme();
    UpdateIcon();
    // Explorer may still be starting at logon. Keep our message window
    // alive for TaskbarCreated and retry registration on the next refresh.
    return true;
}

void TrayIcon::Remove()
{
    if (m_window != nullptr && m_kvmBlinkTimerActive)
    {
        KillTimer(m_window, kKvmBlinkTimerId);
        m_kvmBlinkTimerActive = false;
    }
    m_kvmArrowBlinkOn = true;
    DestroyKvmBlinkIcons();
    if (m_window != nullptr && m_installed)
    {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = m_window;
        data.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &data);
        m_installed = false;
    }
    if (m_icon != nullptr)
    {
        DestroyIcon(m_icon);
        m_icon = nullptr;
    }
    if (m_window != nullptr)
    {
        DestroyWindow(m_window);
        m_window = nullptr;
    }
}

void TrayIcon::SetVisualState(TrayVisualState state, std::wstring const& tooltip, bool isPortrait)
{
    (void)isPortrait;
    if (m_installed && m_state == state && m_tooltip == tooltip && !m_isPortrait) return;
    m_state = state;
    m_tooltip = tooltip;
    m_isPortrait = false;
    UpdateIcon();
}

void TrayIcon::SetKvmCrossingActive(bool active)
{
    if (m_kvmCrossingActive == active) return;
    m_kvmCrossingActive = active;
    if (m_window != nullptr)
    {
        UpdateIcon();
    }
}

void TrayIcon::SetTransferProgressPercent(int percent)
{
    int const normalized = (percent < 0) ? -1 : std::clamp(percent, 0, 100);
    if (m_transferProgressPercent == normalized) return;
    m_transferProgressPercent = normalized;
    if (m_window != nullptr)
    {
        UpdateIcon();
    }
}

void TrayIcon::SetKvmMenuState(
    bool canToggle,
    bool crossingActive,
    bool cursorLockedOnPeer,
    std::wstring const& lockedPeerName)
{
    m_kvmCanToggle = canToggle;
    m_kvmCursorLockedOnPeer = cursorLockedOnPeer;
    m_kvmLockedPeerName = lockedPeerName;
    SetKvmCrossingActive(crossingActive);
}

void TrayIcon::SetCalibrationActive(bool active)
{
    m_calibrationActive = active;
}

void TrayIcon::SetContextMenuHandler(std::function<void()> onContextMenu)
{
    m_onContextMenu = std::move(onContextMenu);
}

bool TrayIcon::GetIconRect(HWND window, RECT& rect)
{
    if (window == nullptr)
    {
        return false;
    }
    NOTIFYICONIDENTIFIER identifier{};
    identifier.cbSize = sizeof(identifier);
    identifier.hWnd = window;
    identifier.uID = kTrayIconId;
    return SUCCEEDED(Shell_NotifyIconGetRect(&identifier, &rect)) ? TRUE : FALSE;
}

void TrayIcon::UpdateTheme()
{
    DWORD light = 1;
    DWORD size = sizeof(light);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
    {
        size = sizeof(light);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
        {
            light = 1;
        }
    }
    m_darkTaskbar = light == 0;
}

void TrayIcon::DestroyKvmBlinkIcons()
{
    for (HICON& icon : m_kvmBlinkIcons)
    {
        if (icon != nullptr)
        {
            DestroyIcon(icon);
            icon = nullptr;
        }
    }
    m_kvmBlinkIconsSize = 0;
}

void TrayIcon::EnsureKvmBlinkIcons()
{
    int size = std::max(32, GetSystemMetrics(SM_CXSMICON) * 2);
    size = std::min(size, 64);
    if (m_kvmBlinkIcons[0] != nullptr
        && m_kvmBlinkIcons[1] != nullptr
        && m_kvmBlinkIconsDark == m_darkTaskbar
        && m_kvmBlinkIconsSize == size)
    {
        return;
    }
    DestroyKvmBlinkIcons();
    m_kvmBlinkIcons[0] = RenderIcon(/*kvmArrowVisible=*/false);
    m_kvmBlinkIcons[1] = RenderIcon(/*kvmArrowVisible=*/true);
    m_kvmBlinkIconsDark = m_darkTaskbar;
    m_kvmBlinkIconsSize = size;
}

void TrayIcon::SyncKvmBlinkTimer()
{
    bool const shouldBlink = (m_window != nullptr && m_kvmCrossingActive && m_transferProgressPercent < 0);
    if (shouldBlink)
    {
        if (!m_kvmBlinkTimerActive)
        {
            m_kvmArrowBlinkOn = true;
            SetTimer(m_window, kKvmBlinkTimerId, kKvmBlinkIntervalMs, nullptr);
            m_kvmBlinkTimerActive = true;
        }
    }
    else if (m_kvmBlinkTimerActive)
    {
        KillTimer(m_window, kKvmBlinkTimerId);
        m_kvmBlinkTimerActive = false;
        m_kvmArrowBlinkOn = true;
    }
}

void TrayIcon::UpdateIcon()
{
    if (m_window == nullptr)
    {
        return;
    }

    SyncKvmBlinkTimer();
    bool const useKvmBlinkCache = (m_kvmCrossingActive && m_transferProgressPercent < 0);
    HICON icon = nullptr;
    bool ownsIcon = false;
    if (useKvmBlinkCache)
    {
        EnsureKvmBlinkIcons();
        icon = m_kvmBlinkIcons[m_kvmArrowBlinkOn ? 1 : 0];
    }
    else
    {
        icon = RenderIcon(/*kvmArrowVisible=*/true);
        ownsIcon = (icon != nullptr);
    }
    if (icon == nullptr)
    {
        icon = LoadIconW(nullptr, IDI_APPLICATION);
        ownsIcon = false;
    }

    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = m_window;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = kTrayCallbackMessage;
    data.hIcon = icon;
    wcsncpy_s(data.szTip, m_tooltip.c_str(), _TRUNCATE);

    BOOL ok = Shell_NotifyIconW(m_installed ? NIM_MODIFY : NIM_ADD, &data);
    if (ok != FALSE && !m_installed)
    {
        m_installed = true;
    }

    if (ownsIcon && icon != nullptr)
    {
        // 系统只保存图标句柄的副本，非缓存临时句柄用完即销毁
        DestroyIcon(icon);
    }
}

HICON TrayIcon::RenderIcon(bool kvmArrowVisible) const
{
    if (!EnsureGdiplus())
    {
        return nullptr;
    }

    int size = std::max(32, GetSystemMetrics(SM_CXSMICON) * 2);
    size = std::min(size, 64);
    // 几何坐标与 macOS MenuBarIcon.swift 一致：18x18 pt 画布、原点在左下；
    // 这里按画布比例缩放并把 y 轴翻转为 GDI+ 的左上原点。
    const float k = static_cast<float>(size) / 18.0f;
    auto X = [k](float v) { return v * k; };
    auto Y = [k](float v) { return (18.0f - v) * k; };
    auto Pt = [&](float x, float y) { return Gdiplus::PointF(X(x), Y(y)); };
    // macOS 坐标系下的 (x, y, w, h) -> GDI+ RectF
    auto Rc = [&](float x, float y, float w, float h) { return Gdiplus::RectF(X(x), Y(y + h), w * k, h * k); };

    Gdiplus::Bitmap bitmap(size, size, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics graphics(&bitmap);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

        // 纯单色：深色任务栏高对比纯白 #FFFFFF，浅色任务栏深墨 #1A1A1E；仅用透明度层级区分状态，严禁彩色 / 渐变
        // 渲染优先级：1. 文件传输进度条 > 2. 跨屏激活 (m_kvmCrossingActive) > 3. 常规显示状态
        BYTE tone = m_darkTaskbar ? 0xFF : 0x1A;
        BYTE toneBlue = m_darkTaskbar ? 0xFF : 0x1E;
        bool const hasTransferProgress = (m_transferProgressPercent >= 0);
        bool const isActiveState = hasTransferProgress || m_kvmCrossingActive || (m_state == TrayVisualState::Online);
        Gdiplus::Color primary(255, tone, tone, toneBlue);
        Gdiplus::Color muted(140, tone, tone, toneBlue); // 约 0.55 透明度
        Gdiplus::Color frameColor = isActiveState ? primary : muted;

        float const strokeWidth = 1.5f * k;
        Gdiplus::Pen framePen(frameColor, strokeWidth);
        framePen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
        framePen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::Pen primaryPen(primary, strokeWidth);
        primaryPen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
        primaryPen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::SolidBrush primaryBrush(primary);

        // 统一横向显示器光学对齐几何（关键边线对齐 0.5 pt 网格）
        float const bx = 1.5f;
        float const by = 5.0f;
        float const bw = 15.0f;
        float const bh = 10.0f;
        float const cornerRadius = 2.25f;
        float const baseY = 2.5f;
        float const baseHalfWidth = 3.5f;
        float const centerX = 9.0f;
        float const midX = bx + bw * 0.5f;
        float const midY = by + bh * 0.5f;

        // 1. 圆角显示器外框 + 居中立柱底座
        {
            Gdiplus::GraphicsPath path;
            AddRoundedRect(path, Rc(bx, by, bw, bh), cornerRadius * k);
            graphics.DrawPath(&framePen, &path);
            graphics.DrawLine(&framePen, Pt(centerX, by), Pt(centerX, baseY));
            graphics.DrawLine(&framePen, Pt(centerX - baseHalfWidth, baseY), Pt(centerX + baseHalfWidth, baseY));
        }

        // 2. 屏幕内部克制的单色符号（1. 传输进度条 > 2. 跨屏激活 ↔ > 3. 常规显示状态）
        if (hasTransferProgress)
        {
            // 传输进度条：同色系低透明轨道 + 全不透明进度条
            float const trackX = bx + 2.5f;
            float const trackW = bw - 5.0f;
            float const trackH = 2.4f;
            float const trackY = midY - trackH * 0.5f;
            Gdiplus::SolidBrush trackBrush(Gdiplus::Color(80, tone, tone, toneBlue));
            Gdiplus::GraphicsPath trackPath;
            AddRoundedRect(trackPath, Rc(trackX, trackY, trackW, trackH), 1.0f * k);
            graphics.FillPath(&trackBrush, &trackPath);

            float const frac = static_cast<float>(std::clamp(m_transferProgressPercent, 0, 100)) / 100.0f;
            float const fillW = std::max(trackH, trackW * frac);
            Gdiplus::GraphicsPath fillPath;
            AddRoundedRect(fillPath, Rc(trackX, trackY, fillW, trackH), 1.0f * k);
            graphics.FillPath(&primaryBrush, &fillPath);
        }
        else if (m_kvmCrossingActive)
        {
            // 跨屏激活态：外框常亮稳定，内屏居中高对比单行单色双向箭头 ↔ 按 700ms 闪烁帧显隐
            // 主轴 x: 4.5..13.5, y: 10.0；左右 45° 翼展 ±2.0；线宽 1.35（100% DPI 16px 锐利无粘连）
            if (kvmArrowVisible)
            {
                Gdiplus::Pen arrowPen(primary, 1.35f * k);
                arrowPen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
                arrowPen.SetLineJoin(Gdiplus::LineJoinRound);

                float const shaftY = 10.0f;
                float const leftX = 4.5f;
                float const rightX = 13.5f;
                float const wing = 2.0f;

                // 主轴
                graphics.DrawLine(&arrowPen, Pt(leftX, shaftY), Pt(rightX, shaftY));
                // 左 45° 箭头翼
                graphics.DrawLine(&arrowPen, Pt(leftX + wing, shaftY + wing), Pt(leftX, shaftY));
                graphics.DrawLine(&arrowPen, Pt(leftX + wing, shaftY - wing), Pt(leftX, shaftY));
                // 右 45° 箭头翼
                graphics.DrawLine(&arrowPen, Pt(rightX - wing, shaftY + wing), Pt(rightX, shaftY));
                graphics.DrawLine(&arrowPen, Pt(rightX - wing, shaftY - wing), Pt(rightX, shaftY));
            }
        }
        else
        switch (m_state)
        {
        case TrayVisualState::Online:
        {
            // 在线：同色系圆角内屏微亮块（低透明度，不引入任何彩色）
            Gdiplus::SolidBrush glow(Gdiplus::Color(64, tone, tone, toneBlue));
            Gdiplus::GraphicsPath inner;
            AddRoundedRect(inner, Rc(bx + 2.25f, by + 2.25f, bw - 4.5f, bh - 4.5f), 0.9f * k);
            graphics.FillPath(&glow, &inner);
            break;
        }
        case TrayVisualState::Offline:
        {
            // 离线：单色斜杠穿透显示器（先镂空细间隙保持轮廓可读，再描斜杠）
            graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
            Gdiplus::Pen gapPen(Gdiplus::Color(0, 0, 0, 0), 3.0f * k);
            gapPen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
            graphics.DrawLine(&gapPen, Pt(3.0f, 3.0f), Pt(15.0f, 15.0f));
            graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
            graphics.DrawLine(&primaryPen, Pt(3.0f, 3.0f), Pt(15.0f, 15.0f));
            break;
        }
        case TrayVisualState::NotConfigured:
        {
            // 未配置：居中克制单色问号（二次曲线转三次贝塞尔）
            auto quad = [&](Gdiplus::GraphicsPath& path, Gdiplus::PointF p0, Gdiplus::PointF c, Gdiplus::PointF p1) {
                Gdiplus::PointF c1(p0.X + (c.X - p0.X) * 2.0f / 3.0f, p0.Y + (c.Y - p0.Y) * 2.0f / 3.0f);
                Gdiplus::PointF c2(p1.X + (c.X - p1.X) * 2.0f / 3.0f, p1.Y + (c.Y - p1.Y) * 2.0f / 3.0f);
                path.AddBezier(p0, c1, c2, p1);
            };
            Gdiplus::Pen glyphPen(primary, 1.35f * k);
            glyphPen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
            glyphPen.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::GraphicsPath curve;
            quad(curve, Pt(midX - 1.3f, midY + 1.4f), Pt(midX + 0.1f, midY + 2.8f), Pt(midX + 1.3f, midY + 1.2f));
            quad(curve, Pt(midX + 1.3f, midY + 1.2f), Pt(midX + 1.2f, midY + 0.05f), Pt(midX, midY - 0.55f));
            graphics.DrawPath(&glyphPen, &curve);
            graphics.FillEllipse(&primaryBrush, Rc(midX - 0.85f, midY - 3.0f, 1.7f, 1.7f));
            break;
        }
        case TrayVisualState::AdbMissing:
        {
            // 缺少 adb：居中克制单色感叹号
            graphics.DrawLine(&primaryPen, Pt(midX, midY + 2.5f), Pt(midX, midY - 0.6f));
            graphics.FillEllipse(&primaryBrush, Rc(midX - 0.85f, midY - 3.0f, 1.7f, 1.7f));
            break;
        }
        }
    }

    HBITMAP colorBitmap = CopyToDib(bitmap, size);
    if (colorBitmap == nullptr)
    {
        return nullptr;
    }
    HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, nullptr);
    if (maskBitmap == nullptr)
    {
        DeleteObject(colorBitmap);
        return nullptr;
    }

    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmMask = maskBitmap;
    info.hbmColor = colorBitmap;
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(colorBitmap);
    DeleteObject(maskBitmap);
    return icon;
}

LRESULT CALLBACK TrayIcon::WndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto self = reinterpret_cast<TrayIcon*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self != nullptr)
    {
        return self->HandleMessage(message, wParam, lParam);
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

LRESULT TrayIcon::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == kTrayCallbackMessage)
    {
        OnTrayEvent(LOWORD(lParam));
        return 0;
    }
    if (message == kTrayShowPanelMessage)
    {
        if (m_onActivate)
        {
            m_onActivate();
        }
        return 0;
    }
    if (message == WM_TIMER && wParam == kKvmBlinkTimerId)
    {
        if (m_installed && m_kvmCrossingActive && m_transferProgressPercent < 0)
        {
            m_kvmArrowBlinkOn = !m_kvmArrowBlinkOn;
            EnsureKvmBlinkIcons();
            if (HICON icon = m_kvmBlinkIcons[m_kvmArrowBlinkOn ? 1 : 0]; icon != nullptr)
            {
                NOTIFYICONDATAW data{};
                data.cbSize = sizeof(data);
                data.hWnd = m_window;
                data.uID = kTrayIconId;
                data.uFlags = NIF_ICON;
                data.hIcon = icon;
                Shell_NotifyIconW(NIM_MODIFY, &data);
            }
        }
        else
        {
            SyncKvmBlinkTimer();
        }
        return 0;
    }
    if (message == WM_SETTINGCHANGE || message == WM_THEMECHANGED || message == WM_DWMCOLORIZATIONCOLORCHANGED || message == WM_DPICHANGED)
    {
        UpdateTheme();
        DestroyKvmBlinkIcons();
        UpdateIcon();
        return 0;
    }
    if (g_taskbarCreatedMessage != 0 && message == g_taskbarCreatedMessage)
    {
        m_installed = false;
        UpdateIcon();
        return 0;
    }
    return DefWindowProcW(m_window, message, wParam, lParam);
}

void TrayIcon::OnTrayEvent(UINT event)
{
    switch (event)
    {
    case WM_LBUTTONDBLCLK:
        // 双击的第二次点击不再 toggle（否则面板闪现即关）；顺延防抖窗口，吞掉紧随其后的 WM_LBUTTONUP
        m_lastActivateTick = GetTickCount64();
        break;
    case WM_LBUTTONUP:
    case NIN_SELECT:
    case NIN_KEYSELECT:
    {
        // WM_LBUTTONUP 与 NIN_SELECT 会在几十毫秒内连发，窗口内重复到达的左键激活只响应一次
        ULONGLONG const now = GetTickCount64();
        if (m_lastActivateTick != 0 && now - m_lastActivateTick < kActivateDebounceMs)
        {
            break;
        }
        m_lastActivateTick = now;
        if (m_onActivate)
        {
            m_onActivate();
        }
        break;
    }
    case WM_RBUTTONUP:
    case WM_CONTEXTMENU:
        if (m_onContextMenu)
        {
            m_onContextMenu();
        }
        else
        {
            ShowContextMenu();
        }
        break;
    default:
        break;
    }
}

void TrayIcon::ShowContextMenu()
{
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr)
    {
        return;
    }
    AppendMenuW(menu, MF_STRING, 1, L"打开快捷面板");
    AppendMenuW(menu, MF_STRING, 3, L"打开控制中心…");
    AppendMenuW(menu, MF_STRING, 2, L"刷新显示器");
    if (m_calibrationActive)
    {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 7, L"完成屏幕校准");
    }
    if (m_kvmCanToggle)
    {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (m_kvmCrossingActive)
        {
            AppendMenuW(menu, MF_STRING, 6, m_kvmCursorLockedOnPeer ? L"解锁跨屏" : L"锁定当前屏");
        }
        else
        {
            AppendMenuW(menu, MF_STRING, 5, L"恢复跨屏");
        }
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 4, L"退出");

    POINT cursor{};
    GetCursorPos(&cursor);
    // 必须先让托盘窗口前台化，否则菜单点外面不会关闭
    SetForegroundWindow(m_window);
    int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, m_window, nullptr);
    DestroyMenu(menu);
    PostMessageW(m_window, WM_NULL, 0, 0);

    if (command != 0 && m_onCommand)
    {
        m_onCommand(command);
    }
}
