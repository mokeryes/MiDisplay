#pragma once

// MiDisplay Wave 4 Option 1 Direct2D 点击穿透视觉反馈（运行于托盘进程，零 IPC）：
// 1. 120/160Hz 光标跟随 Smoked Obsidian Liquid Glass 光环（#111114 @ 86% + 1px #FFFFFF @ 18% 高光边 +
//    绿玉 #1A9E6F 信号点 / 琥珀红 #D9480F 阻断提示点 + 单色 Direct2D 矢量 ⇄ 跨屏图标）
// 2. 屏幕边界 2pt 绿玉 (#1A9E6F) 物理毫米重叠引导边缝（由 PeerLayout::ComputeOverlapSeam 精确给出）
// 所有窗口均采用 WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW，
// 且预渲染至 32bpp 预乘 DIB，移动仅调用 SetWindowPos(SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE)，接近 0% CPU。

#include "SoftKvmProtocol.h"

#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>
#endif

namespace SoftKvm
{
    class CursorPortalOverlay
    {
    public:
        CursorPortalOverlay();
        ~CursorPortalOverlay();

        CursorPortalOverlay(CursorPortalOverlay const&) = delete;
        CursorPortalOverlay& operator=(CursorPortalOverlay const&) = delete;

        // 必须在所属 Win32 消息循环线程调用（如 SoftKvmEngine 专用钩子线程）
        void UpdateVisual(PortalVisualState const& visual, int cursorX, int cursorY);
        void MoveHaloToCursor(int cursorX, int cursorY);
        void HideImmediately();
        bool IsVisible() const noexcept;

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

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

        bool EnsureGraphicsResources();
        bool EnsureSurfaceWindow(LayeredSurface& surface, wchar_t const* className);
        bool EnsureSurfaceBitmap(LayeredSurface& surface, int pixelWidth, int pixelHeight);
        void ReleaseSurfaceBitmap(LayeredSurface& surface);
        void DestroySurface(LayeredSurface& surface);

        bool RenderHaloBitmap(PortalVisualMode mode, double scale);
        bool RenderSeamBitmap(PortalVisualState const& visual, double scale, int& outX, int& outY, int& outW, int& outH);
        bool PresentSurface(LayeredSurface& surface, int x, int y, uint8_t alpha = 255);
        void HideSurface(LayeredSurface& surface);

        static UINT QueryDpiAtPoint(int x, int y) noexcept;
        void ComputeHaloOrigin(int cursorX, int cursorY, int& outX, int& outY) const noexcept;

        Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;

        LayeredSurface m_halo{};
        LayeredSurface m_seam{};

        PortalVisualState m_visual{};
        PortalVisualMode m_renderedHaloMode{ PortalVisualMode::Hidden };
        double m_renderedHaloScale{ 0.0 };
        int m_lastHaloX{ 0 };
        int m_lastHaloY{ 0 };
#else
        PortalVisualState m_visual{};
#endif
    };
} // namespace SoftKvm
