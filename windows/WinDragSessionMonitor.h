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
#ifdef _WIN32
    // 遵循系统左右手鼠标主键交换设置（SM_SWAPBUTTON）查询逻辑主键物理按下态
    inline bool IsPrimaryLogicalMouseButtonDown() noexcept
    {
        int const primaryVk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
        return (GetAsyncKeyState(primaryVk) & 0x8000) != 0;
    }
#endif
    inline constexpr size_t kMaxDragCandidateStatItems = 64;
    inline constexpr uint32_t kDragProbeTimeoutMs = 120;
    inline constexpr uint32_t kSafeCancelGuardHoldMs = 20;
    inline constexpr uint32_t kMaxUnconfirmedOleProbeAttempts = 4; // 首次 + 最多 3 次重试
    inline constexpr int kDragProbeRetryMinMovePx = 16;
    inline constexpr uint64_t kDragProbeRetryMinElapsedMs = 80;
    inline constexpr uint64_t kReverseSourceSafetyTimeoutMs = 30000ULL;
    inline constexpr uint64_t kReverseSourceResumeGraceMs = 1500ULL;
    inline constexpr uint64_t kReverseInboundPendingTimeoutMs = 2000ULL;

    // 独立内存域候选拖拽索引（与系统剪贴板、ClipboardStateMachine 完全隔离）
    struct LocalDragCandidateIndex
    {
        uint64_t gestureId{ 0 };
        bool probeCompleted{ false };
        bool oleCaptureConfirmed{ false }; // true 表示已确认处于 OLE DoDragDrop（CLIPBRDWNDCLASS），可终态锁存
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
        uintptr_t captureHwndValue = 0,
        std::optional<bool> oleCaptureConfirmedOpt = std::nullopt)
    {
        LocalDragCandidateIndex out{};
        out.gestureId = gestureId;
        out.probeCompleted = true;
        out.captureHwndValue = captureHwndValue;
        out.oleCaptureConfirmed = oleCaptureConfirmedOpt.value_or(captureHwndValue != 0 || !rawPaths.empty());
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

    // 便携幂等缓存：
    // - 一旦确认 OLE 拖拽（valid=true 或 oleCaptureConfirmed=true）永久锁存，同一 gestureId 下 10× 按放快捷键 O(1) 复用；
    // - 若尚未进入 OLE 拖拽（!oleCaptureConfirmed && !valid），允许在「快捷键再次按下」或「继续拖动 >= 16px / >= 80ms」时
    //   最多重试 3 次（单手势上限 kMaxUnconfirmedOleProbeAttempts=4），避免应用启动 DoDragDrop 稍晚时永久锁死。
    class DragCandidateCache
    {
    public:
        // 返回 true 表示此 gestureId 允许发起探测（首次或未确认 OLE 时的受控重试），并原子记账防并发风暴
        bool TryBeginProbe(
            uint64_t gestureId,
            int curX,
            int curY,
            uint64_t nowMs,
            bool triggerEdge) noexcept
        {
            if (gestureId == 0)
            {
                return false;
            }
            if (m_probedGestureId != gestureId)
            {
                m_probedGestureId = gestureId;
                m_attemptCount = 1;
                m_probeInFlight = true;
                m_terminal = false;
                m_lastSubmitMs = nowMs;
                m_lastSubmitX = curX;
                m_lastSubmitY = curY;
                if (m_cached.has_value() && m_cached->gestureId != gestureId)
                {
                    m_cached.reset();
                }
                return true;
            }

            if (m_terminal || m_probeInFlight)
            {
                return false;
            }
            if (m_attemptCount >= kMaxUnconfirmedOleProbeAttempts)
            {
                return false;
            }

            int64_t const dx = static_cast<int64_t>(curX) - static_cast<int64_t>(m_lastSubmitX);
            int64_t const dy = static_cast<int64_t>(curY) - static_cast<int64_t>(m_lastSubmitY);
            bool const movedEnough = (dx * dx + dy * dy)
                >= (static_cast<int64_t>(kDragProbeRetryMinMovePx) * static_cast<int64_t>(kDragProbeRetryMinMovePx));
            bool const elapsedEnough = (nowMs >= m_lastSubmitMs)
                && ((nowMs - m_lastSubmitMs) >= kDragProbeRetryMinElapsedMs);

            if (!triggerEdge && !movedEnough && !elapsedEnough)
            {
                return false;
            }

            ++m_attemptCount;
            m_probeInFlight = true;
            m_lastSubmitMs = nowMs;
            m_lastSubmitX = curX;
            m_lastSubmitY = curY;
            return true;
        }

        // 兼容旧接口：返回 true 表示此 gestureId 尚未发起过探测（并原子记账为已提交，防风暴）
        bool MarkProbeSubmittedIfNew(uint64_t gestureId) noexcept
        {
            if (gestureId == 0 || m_probedGestureId == gestureId)
            {
                return false;
            }
            return TryBeginProbe(gestureId, 0, 0, 0, false);
        }

        bool StoreResult(LocalDragCandidateIndex candidate)
        {
            if (candidate.gestureId == 0 || candidate.gestureId != m_probedGestureId)
            {
                return false;
            }
            m_probeInFlight = false;
            if (candidate.valid || candidate.oleCaptureConfirmed)
            {
                m_terminal = true;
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
        uint32_t AttemptCount() const noexcept { return m_attemptCount; }
        bool IsProbeInFlight() const noexcept { return m_probeInFlight; }
        bool IsTerminal() const noexcept { return m_terminal; }

        void Invalidate() noexcept
        {
            m_probedGestureId = 0;
            m_attemptCount = 0;
            m_probeInFlight = false;
            m_terminal = false;
            m_lastSubmitMs = 0;
            m_lastSubmitX = 0;
            m_lastSubmitY = 0;
            m_cached.reset();
        }

    private:
        uint64_t m_probedGestureId{ 0 };
        uint32_t m_attemptCount{ 0 };
        bool m_probeInFlight{ false };
        bool m_terminal{ false };
        uint64_t m_lastSubmitMs{ 0 };
        int m_lastSubmitX{ 0 };
        int m_lastSubmitY{ 0 };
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

    // =========================================================================
    // 反向跨设备文件拖拽状态机（ControlledByPeer -> Locked 拖出源端）
    // 纯 C++20 零 Win32 依赖，供 SoftKvmEngine 与便携单测共用
    // =========================================================================
    enum class ReverseSourceDragActionKind : int
    {
        None = 0,
        CommitSourceCancel = 1,       // Path C：主控投放完成，安全取消源端 DoDragDrop，严禁吊销 m_dragFileToken
        Cancel = 2,                   // Path B / 安全取消：吊销 token + 解除停泊 + 安全取消源端 DoDragDrop
        AwaitResumeCrossEnter = 3,    // Path A 第 1 步（收到 resume_source）：吊销 token + 启动 1500ms 保护窗口，绝不取消源端
        ResumeOnCrossEnter = 4,       // Path A 第 2 步（紧随 0x30 CrossEnter）：解除停泊、恢复远端左键拖拽跟踪
        SafetyTimeoutOrDisconnect = 5,// 30s 超时 / resume 1.5s 未见 0x30 / 断连 / 3×Esc / 禁用：吊销并安全取消
    };

    struct SuspendedReverseSourceDragState
    {
        bool active{ false };
        std::string dragId;
        uint32_t kvmSessionId{ 0 };
        std::string token;
        uint64_t gestureId{ 0 };
        uintptr_t captureHwndValue{ 0 };
        int parkedX{ 0 };
        int parkedY{ 0 };
        uint64_t deadlineMs{ 0 };
        bool awaitingResumeCrossEnter{ false };
        uint64_t resumeDeadlineMs{ 0 };
    };

    struct ReverseSourceDragDecision
    {
        ReverseSourceDragActionKind kind{ ReverseSourceDragActionKind::None };
        bool revokeDragToken{ false };
        bool unparkCursor{ false };
        bool runSafeSourceCancel{ false };
        bool restoreRemoteLeftDrag{ false };
        bool resetRemoteDragTracking{ false };
        std::string dragId;
        uint32_t kvmSessionId{ 0 };
        uint64_t gestureId{ 0 };
        uintptr_t captureHwndValue{ 0 };
        int parkedX{ 0 };
        int parkedY{ 0 };
    };

    class SuspendedReverseSourceDragCoordinator
    {
    public:
        bool IsActive() const noexcept { return m_state.active; }
        bool IsAwaitingResumeCrossEnter() const noexcept { return m_state.active && m_state.awaitingResumeCrossEnter; }
        SuspendedReverseSourceDragState const& State() const noexcept { return m_state; }

        void BeginSuspended(SuspendedReverseSourceDragState state, uint64_t nowMs)
        {
            m_state = std::move(state);
            m_state.active = true;
            m_state.deadlineMs = nowMs + kReverseSourceSafetyTimeoutMs;
            m_state.awaitingResumeCrossEnter = false;
            m_state.resumeDeadlineMs = 0;
        }

        // Path C：收到主控发来的 0x2B(action="commit_source_cancel")
        ReverseSourceDragDecision OnCommitSourceCancel(std::string_view dragId)
        {
            ReverseSourceDragDecision d{};
            if (!MatchesActiveDrag(dragId)) return d;
            d.kind = ReverseSourceDragActionKind::CommitSourceCancel;
            d.revokeDragToken = false; // 严禁吊销 m_dragFileToken，保留 30s TTL 供对端 0x25 拉流
            d.unparkCursor = true;
            d.runSafeSourceCancel = true;
            d.resetRemoteDragTracking = true;
            PopulateCommonFields(d);
            m_state = {};
            return d;
        }

        // Path B / 安全中止：收到主控发来的 0x2B(action="cancel")
        ReverseSourceDragDecision OnCancel(std::string_view dragId)
        {
            ReverseSourceDragDecision d{};
            if (!MatchesActiveDrag(dragId)) return d;
            d.kind = ReverseSourceDragActionKind::Cancel;
            d.revokeDragToken = !m_state.awaitingResumeCrossEnter;
            d.unparkCursor = true;
            d.runSafeSourceCancel = true;
            d.resetRemoteDragTracking = true;
            PopulateCommonFields(d);
            m_state = {};
            return d;
        }

        // Path A 第 1 步：收到主控在 0x30 CrossEnter 之前发来的 0x2B(action="resume_source")
        ReverseSourceDragDecision OnResumeSource(std::string_view dragId, uint64_t nowMs)
        {
            ReverseSourceDragDecision d{};
            if (!MatchesActiveDrag(dragId)) return d;
            d.kind = ReverseSourceDragActionKind::AwaitResumeCrossEnter;
            d.revokeDragToken = !m_state.awaitingResumeCrossEnter;
            d.unparkCursor = false;
            d.runSafeSourceCancel = false;
            d.restoreRemoteLeftDrag = false;
            d.resetRemoteDragTracking = false;
            PopulateCommonFields(d);

            m_state.awaitingResumeCrossEnter = true;
            m_state.deadlineMs = 0;
            m_state.resumeDeadlineMs = nowMs + kReverseSourceResumeGraceMs;
            return d;
        }

        // Path A 第 2 步：收到紧随其后的 0x30 KvmCrossEnter
        ReverseSourceDragDecision OnCrossEnterAfterResume(uint32_t newSessionId)
        {
            ReverseSourceDragDecision d{};
            if (!m_state.active || !m_state.awaitingResumeCrossEnter) return d;
            d.kind = ReverseSourceDragActionKind::ResumeOnCrossEnter;
            d.revokeDragToken = false;
            d.unparkCursor = true;
            d.runSafeSourceCancel = false;
            d.restoreRemoteLeftDrag = true;
            d.resetRemoteDragTracking = false;
            PopulateCommonFields(d);
            d.kvmSessionId = newSessionId;
            m_state = {};
            return d;
        }

        // 定时巡检：30s 安全超时或 resume_source 后 1500ms 仍未见 0x30 KvmCrossEnter
        ReverseSourceDragDecision TickTimeout(uint64_t nowMs)
        {
            if (!m_state.active) return {};
            if (m_state.awaitingResumeCrossEnter)
            {
                if (m_state.resumeDeadlineMs > 0 && nowMs >= m_state.resumeDeadlineMs)
                {
                    return OnSafetyTimeoutOrDisconnect();
                }
                return {};
            }
            if (m_state.deadlineMs > 0 && nowMs >= m_state.deadlineMs)
            {
                return OnSafetyTimeoutOrDisconnect();
            }
            return {};
        }

        // 断连 / Reset / SetEnabled(false) / 3×Esc / 超时 / 非 resume 的意外 0x30 CrossEnter
        ReverseSourceDragDecision OnSafetyTimeoutOrDisconnect()
        {
            ReverseSourceDragDecision d{};
            if (!m_state.active) return d;
            d.kind = ReverseSourceDragActionKind::SafetyTimeoutOrDisconnect;
            d.revokeDragToken = !m_state.awaitingResumeCrossEnter;
            d.unparkCursor = true;
            d.runSafeSourceCancel = true;
            d.resetRemoteDragTracking = true;
            PopulateCommonFields(d);
            m_state = {};
            return d;
        }

        void Reset() noexcept { m_state = {}; }

    private:
        bool MatchesActiveDrag(std::string_view dragId) const noexcept
        {
            return m_state.active && (dragId.empty() || dragId == m_state.dragId);
        }

        void PopulateCommonFields(ReverseSourceDragDecision& d) const
        {
            d.dragId = m_state.dragId;
            d.kvmSessionId = m_state.kvmSessionId;
            d.gestureId = m_state.gestureId;
            d.captureHwndValue = m_state.captureHwndValue;
            d.parkedX = m_state.parkedX;
            d.parkedY = m_state.parkedY;
        }

        SuspendedReverseSourceDragState m_state{};
    };

    // 便携校验：主控端接收 0x2B(action="enter") 反向入站拖拽载荷合法性
    inline bool IsValidReverseInboundDragEnterPayload(
        ClipboardSync::DragSessionSyncPayload const& pkt,
        uint32_t activeKvmSessionId) noexcept
    {
        if (pkt.action != "enter" || pkt.dragId.empty())
        {
            return false;
        }
        if (pkt.token.empty() || pkt.items.empty())
        {
            return false;
        }
        if (pkt.kvmSessionId != 0 && pkt.kvmSessionId != activeKvmSessionId)
        {
            return false;
        }
        return true;
    }

    // =========================================================================
    // 对称主控端反向入站拖拽协调器（CrossedToPeer -> ArmedLocal 作为接收端）
    // 纯 C++20 零 Win32 依赖，供 SoftKvmEngine 与便携单测共用
    // =========================================================================
    enum class ReverseInboundDragPhase : int
    {
        Idle = 0,
        PendingCrossLeave = 1,
        ActiveInArmedLocal = 2,
    };

    enum class ReverseInboundDragActionKind : int
    {
        None = 0,
        Activated = 1,          // 0x31 到达且快捷键+物理左键均按住 -> 激活徽标跟随
        AbortInFlight = 2,      // 0x31 到达时已松快捷键或左键 -> 立即回复 0x2B(cancel) + 武装吞左键抬起
        PathAResumeSource = 3,  // 重新跨回 CrossedToPeer -> 先发 0x2B(resume_source) 再发 0x30
        PathBTriggerCancel = 4, // 提前松开快捷键 -> 隐藏徽标 + 吞左键抬起 + 发 0x2B(cancel)
        PathCCommitDrop = 5,    // 保持快捷键松开物理左键 -> 吞 WM_LBUTTONUP + 发 0x2B(commit_source_cancel) + 拉流
        RemoteCanceled = 6,     // 收到对端 0x2B(cancel)
        SafetyAbort = 7,        // 断连 / 3×Esc / 锁屏 / 禁用 / 挂起超时
    };

    struct ReverseInboundDragDecision
    {
        ReverseInboundDragActionKind kind{ ReverseInboundDragActionKind::None };
        bool showDragBadge{ false };
        bool hideDragBadge{ false };
        bool sendDragCancel{ false };
        bool sendResumeSource{ false };
        bool sendCommitSourceCancel{ false };
        bool triggerDropReceive{ false };
        bool swallowPhysicalLeftUpNow{ false };
        bool armConsumeSubsequentPhysicalLeftUp{ false };
        std::optional<ClipboardSync::DragSessionSyncPayload> payload;
        std::string dragId;
        uint32_t kvmSessionId{ 0 };
    };

    class ReverseInboundDragCoordinator
    {
    public:
        ReverseInboundDragPhase Phase() const noexcept { return m_phase; }
        bool IsPending() const noexcept { return m_phase == ReverseInboundDragPhase::PendingCrossLeave; }
        bool IsActive() const noexcept { return m_phase == ReverseInboundDragPhase::ActiveInArmedLocal; }
        bool HasPendingOrActive() const noexcept { return m_phase != ReverseInboundDragPhase::Idle; }
        bool ShouldConsumePhysicalLeftUp() const noexcept { return m_consumePhysicalLeftUp; }
        std::optional<ClipboardSync::DragSessionSyncPayload> const& Payload() const noexcept { return m_payload; }

        // 主控端在 CrossedToPeer 期间收到对端 0x2B(action="enter")
        void OnRemoteEnterWhileCrossed(ClipboardSync::DragSessionSyncPayload payload, uint64_t nowMs)
        {
            m_phase = ReverseInboundDragPhase::PendingCrossLeave;
            m_payload = std::move(payload);
            m_pendingDeadlineMs = nowMs + kReverseInboundPendingTimeoutMs;
            m_consumePhysicalLeftUp = false;
        }

        // 紧随其后的 0x31 KvmCrossLeave 到达
        ReverseInboundDragDecision OnRemoteCrossLeave(bool triggerHeld, bool physicalLeftDown)
        {
            ReverseInboundDragDecision d{};
            if (m_phase != ReverseInboundDragPhase::PendingCrossLeave || !m_payload.has_value())
            {
                return d;
            }
            d.dragId = m_payload->dragId;
            d.kvmSessionId = m_payload->kvmSessionId;
            if (triggerHeld && physicalLeftDown)
            {
                m_phase = ReverseInboundDragPhase::ActiveInArmedLocal;
                m_pendingDeadlineMs = 0;
                d.kind = ReverseInboundDragActionKind::Activated;
                d.showDragBadge = true;
                d.payload = m_payload;
                return d;
            }

            d.kind = ReverseInboundDragActionKind::AbortInFlight;
            d.hideDragBadge = true;
            d.sendDragCancel = true;
            d.armConsumeSubsequentPhysicalLeftUp = physicalLeftDown;
            m_consumePhysicalLeftUp = physicalLeftDown;
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // Path A：激活期间重新跨回 CrossedToPeer（发 resume_source 严格先于 0x30 CrossEnter）
        ReverseInboundDragDecision OnRecrossToPeer(uint32_t newSessionId)
        {
            ReverseInboundDragDecision d{};
            if (m_phase != ReverseInboundDragPhase::ActiveInArmedLocal || !m_payload.has_value())
            {
                return d;
            }
            d.kind = ReverseInboundDragActionKind::PathAResumeSource;
            d.hideDragBadge = true;
            d.sendResumeSource = true;
            d.dragId = m_payload->dragId;
            d.kvmSessionId = (newSessionId != 0) ? newSessionId : m_payload->kvmSessionId;
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // Path B：激活期间提前松开跨屏触发键
        ReverseInboundDragDecision OnTriggerReleased()
        {
            ReverseInboundDragDecision d{};
            if (m_phase != ReverseInboundDragPhase::ActiveInArmedLocal || !m_payload.has_value())
            {
                return d;
            }
            d.kind = ReverseInboundDragActionKind::PathBTriggerCancel;
            d.hideDragBadge = true;
            d.sendDragCancel = true;
            d.armConsumeSubsequentPhysicalLeftUp = true;
            d.dragId = m_payload->dragId;
            d.kvmSessionId = m_payload->kvmSessionId;
            m_consumePhysicalLeftUp = true;
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // Path C：激活期间保持触发键并松开物理左键
        ReverseInboundDragDecision OnPhysicalLeftUp()
        {
            ReverseInboundDragDecision d{};
            if (m_phase != ReverseInboundDragPhase::ActiveInArmedLocal || !m_payload.has_value())
            {
                return d;
            }
            d.kind = ReverseInboundDragActionKind::PathCCommitDrop;
            d.hideDragBadge = true;
            d.sendCommitSourceCancel = true;
            d.triggerDropReceive = true;
            d.swallowPhysicalLeftUpNow = true;
            d.payload = *m_payload;
            d.dragId = m_payload->dragId;
            d.kvmSessionId = m_payload->kvmSessionId;
            m_consumePhysicalLeftUp = false;
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // 对端发来 0x2B(action="cancel")
        ReverseInboundDragDecision OnRemoteCancel(std::string_view dragId)
        {
            ReverseInboundDragDecision d{};
            if (m_phase == ReverseInboundDragPhase::Idle || !m_payload.has_value())
            {
                return d;
            }
            if (!dragId.empty() && dragId != m_payload->dragId)
            {
                return d;
            }
            d.kind = ReverseInboundDragActionKind::RemoteCanceled;
            d.hideDragBadge = true;
            d.dragId = m_payload->dragId;
            d.kvmSessionId = m_payload->kvmSessionId;
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // 断连 / 3×Esc / 锁屏 / 禁用 / 角色切换兜底
        ReverseInboundDragDecision OnSafetyAbort(bool physicalLeftStillHeld)
        {
            ReverseInboundDragDecision d{};
            if (m_phase == ReverseInboundDragPhase::Idle || !m_payload.has_value())
            {
                return d;
            }
            d.kind = ReverseInboundDragActionKind::SafetyAbort;
            d.hideDragBadge = true;
            d.sendDragCancel = true;
            d.armConsumeSubsequentPhysicalLeftUp = physicalLeftStillHeld;
            d.dragId = m_payload->dragId;
            d.kvmSessionId = m_payload->kvmSessionId;
            if (physicalLeftStillHeld)
            {
                m_consumePhysicalLeftUp = true;
            }
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            return d;
        }

        // PendingCrossLeave 超时巡检（收到 0x2B(enter) 后 2s 内未收到 0x31）
        ReverseInboundDragDecision TickPendingTimeout(uint64_t nowMs)
        {
            if (m_phase == ReverseInboundDragPhase::PendingCrossLeave
                && m_pendingDeadlineMs > 0
                && nowMs >= m_pendingDeadlineMs)
            {
                return OnSafetyAbort(/*physicalLeftStillHeld=*/false);
            }
            return {};
        }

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
            m_phase = ReverseInboundDragPhase::Idle;
            m_payload.reset();
            m_pendingDeadlineMs = 0;
            m_consumePhysicalLeftUp = false;
        }

    private:
        ReverseInboundDragPhase m_phase{ ReverseInboundDragPhase::Idle };
        std::optional<ClipboardSync::DragSessionSyncPayload> m_payload;
        uint64_t m_pendingDeadlineMs{ 0 };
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

        // <5µs 零锁/免 COM 边沿提交：由 WH_MOUSE_LL 或受控态注入路径调用；按 (gestureId, probeAttempt) 幂等去重
        void RequestProbeAsync(
            uint64_t gestureId,
            int startX,
            int startY,
            int curX,
            int curY,
            bool isRemote = false,
            uint32_t probeAttempt = 1) noexcept;

        // 取消当前进行中探测并清空 gestureId 缓存（未跨屏 WM_LBUTTONUP 时调用）
        void CancelAndInvalidateGesture() noexcept;

        // 在独立辅助 STA 线程异步执行无开始菜单副作用的源端安全取消序列：
        // 1) 在 parkedPt 下短暂垫 2×2px 无 IDropTarget 惰性护栏窗
        // 2) 向 CLIPBRDWNDCLASS 捕获窗直投 WM_KEYDOWN(VK_ESCAPE, 0x00010001) + WM_CANCELMODE
        // 3) 经 injectThread 注入带 kSelfInjectedExtraInfo 的 MOUSEEVENTF_LEFTUP
        // 4) 保持护栏窗 20ms 后销毁
        void ExecuteSafeSourceCancelAsync(
            uintptr_t captureHwndValue,
            int parkedX,
            int parkedY,
            bool injectSyntheticLeftUp = true) noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
} // namespace SoftKvm
