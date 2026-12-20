#pragma once

// 逐像素 Alpha 分层透明（WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW）
// Direct2D + DirectWrite Liquid Glass 跨机文件传输堆叠悬浮胶囊（352×64 DIP/行，最多 3 行 + 24 DIP 溢出汇总栏）。
// 严格遵循 DESIGN.md：单色极简熏黑/雾白液态玻璃，Jade 运行/完成，Titanium 暂停，Amber 回退默认目录，Ember 失败；
// 禁用 #0071E3 / #007AFF 与 Emoji；点击暂停/继续/取消/打开目录/溢出栏绝不抢占前景窗口焦点（MA_NOACTIVATE）。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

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
        Paused = 5,
    };

    enum class Direction : int
    {
        None = 0,
        Sending = 1,
        Receiving = 2,
    };

    inline constexpr wchar_t kFallbackNoticeMarker[] = L"__MIDISPLAY_FALLBACK_DEFAULT__";

    inline constexpr int kMaxVisibleCapsuleRows = 3;
    inline constexpr float kCapsuleShadowInsetDip = 16.0f;
    inline constexpr float kCapsuleWidthDip = 352.0f;
    inline constexpr float kCapsuleRowHeightDip = 64.0f;
    inline constexpr float kOverflowFooterHeightDip = 24.0f;
    inline constexpr float kCapsuleRadiusDip = 20.0f;
    inline constexpr float kCapsuleWorkEdgeMarginDip = 16.0f;

    struct CapsuleModel
    {
        bool visible{ false };
        uint32_t slotId{ 0 };
        std::wstring peerHostId;
        uint64_t hostGeneration{ 0 };
        Direction direction{ Direction::None };
        Phase phase{ Phase::Idle };
        bool manifestFinal{ false };
        bool isDropFallback{ false };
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

    using ItemModel = CapsuleModel;

    struct StackModel
    {
        std::vector<CapsuleModel> items;
    };

    struct RectF
    {
        float left{ 0.0f };
        float top{ 0.0f };
        float right{ 0.0f };
        float bottom{ 0.0f };

        constexpr float Width() const noexcept { return right > left ? (right - left) : 0.0f; }
        constexpr float Height() const noexcept { return bottom > top ? (bottom - top) : 0.0f; }
        constexpr bool Empty() const noexcept { return right <= left || bottom <= top; }
        constexpr bool Contains(float x, float y) const noexcept
        {
            return !Empty() && x >= left && x <= right && y >= top && y <= bottom;
        }
    };

    struct RowLayout
    {
        uint32_t slotId{ 0 };
        std::wstring peerHostId;
        uint64_t hostGeneration{ 0 };
        Phase phase{ Phase::Idle };
        Direction direction{ Direction::None };
        bool isDropFallback{ false };
        CapsuleModel item{};
        RectF rowRect{};
        RectF pauseResumeBtnRect{};     // 仅真实 Running (!Preparing && !Verifying) / Paused 非空
        RectF cancelOrDismissBtnRect{}; // 每行右侧 × 按钮
        RectF actionBtnRect{};          // Completed 接收态的「打开目录」/「打开定位」胶囊按钮
    };

    struct StackLayout
    {
        double dpiScale{ 1.0 };
        int totalCount{ 0 };
        int visibleCount{ 0 };
        int overflowCount{ 0 };
        float bodyWidthDip{ 0.0f };
        float bodyHeightDip{ 0.0f };
        float windowWidthDip{ 0.0f };
        float windowHeightDip{ 0.0f };
        int pixelWidth{ 0 };
        int pixelHeight{ 0 };
        RectF bodyRect{};
        std::vector<RowLayout> rows;
        RectF overflowFooterRect{};
    };

    inline constexpr bool IsPreparing(CapsuleModel const& item) noexcept
    {
        return !item.manifestFinal && item.totalBytes == 0u && item.bytesDone == 0u;
    }

    inline constexpr bool IsVerifying(CapsuleModel const& item) noexcept
    {
        return item.phase == Phase::Running
            && item.manifestFinal
            && item.totalBytes > 0u
            && item.bytesDone >= item.totalBytes;
    }

    // Unknown totals and verification use a segmented track. Only a confirmed
    // completion may override an absent percentage with a full bar.
    inline constexpr std::optional<int> ProgressPercent(CapsuleModel const& item) noexcept
    {
        if (item.phase == Phase::Completed) return 100;
        if (IsVerifying(item) || !item.manifestFinal) return std::nullopt;
        return std::clamp(item.percent, 0, 100);
    }

    inline bool IsFallbackDefaultNoticeModel(CapsuleModel const& model) noexcept
    {
        if (model.phase != Phase::Completed || model.direction != Direction::Receiving)
        {
            return false;
        }
        if (model.fallbackDefaultNotice || model.isDropFallback)
        {
            return true;
        }
        return model.errorMessage.rfind(kFallbackNoticeMarker, 0) == 0;
    }

    inline constexpr bool IsDisplayablePhase(Phase phase) noexcept
    {
        return phase == Phase::Running
            || phase == Phase::Paused
            || phase == Phase::Completed
            || phase == Phase::Failed;
    }

    inline constexpr int PhaseDisplayPriority(Phase phase) noexcept
    {
        switch (phase)
        {
        case Phase::Running: return 0;
        case Phase::Paused: return 1;
        case Phase::Failed: return 2;
        case Phase::Completed: return 3;
        default: return 4;
        }
    }

    // 纯跨平台堆叠胶囊几何布局计算（1 项保持 352×64 DIP，2~3 项纵向堆叠，>3 项附加 24 DIP 溢出汇总栏）
    inline StackLayout ComputeStackLayout(std::vector<CapsuleModel> const& items, double dpiScale = 1.0)
    {
        StackLayout layout{};
        layout.dpiScale = dpiScale > 0.0 ? dpiScale : 1.0;

        std::vector<CapsuleModel> active;
        active.reserve(items.size());
        for (auto const& item : items)
        {
            if (item.visible && IsDisplayablePhase(item.phase))
            {
                active.push_back(item);
            }
        }
        if (active.empty())
        {
            return layout;
        }

        std::stable_sort(active.begin(), active.end(), [](CapsuleModel const& a, CapsuleModel const& b) {
            return PhaseDisplayPriority(a.phase) < PhaseDisplayPriority(b.phase);
        });

        layout.totalCount = static_cast<int>(active.size());
        layout.visibleCount = (std::min)(layout.totalCount, kMaxVisibleCapsuleRows);
        layout.overflowCount = layout.totalCount > kMaxVisibleCapsuleRows
            ? (layout.totalCount - kMaxVisibleCapsuleRows)
            : 0;

        layout.bodyWidthDip = kCapsuleWidthDip;
        layout.bodyHeightDip = static_cast<float>(layout.visibleCount) * kCapsuleRowHeightDip
            + (layout.overflowCount > 0 ? kOverflowFooterHeightDip : 0.0f);
        layout.windowWidthDip = layout.bodyWidthDip + kCapsuleShadowInsetDip * 2.0f;
        layout.windowHeightDip = layout.bodyHeightDip + kCapsuleShadowInsetDip * 2.0f;
        layout.pixelWidth = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(layout.windowWidthDip) * layout.dpiScale)));
        layout.pixelHeight = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(layout.windowHeightDip) * layout.dpiScale)));

        layout.bodyRect = RectF{
            kCapsuleShadowInsetDip,
            kCapsuleShadowInsetDip,
            kCapsuleShadowInsetDip + layout.bodyWidthDip,
            kCapsuleShadowInsetDip + layout.bodyHeightDip
        };

        layout.rows.reserve(static_cast<size_t>(layout.visibleCount));
        for (int i = 0; i < layout.visibleCount; ++i)
        {
            auto const& item = active[static_cast<size_t>(i)];
            float const rowTop = layout.bodyRect.top + static_cast<float>(i) * kCapsuleRowHeightDip;
            float const rowBottom = rowTop + kCapsuleRowHeightDip;

            RowLayout row{};
            row.slotId = item.slotId;
            row.peerHostId = item.peerHostId;
            row.hostGeneration = item.hostGeneration;
            row.phase = item.phase;
            row.direction = item.direction;
            row.isDropFallback = IsFallbackDefaultNoticeModel(item);
            row.item = item;
            row.rowRect = RectF{ layout.bodyRect.left, rowTop, layout.bodyRect.right, rowBottom };

            // 右侧 × 按钮（24×24 DIP）
            row.cancelOrDismissBtnRect = RectF{
                layout.bodyRect.right - 34.0f,
                rowTop + 10.0f,
                layout.bodyRect.right - 10.0f,
                rowTop + 34.0f
            };

            if ((item.phase == Phase::Running && !IsPreparing(item) && !IsVerifying(item))
                || item.phase == Phase::Paused)
            {
                // 暂停/继续圆钮位于 × 左侧（6 DIP 间距，24×24 DIP，严格不重叠）；
                // Preparing 与 100% Verifying 态严禁生成暂停按钮。
                row.pauseResumeBtnRect = RectF{
                    row.cancelOrDismissBtnRect.left - 30.0f,
                    rowTop + 10.0f,
                    row.cancelOrDismissBtnRect.left - 6.0f,
                    rowTop + 34.0f
                };
            }
            else if (item.phase == Phase::Completed && item.direction == Direction::Receiving)
            {
                // 完成接收态右侧「打开目录」/「打开定位」胶囊按钮（62×24 DIP，位于 × 左侧 6 DIP）
                row.actionBtnRect = RectF{
                    row.cancelOrDismissBtnRect.left - 68.0f,
                    rowTop + 10.0f,
                    row.cancelOrDismissBtnRect.left - 6.0f,
                    rowTop + 34.0f
                };
            }

            layout.rows.push_back(std::move(row));
        }

        if (layout.overflowCount > 0)
        {
            float const footerTop = layout.bodyRect.top + static_cast<float>(layout.visibleCount) * kCapsuleRowHeightDip;
            layout.overflowFooterRect = RectF{
                layout.bodyRect.left,
                footerTop,
                layout.bodyRect.right,
                footerTop + kOverflowFooterHeightDip
            };
        }

        return layout;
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

    struct ThemePalette
    {
        uint32_t surfaceArgb{ 0 };
        uint32_t inkArgb{ 0 };
        uint32_t secondaryArgb{ 0 };
        uint32_t hairlineArgb{ 0 };
        uint32_t jadeArgb{ 0 };
        uint32_t emberArgb{ 0 };
        uint32_t amberArgb{ 0 };
        bool isDark{ false };
        bool opaque{ false };
        bool highContrast{ false };
        uint32_t positiveTextArgb{};
        uint32_t warningTextArgb{};
        uint32_t errorTextArgb{};

        bool operator==(ThemePalette const&) const = default;
    };

    class TransferCapsuleHud
    {
    public:
        TransferCapsuleHud();
        ~TransferCapsuleHud();

        TransferCapsuleHud(TransferCapsuleHud const&) = delete;
        TransferCapsuleHud& operator=(TransferCapsuleHud const&) = delete;

        void SetThemePalette(std::optional<ThemePalette> palette);
        void Update(CapsuleModel const& model);
        void Update(StackModel const& model);
        void UpdateStack(std::vector<CapsuleModel> const& items);
        void HideImmediately();
        bool IsVisible() const;

        struct ActionTarget
        {
            uint32_t slotId{ 0 };
            std::wstring peerHostId;
            uint64_t hostGeneration{ 0 };
        };

        std::function<void(uint32_t)> OnPause;
        std::function<void(uint32_t)> OnResume;
        std::function<void(uint32_t)> OnCancel;
        std::function<void(uint32_t)> OnDismiss;
        std::function<void(uint32_t, std::wstring const& /*firstPath*/, std::wstring const& /*destDir*/)> OnOpenFolder;
        std::function<void()> OnOpenMainWindow;

        // Identity-bound callbacks (slotId + peerHostId + hostGeneration) for TransferActionGuard protection;
        // when set, these take precedence over the legacy slotId-only callbacks above.
        std::function<void(ActionTarget const&)> OnPauseGuarded;
        std::function<void(ActionTarget const&)> OnResumeGuarded;
        std::function<void(ActionTarget const&)> OnCancelGuarded;
        std::function<void(ActionTarget const&)> OnDismissGuarded;
        std::function<void(ActionTarget const&, std::wstring const& /*firstPath*/, std::wstring const& /*destDir*/)> OnOpenFolderGuarded;

    private:
#ifdef _WIN32
        enum class HoverPart : int
        {
            None = 0,
            PauseResume = 1,
            CancelOrDismiss = 2,
            Action = 3,
            OverflowFooter = 4,
            RowBody = 5,
        };
        using HitPart = HoverPart;

        struct HitResult
        {
            int rowIndex{ -1 };
            HoverPart part{ HoverPart::None };

            bool operator==(HitResult const&) const = default;
        };

        struct PressedHit
        {
            HitPart part{ HitPart::None };
            uint32_t slotId{ 0 };
            std::wstring peerHostId;
            uint64_t hostGeneration{ 0 };

            bool operator==(PressedHit const&) const = default;
        };

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
        LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

        bool EnsureWindow();
        bool EnsureGraphicsResources();
        bool EnsureBitmapBuffer(int pixelWidth, int pixelHeight);
        void ReleaseBitmapBuffer();

        void RenderAndPresent();
        void DrawScene(ID2D1RenderTarget* rt, float totalW, float totalH);
        void DrawRow(
            ID2D1RenderTarget* rt,
            int rowIndex,
            RowLayout const& row,
            bool dark,
            D2D1_COLOR_F const& ink,
            D2D1_COLOR_F const& titanium,
            D2D1_COLOR_F const& jade,
            D2D1_COLOR_F const& ember,
            D2D1_COLOR_F const& amber,
            D2D1_COLOR_F const& trackBg);
        bool UpdateLayeredAlpha(uint8_t alpha);
        HitResult HitTestClient(int clientX, int clientY) const noexcept;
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
        HitResult m_hover{};
        PressedHit m_pressedHit{};
        bool m_trackingMouse{ false };

        StackLayout m_layout{};
#endif
        std::optional<ThemePalette> m_themePalette;
        std::vector<CapsuleModel> m_items;
    };
} // namespace TransferHud
