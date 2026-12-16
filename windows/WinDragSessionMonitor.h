#pragma once

// MiDisplay Wave 3 方案 #2 + #4 Windows 零注入源端拖拽探测器与独立内存索引域：
// - 严禁 DLL 注入、严禁合成 Ctrl+C、严禁 OpenClipboard；
// - 严禁在 WH_MOUSE_LL 或 stateMutex 内执行 COM / Shell / 文件系统 IO；
// - 常驻独立 STA 线程（OleInitialize / COINIT_APARTMENTTHREADED + 轻消息泵 + 80ms 超时守卫）：
//   1) GetGUIThreadInfo 校验 hwndCapture 类名为 CLIPBRDWNDCLASS（100% 区分真实 OLE DoDragDrop 与框选/标题栏拖动）
//   2) 层 1 快路径（<4ms）：Explorer (CabinetWClass/ExploreWClass 含 Win11 ShellTabWindowClass) 与桌面 (SWC_DESKTOP)
//      经 IShellWindows -> IShellBrowser -> IShellView::GetItemObject(SVGIO_SELECTION) 读取 CF_HDROP
//   3) 层 2 通用兜底（Everything / 微信 / 第三方文件管理器）：光标下短暂置顶 2×2px alpha=1/255 官方 COM RegisterDragDrop
//      探针窗 + (+0,+0) 自标移动，于 IDropTarget::DragEnter(DROPEFFECT_COPY) 读取 CF_HDROP 后立即 Revoke 并销毁
// - LocalDragCandidateIndex 以 gestureId 为幂等键缓存顶层前 64 项单次非递归 stat 与 10 类统一图标；
//   同一手势反复按放跨屏键 10 次 O(1) 复用缓存（0 磁盘 IO、0 COM RPC、0 网络包、0 剪贴板变动）。

#include "ClipboardSyncProtocol.h"
#include "SoftKvmProtocol.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace SoftKvm
{
    inline constexpr size_t kMaxDragCandidateStatItems = 64;
    inline constexpr uint32_t kDragProbeTimeoutMs = 80;
    inline constexpr uint32_t kSafeCancelGuardHoldMs = 20;

    // 独立内存域候选拖拽索引（与系统剪贴板、ClipboardStateMachine 完全隔离）
    struct LocalDragCandidateIndex
    {
        uint64_t gestureId{ 0 };
        bool probeCompleted{ false };
        bool valid{ false };
        bool hasDirectories{ false };
        int itemCount{ 0 };
        uint64_t knownBytes{ 0 };
        ClipboardSync::DragFileIconKind iconKind{ ClipboardSync::DragFileIconKind::Generic };
        std::vector<std::filesystem::path> paths;
        std::vector<ClipboardSync::RemoteFileTopEntry> topEntries;
        uintptr_t captureHwndValue{ 0 }; // CLIPBRDWNDCLASS HWND，供延迟取消直投 WM_KEYDOWN(VK_ESCAPE) + WM_CANCELMODE
    };

    // 便携纯函数：根据顶层路径列表构建 LocalDragCandidateIndex（仅对前 64 项执行单次非递归 stat）
    inline LocalDragCandidateIndex BuildDragCandidateIndexFromPaths(
        uint64_t gestureId,
        std::vector<std::filesystem::path> const& rawPaths,
        uintptr_t captureHwndValue = 0)
    {
        LocalDragCandidateIndex out{};
        out.gestureId = gestureId;
        out.probeCompleted = true;
        out.captureHwndValue = captureHwndValue;
        if (gestureId == 0 || rawPaths.empty())
        {
            out.valid = false;
            return out;
        }

        out.paths.reserve(rawPaths.size());
        std::vector<ClipboardSync::FileIndexItem> iconItems;
        size_t const statLimit = (std::min)(rawPaths.size(), kMaxDragCandidateStatItems);
        iconItems.reserve(statLimit);
        out.topEntries.reserve(statLimit);

        for (size_t i = 0; i < rawPaths.size(); ++i)
        {
            auto const& p = rawPaths[i];
            if (p.empty()) continue;
            out.paths.push_back(p);

            if (out.topEntries.size() < kMaxDragCandidateStatItems)
            {
                bool isDir = false;
                uint64_t sizeBytes = 0;
#ifdef _WIN32
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                std::wstring wide = p.wstring();
                if (!wide.empty() && GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &fad) != FALSE)
                {
                    isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    if (!isDir)
                    {
                        ULARGE_INTEGER sz{};
                        sz.LowPart = fad.nFileSizeLow;
                        sz.HighPart = fad.nFileSizeHigh;
                        sizeBytes = static_cast<uint64_t>(sz.QuadPart);
                    }
                }
#else
                std::error_code ec;
                auto st = std::filesystem::symlink_status(p, ec);
                if (!ec)
                {
                    if (std::filesystem::is_symlink(st))
                    {
                        auto targetSt = std::filesystem::status(p, ec);
                        if (!ec) st = targetSt;
                    }
                    isDir = std::filesystem::is_directory(st);
                    if (!isDir && std::filesystem::is_regular_file(st))
                    {
                        auto sz = std::filesystem::file_size(p, ec);
                        if (!ec) sizeBytes = static_cast<uint64_t>(sz);
                    }
                }
#endif
                std::string nameUtf8 = ClipboardSync::FsPathToUtf8(p.filename());
                if (nameUtf8.empty())
                {
                    nameUtf8 = ClipboardSync::FsPathToUtf8(p);
                }

                if (isDir)
                {
                    out.hasDirectories = true;
                }
                else
                {
                    out.knownBytes += sizeBytes;
                }

                ClipboardSync::RemoteFileTopEntry top{};
                top.name = nameUtf8;
                top.isDir = isDir;
                top.sizeBytes = sizeBytes;
                out.topEntries.push_back(top);

                ClipboardSync::FileIndexItem item{};
                item.name = std::move(nameUtf8);
                item.isDir = isDir;
                item.sizeBytes = sizeBytes;
                iconItems.push_back(std::move(item));
            }
        }

        out.itemCount = static_cast<int>(out.paths.size());
        if (out.itemCount <= 0)
        {
            out.valid = false;
            return out;
        }
        out.iconKind = ClipboardSync::ResolveDragFileIconKind(iconItems);
        out.valid = true;
        return out;
    }

    // 便携幂等缓存：同一 gestureId 下 10× 按放快捷键 O(1) 复用，0 重复探测 / 0 IO / 0 剪贴板写入
    class DragCandidateCache
    {
    public:
        // 返回 true 表示此 gestureId 尚未发起过探测（并原子记账为已提交，防风暴）
        bool MarkProbeSubmittedIfNew(uint64_t gestureId) noexcept
        {
            if (gestureId == 0 || m_probedGestureId == gestureId)
            {
                return false;
            }
            m_probedGestureId = gestureId;
            if (m_cached.has_value() && m_cached->gestureId != gestureId)
            {
                m_cached.reset();
            }
            return true;
        }

        bool StoreResult(LocalDragCandidateIndex candidate)
        {
            if (candidate.gestureId == 0 || candidate.gestureId != m_probedGestureId)
            {
                return false;
            }
            m_cached = std::move(candidate);
            return true;
        }

        std::optional<LocalDragCandidateIndex> GetIfMatches(uint64_t gestureId) const
        {
            if (gestureId == 0 || !m_cached.has_value() || m_cached->gestureId != gestureId)
            {
                return std::nullopt;
            }
            return m_cached;
        }

        bool HasValidCandidate(uint64_t gestureId) const noexcept
        {
            return gestureId != 0
                && m_cached.has_value()
                && m_cached->gestureId == gestureId
                && m_cached->valid;
        }

        uint64_t ProbedGestureId() const noexcept { return m_probedGestureId; }

        void Invalidate() noexcept
        {
            m_probedGestureId = 0;
            m_cached.reset();
        }

    private:
        uint64_t m_probedGestureId{ 0 };
        std::optional<LocalDragCandidateIndex> m_cached;
    };

    // 延迟取消（Deferred Source-Drag Cancellation）三路闭环纯状态决策机（供 SoftKvmEngine 与便携单测共用）
    enum class DeferredDragTransitionKind : int
    {
        None = 0,
        CrossedEnter = 1,      // 跨入对端：保持源端 OLE 挂起，签发独立 m_dragFileToken + 发 0x2B(enter)
        PathAReturnSource = 2, // 路径 A：拖错拉回源端，发 0x2B(cancel) + 撤 token，保留本地左键无缝续接源端 DoDragDrop
        PathBTriggerAbort = 3, // 路径 B：跨入对端后先松开跨屏键，发 0x2B(cancel) + 撤 token + 安全取消源端 + 吞后续物理 LeftUp
        PathCCommitDrop = 4,   // 路径 C：跨入对端后按住跨屏键松开左键，吞 LeftUp + 发 0x2C + 安全取消源端（保留 token 30s 供拉流）
        SafetyAbort = 5,       // 断连 / 3×Esc / 锁屏 / 切角兜底：无条件发 cancel + 撤 token + 安全取消源端
    };

    struct CrossedDragSessionState
    {
        bool active{ false };
        std::string dragId;
        std::string token;
        uint32_t kvmSessionId{ 0 };
        uint64_t gestureId{ 0 };
        uintptr_t captureHwndValue{ 0 };
        int parkedX{ 0 };
        int parkedY{ 0 };
        ClipboardSync::DragFileIconKind iconKind{ ClipboardSync::DragFileIconKind::Generic };
        int itemCount{ 0 };
        bool hasDirectories{ false };
        uint64_t knownBytes{ 0 };
        std::vector<std::filesystem::path> paths;
        std::vector<ClipboardSync::RemoteFileTopEntry> topEntries;
    };

    struct DeferredDragDecision
    {
        DeferredDragTransitionKind kind{ DeferredDragTransitionKind::None };
        bool sendDragCancel{ false };
        bool sendDragCommit{ false };
        bool revokeDragToken{ false };
        bool runSafeSourceCancel{ false };
        bool preserveLocalLeftDrag{ false };
        bool swallowPhysicalLeftUpNow{ false };
        bool armConsumeSubsequentPhysicalLeftUp{ false };
        std::string dragId;
        uint32_t kvmSessionId{ 0 };
        uintptr_t captureHwndValue{ 0 };
        int parkedX{ 0 };
        int parkedY{ 0 };
    };

    class DeferredSourceDragCoordinator
    {
    public:
        bool IsCrossedDragActive() const noexcept { return m_session.active; }
        bool ShouldConsumePhysicalLeftUp() const noexcept { return m_consumePhysicalLeftUp; }
        CrossedDragSessionState const& ActiveSession() const noexcept { return m_session; }

        void BeginCrossedDrag(CrossedDragSessionState session)
        {
            m_session = std::move(session);
            m_session.active = true;
            m_consumePhysicalLeftUp = false;
        }

        // 路径 A：收到对端 0x31 CrossLeave 返回源端（用户仍按住左键与跨屏键）
        DeferredDragDecision OnReturnedToSourceViaCrossLeave()
        {
            DeferredDragDecision d{};
            if (!m_session.active) return d;
            d.kind = DeferredDragTransitionKind::PathAReturnSource;
            d.sendDragCancel = true;
            d.revokeDragToken = true;
            d.runSafeSourceCancel = false;
            d.preserveLocalLeftDrag = true;
            d.dragId = m_session.dragId;
            d.kvmSessionId = m_session.kvmSessionId;
            m_session = {};
            return d;
        }

        // 路径 B：跨入对端后，松左键前先松开跨屏快捷键（反悔放弃）
        DeferredDragDecision OnTriggerReleasedWhileCrossed()
        {
            DeferredDragDecision d{};
            if (!m_session.active) return d;
            d.kind = DeferredDragTransitionKind::PathBTriggerAbort;
            d.sendDragCancel = true;
            d.revokeDragToken = true;
            d.runSafeSourceCancel = true;
            d.preserveLocalLeftDrag = false;
            d.armConsumeSubsequentPhysicalLeftUp = true;
            d.dragId = m_session.dragId;
            d.kvmSessionId = m_session.kvmSessionId;
            d.captureHwndValue = m_session.captureHwndValue;
            d.parkedX = m_session.parkedX;
            d.parkedY = m_session.parkedY;
            m_consumePhysicalLeftUp = true;
            m_session = {};
            return d;
        }

        // 路径 C：跨入对端后，保持按住跨屏键并松开左键（正式复制投放）
        DeferredDragDecision OnPhysicalLeftUpWhileCrossed()
        {
            DeferredDragDecision d{};
            if (!m_session.active) return d;
            d.kind = DeferredDragTransitionKind::PathCCommitDrop;
            d.sendDragCommit = true;
            d.revokeDragToken = false; // 保留独立 m_dragFileToken 30s 供对端 0x25 FilePullRequest 拉流
            d.runSafeSourceCancel = true;
            d.swallowPhysicalLeftUpNow = true;
            d.dragId = m_session.dragId;
            d.kvmSessionId = m_session.kvmSessionId;
            d.captureHwndValue = m_session.captureHwndValue;
            d.parkedX = m_session.parkedX;
            d.parkedY = m_session.parkedY;
            m_consumePhysicalLeftUp = false;
            m_session = {};
            return d;
        }

        // 断连 / 3×Esc / 锁屏 / 切角 / 退出兜底
        DeferredDragDecision OnAbortOrDisconnect(bool physicalLeftStillHeld)
        {
            DeferredDragDecision d{};
            if (!m_session.active) return d;
            d.kind = DeferredDragTransitionKind::SafetyAbort;
            d.sendDragCancel = true;
            d.revokeDragToken = true;
            d.runSafeSourceCancel = true;
            d.armConsumeSubsequentPhysicalLeftUp = physicalLeftStillHeld;
            d.dragId = m_session.dragId;
            d.kvmSessionId = m_session.kvmSessionId;
            d.captureHwndValue = m_session.captureHwndValue;
            d.parkedX = m_session.parkedX;
            d.parkedY = m_session.parkedY;
            if (physicalLeftStillHeld)
            {
                m_consumePhysicalLeftUp = true;
            }
            m_session = {};
            return d;
        }

        // 吞掉路径 B 或安全中止后用户真正松开物理左键产生的孤儿 WM_LBUTTONUP
        bool ConsumePendingPhysicalLeftUp() noexcept
        {
            if (!m_consumePhysicalLeftUp) return false;
            m_consumePhysicalLeftUp = false;
            return true;
        }

        void ClearPendingLeftUpOnNewLeftDown() noexcept
        {
            m_consumePhysicalLeftUp = false;
        }

        void ResetAll() noexcept
        {
            m_session = {};
            m_consumePhysicalLeftUp = false;
        }

    private:
        CrossedDragSessionState m_session{};
        bool m_consumePhysicalLeftUp{ false };
    };

    // 常驻 STA 线程零注入拖拽探测器 + 安全源端取消辅助执行器
    class WinDragSessionMonitor
    {
    public:
        using ProbeCompletedCallback = std::function<void(LocalDragCandidateIndex const&)>;
        using InjectSyntheticLeftUpCallback = std::function<void()>;

        WinDragSessionMonitor();
        ~WinDragSessionMonitor();

        WinDragSessionMonitor(WinDragSessionMonitor const&) = delete;
        WinDragSessionMonitor& operator=(WinDragSessionMonitor const&) = delete;

        bool Start(
            ProbeCompletedCallback onProbeCompleted,
            InjectSyntheticLeftUpCallback onInjectSyntheticLeftUp);
        void Stop();

        // <5µs 零锁/免 COM 边沿提交：由 WH_MOUSE_LL 或触发态更新路径调用；同 gestureId 自动幂等去重
        void RequestProbeAsync(uint64_t gestureId, int startX, int startY, int curX, int curY) noexcept;

        // 取消当前进行中探测并清空 gestureId 缓存（未跨屏 WM_LBUTTONUP 时调用）
        void CancelAndInvalidateGesture() noexcept;

        // 在独立辅助 STA 线程异步执行无开始菜单副作用的源端安全取消序列：
        // 1) 在 parkedPt 下短暂垫 2×2px 无 IDropTarget 惰性护栏窗
        // 2) 向 CLIPBRDWNDCLASS 捕获窗直投 WM_KEYDOWN(VK_ESCAPE, 0x00010001) + WM_CANCELMODE
        // 3) 经 injectThread 注入带 kSelfInjectedExtraInfo 的 MOUSEEVENTF_LEFTUP
        // 4) 保持护栏窗 20ms 后销毁
        void ExecuteSafeSourceCancelAsync(uintptr_t captureHwndValue, int parkedX, int parkedY) noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace SoftKvm
