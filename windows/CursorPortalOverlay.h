#pragma once

// MiDisplay Wave 4 Toggle 模式 Direct2D 点击穿透视觉反馈（运行于托盘进程，零 IPC）：
// 1. 窄带近边冰川青辉光（UpdateEdgeGlow）：仅在鼠标逼近活跃跨机重叠边（28→4 DIP smoothstep）时按需淡入，
//    离区 ~140ms 平滑淡出至 0 后立即 SW_HIDE 零合成开销，彻底移除常态跟手药丸与常驻边缘条；
// 2. 方案 #2/#4 跨设备拖拽武装浮标 ShowArmedDrag：Smoked Obsidian 胶囊 + 10 类 16×16 纯 Direct2D 几何矢量图标
//    （Multi 附带等宽 ×N 角标，零蓝色、零 Emoji），锚定光标右上方并保证含 shadowPad 整矩形距光标热点 >= 12 DIP 净空；
// 3. 托盘进程内 Direct2D Smoked Obsidian Liquid Glass 悬浮胶囊通知（方案 N2）：单色 ↔ 矢量图标 + 主/副标题，
//    定位在鼠标所在屏幕底部居中，1.5s 自动平滑淡出，连续触发原地刷新重置定时器不堆叠。
// 所有窗口严格保持 WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW，
// 严禁注册 IDropTarget，100% OLE 拖拽点击穿透。

#include "ClipboardSyncProtocol.h"
#include "SoftKvmProtocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#endif

namespace SoftKvm
{
    inline constexpr double kDragBadgeOffsetXDip = 18.0;
    inline constexpr double kDragBadgeOffsetYDip = 14.0;
    inline constexpr double kDragBadgeMinHotspotClearanceDip = 12.0;

    struct HaloRectPx
    {
        int left{ 0 };
        int top{ 0 };
        int right{ 0 };
        int bottom{ 0 };

        int Width() const noexcept { return right - left; }
        int Height() const noexcept { return bottom - top; }
    };

    // 便携纯函数：计算光标点 (px, py) 到矩形（含 shadowPad）的最短欧氏距离（像素）
    inline double ComputePointToHaloRectDistancePx(int px, int py, HaloRectPx const& rect) noexcept
    {
        int dx = 0;
        if (px < rect.left) dx = rect.left - px;
        else if (px > rect.right) dx = px - rect.right;

        int dy = 0;
        if (py < rect.top) dy = rect.top - py;
        else if (py > rect.bottom) dy = py - rect.bottom;

        return std::hypot(static_cast<double>(dx), static_cast<double>(dy));
    }

    // 便携纯函数：计算跨设备拖拽浮标外接窗口矩形（含 shadowPad），默认锚定光标右上方
    // (cursorX + 18*scale, cursorY - haloH - 14*scale)，贴边单轴翻转后仍强制保证与 (cursorX, cursorY) >= 12 DIP 净空
    inline HaloRectPx ComputeArmedDragBadgeRect(
        int cursorX,
        int cursorY,
        int surfaceW,
        int surfaceH,
        int monLeft,
        int monTop,
        int monRight,
        int monBottom,
        double scale) noexcept
    {
        double const s = (scale > 0.1) ? scale : 1.0;
        int const w = (std::max)(1, surfaceW);
        int const h = (std::max)(1, surfaceH);
        int const offsetX = static_cast<int>(std::lround(kDragBadgeOffsetXDip * s));
        int const offsetY = static_cast<int>(std::lround(kDragBadgeOffsetYDip * s));
        int const minClearPx = static_cast<int>(std::ceil(kDragBadgeMinHotspotClearanceDip * s));

        // 1. 首选光标右上方（Windows Y 向下：避开 Win11 原生「移动到/复制到…」右下提示）
        int x = cursorX + offsetX;
        int y = cursorY - h - offsetY;

        bool const hasMonitor = (monRight > monLeft && monBottom > monTop);
        if (hasMonitor)
        {
            // 2. 单轴贴边翻转
            if (x + w > monRight)
            {
                x = cursorX - offsetX - w;
            }
            if (y < monTop)
            {
                y = cursorY + offsetY;
            }
            if (y + h > monBottom)
            {
                y = cursorY - h - offsetY;
            }

            int const maxX = (std::max)(monLeft, monRight - w);
            int const maxY = (std::max)(monTop, monBottom - h);
            x = std::clamp(x, monLeft, maxX);
            y = std::clamp(y, monTop, maxY);

            // 3. 强制校验含 shadowPad 的整矩形与精确光标像素保留 >= 12 DIP 绝对净空
            HaloRectPx rect{ x, y, x + w, y + h };
            if (ComputePointToHaloRectDistancePx(cursorX, cursorY, rect) < static_cast<double>(minClearPx))
            {
                if (cursorX + minClearPx + w <= monRight)
                {
                    x = cursorX + minClearPx;
                }
                else if (cursorX - minClearPx - w >= monLeft)
                {
                    x = cursorX - minClearPx - w;
                }
                else if (cursorY - minClearPx - h >= monTop)
                {
                    y = cursorY - minClearPx - h;
                }
                else if (cursorY + minClearPx + h <= monBottom)
                {
                    y = cursorY + minClearPx;
                }
            }
        }

        return HaloRectPx{ x, y, x + w, y + h };
    }

    struct EdgeGlowVisual
    {
        bool visible{ false };
        float alpha{ 0.0f };
        std::string seamId;
        PortalEdgeSeam seam{};

        bool operator==(EdgeGlowVisual const&) const = default;
    };

    // Peer-07: Pure POD read-only visual tokens forwarded from TrayHost SetOverlayThemeTokensId (ID 7).
    // When active == false (legacy UI or high contrast), CursorPortalOverlay uses its original constants 100%.
    struct PortalThemeTokens
    {
        uint32_t surfaceArgb{ 0 };
        uint32_t inkArgb{ 0 };
        uint32_t jadeArgb{ 0 };
        uint32_t hairlineArgb{ 0 };
        bool active{ false };

        bool operator==(PortalThemeTokens const&) const = default;
    };

    class CursorPortalOverlay
    {
    public:
        CursorPortalOverlay();
        ~CursorPortalOverlay();

        CursorPortalOverlay(CursorPortalOverlay const&) = delete;
        CursorPortalOverlay& operator=(CursorPortalOverlay const&) = delete;

        void SetThemeTokens(PortalThemeTokens const& tokens);
        static void SetGlobalThemeTokens(PortalThemeTokens const& tokens) noexcept;

        // 必须在所属 Win32 消息循环线程调用（如 SoftKvmEngine 专用钩子线程）
        void UpdateVisual(PortalVisualState const& visual, int cursorX, int cursorY);
        void UpdateEdgeGlow(EdgeGlowVisual const& glow, bool immediateHide = false);
        void HideEdgeGlowImmediately();
        void ShowCrossingNotification(
            std::wstring const& title,
            std::wstring const& subtitle,
            bool active,
            bool isWarning = false);
        void HideNotificationImmediately();
        void ShowArmedDrag(
            int cursorX,
            int cursorY,
            ClipboardSync::DragFileIconKind iconKind,
            int itemCount);
        void ShowArmedDragWithSeam(
            PortalVisualState const& seamVisual,
            int cursorX,
            int cursorY,
            ClipboardSync::DragFileIconKind iconKind,
            int itemCount);
        void MoveHaloToCursor(int cursorX, int cursorY);
        void HideImmediately();
        bool IsVisible() const noexcept;
        bool IsDragBadgeActive() const noexcept;

    private:
#ifdef _WIN32
        struct LayeredSurface
        {
            HWND hwnd{ nullptr };
            HDC memDc{ nullptr };
            HBITMAP dib{ nullptr };
            HGDIOBJ oldBmp{ nullptr };
            void* bits{ nullptr };
            int width{ 0 };
            int height{ 0 };
            bool visible{ false };
        };

        struct SeamSurfaceSlot
        {
            LayeredSurface surface{};
            PortalEdgeSeam renderedSeam{};
            double renderedScale{ 0.0 };
            int renderedX{ 0 };
            int renderedY{ 0 };
            uint64_t renderedThemeEpoch{ 0 };
            bool hasRenderedSnapshot{ false };
        };

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
        void HandleSurfaceTimer(HWND hwnd, UINT_PTR timerId);

        bool EnsureGraphicsResources();
        bool EnsureSurfaceWindow(LayeredSurface& surface, wchar_t const* className);
        bool EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight);
        void ReleaseSurfaceBitmap(LayeredSurface& surface);
        void DestroySurface(LayeredSurface& surface);

        bool RenderDragBadgeBitmap(ClipboardSync::DragFileIconKind iconKind, int itemCount, double scale);
        bool RenderNotificationBitmap(
            std::wstring const& title,
            std::wstring const& subtitle,
            bool active,
            bool isWarning,
            double scale);
        void DrawDragFileVectorIcon(
            ID2D1RenderTarget* rt,
            ClipboardSync::DragFileIconKind iconKind,
            float left,
            float top,
            ID2D1Brush* strokeBrush) const;
        bool RenderSeamBitmap(
            LayeredSurface& surface,
            PortalEdgeSeam const& seam,
            double scale,
            int& outX,
            int& outY,
            int& outW,
            int& outH);
        void HideAllSeams();
        bool PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha = 255, bool forceTopmost = false);
        void HideSurface(LayeredSurface& surface);

        static UINT QueryDpiAtPoint(int x, int y) noexcept;
        void ComputeHaloOrigin(int cursorX, int cursorY, int& outX, int& outY) const noexcept;

        Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;
        Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;

        LayeredSurface m_halo{};
        SeamSurfaceSlot m_glowSeam{};
        LayeredSurface m_toast{};

        PortalVisualState m_visual{};
        EdgeGlowVisual m_edgeGlow{};
        uint8_t m_glowCurrentAlpha{ 0 };
        uint8_t m_glowFadeStartAlpha{ 0 };
        ULONGLONG m_glowFadeStartTickMs{ 0 };
        bool m_glowFadingOut{ false };

        int m_toastX{ 0 };
        int m_toastY{ 0 };
        ULONGLONG m_toastFadeStartTickMs{ 0 };
        bool m_toastFadingOut{ false };

        bool m_dragBadgeActive{ false };
        bool m_renderedDragBadge{ false };
        ClipboardSync::DragFileIconKind m_renderedDragIcon{ ClipboardSync::DragFileIconKind::Generic };
        int m_renderedDragCount{ 0 };
        double m_renderedHaloScale{ 0.0 };
        uint64_t m_renderedDragThemeEpoch{ 0 };
        int m_lastHaloX{ 0 };
        int m_lastHaloY{ 0 };
#else
        PortalVisualState m_visual{};
        EdgeGlowVisual m_edgeGlow{};
        bool m_dragBadgeActive{ false };
        ClipboardSync::DragFileIconKind m_dragIcon{ ClipboardSync::DragFileIconKind::Generic };
        int m_dragCount{ 0 };
#endif
        std::atomic<uint64_t> m_themeEpoch{ 0 };
    };
} // namespace SoftKvm
