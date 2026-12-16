#pragma once

// 逐像素 Alpha 分层透明（WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW）
// Direct2D + DirectWrite Liquid Glass 跨机文件传输悬浮胶囊（296×64 DIP，屏幕右下角任务栏上方）。
// 传输开始即立刻弹出并全程常驻直至完成，无手动收起交互；小文件（< 250ms）完成后停留 1s，普通/大文件停留 3s；
// 点击 × 取消（运行中）或关闭（终态）/ 打开文件夹绝不抢占前景窗口焦点（MA_NOACTIVATE）。

#include <cstdint>
#include <functional>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#endif

namespace TransferHud
{
    enum class Phase : int
    {
        Idle = 0,
        Running = 1,
        Completed = 2,
        Failed = 3,
        Cancelled = 4,
    };

    enum class Direction : int
    {
        None = 0,
        Sending = 1,
        Receiving = 2,
    };

    inline constexpr wchar_t kFallbackNoticeMarker[] = L"__MIDISPLAY_FALLBACK_DEFAULT__";

    struct CapsuleModel
    {
        bool visible{ false };
        Direction direction{ Direction::None };
        Phase phase{ Phase::Idle };
        bool manifestFinal{ false };
        int filesDone{ 0 };
        int totalFiles{ 0 };
        uint64_t bytesDone{ 0 };
        uint64_t totalBytes{ 0 };
        int percent{ 0 };
        double ewmaBytesPerSec{ 0.0 };
        int etaSeconds{ -1 };
        std::wstring headline;
        std::wstring errorMessage;
        std::wstring firstPath;
        std::wstring destDir;
        bool fallbackDefaultNotice{ false };
    };

    inline bool IsFallbackDefaultNoticeModel(CapsuleModel const& model) noexcept
    {
        if (model.phase != Phase::Completed || model.direction != Direction::Receiving)
        {
            return false;
        }
        if (model.fallbackDefaultNotice)
        {
            return true;
        }
        return model.errorMessage.rfind(kFallbackNoticeMarker, 0) == 0;
    }

    inline std::wstring FormatFallbackPathSummaryW(std::wstring const& destDir, size_t maxChars = 30)
    {
        if (destDir.empty())
        {
            return L"默认目录";
        }
        if (destDir.size() <= maxChars)
        {
            return destDir;
        }
        // 保留末尾两级路径分量（如 "...\\Downloads\\MiDisplay"）
        size_t lastSep = destDir.find_last_of(L"\\/");
        if (lastSep != std::wstring::npos && lastSep > 0)
        {
            size_t prevSep = destDir.find_last_of(L"\\/", lastSep - 1);
            if (prevSep != std::wstring::npos)
            {
                std::wstring tail = destDir.substr(prevSep);
                if (tail.size() + 1 <= maxChars)
                {
                    return std::wstring(L"\x2026") + tail;
                }
            }
            std::wstring leaf = destDir.substr(lastSep);
            if (leaf.size() + 1 <= maxChars)
            {
                return std::wstring(L"\x2026") + leaf;
            }
        }
        if (maxChars <= 2)
        {
            return destDir.substr(destDir.size() - maxChars);
        }
        return std::wstring(L"\x2026") + destDir.substr(destDir.size() - (maxChars - 1));
    }

    // 格式化人类可读字节数（如 "12.4 MB"），统一供胶囊与主面板使用
    std::wstring FormatByteSizeW(uint64_t bytes);
    std::wstring FormatSpeedW(double bytesPerSec);
    std::wstring FormatEtaW(int etaSeconds);

    class TransferCapsuleHud
    {
    public:
        TransferCapsuleHud();
        ~TransferCapsuleHud();

        TransferCapsuleHud(TransferCapsuleHud const&) = delete;
        TransferCapsuleHud& operator=(TransferCapsuleHud const&) = delete;

        void Update(CapsuleModel const& model);
        void HideImmediately();
        bool IsVisible() const;

        std::function<void()> OnCancel;
        std::function<void()> OnDismiss;
        std::function<void(std::wstring const& /*firstPath*/, std::wstring const& /*destDir*/)> OnOpenFolder;

    private:
#ifdef _WIN32
        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
        LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

        bool EnsureWindow();
        bool EnsureGraphicsResources();
        bool EnsureBitmapBuffer(int pixelWidth, int pixelHeight);
        void ReleaseBitmapBuffer();

        void RenderAndPresent();
        void DrawScene(ID2D1RenderTarget* rt, float totalW, float totalH);
        bool UpdateLayeredAlpha(uint8_t alpha);
        bool HitTestCancel(int clientX, int clientY) const noexcept;
        bool HitTestOpenBtn(int clientX, int clientY) const noexcept;
        bool HitTestBody(int clientX, int clientY) const noexcept;

        Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
        Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_dcTarget;
        Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;

        HWND m_hwnd{ nullptr };
        HDC m_memDc{ nullptr };
        HBITMAP m_dib{ nullptr };
        HGDIOBJ m_oldBmp{ nullptr };
        void* m_dibBits{ nullptr };
        int m_bmpWidth{ 0 };
        int m_bmpHeight{ 0 };
        double m_scale{ 1.0 };
        POINT m_windowPos{ 0, 0 };
        bool m_visible{ false };
        bool m_hoverCancel{ false };
        bool m_hoverOpenBtn{ false };
        bool m_hoverBody{ false };
        bool m_trackingMouse{ false };

        D2D1_RECT_F m_bodyRectDip{};
        D2D1_RECT_F m_cancelRectDip{};
        D2D1_RECT_F m_openBtnRectDip{};
#endif
        CapsuleModel m_model{};
    };
} // namespace TransferHud
