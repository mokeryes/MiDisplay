#pragma once

// MiDisplay Wave 4 Option 1 + Wave 3 跨设备文件拖拽 Direct2D 点击穿透视觉反馈（运行于托盘进程，零 IPC）：
// 1. 120/160Hz 光标跟随 Smoked Obsidian Liquid Glass 光环（#111114 @ 86% + 1DIP #FFFFFF @ 18% 高光边 +
//    冰川青 #5EEAD4 / #2AA89A 信号点 / 琥珀红 #D9480F 阻断提示点 + 单色 Direct2D 矢量 ⇄ 跨屏图标）
// 2. 方案 #2/#4 跨设备拖拽武装浮标 ShowArmedDrag：Smoked Obsidian 胶囊 + 10 类 16×16 纯 Direct2D 几何矢量图标
//    （Multi 附带等宽 ×N 角标，零蓝色、零 Emoji），锚定光标右上方并保证含 shadowPad 整矩形距光标热点 >= 12 DIP 净空
// 3. 屏幕边界方案 C 多缝冰川青边轨（46 DIP 池化分层窗口，含 38 DIP 4-stop 内晕 + 5 DIP 主轨 + 1.5 DIP 冰白亮芯 + T 形端点止点；无刻度、无滑块、无赤陶边）
// 所有窗口严格保持 WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW，
// 严禁注册 IDropTarget，100% OLE 拖拽点击穿透。

#include "ClipboardSyncProtocol.h"
#include "SoftKvmProtocol.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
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

    class CursorPortalOverlay
    {
    public:
        CursorPortalOverlay();
        ~CursorPortalOverlay();

        CursorPortalOverlay(CursorPortalOverlay const&) = delete;
        CursorPortalOverlay& operator=(CursorPortalOverlay const&) = delete;

        // 必须在所属 Win32 消息循环线程调用（如 SoftKvmEngine 专用钩子线程）
        void UpdateVisual(PortalVisualState const& visual, int cursorX, int cursorY);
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
            bool hasRenderedSnapshot{ false };
        };

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

        bool EnsureGraphicsResources();
        bool EnsureSurfaceWindow(LayeredSurface& surface, wchar_t const* className);
        bool EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight);
        void ReleaseSurfaceBitmap(LayeredSurface& surface);
        void DestroySurface(LayeredSurface& surface);

        bool RenderHaloBitmap(PortalVisualMode mode, double scale);
        bool RenderDragBadgeBitmap(ClipboardSync::DragFileIconKind iconKind, int itemCount, double scale);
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
        void SyncSeamSurfaces(PortalVisualState const& visual);
        void HideAllSeams();
        bool PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha = 255, bool forceTopmost = false);
        void HideSurface(LayeredSurface& surface);

        static UINT QueryDpiAtPoint(int x, int y) noexcept;
        void ComputeHaloOrigin(int cursorX, int cursorY, int& outX, int& outY) const noexcept;

        Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;
        Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;

        LayeredSurface m_halo{};
        std::vector<SeamSurfaceSlot> m_seams;

        PortalVisualState m_visual{};
        PortalVisualMode m_renderedHaloMode{ PortalVisualMode::Hidden };
        bool m_dragBadgeActive{ false };
        bool m_renderedDragBadge{ false };
        ClipboardSync::DragFileIconKind m_renderedDragIcon{ ClipboardSync::DragFileIconKind::Generic };
        int m_renderedDragCount{ 0 };
        double m_renderedHaloScale{ 0.0 };
        int m_lastHaloX{ 0 };
        int m_lastHaloY{ 0 };
#else
        PortalVisualState m_visual{};
        bool m_dragBadgeActive{ false };
        ClipboardSync::DragFileIconKind m_dragIcon{ ClipboardSync::DragFileIconKind::Generic };
        int m_dragCount{ 0 };
#endif
    };
} // namespace SoftKvm
