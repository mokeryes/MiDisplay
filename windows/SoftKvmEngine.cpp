#include "SoftKvmEngine.h"
#include "RustKvmBatch.h"
#include "InputServiceClient.h"
#include "InputServiceProtocol.h"
#include "VolumeKeyPolicy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#include "AppLogger.h"
#include "Util.h"
#include "WinDragSessionMonitor.h"
#include <windows.h>
#include <wtsapi32.h>
#pragma comment(lib, "wtsapi32.lib")

namespace SoftKvm
{
    namespace
    {
        constexpr wchar_t kHiddenWindowClass[] = L"MiDisplaySoftKvmWorkerWindow";
        constexpr wchar_t kCursorParkingShieldClass[] = L"MiDisplaySoftKvmCursorShield";
        constexpr UINT kMsgApplyVisual = WM_APP + 210;
        constexpr UINT kMsgApplyCursorLock = WM_APP + 211;
        constexpr UINT kMsgWarpCursor = WM_APP + 212;
        constexpr UINT kMsgRefreshHooks = WM_APP + 213;
        constexpr UINT kMsgMoveHalo = WM_APP + 214;
        constexpr UINT kMsgFlushOutbound = WM_APP + 215;
        constexpr UINT kMsgFlushCalibrationEvents = WM_APP + 216;
        constexpr UINT kMsgDragProbeReady = WM_APP + 217;
        constexpr UINT kMsgUpdateEdgeGlow = WM_APP + 218;
        constexpr UINT kMsgShowCrossingToast = WM_APP + 219;
        constexpr UINT kMsgProcessRelayedHooks = WM_APP + 220;
        constexpr UINT kMsgSyncServicePolicy = WM_APP + 221;
        constexpr UINT kMsgServiceStatusChanged = WM_APP + 222;
        constexpr UINT kMsgArmKeyMergeTimer = WM_APP + 223;
        constexpr UINT kMsgSyncCursorShield = WM_APP + 224;
        constexpr UINT kMsgMouseSourceChanged = WM_APP + 225;
        constexpr size_t kMaxRelayedHookQueueSize = 512u;

        inline constexpr bool IsLocalFocusReceivableState(KvmState st) noexcept
        {
            return st == KvmState::PooledLocalFocus || st == KvmState::ControlledByPeer;
        }

        inline constexpr uint8_t MouseButtonMaskBit(MouseButtonCode btn) noexcept
        {
            switch (btn)
            {
            case MouseButtonCode::Left:    return 0x01u;
            case MouseButtonCode::Right:   return 0x02u;
            case MouseButtonCode::Middle:  return 0x04u;
            case MouseButtonCode::Back:    return 0x08u;
            case MouseButtonCode::Forward: return 0x10u;
            }
            return 0u;
        }

        inline int64_t ComputeHookEventMonoUs(DWORD llHookTimeMs, int64_t& lastMonoUs) noexcept
        {
            int64_t const entryUs = PeerProtocol::MonotonicNowUs();
            int32_t const rawDwellMs = static_cast<int32_t>(::GetTickCount() - llHookTimeMs);
            int64_t const dwellMs = (rawDwellMs > 0)
                ? static_cast<int64_t>((std::min)(rawDwellMs, 50))
                : 0LL;
            int64_t eventUs = entryUs - dwellMs * 1'000LL;
            if (eventUs < lastMonoUs)
            {
                eventUs = lastMonoUs;
            }
            lastMonoUs = eventUs;
            return eventUs;
        }

        constexpr double kInjectFastPathGuardBandDip = 48.0;
        constexpr uint32_t kInjectFastPathReconcileFrames = 64u;

        // 保守计算点 (x, y) 到所有活跃跨机重叠接缝线段的最短欧氏距离（DIP）；空接缝返回极大值
        double ComputeMinDistanceToCrossSeamsDip(
            double x,
            double y,
            std::vector<ResolvedCrossingGeometry> const& geoms) noexcept
        {
            if (geoms.empty() || !std::isfinite(x) || !std::isfinite(y))
            {
                return 1e9;
            }
            double minDist = 1e9;
            for (auto const& g : geoms)
            {
                if (!g.valid) continue;
                double const s0 = (std::min)(g.LocalSeamStart(), g.LocalSeamEnd());
                double const s1 = (std::max)(g.LocalSeamStart(), g.LocalSeamEnd());
                if ((s1 - s0) < 1.0) continue;

                double dx = 0.0;
                double dy = 0.0;
                switch (g.localExitEdge)
                {
                case PeerLayout::AdjacencyEdge::Left:
                {
                    double const ex = g.localDisplay.boundsX;
                    dx = std::fabs(x - ex);
                    dy = (y < s0) ? (s0 - y) : (y > s1 ? (y - s1) : 0.0);
                    break;
                }
                case PeerLayout::AdjacencyEdge::Right:
                {
                    double const ex = g.localDisplay.boundsX + g.localDisplay.boundsW;
                    dx = std::fabs(x - ex);
                    dy = (y < s0) ? (s0 - y) : (y > s1 ? (y - s1) : 0.0);
                    break;
                }
                case PeerLayout::AdjacencyEdge::Top:
                {
                    double const ey = g.localDisplay.boundsY;
                    dx = (x < s0) ? (s0 - x) : (x > s1 ? (x - s1) : 0.0);
                    dy = std::fabs(y - ey);
                    break;
                }
                case PeerLayout::AdjacencyEdge::Bottom:
                {
                    double const ey = g.localDisplay.boundsY + g.localDisplay.boundsH;
                    dx = (x < s0) ? (s0 - x) : (x > s1 ? (x - s1) : 0.0);
                    dy = std::fabs(y - ey);
                    break;
                }
                }
                double const d = std::hypot(dx, dy);
                if (d < minDist) minDist = d;
            }
            return minDist;
        }

        uint8_t QuantizeEdgeGlowAlpha(EdgeGlowEvaluation const& eval) noexcept
        {
            if (!eval.visible || eval.alpha <= 0.001f) return 0;
            return static_cast<uint8_t>(std::clamp(std::lround(static_cast<double>(eval.alpha) * 255.0), 1L, 255L));
        }

        struct CrossingToastRequest
        {
            std::wstring title;
            std::wstring subtitle;
            bool active{ false };
            bool isWarning{ false };
        };

        std::wstring EmergencyReclaimItemDisplayNameW(std::string_view item)
        {
            if (item == "crossing") return L"共享键鼠跨屏";
            if (item == "cursor_lock") return L"当前屏幕锁定";
            if (item == "held_inputs") return L"按住的键鼠按键";
            if (item == "drag") return L"跨设备拖拽";
            return {};
        }

        std::wstring ResolveEmergencyReclaimInitiatorLabelW(
            CrossingNotification const& notif,
            std::string const& localHostId)
        {
            bool const hasInitiatorHost = notif.initiatorHostId.has_value() && !notif.initiatorHostId->empty();
            if (hasInitiatorHost && !localHostId.empty()
                && UnifiedEventPrecedence::CompareAsciiLower(*notif.initiatorHostId, localHostId) == 0)
            {
                return L"Windows（本机）";
            }
            if (notif.initiatorOs.has_value())
            {
                std::string const normOs = PeerProtocol::NormalizeOsTag(*notif.initiatorOs);
                if (normOs == "macos") return L"Mac";
                if (normOs == "windows") return L"Windows";
            }
            return L"对端设备";
        }

        CrossingToastRequest FormatCrossingToast(
            CrossingNotification const& notif,
            std::string const& focusHostNameUtf8,
            std::string const& localHostId = {},
            bool isLocalInRemoteFocus = false)
        {
            CrossingToastRequest req{};
            std::wstring const peerNameW = focusHostNameUtf8.empty()
                ? std::wstring(L"对端设备")
                : Util::Utf8ToWide(focusHostNameUtf8);
            std::wstring const hostNameW = focusHostNameUtf8.empty()
                ? std::wstring(L"当前屏幕")
                : Util::Utf8ToWide(focusHostNameUtf8);

            switch (notif.kind)
            {
            case CrossingNotificationKind::Activated:
                if (isLocalInRemoteFocus)
                {
                    req.title = L"键鼠焦点已切至 " + peerNameW;
                    req.subtitle = L"移回屏幕边缘或连按 3 次 Esc 立即收回本机";
                    req.active = true;
                    req.isWarning = true;
                }
                else
                {
                    req.title = L"MiDisplay 跨屏已激活";
                    req.subtitle = L"双端键鼠已汇入共享光标";
                    req.active = true;
                }
                break;
            case CrossingNotificationKind::Deactivated:
                req.title = L"MiDisplay 跨屏已关闭";
                req.subtitle = L"双端已恢复独立光标控制";
                req.active = false;
                break;
            case CrossingNotificationKind::CursorLocked:
            case CrossingNotificationKind::DeactivatedCursorLockedOnPeer:
                if (isLocalInRemoteFocus)
                {
                    req.title = L"光标已锁定在 " + peerNameW;
                    req.subtitle = L"再按快捷键解锁 / 连按 3 次 Esc 收回本机";
                    req.active = true;
                    req.isWarning = true;
                }
                else
                {
                    req.title = L"共享光标已锁定";
                    req.subtitle = L"已固定在 " + hostNameW;
                    req.active = true;
                }
                break;
            case CrossingNotificationKind::CursorUnlocked:
                if (isLocalInRemoteFocus)
                {
                    req.title = L"键鼠焦点已切至 " + peerNameW;
                    req.subtitle = L"跨屏接缝已解锁 · 移回边缘或连按 3 次 Esc 收回本机";
                    req.active = true;
                    req.isWarning = true;
                }
                else
                {
                    req.title = L"跨屏接缝已解锁";
                    req.subtitle = L"可自由推过屏幕边缘";
                    req.active = true;
                }
                break;
            case CrossingNotificationKind::DeactivatedReclaimedToController:
                if (notif.reason == "emergency_reclaim")
                {
                    req.title = ResolveEmergencyReclaimInitiatorLabelW(notif, localHostId) + L" 已触发 3×Esc 紧急收回";
                    std::wstring joined;
                    if (notif.cancelledItems.has_value())
                    {
                        for (auto const& key : kEmergencyReclaimItemOrder)
                        {
                            bool present = false;
                            for (auto const& item : *notif.cancelledItems)
                            {
                                if (item == key) { present = true; break; }
                            }
                            if (!present) continue;
                            std::wstring const label = EmergencyReclaimItemDisplayNameW(key);
                            if (label.empty()) continue;
                            if (!joined.empty()) joined += L"、";
                            joined += label;
                        }
                    }
                    req.subtitle = joined.empty()
                        ? std::wstring(L"无进行中的跨屏状态，已保持独立控制")
                        : (L"已取消：" + joined + L"；按快捷键可恢复跨屏");
                    req.active = false;
                    req.isWarning = true;
                }
                else
                {
                    req.title = L"已紧急退出跨屏";
                    req.subtitle = L"已释放全部按键并恢复独立控制";
                    req.active = false;
                }
                break;
            case CrossingNotificationKind::Rejected:
                req.title = L"无法激活跨屏";
                req.active = false;
                req.isWarning = true;
                switch (notif.rejectReason)
                {
                case ToggleRejectReason::PeerDisconnected:
                    req.subtitle = L"对端未连接";
                    break;
                case ToggleRejectReason::PeerDisabled:
                    req.subtitle = L"对端已禁用跨屏键鼠";
                    break;
                case ToggleRejectReason::NoActivePeerDisplay:
                    req.subtitle = L"对端无活跃屏幕";
                    break;
                case ToggleRejectReason::NoOverlappingSeam:
                    req.subtitle = L"未配置相邻重叠边";
                    break;
                case ToggleRejectReason::LocalDisabled:
                    req.subtitle = L"跨屏键鼠未启用";
                    break;
                default:
                    break;
                }
                break;
            case CrossingNotificationKind::None:
            default:
                break;
            }
            return req;
        }

        constexpr UINT_PTR kTimerFlushCoalescer = 1;
        constexpr UINT_PTR kTimerKeepalive = 2;
        constexpr UINT_PTR kTimerWatchdog = 3;

        std::atomic<bool> g_cursorClippedByKvm{ false };
        std::atomic<uint64_t> g_lastSendInputFailWarnMs{ 0 };
        std::atomic<uint64_t> g_lastSlowInjectWarnMs{ 0 };
        std::atomic<uint64_t> g_lastUipiHintLogMs{ 0 };
        std::atomic<uint64_t> g_lastParkWarpWarnMs{ 0 };
        std::atomic<uint64_t> g_lastReturnWarpRetryLogMs{ 0 };

        ScreenClampBoundsI32 QueryScreenClampBoundsForPoint(int32_t x, int32_t y) noexcept
        {
            ScreenClampBoundsI32 bounds{};
            int const virtW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
            int const virtH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (virtW > 0 && virtH > 0)
            {
                int const virtL = GetSystemMetrics(SM_XVIRTUALSCREEN);
                int const virtT = GetSystemMetrics(SM_YVIRTUALSCREEN);
                bounds.hasVirtualScreen = true;
                bounds.virtLeft = static_cast<int32_t>(virtL);
                bounds.virtTop = static_cast<int32_t>(virtT);
                bounds.virtRight = static_cast<int32_t>(virtL + virtW);
                bounds.virtBottom = static_cast<int32_t>(virtT + virtH);
            }
            POINT const queryPt{ static_cast<LONG>(x), static_cast<LONG>(y) };
            HMONITOR const directMon = MonitorFromPoint(queryPt, MONITOR_DEFAULTTONULL);
            bounds.pointInAnyMonitor = (directMon != nullptr);
            if (!bounds.pointInAnyMonitor)
            {
                HMONITOR const nearestMon = MonitorFromPoint(queryPt, MONITOR_DEFAULTTONEAREST);
                if (nearestMon != nullptr)
                {
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    if (GetMonitorInfoW(nearestMon, &mi) != FALSE)
                    {
                        bounds.hasNearestMonitor = true;
                        bounds.monLeft = static_cast<int32_t>(mi.rcMonitor.left);
                        bounds.monTop = static_cast<int32_t>(mi.rcMonitor.top);
                        bounds.monRight = static_cast<int32_t>(mi.rcMonitor.right);
                        bounds.monBottom = static_cast<int32_t>(mi.rcMonitor.bottom);
                    }
                }
            }
            return bounds;
        }

        std::string FormatKvmStateLabel(KvmState state, uint32_t sessionId)
        {
            switch (state)
            {
            case KvmState::Disabled: return "disabled";
            case KvmState::Locked: return "locked";
            case KvmState::PooledLocalFocus: return "pooledLocalFocus(#" + std::to_string(sessionId) + ")";
            case KvmState::BlockedNoPeerDisplay: return "blockedNoPeerDisplay";
            case KvmState::PooledRemoteFocus: return "pooledRemoteFocus(#" + std::to_string(sessionId) + ")";
            case KvmState::ControlledByPeer: return "controlledByPeer(#" + std::to_string(sessionId) + ")";
            }
            return "unknown";
        }

        uint64_t MonotonicNowUs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(
                duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
        }

        uint64_t MonotonicNowMs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        }

        int64_t WallClockNowMs() noexcept
        {
            using namespace std::chrono;
            return static_cast<int64_t>(
                duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
        }

        void NoteSendInputResult(UINT sent, char const* kind) noexcept
        {
            if (sent != 0) return;
            uint64_t nowMs = MonotonicNowMs();
            uint64_t prevMs = g_lastSendInputFailWarnMs.load(std::memory_order_relaxed);
            if (nowMs >= prevMs && (nowMs - prevMs) >= 5000)
            {
                if (g_lastSendInputFailWarnMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_relaxed))
                {
                    DWORD err = GetLastError();
                    MiDisplay::AppLogger::Shared().Warn(
                        std::string("Soft KVM SendInput(") + kind + ") 返回 0 (GetLastError=" + std::to_string(err)
                        + ")：若当前前台为高权窗口/PIN/UAC，请在设置中开启「系统输入服务（设备管理器 / PIN / UAC）」",
                        MiDisplay::LogCategory::Input);
                }
            }
        }

        // injectThread 单次排空的细粒度统计：用于一眼区分慢帧来自本进程还是第三方 Windows 进程钩子阻塞 SendInput
        struct InjectStats
        {
            uint64_t maxSendUs{ 0 };
            size_t sendBatches{ 0 };
            size_t moveOps{ 0 };
            size_t wheelOps{ 0 };
            size_t buttonOps{ 0 };
            size_t keyOps{ 0 };
            size_t warpOps{ 0 };
            uint64_t sendFailCount{ 0 };
            uint64_t stalledSendCount{ 0 };
            uint64_t lastStallEndUs{ 0 };
            uint64_t armedSlowPathHits{ 0 };
            uint64_t haloPosts{ 0 };
            std::array<uint64_t, 32> sendDurationsUs{};
            size_t sendDurationCount{ 0 };
            std::array<uint64_t, 32> queueDelaysUs{};
            size_t queueDelayCount{ 0 };
            GameMouse::Buffer* traceBuffer{};
            std::array<PendingInjectOp const*, 8> localTrace{};
            bool tracingBatch{};

            void TraceLocal(UINT index, PendingInjectOp const& op) noexcept
            {
                if (!op.trace.run) return;
                localTrace[index] = &op;
                tracingBatch = true;
            }
        };

        std::atomic<int64_t> g_lastSyntheticSendInputMonoMs{ 0 };

        void NoteSyntheticSendInputAtomic() noexcept
        {
            int64_t const nowMs = static_cast<int64_t>(MonotonicNowMs());
            int64_t prev = g_lastSyntheticSendInputMonoMs.load(std::memory_order_relaxed);
            while (nowMs > prev
                && !g_lastSyntheticSendInputMonoMs.compare_exchange_weak(
                    prev, nowMs, std::memory_order_release, std::memory_order_relaxed))
            {
            }
        }

        UINT TimedSendInput(UINT count, INPUT* inputs, InjectStats& stats) noexcept
        {
            NoteSyntheticSendInputAtomic();
            if (stats.tracingBatch)
            {
                auto const begin = MonotonicNowUs();
                for (UINT i = 0; i < count; ++i)
                    if (auto op = stats.localTrace[i]) op->Trace(*stats.traceBuffer, GameMouse::Submit, begin);
            }
            uint64_t const t0 = MonotonicNowUs();
            UINT const sent = SendInput(count, inputs, sizeof(INPUT));
            NoteSyntheticSendInputAtomic();
            uint64_t const t1 = MonotonicNowUs();
            uint64_t const dt = (t1 >= t0) ? (t1 - t0) : 0;
            if (stats.tracingBatch)
            {
                for (UINT i = 0; i < count; ++i)
                {
                    if (auto op = stats.localTrace[i])
                        op->Trace(*stats.traceBuffer, GameMouse::Complete, t1, static_cast<int64_t>(dt), i >= sent);
                    stats.localTrace[i] = nullptr;
                }
                stats.tracingBatch = false;
            }
            if (dt > stats.maxSendUs)
            {
                stats.maxSendUs = dt;
            }
            if (stats.sendDurationCount < stats.sendDurationsUs.size())
            {
                stats.sendDurationsUs[stats.sendDurationCount++] = dt;
            }
            if (sent == 0)
            {
                ++stats.sendFailCount;
            }
            if (dt >= kSendInputStallThresholdUs)
            {
                ++stats.stalledSendCount;
                stats.lastStallEndUs = t1;
                char stallBuf[160]{};
                std::snprintf(
                    stallBuf,
                    sizeof(stallBuf),
                    "[KVM] send_input_stalled_ms=%.1f (count=%u, sent=%u)",
                    static_cast<double>(dt) / 1000.0,
                    count,
                    sent);
                MiDisplay::AppLogger::Shared().Warn(stallBuf, MiDisplay::LogCategory::Input);
            }
            ++stats.sendBatches;
            return sent;
        }

        void NoteSlowInjectBatchIfNeeded(uint64_t elapsedUs, size_t opCount, InjectStats const& stats) noexcept
        {
            if (elapsedUs < 20000 && stats.maxSendUs < 20000 && opCount < 16) return;
            uint64_t nowMs = MonotonicNowMs();
            uint64_t prevMs = g_lastSlowInjectWarnMs.load(std::memory_order_relaxed);
            if (nowMs >= prevMs && (nowMs - prevMs) >= 2000)
            {
                if (g_lastSlowInjectWarnMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_relaxed))
                {
                    char buf[384]{};
                    std::snprintf(
                        buf,
                        sizeof(buf),
                        "[WARN] Soft KVM Windows 注入慢帧/积压: elapsed=%.1fms, maxSend=%.1fms, sendBatches=%zu, ops=%zu "
                        "(move=%zu, wheel=%zu, btn=%zu, key=%zu, warp=%zu)%s",
                        static_cast<double>(elapsedUs) / 1000.0,
                        static_cast<double>(stats.maxSendUs) / 1000.0,
                        stats.sendBatches,
                        opCount,
                        stats.moveOps,
                        stats.wheelOps,
                        stats.buttonOps,
                        stats.keyOps,
                        stats.warpOps,
                        stats.maxSendUs >= 20000 ? " — 单次 SendInput 阻塞，疑似第三方进程低级钩子超时" : "");
                    MiDisplay::AppLogger::Shared().Warn(buf, MiDisplay::LogCategory::Input);
                }
            }
        }

        void FlushMouseInputBatch(
            std::array<INPUT, 8>& batch,
            UINT& count,
            int32_t& batchedMoveDx,
            int32_t& batchedMoveDy,
            InjectStats& stats) noexcept
        {
            if (count == 0) return;
            UINT sent = TimedSendInput(count, batch.data(), stats);
            if (sent == 0)
            {
                // Symmetric KVM v2 §3.3.2：严禁退化为无 dwExtraInfo 标记的 SetCursorPos 回退，高权/UAC 桌面交由 InputServiceClient 注入
                NoteSendInputResult(0, "mouseBatch");
            }
            count = 0;
            batchedMoveDx = 0;
            batchedMoveDy = 0;
        }

        void InjectKeyHid(uint16_t hidUsage, bool down, InjectStats& stats) noexcept
        {
            auto spec = HidToWin32(hidUsage);
            if (!spec) return;

            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wScan = spec->scanCode;
            in.ki.dwFlags = KEYEVENTF_SCANCODE
                | (spec->extended ? KEYEVENTF_EXTENDEDKEY : 0u)
                | (down ? 0u : KEYEVENTF_KEYUP);
            in.ki.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            NoteSendInputResult(TimedSendInput(1, &in, stats), "key");
        }

        UINT InjectMouseButton(MouseButtonCode button, bool down, InjectStats& stats, PendingInjectOp const& op) noexcept
        {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            switch (button)
            {
            case MouseButtonCode::Left:
                in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                break;
            case MouseButtonCode::Right:
                in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
                break;
            case MouseButtonCode::Middle:
                in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
                break;
            case MouseButtonCode::Back:
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON1;
                break;
            case MouseButtonCode::Forward:
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON2;
                break;
            default:
                return 0;
            }
            stats.TraceLocal(0, op);
            UINT const sent = TimedSendInput(1, &in, stats);
            NoteSendInputResult(sent, "mouseButton");
            return sent;
        }

        // 将蓝边拖动时的光标坐标钳位到对应屏内侧 insetPx 像素滑轨（拖动中默认 2px，松手安全内缩 6px；切向钳位至 [boundsMin + 1, boundsMax - 1]）
        POINT ComputeCalibrationSeamRailPoint(
            Calibration::ScreenRectPx const& bounds,
            PeerLayout::AdjacencyEdge edge,
            int targetX,
            int targetY,
            int insetPx = 2) noexcept
        {
            if (bounds.IsEmpty())
            {
                return POINT{ targetX, targetY };
            }
            int const safeInset = (std::max)(0, insetPx);
            int const maxXInclusive = (std::max)(bounds.left, bounds.right - 1);
            int const maxYInclusive = (std::max)(bounds.top, bounds.bottom - 1);
            int const clampMinX = (std::min)(bounds.left + 1, maxXInclusive);
            int const clampMaxX = (std::max)(clampMinX, maxXInclusive - 1);
            int const clampMinY = (std::min)(bounds.top + 1, maxYInclusive);
            int const clampMaxY = (std::max)(clampMinY, maxYInclusive - 1);

            switch (edge)
            {
            case PeerLayout::AdjacencyEdge::Left:
                return POINT{
                    std::clamp(bounds.left + safeInset, bounds.left, maxXInclusive),
                    std::clamp(targetY, clampMinY, clampMaxY)
                };
            case PeerLayout::AdjacencyEdge::Right:
                return POINT{
                    std::clamp(maxXInclusive - safeInset, bounds.left, maxXInclusive),
                    std::clamp(targetY, clampMinY, clampMaxY)
                };
            case PeerLayout::AdjacencyEdge::Top:
                return POINT{
                    std::clamp(targetX, clampMinX, clampMaxX),
                    std::clamp(bounds.top + safeInset, bounds.top, maxYInclusive)
                };
            case PeerLayout::AdjacencyEdge::Bottom:
                return POINT{
                    std::clamp(targetX, clampMinX, clampMaxX),
                    std::clamp(maxYInclusive - safeInset, bounds.top, maxYInclusive)
                };
            }
            return POINT{ targetX, targetY };
        }

        void InjectMouseWarpAbsolute(double x, double y, InjectStats& stats) noexcept
        {
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = (std::max)(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
            int vh = (std::max)(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

            double normX = ((x - static_cast<double>(vx)) * 65535.0) / static_cast<double>((std::max)(1, vw - 1));
            double normY = ((y - static_cast<double>(vy)) * 65535.0) / static_cast<double>((std::max)(1, vh - 1));

            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = static_cast<LONG>(std::lround(std::clamp(normX, 0.0, 65535.0)));
            in.mi.dy = static_cast<LONG>(std::lround(std::clamp(normY, 0.0, 65535.0)));
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            TimedSendInput(1, &in, stats);
        }

        bool IsInputDesktopAccessible() noexcept
        {
            HDESK inputDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
            if (inputDesk == nullptr)
            {
                return false;
            }
            CloseDesktop(inputDesk);
            return true;
        }

        bool IsForegroundWindowUipiInaccessibleOrLocked(HWND fg) noexcept
        {
            // 1. 锁屏 / UAC 安全桌面检测：无法打开当前输入桌面
            if (!IsInputDesktopAccessible())
            {
                return true;
            }

            // 2. UIPI 高权前台窗口检测：仅当本进程未提权且前台进程为提权进程（或无权查询）时返回 true
            if (fg == nullptr)
            {
                return false;
            }
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == 0 || fgPid == GetCurrentProcessId())
            {
                return false;
            }
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fgPid);
            if (proc == nullptr)
            {
                return GetLastError() == ERROR_ACCESS_DENIED;
            }
            bool elevatedFg = false;
            HANDLE token = nullptr;
            if (OpenProcessToken(proc, TOKEN_QUERY, &token) != FALSE && token != nullptr)
            {
                TOKEN_ELEVATION elev{};
                DWORD cb = sizeof(elev);
                if (GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb) != FALSE)
                {
                    elevatedFg = (elev.TokenIsElevated != 0);
                }
                CloseHandle(token);
            }
            else if (GetLastError() == ERROR_ACCESS_DENIED)
            {
                elevatedFg = true;
            }
            CloseHandle(proc);
            return elevatedFg && !IsCurrentProcessElevated();
        }
    } // namespace

    bool IsCurrentProcessElevated() noexcept
    {
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE || !token)
        {
            return false;
        }
        TOKEN_ELEVATION elev{};
        DWORD cb = sizeof(elev);
        BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb);
        CloseHandle(token);
        return ok != FALSE && elev.TokenIsElevated != 0;
    }

    bool IsElevatedStartupTaskInstalled() noexcept
    {
        return false;
    }

    bool RelaunchSelfElevatedIfTaskInstalled() noexcept
    {
        return false;
    }

    bool SetElevatedStartupTaskEnabled(bool) noexcept
    {
        return false;
    }

    bool IsInputServiceInstalled()
    {
        return MiDisplay::InputService::InputServiceClient::IsServiceInstalled();
    }

    bool IsInputServiceRunning()
    {
        return MiDisplay::InputService::InputServiceClient::IsServiceRunning();
    }

    InputServiceStatus QueryInputServiceStatus()
    {
        return MiDisplay::InputService::InputServiceClient::QueryInputServiceStatus();
    }

    bool InstallOrUpdateInputService(std::wstring* outError)
    {
        return MiDisplay::InputService::InputServiceClient::InstallOrUpdateInputService(outError);
    }

    bool UninstallInputService(std::wstring* outError)
    {
        return MiDisplay::InputService::InputServiceClient::UninstallInputService(outError);
    }

    bool IsFirewallRulesAllowed()
    {
        return MiDisplay::InputService::InputServiceClient::IsFirewallRulesAllowed();
    }

    bool AllowFirewallRules(std::wstring* outError)
    {
        return MiDisplay::InputService::InputServiceClient::AllowFirewallRules(outError);
    }

    bool InstallInputServiceAndAllowFirewall(std::wstring* outError, bool* outCancelled)
    {
        return MiDisplay::InputService::InputServiceClient::InstallInputServiceAndAllowFirewall(outError, outCancelled);
    }

    void Engine::EmergencyUnlockCursorAtomic() noexcept
    {
        if (g_cursorClippedByKvm.exchange(false, std::memory_order_acq_rel))
        {
            ::ClipCursor(nullptr);
        }
        else
        {
            ::ClipCursor(nullptr);
        }
    }

    struct Engine::Impl
    {
        static thread_local Impl* s_threadSelf;

        std::mutex stateMutex;
        SoftKvmConfig persistedConfig{};
        SoftKvmConfig config{};
        bool calibrationActiveFlag{ false };
        bool calibrationLocalIsDriver{ true };
        std::optional<KvmRole> calibrationRoleOverride;
        uint64_t autoPoolBackoffUntilMs{ 0ULL };
        uint64_t calibrationAbortCooldownUntilMs{ 0ULL };
        uint64_t pendingCalibrationAutoPoolReevalAtMs{ 0ULL };
        std::atomic<uint64_t> atomicPendingCalibrationAutoPoolReevalAtMs{ 0ULL };
        std::string localHostId;
        SoftKvmStateMachine sm;
        // Symmetric KVM v2 双鼠 MotionLease 仲裁器 + 双盘微滑窗定序队列 + 双源修饰键并集追踪器（受 stateMutex 保护）
        MotionLeaseArbiter motionLease{};
        UnifiedKeyMergeQueue keyMergeQueue{};
        PerSourceKeyTracker perSourceKeys{};
        uint8_t localMouseButtonsMask{ 0u };
        uint8_t remoteMouseButtonsMask{ 0u };
        uint32_t localKeySeq{ 0u };
        uint32_t remoteKeyFallbackSeq{ 0u };
        uint32_t outboundInputSeq{ 0u };
        int64_t lastLocalKeyHookUs{ 0 };
        int64_t lastLocalMouseHookUs{ 0 };
        int64_t lastInboundFocusReturnMs{ 0 };
        uint32_t lastInboundFocusReturnSid{ 0 };
        bool pendingOutboundLeaseClaim{ false };
        int64_t pendingOutboundLeaseStartTsUs{ 0 };
        int64_t lastOutboundCrossingEpochMs{ 0 };
        MouseDeltaCoalescer coalescer;
        AdaptivePollingRateController pollingController;
        std::atomic<int> atomicEffectivePollingHz{ 250 };
        int remoteAuthoritativePollingHz{ 0 };
        int lastBroadcastControllerPollingHz{ 0 };
        WheelAccumulator wheelAcc{ 30, 1.0 };         // 连续触控板滚动：1/4 格 (30/120) 步进，兼顾平滑与低队列开销
        WheelAccumulator discreteWheelAcc{ 120, 1.0 }; // 离散物理鼠标滚轮：严格按 Windows 原生 WHEEL_DELTA(120) 标准刻度注入
        EmergencyEscDetector escDetector;
        // 校准模式单按 ESC 截停状态机（严禁被 ClearAllHeldAndDragInputsLocked 清零，以保证退出瞬间继续吞掉配对 WM_KEYUP）
        CalibrationEscInterceptor calibrationEscInterceptor{};
        KeyUpSweepTracker sweepTracker;
        SecureDesktopEscapeDetector watchdogSecureDesktopDetector{}; // 受 stateMutex 保护（workerThread 看门狗用）
        SecureDesktopEscapeDetector injectSecureDesktopDetector{};   // 仅在 injectThread 上访问（零锁热路径）
        EngineCallbacks callbacks{};

        // 钩子线程直接维护的物理修饰键与 Toggle 边沿状态
        struct HeldModifierKeys
        {
            bool leftCtrl{ false };
            bool rightCtrl{ false };
            bool leftAlt{ false };
            bool rightAlt{ false };
            bool leftShift{ false };
            bool rightShift{ false };
            bool leftWin{ false };
            bool rightWin{ false };

            uint32_t ActiveModMask() const noexcept
            {
                uint32_t mask = 0;
                if (leftCtrl || rightCtrl) mask |= kTriggerModCtrl;
                if (leftAlt || rightAlt) mask |= kTriggerModAlt;
                if (leftShift || rightShift) mask |= kTriggerModShift;
                if (leftWin || rightWin) mask |= kTriggerModWin;
                return mask;
            }

            bool Any() const noexcept
            {
                return leftCtrl || rightCtrl || leftAlt || rightAlt
                    || leftShift || rightShift || leftWin || rightWin;
            }
        };
        HeldModifierKeys heldMods{};
        BrightnessHotkeyMatcher brightnessHotkeyMatcher{};
        std::array<int8_t, 256> vkSwallowedBrightnessDir{};
        std::atomic<bool> atomicCaptureVolumeKeys{ true };
        RemoteVolumeKeyTracker remoteVolumeTracker{};
        bool toggleKeyHeld{ false };
        std::array<bool, 256> vkSwallowedToggleUp{};
        std::array<bool, 256> vkPassedToLocalOs{};
        std::array<bool, 256> vkSuppressedAsTrigger{};
        std::array<bool, 256> vkForwardedToRemote{};
        std::array<uint16_t, 256> vkForwardedHid{};
        std::array<bool, 256> vkConsumedDownInRemote{};
        bool escKeyHeld{ false };
        bool mouseX1PassedToLocalOs{ false };
        bool mouseX2PassedToLocalOs{ false };
        bool mouseX1ConsumedInRemote{ false };
        bool mouseX2ConsumedInRemote{ false };
        // Wave 3 方案 #2/#4：源端左键记账、<5µs 拖拽手势跟踪、独立候选缓存与延迟取消三路状态机（受 stateMutex 保护）
        bool mouseLeftPassedToLocalOs{ false };
        POINT dragStartPt{ 0, 0 };
        uint64_t dragStartMs{ 0 };
        bool localDragThresholdMet{ false };
        uint64_t activeDragGestureId{ 0 };
        uint64_t nextDragGestureId{ 0 };
        uint64_t dragIdSeq{ 0 };
        DragCandidateCache dragCache;
        DeferredSourceDragCoordinator dragCoordinator;

        // 反向拖拽源端跟踪（ControlledByPeer 下由远端注入的本地左键拖拽，受 stateMutex 保护）
        bool remoteInjectedLeftDown{ false };
        POINT remoteDragStartPt{ 0, 0 };
        bool remoteDragThresholdMet{ false };
        uint64_t remoteDragGestureId{ 0 };
        bool reverseSourceCursorParked{ false };
        std::atomic<bool> atomicReverseSourceCursorParked{ false };
        POINT reverseSourceParkedPt{ 0, 0 };
        SuspendedReverseSourceDragCoordinator reverseSourceCoordinator;

        // 对称主控端反向入站拖拽跟踪（CrossedToPeer -> ArmedLocal，受 stateMutex 保护）
        bool physicalLeftDownInRemote{ false };
        ReverseInboundDragCoordinator reverseInboundCoordinator;

        // 目标端收到 0x2B(enter/cancel) 时的远端拖拽浮标状态（受 stateMutex 保护）
        bool remoteDragVisualActive{ false };
        ClipboardSync::DragFileIconKind remoteDragIconKind{ ClipboardSync::DragFileIconKind::Generic };
        int remoteDragItemCount{ 0 };

        // 常驻 STA 线程拖拽探测器 + 叶子锁结果槽（STA 线程绝不获取 stateMutex）
        WinDragSessionMonitor dragMonitor;
        std::mutex dragProbeResultMutex;
        std::optional<LocalDragCandidateIndex> pendingDragProbeResult;

        struct PendingDragTokenAuth
        {
            std::string token;
            std::string dragId;
            std::vector<std::filesystem::path> paths;
        };
        struct PendingSafeCancel
        {
            uintptr_t captureHwndValue{ 0 };
            int parkedX{ 0 };
            int parkedY{ 0 };
            bool injectSyntheticLeftUp{ true };
        };
        struct PendingReverseInboundCommit
        {
            ClipboardSync::DragSessionSyncPayload drag;
            int dropX{ 0 };
            int dropY{ 0 };
        };
        std::vector<PendingDragTokenAuth> pendingDragTokenAuths;
        std::vector<std::string> pendingDragTokenRevokes;
        std::vector<PendingSafeCancel> pendingSafeCancels;
        std::vector<PendingReverseInboundCommit> pendingReverseInboundCommits;
        bool pendingClearRemoteDragSession{ false };
        // UIPI / 锁屏检测轻量缓存（避免在 1000Hz WM_MOUSEMOVE 中反复打开进程令牌）
        HWND lastUipiFgHwnd{ nullptr };
        uint64_t lastUipiCheckMs{ 0 };
        bool cachedUipiOrLocked{ false };
        double controlledLocalMoveAccumPx{ 0.0 };

        // 异步 return Warp 跨线程无锁围栏：防返屏绝对落位完成前放行停泊点原生移动或伪线段重跨
        struct PendingWarpItem
        {
            int x{ 0 };
            int y{ 0 };
            uint64_t seq{ 0 };
        };
        mutable ReturnWarpFence returnWarpFence{};
        uint64_t lastReturnWarpTimeoutLogMs{ 0 };
        std::vector<PendingWarpItem> pendingWarpQueue;

        bool localCursorLocked{ false };
        POINT lockAnchorPt{ 0, 0 };
        std::optional<PeerProtocol::PeerDisplayDescriptor> pendingParkSourceDisplay;
        std::optional<PeerLayout::AdjacencyEdge> pendingParkExitEdge;
        bool pendingParkIsInternalLocalSeam{ false };
        ParkSnapFilter parkSnapFilter{};
        ParkWarpConfirmationGate parkWarpGate{};
        uint64_t activeParkWarpEpoch{ 0ULL }; // 受 stateMutex 保护
        ReturnWarpTimestampGate returnWarpGate{};
        CrossOutFrameRecorder crossOutRecorder{}; // 受 stateMutex 保护
        std::atomic<int32_t> atomicParkAnchorX{ 0 };
        std::atomic<int32_t> atomicParkAnchorY{ 0 };
        std::atomic<bool> awaitingLocalParkWarpHook{ false };
        std::atomic<bool> localParkWarpLandedPending{ false };
        uint64_t lastParkSpikeLogMs{ 0 };
        uint64_t lastParkFilteredLogMs{ 0 };
        bool hasPreParkCursorPt{ false };
        POINT preParkCursorPt{ 0, 0 };
        uint64_t lastSentBatchMs{ 0 };
        uint32_t lastLoggedSessionId{ 0 };
        struct OutboundInputItem
        {
            KvmInputRecord rec{};
            int64_t unifiedTsUs{ 0 };
            uint32_t sourceSeq{ 0 };
        };
        std::vector<OutboundInputItem> outboundQueue;
        std::vector<std::pair<PeerProtocol::PeerMessageType, std::string>> pendingControlJsonQueue;
        std::vector<std::pair<MiDisplay::LogLevel, std::string>> pendingLogQueue;
        GameMouse::Recorder mouseTrace;
        RemoteInjectQueue pendingRemoteInjectQueue; // 受 injectMutex 保护（叶子锁），由 injectThread 专职消费
        bool flushMessagePosted{ false };
        bool pendingForceKeepalive{ false };

        // 跨线程同步给 Overlay 的最新视觉状态
        PortalVisualState pendingVisual{};
        POINT pendingWarpPt{ 0, 0 };
        std::atomic<bool> pendingLockState{ false };
        std::atomic<int> atomicState{ static_cast<int>(KvmState::Locked) };
        std::atomic<uint32_t> atomicControlledSid{ 0 };   // 受控态活跃 sessionId 原子镜像（injectThread 免锁热路径）
        std::atomic<bool> atomicArmedOnRemote{ false };   // 受控态返程武装状态原子镜像（!armedOnRemote 免抢 stateMutex）
        std::atomic<bool> atomicRemoteLeftDown{ false };  // 受控态远端左键是否按下（拖拽期间退出快路径）
        std::atomic<bool> atomicRemoteDragNeedsThreshold{ false }; // 受控态远端左键已按下且尚未越过 SM_CXDRAG/SM_CYDRAG 阈值
        std::atomic<bool> atomicCrossingActive{ false };  // Toggle 跨屏激活态原子镜像（主控 toggleActive / 被控 remoteCrossingActive）
        std::atomic<bool> atomicCursorLockedOnPeer{ false }; // 主控端光标锁定在被控端原子镜像
        std::atomic<uint64_t> atomicCoalesceWindowUs{ kCoalesceWindow250HzUs }; // 动态回报率合并窗（0 = 1000Hz 双端有线直通）
        std::atomic<bool> atomicHasSlowSendStreak{ false }; // 仅当存在 >=8ms 慢发送连击时才在发送热路径加锁更新 pollingController
        std::atomic<bool> running{ false };
        std::atomic<bool> hooksInstalled{ false };
        std::atomic<int> atomicRole{ static_cast<int>(KvmRole::Controlled) }; // 钩子回调零锁读取当前角色
        std::atomic<bool> haloVisibleHint{ false };                           // injectThread 零锁判断是否需要通知 hookThread 移动拖拽浮标
        std::atomic<HWND> postTargetHwnd{ nullptr };                          // injectThread 向 hookThread 投递消息的目标窗口
        std::atomic<bool> atomicCalibrationActive{ false };                   // 校准模式零锁镜像
        std::atomic<bool> atomicCalibrationEscPendingUp{ false };             // 校准 ESC 退出后等待配对 WM_KEYUP 保活钩子镜像
        std::atomic<uint64_t> atomicCalibrationGen{ 0 };                      // 校准代次（用于 injectThread 失效陈旧蓝带拖拽）
        std::string peerHostId;                                               // 最近一次已知的对端 hostId / os / 显示名
        std::string peerOs;
        std::string peerDisplayName;

        // 叶子锁 seamCacheMutex：跨机接缝只读几何缓存，供 injectThread 1000Hz 无锁快路径与 LocalSeamWarp 让位检查使用
        mutable std::mutex seamCacheMutex;
        std::vector<ResolvedCrossingGeometry> sharedCrossGeometries;
        std::atomic<uint64_t> atomicSeamCacheVersion{ 0 };

        // 仅 injectThread 访问的 1000Hz 快路径光标估计、接缝快照与窄带辉光量化去重状态
        uint64_t injectCachedSeamVersion{ 0 };
        std::vector<ResolvedCrossingGeometry> injectCachedGeometries;
        bool injectHasEstCursor{ false };
        double injectEstCursorX{ 0.0 };
        double injectEstCursorY{ 0.0 };
        uint32_t injectFastPathFrames{ 0 };
        double injectFastPathAccumDist{ 0.0 };
        std::string injectPrevGlowSeamId;
        bool injectLastGlowVisible{ false };
        uint8_t injectLastGlowQuantAlpha{ 0 };
        std::string injectLastGlowSeamId;

        // 主控端 ArmedLocal 窄带辉光量化去重状态（仅 hookThread 访问）
        std::string controllerPrevGlowSeamId;
        bool controllerLastGlowVisible{ false };
        uint8_t controllerLastGlowQuantAlpha{ 0 };
        std::string controllerLastGlowSeamId;

        // 叶子锁 edgeGlowPostMutex / toastPostMutex：向 hookThread 传递窄带辉光与 Liquid Glass 悬浮胶囊请求
        std::mutex edgeGlowPostMutex;
        EdgeGlowVisual pendingEdgeGlow{};
        bool pendingEdgeGlowImmediateHide{ false };
        bool pendingEdgeGlowDirty{ false };

        std::mutex toastPostMutex;
        std::optional<CrossingToastRequest> pendingToastRequest;

        // 跨屏激活态变化回调挂起标志（受 stateMutex 保护，由 OutboundNetworkBatch 在无锁状态下派发）
        bool pendingCrossingModeNotify{ false };
        bool pendingCrossingActiveVal{ false };
        bool pendingCursorLockedVal{ false };
        bool pendingPooledClockRateNotify{ false };
        bool pendingPooledClockRateVal{ false };
        std::atomic<bool> atomicPooledClockRate{ false };
        std::atomic<bool> atomicPeerHoldsMouseLease{ false };
        std::atomic<bool> peerMouseSource{ false };
        std::atomic<double> crossMouseSpeedScale{ 1.0 };
        CrossMouseScaler crossMouseScaler; // injectThread only
        std::atomic<bool> atomicSwallowLocalKeysForMerge{ false };

        // 方案 #1 蓝带热区几何（叶子锁 calibrationMutex：绝不在持此锁时获取 stateMutex / injectMutex）
        struct SeamDragSession
        {
            bool active{ false };
            uint32_t sessionId{ 0 };
            uint64_t calGen{ 0 };
            std::string seamId;
            std::string displayKey;
            Calibration::ScreenRectPx boundsPx{};
            PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
            PeerLayout::WorkspaceSeamAxis axis{ PeerLayout::WorkspaceSeamAxis::Vertical };
            double mmPerPixel{ 0.25 };
            double tangentSign{ 1.0 };
            double dpiScale{ 1.0 };
            POINT anchorPt{ 0, 0 };
            POINT currentRailPt{ 0, 0 };
            double accumTangentPx{ 0.0 };
        };
        std::mutex calibrationMutex;
        Calibration::OverlayScene calibrationScene{};
        PeerProtocol::UnifiedWorkspaceLayout calibrationLayout{};
        SeamDragSession localSeamDrag{};  // 仅在 hookThread / stateMutex 内访问
        std::string localHoveredSeamId;   // 仅在 hookThread / stateMutex 内访问
        SeamDragSession remoteSeamDrag{}; // 仅在 injectThread 内访问
        std::string remoteHoveredSeamId;  // 仅在 injectThread 内访问
        bool remoteDoneBtnBlockedDown{ false }; // 仅在 injectThread 内访问：UIPI 阻塞按下「完成」按钮标记

        // 校准事件异步冲刷队列（叶子锁 calibrationEventMutex：绝不阻塞钩子/injectThread）
        struct CalibrationEventQueue
        {
            bool hasCursor{ false };
            int cursorX{ 0 };
            int cursorY{ 0 };
            bool cursorDragging{ false };
            bool hasHover{ false };
            std::string hoveredSeamId;
            bool hasDragUpdate{ false };
            std::string dragUpdateSeamId;
            double dragUpdateDeltaMm{ 0.0 };
            std::vector<std::pair<std::string, double>> dragEnds;
            bool finishRequested{ false };
            bool escExitRequested{ false };
            std::vector<std::string> aborts;
            bool postPending{ false };
        };
        std::mutex calibrationEventMutex;
        CalibrationEventQueue calEvents{};

        // 受控态分段遥测状态：由叶子锁 telemetryMutex 保护（绝不在持 telemetryMutex 时再取 stateMutex 或 injectMutex）
        struct TelemetrySessionState
        {
            uint32_t sessionId{ 0 };
            bool active{ false };
            uint64_t windowStartMs{ 0 };
            uint64_t lastBatchArrivalUs{ 0 };
            bool hasLastBatchArrival{ false };
            uint64_t lastMoveBatchArrivalUs{ 0 };
            bool hasLastMoveBatchArrival{ false };
            bool armedActive{ false };
            uint64_t armedSinceMs{ 0 };
            uint64_t armedTransitions{ 0 };
            uint64_t armedDurationMs{ 0 };
            uint64_t sessionKeySweepCount{ 0 };
            KvmSessionTelemetryWindow window{};
        };
        std::mutex telemetryMutex;
        TelemetrySessionState telemetry{};

        // Thread 2：独立 injectThread —— 不装任何钩子、不跑消息泵，仅消费 RemoteInjectQueue 并在释放所有锁后批量 SendInput
        std::mutex injectMutex;
        std::condition_variable injectCv;
        std::atomic<bool> injectStop{ false };
        std::thread injectThread;

        // Thread 3：纯净 hookThread（原 workerThread）—— 绝不调用 SendInput
        std::thread workerThread;
        DWORD workerThreadId{ 0 };
        HWND workerHwnd{ nullptr };
        HWND cursorShieldHwnd{ nullptr };      // 仅在 workerThread 创建/定位/隐藏/销毁的 16x16 崩溃安全隐鼠停泊盾窗（§3.3.1）
        bool cursorShieldVisible{ false };     // 受 stateMutex 保护：盾窗期望可见态（由 workerThread 锁外同步至 HWND）
        struct PendingShieldClipAction
        {
            bool pending{ false };
            bool desiredShieldVisible{ false };
            POINT desiredShieldPt{ 0, 0 };
            bool desiredLocalClipActive{ false };
            RECT desiredLocalClipRect{ 0, 0, 0, 0 };
            bool clearLocalClip{ false };
            uint64_t generation{ 0ULL };
        };
        PendingShieldClipAction shieldClipAction{};
        bool shieldClipMsgPosted{ false };
        // 独立叶子锁：串行保护主程序侧 ::ClipCursor（严禁与 stateMutex 嵌套持有）
        std::mutex localClipDesktopMutex;
        std::atomic<uint64_t> atomicLocalClipGen{ 0ULL };
        std::atomic<bool> atomicLocalClipDesired{ false };
        HANDLE coalesceTimerHandle{ nullptr }; // 仅在 workerThread 创建、武装、等待与销毁的高精尾包定时器
        bool coalesceTimerArmed{ false };      // 仅在 workerThread 访问
        HANDLE keyMergeTimerHandle{ nullptr }; // 仅在 workerThread 创建、武装、等待与销毁的 1ms 双盘定序出队定时器
        bool keyMergeTimerArmed{ false };      // 仅在 workerThread 访问
        HHOOK kbHook{ nullptr };
        HHOOK mouseHook{ nullptr };
        CursorPortalOverlay overlay;

        // 系统输入服务（MiDisplayInputService）Named Pipe 客户端与零锁热路径状态镜像
        MiDisplay::InputService::InputServiceClient inputServiceClient;
        std::atomic<bool> atomicServiceConnected{ false };
        std::atomic<bool> atomicServiceDesktopAttached{ false };
        std::atomic<uint8_t> atomicServiceDesktopKind{ 0 };
        std::atomic<bool> atomicServiceHookRelayActive{ false };
        std::atomic<bool> atomicUipiBlockedHint{ false };
        std::atomic<int64_t> atomicLastLocalPhysicalInputMs{ 0 };
        std::atomic<bool> atomicWtsSessionLocked{ false };
        std::atomic<bool> atomicServiceSessionLocked{ false };

        void NoteLocalPhysicalInputAtomic() noexcept
        {
            int64_t const nowMs = static_cast<int64_t>(MonotonicNowMs());
            int64_t prev = atomicLastLocalPhysicalInputMs.load(std::memory_order_relaxed);
            while (nowMs > prev
                && !atomicLastLocalPhysicalInputMs.compare_exchange_weak(
                    prev, nowMs, std::memory_order_release, std::memory_order_relaxed))
            {
            }
        }

        void SyncSessionSecurityStateToSmLocked() noexcept
        {
            bool const wtsLocked = atomicWtsSessionLocked.load(std::memory_order_acquire);
            bool const svcLocked = atomicServiceSessionLocked.load(std::memory_order_acquire);
            auto const desktopKind = static_cast<MiDisplay::InputService::DesktopKind>(
                atomicServiceDesktopKind.load(std::memory_order_acquire));
            bool secureDesktop =
                (desktopKind == MiDisplay::InputService::DesktopKind::Winlogon)
                || (desktopKind == MiDisplay::InputService::DesktopKind::ScreenSaver);
            if (!atomicServiceConnected.load(std::memory_order_acquire))
            {
                secureDesktop = secureDesktop || !IsInputDesktopAccessible();
            }
            sm.SetSessionSecurityState(wtsLocked || svcLocked, secureDesktop);
        }

        // Phase 3 Rust core-rs 协同引擎后端（默认 RustCoreV3；初始化失败或开关切换时自动回退 Legacy）
        std::atomic<bool> persistedV3Enabled{ true };
        std::atomic<bool> rustBackendAllowed{ false };
        std::atomic<MiDisplay::Synergy::KvmEngineBackend> activeBackend{ MiDisplay::Synergy::KvmEngineBackend::Legacy };
        std::mutex rustLifecycleMutex;
        MiDisplay::Synergy::RustSynergyBridge rustBridge;
        std::mutex rustDdcCbMutex;
        MiDisplay::Synergy::RustSynergyBridge::DdcExecuteFn rustDdcCb;
        // 叶子锁：跟踪经服务中继喂入 Rust 的本地物理按下 HID usage（用于打标 kLocalHidFlagKeyRepeat，防长按 Esc 误触发 3xEsc）
        std::mutex rustHeldLocalKeysMutex;
        std::array<uint64_t, 4> rustHeldLocalHidKeys{};
        // 叶子锁：跟踪从 Rust 注入队列出队的 AI Agent 键鼠按下状态（用于展开 kInjectKindKeyUpSweep）
        std::mutex rustAgentHeldMutex;
        std::array<uint64_t, 4> rustAgentHeldHidKeys{};
        uint8_t rustAgentHeldButtonsMask{ 0u };
        // 叶子锁：缓存已同步至 Rust 的 poolMode / focusHostId / pollingHz，避免热路径重复 FFI 调用
        std::mutex rustSyncStateMutex;
        std::optional<uint8_t> lastSyncedRustPoolMode;
        std::optional<std::string> lastSyncedRustFocusHostId;
        std::optional<uint16_t> lastSyncedRustPollingHz;

        bool IsRustCoreActive() const noexcept
        {
            return activeBackend.load(std::memory_order_acquire) == MiDisplay::Synergy::KvmEngineBackend::RustCoreV3
                && rustBridge.IsInitialized();
        }

        static uint8_t MapPoolModeToRust(PoolMode mode) noexcept
        {
            switch (mode)
            {
            case PoolMode::PooledOpen:
                return MiDisplay::Synergy::kPoolModePooledOpen;
            case PoolMode::PooledCursorLocked:
                return MiDisplay::Synergy::kPoolModePooledCursorLocked;
            case PoolMode::Locked:
            default:
                return MiDisplay::Synergy::kPoolModeLocked;
            }
        }

        bool UpdateRustHeldLocalKey(uint16_t hidUsage, bool isDown) noexcept
        {
            if (hidUsage >= 256u)
            {
                return false;
            }
            std::lock_guard<std::mutex> lk(rustHeldLocalKeysMutex);
            size_t const wordIdx = static_cast<size_t>(hidUsage >> 6u);
            uint64_t const bit = uint64_t{ 1u } << static_cast<unsigned>(hidUsage & 63u);
            bool const wasHeld = (rustHeldLocalHidKeys[wordIdx] & bit) != 0u;
            if (isDown)
            {
                rustHeldLocalHidKeys[wordIdx] |= bit;
                return wasHeld;
            }
            rustHeldLocalHidKeys[wordIdx] &= ~bit;
            return false;
        }

        void ClearRustHeldLocalKeys() noexcept
        {
            std::lock_guard<std::mutex> lk(rustHeldLocalKeysMutex);
            rustHeldLocalHidKeys.fill(0u);
        }

        void TrackRustAgentKey(uint16_t hidUsage, bool down) noexcept
        {
            if (hidUsage >= 256u)
            {
                return;
            }
            std::lock_guard<std::mutex> lk(rustAgentHeldMutex);
            size_t const wordIdx = static_cast<size_t>(hidUsage >> 6u);
            uint64_t const bit = uint64_t{ 1u } << static_cast<unsigned>(hidUsage & 63u);
            if (down)
            {
                rustAgentHeldHidKeys[wordIdx] |= bit;
            }
            else
            {
                rustAgentHeldHidKeys[wordIdx] &= ~bit;
            }
        }

        void TrackRustAgentButton(uint16_t btnCode, bool down) noexcept
        {
            if (btnCode < 1u || btnCode > 5u)
            {
                return;
            }
            std::lock_guard<std::mutex> lk(rustAgentHeldMutex);
            uint8_t const bit = static_cast<uint8_t>(1u << static_cast<unsigned>(btnCode - 1u));
            if (down)
            {
                rustAgentHeldButtonsMask |= bit;
            }
            else
            {
                rustAgentHeldButtonsMask = static_cast<uint8_t>(rustAgentHeldButtonsMask & ~bit);
            }
        }

        void ClearRustAgentHeldState() noexcept
        {
            std::lock_guard<std::mutex> lk(rustAgentHeldMutex);
            rustAgentHeldHidKeys.fill(0u);
            rustAgentHeldButtonsMask = 0u;
        }

        void ExpandRustAgentKeyUpSweep(
            uint16_t specificHidUsage,
            uint64_t nowUs,
            std::vector<PendingInjectOp>& ops)
        {
            if (specificHidUsage != 0u)
            {
                TrackRustAgentKey(specificHidUsage, false);
                PendingInjectOp upOp{};
                upOp.sessionId = 0u;
                upOp.enqueueUs = nowUs;
                upOp.kind = PendingInjectKind::KeyHid;
                upOp.code = specificHidUsage;
                upOp.down = false;
                ops.push_back(upOp);
                return;
            }
            std::array<uint64_t, 4> keysSnapshot{};
            uint8_t btnsSnapshot = 0u;
            {
                std::lock_guard<std::mutex> lk(rustAgentHeldMutex);
                keysSnapshot = rustAgentHeldHidKeys;
                btnsSnapshot = rustAgentHeldButtonsMask;
                rustAgentHeldHidKeys.fill(0u);
                rustAgentHeldButtonsMask = 0u;
            }
            for (uint16_t btn = 1u; btn <= 5u; ++btn)
            {
                if ((btnsSnapshot & static_cast<uint8_t>(1u << static_cast<unsigned>(btn - 1u))) != 0u)
                {
                    PendingInjectOp upBtn{};
                    upBtn.sessionId = 0u;
                    upBtn.enqueueUs = nowUs;
                    upBtn.kind = PendingInjectKind::MouseButton;
                    upBtn.code = btn;
                    upBtn.down = false;
                    ops.push_back(upBtn);
                }
            }
            for (size_t wordIdx = 0u; wordIdx < keysSnapshot.size(); ++wordIdx)
            {
                uint64_t const word = keysSnapshot[wordIdx];
                if (word == 0u) continue;
                for (unsigned bitIdx = 0u; bitIdx < 64u; ++bitIdx)
                {
                    if ((word & (uint64_t{ 1u } << bitIdx)) != 0u)
                    {
                        PendingInjectOp upKey{};
                        upKey.sessionId = 0u;
                        upKey.enqueueUs = nowUs;
                        upKey.kind = PendingInjectKind::KeyHid;
                        upKey.code = static_cast<uint16_t>(wordIdx * 64u + bitIdx);
                        upKey.down = false;
                        ops.push_back(upKey);
                    }
                }
            }
        }

        void ResetRustSyncStateCache() noexcept
        {
            std::lock_guard<std::mutex> lk(rustSyncStateMutex);
            lastSyncedRustPoolMode.reset();
            lastSyncedRustFocusHostId.reset();
            lastSyncedRustPollingHz.reset();
        }

        void SyncRustKvmPollingHz(uint16_t pollingHz) noexcept
        {
            if (pollingHz == 0u || !IsRustCoreActive())
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                if (lastSyncedRustPollingHz.has_value() && *lastSyncedRustPollingHz == pollingHz)
                {
                    return;
                }
            }
            if (rustBridge.SetPollingRateHz(pollingHz))
            {
                std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                lastSyncedRustPollingHz = pollingHz;
            }
        }

        void SyncRustKvmStateSnapshot(
            uint8_t poolMode,
            std::string const& focusHostId,
            uint16_t pollingHz) noexcept
        {
            if (!IsRustCoreActive())
            {
                return;
            }
            bool poolChanged = false;
            bool focusChanged = false;
            bool pollChanged = false;
            {
                std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                poolChanged = !lastSyncedRustPoolMode.has_value() || *lastSyncedRustPoolMode != poolMode;
                focusChanged = !focusHostId.empty()
                    && (!lastSyncedRustFocusHostId.has_value() || *lastSyncedRustFocusHostId != focusHostId);
                pollChanged = (pollingHz > 0u)
                    && (!lastSyncedRustPollingHz.has_value() || *lastSyncedRustPollingHz != pollingHz);
            }
            if (!poolChanged && !focusChanged && !pollChanged)
            {
                return;
            }
            try
            {
                if (poolChanged && rustBridge.SetPoolMode(poolMode))
                {
                    std::string localCanon;
                    if (poolMode == MiDisplay::Synergy::kPoolModeLocked)
                    {
                        ClearRustHeldLocalKeys();
                        localCanon = rustBridge.LocalHostId();
                    }
                    std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                    lastSyncedRustPoolMode = poolMode;
                    if (poolMode == MiDisplay::Synergy::kPoolModeLocked && !localCanon.empty())
                    {
                        // Rust set_pool_mode(Locked) resets active focus back to canonical localHostId.
                        lastSyncedRustFocusHostId = localCanon;
                        focusChanged = !focusHostId.empty()
                            && MiDisplay::Synergy::CanonicalizeHostId(focusHostId) != localCanon;
                    }
                }
                if (focusChanged)
                {
                    std::string const canonFocus = MiDisplay::Synergy::CanonicalizeHostId(focusHostId);
                    bool needFocusCall = true;
                    {
                        std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                        if (lastSyncedRustFocusHostId.has_value()
                            && MiDisplay::Synergy::CanonicalizeHostId(*lastSyncedRustFocusHostId) == canonFocus)
                        {
                            lastSyncedRustFocusHostId = focusHostId;
                            needFocusCall = false;
                        }
                    }
                    if (needFocusCall && rustBridge.FocusHost(canonFocus))
                    {
                        ClearRustHeldLocalKeys();
                        std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                        lastSyncedRustFocusHostId = focusHostId;
                    }
                }
                if (pollChanged && rustBridge.SetPollingRateHz(pollingHz))
                {
                    std::lock_guard<std::mutex> lk(rustSyncStateMutex);
                    lastSyncedRustPollingHz = pollingHz;
                }
            }
            catch (...)
            {
            }
        }

        void SyncRustKvmStateFromStateLocked() noexcept
        {
            if (!IsRustCoreActive())
            {
                return;
            }
            uint8_t const poolMode = MapPoolModeToRust(sm.CurrentPoolMode());
            std::string const& focusHostId = sm.ActiveFocusHostId();
            int const hz = atomicEffectivePollingHz.load(std::memory_order_acquire);
            uint16_t const pollingHz = (hz > 0 && hz <= 65535) ? static_cast<uint16_t>(hz) : 0u;
            SyncRustKvmStateSnapshot(poolMode, focusHostId, pollingHz);
        }

        // 须在持有 rustLifecycleMutex 且未持有 stateMutex 时调用
        void ApplyBackendPreferenceLocked(bool v3Enabled) noexcept
        {
            try
            {
                using namespace MiDisplay::Synergy;
                KvmEngineBackend const resolved = ResolveKvmEngineBackendFromEnv(v3Enabled);
                if (resolved == KvmEngineBackend::Legacy)
                {
                    activeBackend.store(KvmEngineBackend::Legacy, std::memory_order_release);
                    ClearRustHeldLocalKeys();
                    ClearRustAgentHeldState();
                    ResetRustSyncStateCache();
                    if (rustBridge.IsInitialized())
                    {
                        (void)rustBridge.SetEngineV3Enabled(false);
                    }
                    MiDisplay::AppLogger::Shared().Info(
                        "[KVM] Using Legacy backend (per config or MIDISPLAY_KVM_BACKEND override)",
                        MiDisplay::LogCategory::Input);
                    return;
                }

                bool const wasActive =
                    (activeBackend.load(std::memory_order_acquire) == KvmEngineBackend::RustCoreV3);
                if (!rustBridge.IsInitialized())
                {
                    std::string bridgeHostId;
                    {
                        std::lock_guard<std::mutex> lk(stateMutex);
                        bridgeHostId = localHostId;
                    }
                    RustSynergyBridge::DdcExecuteFn ddcCb;
                    {
                        std::lock_guard<std::mutex> clk(rustDdcCbMutex);
                        ddcCb = rustDdcCb;
                    }
                    rustBridge.SetInjectReadyCallback([this]() {
                        DrainRustInjectBatchToQueue();
                    });
                    rustBridge.SetDdcExecuteCallback(std::move(ddcCb));
                    if (!rustBridge.Initialize(bridgeHostId, "MiDisplay-Windows", "windows"))
                    {
                        rustBridge.SetInjectReadyCallback({});
                        rustBridge.Shutdown();
                        ClearRustHeldLocalKeys();
                        ClearRustAgentHeldState();
                        ResetRustSyncStateCache();
                        activeBackend.store(KvmEngineBackend::Legacy, std::memory_order_release);
                        MiDisplay::AppLogger::Shared().Warn(
                            "[KVM] RustCoreV3 initialization failed; gracefully falling back to Legacy backend",
                            MiDisplay::LogCategory::Input);
                        return;
                    }
                }

                (void)rustBridge.SetEngineV3Enabled(true);
                if (!wasActive)
                {
                    ClearRustHeldLocalKeys();
                    ClearRustAgentHeldState();
                    ResetRustSyncStateCache();
                    activeBackend.store(KvmEngineBackend::RustCoreV3, std::memory_order_release);
                    uint8_t poolMode = kPoolModeLocked;
                    std::string focusHostId;
                    uint16_t pollingHz = 0u;
                    {
                        std::lock_guard<std::mutex> lk(stateMutex);
                        poolMode = MapPoolModeToRust(sm.CurrentPoolMode());
                        focusHostId = sm.ActiveFocusHostId();
                        int const hz = atomicEffectivePollingHz.load(std::memory_order_acquire);
                        if (hz > 0 && hz <= 65535)
                        {
                            pollingHz = static_cast<uint16_t>(hz);
                        }
                    }
                    SyncRustKvmStateSnapshot(poolMode, focusHostId, pollingHz);
                    MiDisplay::AppLogger::Shared().Info(
                        "[KVM] RustCoreV3 backend initialized (hostId=" + rustBridge.LocalHostId() + ")",
                        MiDisplay::LogCategory::Input);
                }
            }
            catch (...)
            {
            }
        }

        void DrainRustInjectBatchToQueue()
        {
            if (!IsRustCoreActive())
            {
                return;
            }
            std::vector<MdInjectEvent> events;
            if (!rustBridge.PopInjectBatch(events, 128u) || events.empty())
            {
                return;
            }
            uint64_t const nowUs = MonotonicNowUs();
            std::vector<PendingInjectOp> ops;
            ops.reserve(events.size());
            for (auto const& ev : events)
            {
                // Legacy 仍持有 Windows 人类 KVM 数据面；此处仅消费 AI Agent 注入与清扫，
                // 避免与 Legacy HandleLocalEmergencyEscLocked 产生双重 key-up sweep。
                if (ev.actor_kind != static_cast<uint8_t>(MD_ACTOR_AI_AGENT))
                {
                    continue;
                }
                PendingInjectOp op{};
                op.sessionId = 0u;
                op.enqueueUs = nowUs;
                switch (ev.kind)
                {
                case MiDisplay::Synergy::kInjectKindMoveRel:
                    op.kind = PendingInjectKind::MouseMoveRelative;
                    op.x = ev.param1;
                    op.y = ev.param2;
                    ops.push_back(op);
                    break;
                case MiDisplay::Synergy::kInjectKindMoveAbsWarp:
                    op.kind = PendingInjectKind::WarpAbsolute;
                    op.x = ev.param1;
                    op.y = ev.param2;
                    ops.push_back(op);
                    break;
                case MiDisplay::Synergy::kInjectKindMouseBtn:
                    op.kind = PendingInjectKind::MouseButton;
                    op.code = ev.hid_usage;
                    op.down = (ev.param1 != 0);
                    TrackRustAgentButton(op.code, op.down);
                    ops.push_back(op);
                    break;
                case MiDisplay::Synergy::kInjectKindWheel:
                    op.kind = PendingInjectKind::MouseWheel;
                    op.x = ev.param1;
                    op.y = ev.param2;
                    ops.push_back(op);
                    break;
                case MiDisplay::Synergy::kInjectKindKeyHid:
                    op.kind = PendingInjectKind::KeyHid;
                    op.code = ev.hid_usage;
                    op.down = (ev.param1 != 0);
                    TrackRustAgentKey(op.code, op.down);
                    ops.push_back(op);
                    break;
                case MiDisplay::Synergy::kInjectKindKeyUpSweep:
                    ExpandRustAgentKeyUpSweep(ev.hid_usage, nowUs, ops);
                    break;
                default:
                    break;
                }
            }
            if (!ops.empty())
            {
                EnqueueRemoteInjectBatch(ops);
            }
        }

        void FeedRelayedHookEventToRust(
            MiDisplay::InputService::HookEvent const& ev,
            int64_t eventMonoUs)
        {
            using namespace MiDisplay::InputService;
            using namespace MiDisplay::Synergy;
            if (!IsRustCoreActive())
            {
                return;
            }
            uint32_t baseFlags = 0u;
            if (static_cast<DesktopKind>(atomicServiceDesktopKind.load(std::memory_order_acquire)) == DesktopKind::Winlogon)
            {
                baseFlags |= kLocalHidFlagElevatedDesktop;
            }

            MdLocalHidEvent hidEv{};
            hidEv.actor_kind = static_cast<uint8_t>(MD_ACTOR_HUMAN);
            hidEv.flags = baseFlags;
            hidEv.host_mono_us = eventMonoUs;

            switch (ev.kind)
            {
            case HookEventKind::EmergencyEscTriggered:
                // 不在此处重复调用 SetPoolMode(Locked) 清扫：后续 Legacy HandleLocalEmergencyEscLocked
                // 将执行唯一一次人键清扫并通过 OnSessionTransitionLocked 同步池模式至 Rust。
                ClearRustHeldLocalKeys();
                return;
            case HookEventKind::KeyDown:
            case HookEventKind::KeyUp:
            {
                uint16_t const scanCode = static_cast<uint16_t>(ev.dx & 0xFFFF);
                bool const extended = (ev.flags & kHookKeyFlagExtended) != 0u;
                auto const hid = Win32ToHid(scanCode, extended, static_cast<uint16_t>(ev.code));
                if (!hid.has_value())
                {
                    return;
                }
                bool const isDown = (ev.kind == HookEventKind::KeyDown);
                hidEv.kind = isDown ? kLocalHidKindKeyDown : kLocalHidKindKeyUp;
                hidEv.hid_usage = *hid;
                if (UpdateRustHeldLocalKey(*hid, isDown))
                {
                    hidEv.flags |= kLocalHidFlagKeyRepeat;
                }
                break;
            }
            case HookEventKind::MouseMoveAbs:
                hidEv.kind = kLocalHidKindMouseMoveAbs;
                hidEv.x = ev.x;
                hidEv.y = ev.y;
                hidEv.dx = ev.dx;
                hidEv.dy = ev.dy;
                break;
            case HookEventKind::MouseMoveRel:
                hidEv.kind = kLocalHidKindMouseMoveRel;
                hidEv.x = ev.x;
                hidEv.y = ev.y;
                hidEv.dx = ev.dx;
                hidEv.dy = ev.dy;
                break;
            case HookEventKind::MouseButton:
            {
                uint16_t btn = 0u;
                bool down = false;
                if (ev.code >= 1u && ev.code <= 5u)
                {
                    btn = static_cast<uint16_t>(ev.code);
                    down = ((ev.flags & 1u) != 0u) || (ev.flags == 0u && ev.dx != 0);
                }
                else
                {
                    switch (ev.code)
                    {
                    case WM_LBUTTONDOWN: btn = kMouseBtnLeft; down = true; break;
                    case WM_LBUTTONUP:   btn = kMouseBtnLeft; down = false; break;
                    case WM_RBUTTONDOWN: btn = kMouseBtnRight; down = true; break;
                    case WM_RBUTTONUP:   btn = kMouseBtnRight; down = false; break;
                    case WM_MBUTTONDOWN: btn = kMouseBtnMiddle; down = true; break;
                    case WM_MBUTTONUP:   btn = kMouseBtnMiddle; down = false; break;
                    case WM_XBUTTONDOWN: btn = (HIWORD(ev.flags) == XBUTTON2 || ev.dx == 2) ? kMouseBtnForward : kMouseBtnBack; down = true; break;
                    case WM_XBUTTONUP:   btn = (HIWORD(ev.flags) == XBUTTON2 || ev.dx == 2) ? kMouseBtnForward : kMouseBtnBack; down = false; break;
                    default: return;
                    }
                }
                hidEv.kind = kLocalHidKindMouseBtn;
                hidEv.hid_usage = btn;
                hidEv.x = down ? 1 : 0;
                break;
            }
            case HookEventKind::MouseWheel:
                hidEv.kind = kLocalHidKindWheel;
                hidEv.x = ev.dx;
                hidEv.y = ev.dy;
                break;
            default:
                return;
            }
            (void)rustBridge.OnLocalHidEvent(hidEv);
        }

        // 叶子锁 serviceStatusMutex：缓存最新服务状态，绝不在持锁期间调任何外部回调或取 stateMutex
        mutable std::mutex serviceStatusMutex;
        InputServiceStatus cachedServiceStatus{};

        // 叶子锁 relayedHookMutex：InputServiceClient IO 线程 -> workerThread 的有界钩子事件中继队列
        struct RelayedHookEntry
        {
            MiDisplay::InputService::HookEvent event{};
            bool microsecondTimestamps{ false };
        };
        std::mutex relayedHookMutex;
        std::deque<RelayedHookEntry> relayedHookQueue;
        bool relayedHookPostPending{ false };
        bool hasLastRelayedCursor{ false };
        int32_t lastRelayedCursorX{ 0 };
        int32_t lastRelayedCursorY{ 0 };

        // 叶子锁 policySendMutex：策略去重缓存，确保仅在策略变更或重连时向 Helper 下发 UpdateCapturePolicy
        std::mutex policySendMutex;
        bool hasLastSentPolicy{ false };
        MiDisplay::InputService::UpdateCapturePolicyPayload lastSentPolicy{};
        uint16_t lastSentPolicyFlags{ 0u };

        bool IsServiceHookRelayCapable() const noexcept
        {
            if (!atomicServiceConnected.load(std::memory_order_acquire))
            {
                return false;
            }
            uint32_t const caps = inputServiceClient.CapabilityFlags();
            return (caps == 0u) || ((caps & MiDisplay::InputService::kCapHookRelay) != 0u);
        }

        bool ShouldUseServiceHookRelayLocked() const noexcept
        {
            if (!IsServiceHookRelayCapable())
            {
                return false;
            }
            // 实屏校准仅在普通交互桌面进行，交由本地钩子同步处理蓝带命中吞并与 Esc 退出，避免点击穿透
            if (calibrationActiveFlag)
            {
                return false;
            }
            return config.enabled;
        }

        void PostSyncServicePolicy() noexcept
        {
            if (!atomicServiceConnected.load(std::memory_order_acquire))
            {
                return;
            }
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (target != nullptr)
            {
                PostMessageW(target, kMsgSyncServicePolicy, 0, 0);
            }
        }

        void PostArmKeyMergeTimer() noexcept
        {
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (target != nullptr)
            {
                PostMessageW(target, kMsgArmKeyMergeTimer, 0, 0);
            }
        }

        std::pair<MiDisplay::InputService::UpdateCapturePolicyPayload, uint16_t> BuildCapturePolicyLocked() const noexcept
        {
            using namespace MiDisplay::InputService;
            UpdateCapturePolicyPayload policy{};
            uint16_t policyFlags = 0u;
            bool const wantRelay = ShouldUseServiceHookRelayLocked();
            policy.hookRelayEnabled = wantRelay;

            if (!wantRelay)
            {
                policy.mode = CaptureMode::Idle;
            }
            else if (sm.State() == KvmState::PooledRemoteFocus)
            {
                policy.mode = CaptureMode::CrossedToPeer;
            }
            else if (calibrationActiveFlag)
            {
                policy.mode = CaptureMode::CalibrationActive;
            }
            else if (IsLocalFocusReceivableState(sm.State()))
            {
                policy.mode = CaptureMode::CrossingArmed;
            }
            else
            {
                policy.mode = CaptureMode::Idle;
            }

            // Symmetric KVM v2：双端全对称始终下发有效 Toggle 快捷键（不再按 role 门控）
            if (wantRelay && !calibrationActiveFlag && config.enabled)
            {
                policy.toggleVk = config.toggleVk;
                policy.toggleModifiersMask = config.toggleModMask & kModMask;
            }

            if (wantRelay && !calibrationActiveFlag)
            {
                int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                if (IsLocalFocusReceivableState(sm.State()))
                {
                    if (motionLease.IsHeldByOther(localHostId, nowQpcUs)
                        || returnWarpFence.ShouldBlockHardwareMove(MonotonicNowMs()))
                    {
                        policyFlags |= kPolicyFlagSwallowLocalMouseForPeerLease;
                    }
                    if (keyMergeQueue.IsSourceActive(KeySource::Remote, nowQpcUs) || !keyMergeQueue.Empty())
                    {
                        policyFlags |= kPolicyFlagSwallowLocalKeysForMerge;
                    }
                    if (reverseInboundCoordinator.IsActive())
                    {
                        policyFlags |= kPolicyFlagSwallowLocalLeftForDrag;
                    }
                }
                else if (sm.State() == KvmState::PooledRemoteFocus)
                {
                    if (motionLease.IsHeldByOther(localHostId, nowQpcUs))
                    {
                        policyFlags |= kPolicyFlagSwallowLocalMouseForPeerLease;
                    }
                    if (dragCoordinator.IsCrossedDragActive()
                        || (mouseLeftPassedToLocalOs
                            && (dragCache.HasValidCandidate(activeDragGestureId)
                                || (dragCache.ProbedGestureId() == activeDragGestureId
                                    && dragCache.IsProbeInFlight()))))
                    {
                        policyFlags |= kPolicyFlagSwallowLocalLeftForDrag;
                    }
                }
            }

            if (policy.mode == CaptureMode::CrossedToPeer && localCursorLocked)
            {
                policy.clipEnabled = true;
                policy.clipRect = RectI32{
                    static_cast<int32_t>(lockAnchorPt.x),
                    static_cast<int32_t>(lockAnchorPt.y),
                    static_cast<int32_t>(lockAnchorPt.x + 1),
                    static_cast<int32_t>(lockAnchorPt.y + 1)
                };
            }
            else if (reverseSourceCursorParked)
            {
                policy.clipEnabled = true;
                policy.clipRect = RectI32{
                    static_cast<int32_t>(reverseSourceParkedPt.x),
                    static_cast<int32_t>(reverseSourceParkedPt.y),
                    static_cast<int32_t>(reverseSourceParkedPt.x + 1),
                    static_cast<int32_t>(reverseSourceParkedPt.y + 1)
                };
            }

            auto const& geoms = sm.Geometries();
            uint32_t seamCount = 0;
            for (auto const& g : geoms)
            {
                if (!g.valid || seamCount >= kMaxSeamRects)
                {
                    continue;
                }
                double const s0 = (std::min)(g.LocalSeamStart(), g.LocalSeamEnd());
                double const s1 = (std::max)(g.LocalSeamStart(), g.LocalSeamEnd());
                if ((s1 - s0) < 1.0)
                {
                    continue;
                }
                RectI32 rc{};
                switch (g.localExitEdge)
                {
                case PeerLayout::AdjacencyEdge::Left:
                {
                    int32_t const ex = static_cast<int32_t>(std::lround(g.localDisplay.boundsX));
                    rc = RectI32{ ex - 2, static_cast<int32_t>(std::lround(s0)), ex + 2, static_cast<int32_t>(std::lround(s1)) };
                    break;
                }
                case PeerLayout::AdjacencyEdge::Right:
                {
                    int32_t const ex = static_cast<int32_t>(std::lround(g.localDisplay.boundsX + g.localDisplay.boundsW));
                    rc = RectI32{ ex - 2, static_cast<int32_t>(std::lround(s0)), ex + 2, static_cast<int32_t>(std::lround(s1)) };
                    break;
                }
                case PeerLayout::AdjacencyEdge::Top:
                {
                    int32_t const ey = static_cast<int32_t>(std::lround(g.localDisplay.boundsY));
                    rc = RectI32{ static_cast<int32_t>(std::lround(s0)), ey - 2, static_cast<int32_t>(std::lround(s1)), ey + 2 };
                    break;
                }
                case PeerLayout::AdjacencyEdge::Bottom:
                {
                    int32_t const ey = static_cast<int32_t>(std::lround(g.localDisplay.boundsY + g.localDisplay.boundsH));
                    rc = RectI32{ static_cast<int32_t>(std::lround(s0)), ey - 2, static_cast<int32_t>(std::lround(s1)), ey + 2 };
                    break;
                }
                }
                policy.seamRects[seamCount++] = rc;
            }
            policy.seamRectCount = seamCount;
            return { policy, policyFlags };
        }

        // 调用方已持有 stateMutex；锁序严格单向 stateMutex -> policySendMutex -> InputServiceClient::writeMutex
        // （全纯叶子锁，零同步 I/O、零回调、零 HWND 访问）。
        void EnqueueCapturePolicyToServiceLocked(bool force = false)
        {
            auto built = BuildCapturePolicyLocked();
            MiDisplay::InputService::UpdateCapturePolicyPayload const& policy = built.first;
            uint16_t const policyFlags = built.second;
            atomicServiceHookRelayActive.store(policy.hookRelayEnabled, std::memory_order_release);
            if (!atomicServiceConnected.load(std::memory_order_acquire))
            {
                return;
            }

            bool shouldSend = false;
            {
                std::lock_guard<std::mutex> plk(policySendMutex);
                if (force || !hasLastSentPolicy || !(lastSentPolicy == policy) || lastSentPolicyFlags != policyFlags)
                {
                    lastSentPolicy = policy;
                    lastSentPolicyFlags = policyFlags;
                    hasLastSentPolicy = true;
                    shouldSend = true;
                }
            }
            if (shouldSend)
            {
                (void)inputServiceClient.SendCapturePolicy(policy, policyFlags);
            }
        }

        // 严禁在持有 stateMutex 时调用！
        void SyncCapturePolicyToService(bool force = false)
        {
            std::lock_guard<std::mutex> lk(stateMutex);
            EnqueueCapturePolicyToServiceLocked(force);
        }

        // 由 InputServiceClient IO 线程调用（严禁获取 stateMutex，避免锁序反转）
        void HandleInputServiceStatusChanged(InputServiceStatus const& incoming)
        {
            bool const prevConnected = atomicServiceConnected.exchange(incoming.connected, std::memory_order_acq_rel);
            atomicServiceDesktopAttached.store(incoming.desktopAttached, std::memory_order_release);
            atomicServiceDesktopKind.store(incoming.desktopKind, std::memory_order_release);

            InputServiceStatus merged = incoming;
            if (incoming.connected)
            {
                atomicUipiBlockedHint.store(false, std::memory_order_release);
                merged.uipiBlockedHint = false;
            }
            else
            {
                if (prevConnected)
                {
                    atomicServiceHookRelayActive.store(false, std::memory_order_release);
                }
                atomicServiceSessionLocked.store(false, std::memory_order_release);
                merged.uipiBlockedHint = incoming.uipiBlockedHint
                    || atomicUipiBlockedHint.load(std::memory_order_acquire);
            }

            {
                std::lock_guard<std::mutex> lk(serviceStatusMutex);
                cachedServiceStatus = merged;
            }

            if (prevConnected != incoming.connected)
            {
                {
                    std::lock_guard<std::mutex> plk(policySendMutex);
                    hasLastSentPolicy = false;
                }
                HWND target = postTargetHwnd.load(std::memory_order_acquire);
                if (target != nullptr)
                {
                    PostMessageW(target, kMsgServiceStatusChanged, incoming.connected ? 1u : 0u, 0);
                }
            }

            if (callbacks.onInputServiceStatusChanged)
            {
                callbacks.onInputServiceStatusChanged(merged);
            }
        }

        // 由 InputServiceClient IO 线程调用（严禁获取 stateMutex）
        void HandleInputServiceDesktopChanged(MiDisplay::InputService::DesktopChangedPayload const& dc)
        {
            atomicServiceDesktopKind.store(static_cast<uint8_t>(dc.desktopKind), std::memory_order_release);
            atomicServiceDesktopAttached.store(dc.desktopAttached, std::memory_order_release);
            atomicServiceSessionLocked.store(dc.sessionLocked, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(serviceStatusMutex);
                cachedServiceStatus.desktopKind = static_cast<uint8_t>(dc.desktopKind);
                cachedServiceStatus.desktopAttached = dc.desktopAttached;
            }
            MiDisplay::AppLogger::Shared().Info(
                "[InputService] 桌面状态变更 desktopKind="
                + std::to_string(static_cast<unsigned>(dc.desktopKind))
                + " attached=" + (dc.desktopAttached ? "1" : "0")
                + " sessionLocked=" + (dc.sessionLocked ? "1" : "0"),
                MiDisplay::LogCategory::Input);

            if (IsRustCoreActive())
            {
                using namespace MiDisplay::InputService;
                using namespace MiDisplay::Synergy;
                uint8_t boundary = kBoundaryCleared;
                std::string_view detail = "default_desktop";
                switch (dc.desktopKind)
                {
                case DesktopKind::Winlogon:
                    boundary = kBoundaryWinlogon;
                    detail = "winlogon_desktop";
                    break;
                case DesktopKind::ScreenSaver:
                    boundary = kBoundaryScreenSaver;
                    detail = "screensaver_desktop";
                    break;
                case DesktopKind::Default:
                    if (dc.sessionLocked)
                    {
                        boundary = kBoundarySessionLocked;
                        detail = "session_locked";
                    }
                    break;
                case DesktopKind::Other:
                case DesktopKind::Unknown:
                default:
                    if (dc.sessionLocked)
                    {
                        boundary = kBoundarySessionLocked;
                        detail = "session_locked";
                    }
                    else
                    {
                        return;
                    }
                    break;
                }
                if (boundary != kBoundaryCleared)
                {
                    ClearRustHeldLocalKeys();
                }
                (void)rustBridge.NotifySensitiveBoundary(boundary, detail, NowHostMonoUs());
            }
        }

        // 由 InputServiceClient IO 线程调用（严禁获取 stateMutex，队列有界防积压）
        void EnqueueRelayedHookEvents(
            MiDisplay::InputService::HookEventBatchPayload const& batch,
            uint16_t frameFlags = 0u)
        {
            if (batch.eventCount == 0u)
            {
                return;
            }
            bool const usesMicroUs = (frameFlags & MiDisplay::InputService::kFrameFlagMicrosecondTimestamps) != 0u;
            bool shouldPost = false;
            {
                std::lock_guard<std::mutex> lk(relayedHookMutex);
                uint32_t const count = (std::min)(batch.eventCount, MiDisplay::InputService::kMaxHookEventsPerBatch);
                for (uint32_t i = 0; i < count; ++i)
                {
                    auto const& ev = batch.events[i];
                    if (relayedHookQueue.size() >= kMaxRelayedHookQueueSize)
                    {
                        // 优先丢弃队首旧鼠标移动事件，保留按键/Toggle/3xEsc/按键抬起
                        bool droppedMove = false;
                        for (auto it = relayedHookQueue.begin(); it != relayedHookQueue.end(); ++it)
                        {
                            if (it->event.kind == MiDisplay::InputService::HookEventKind::MouseMoveAbs
                                || it->event.kind == MiDisplay::InputService::HookEventKind::MouseMoveRel)
                            {
                                relayedHookQueue.erase(it);
                                droppedMove = true;
                                break;
                            }
                        }
                        if (!droppedMove && !relayedHookQueue.empty())
                        {
                            relayedHookQueue.pop_front();
                        }
                    }
                    relayedHookQueue.push_back(RelayedHookEntry{ ev, usesMicroUs });
                }
                if (!relayedHookPostPending)
                {
                    relayedHookPostPending = true;
                    shouldPost = true;
                }
            }
            if (shouldPost)
            {
                HWND target = postTargetHwnd.load(std::memory_order_acquire);
                if (target == nullptr || PostMessageW(target, kMsgProcessRelayedHooks, 0, 0) == FALSE)
                {
                    std::lock_guard<std::mutex> lk(relayedHookMutex);
                    relayedHookPostPending = false;
                }
            }
        }

        // 由 injectThread 在服务离线且本机 SendInput 失败时调用（限频诊断日志 + 置位 UIPI 提示）
        void ReportLocalUipiBlockedFromInjectThread()
        {
            if (atomicServiceConnected.load(std::memory_order_acquire))
            {
                return;
            }
            bool const firstHint = !atomicUipiBlockedHint.exchange(true, std::memory_order_acq_rel);
            if (firstHint)
            {
                inputServiceClient.SetUipiBlockedHint(true);
            }
            uint64_t const nowMs = MonotonicNowMs();
            uint64_t prevMs = g_lastUipiHintLogMs.load(std::memory_order_relaxed);
            if (nowMs >= prevMs && (nowMs - prevMs) >= 10000u)
            {
                if (g_lastUipiHintLogMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_relaxed))
                {
                    MiDisplay::AppLogger::Shared().Warn(
                        "[KVM] 检测到本机 SendInput 被 UIPI 高权窗口拦截且系统输入服务未连接，请在设置中开启「系统输入服务（设备管理器 / PIN / UAC）」",
                        MiDisplay::LogCategory::Input);
                }
            }
        }

        struct OutboundNetworkBatch
        {
            std::vector<PendingDragTokenAuth> dragTokenAuths;
            std::vector<std::string> dragTokenRevokes;
            std::vector<PendingSafeCancel> safeCancels;
            bool clearRemoteDragSession{ false };
            std::vector<std::pair<PeerProtocol::PeerMessageType, std::string>> jsonMessages;
            std::vector<PendingReverseInboundCommit> reverseInboundCommits;
            std::vector<std::vector<uint8_t>> binaryBatches;
            std::vector<std::pair<MiDisplay::LogLevel, std::string>> logMessages;
            bool hasCrossingModeChange{ false };
            bool crossingActive{ false };
            bool cursorLockedOnPeer{ false };
            bool hasPooledClockRateChange{ false };
            bool pooledClockRateActive{ false };

            bool Empty() const noexcept
            {
                return dragTokenAuths.empty()
                    && dragTokenRevokes.empty()
                    && safeCancels.empty()
                    && !clearRemoteDragSession
                    && jsonMessages.empty()
                    && reverseInboundCommits.empty()
                    && binaryBatches.empty()
                    && logMessages.empty()
                    && !hasCrossingModeChange
                    && !hasPooledClockRateChange;
            }
        };

        void QueueAsyncLogLocked(MiDisplay::LogLevel level, std::string msg)
        {
            pendingLogQueue.emplace_back(level, std::move(msg));
            ScheduleAsyncFlushLocked(false);
        }

        Calibration::ScreenRectPx ReadDonePillRect() const noexcept
        {
            if (callbacks.getCalibrationDonePillRect)
            {
                return callbacks.getCalibrationDonePillRect();
            }
            return Calibration::ScreenRectPx{};
        }

        bool HitTestDoneButton(int x, int y) const noexcept
        {
            if (callbacks.hitTestCalibrationDoneButton)
            {
                return callbacks.hitTestCalibrationDoneButton(x, y);
            }
            return false;
        }

        std::optional<Calibration::BlueSeamHitResult> HitTestBlueSeam(
            int cursorX,
            int cursorY,
            Calibration::ScreenRectPx const& donePillRect)
        {
            std::lock_guard<std::mutex> lk(calibrationMutex);
            return Calibration::HitTestBlueSeamHotzone(
                calibrationScene,
                calibrationLayout,
                cursorX,
                cursorY,
                donePillRect);
        }

        double LookupCalibrationDisplayDpiScale(
            std::string_view displayKey,
            Calibration::ScreenRectPx const& boundsPx)
        {
            std::lock_guard<std::mutex> lk(calibrationMutex);
            auto resolveScale = [](Calibration::LocalDisplayCalibrationSurfaceSpec const& d) noexcept -> double {
                double scale = 1.0;
                if (d.descriptor.boundsW > 0.0)
                {
                    scale = EffectiveCalibrationDpiScale(d.descriptor);
                }
                if (std::isfinite(d.dpiScale) && d.dpiScale > 0.1)
                {
                    scale = (std::max)(scale, std::clamp(d.dpiScale, 1.0, 4.0));
                }
                return std::clamp(scale, 1.0, 4.0);
            };
            if (!displayKey.empty())
            {
                for (auto const& d : calibrationScene.displays)
                {
                    if (d.displayKey == displayKey)
                    {
                        return resolveScale(d);
                    }
                }
            }
            if (!boundsPx.IsEmpty())
            {
                for (auto const& d : calibrationScene.displays)
                {
                    if (d.boundsPx == boundsPx)
                    {
                        return resolveScale(d);
                    }
                }
            }
            return 1.0;
        }

        static int32_t ComputeCalibrationSeamReleaseInsetPx(double dpiScale) noexcept
        {
            double const safeScale = (std::isfinite(dpiScale) && dpiScale > 0.1)
                ? std::clamp(dpiScale, 1.0, 4.0)
                : 1.0;
            int32_t const minInsetPx = static_cast<int32_t>(std::lround(kCalibrationSeamReleaseInsetDip));
            return (std::max)(minInsetPx, static_cast<int32_t>(std::lround(kCalibrationSeamReleaseInsetDip * safeScale)));
        }

        void PostCalibrationFlushLocked() noexcept
        {
            if (calEvents.postPending) return;
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (!target) return;
            calEvents.postPending = true;
            if (PostMessageW(target, kMsgFlushCalibrationEvents, 0, 0) == FALSE)
            {
                calEvents.postPending = false;
            }
        }

        void QueueCalibrationCursor(int x, int y, bool dragging)
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.hasCursor = true;
            calEvents.cursorX = x;
            calEvents.cursorY = y;
            calEvents.cursorDragging = dragging;
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationHover(std::string const& seamId)
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.hasHover = true;
            calEvents.hoveredSeamId = seamId;
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationDragUpdate(std::string const& seamId, double deltaMm)
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.hasDragUpdate = true;
            calEvents.dragUpdateSeamId = seamId;
            calEvents.dragUpdateDeltaMm = deltaMm;
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationDragEnd(std::string const& seamId, double finalDeltaMm)
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.hasDragUpdate = false;
            calEvents.dragEnds.emplace_back(seamId, finalDeltaMm);
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationFinish()
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.finishRequested = true;
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationEscExit()
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.escExitRequested = true;
            PostCalibrationFlushLocked();
        }

        void QueueCalibrationAbort(std::string const& reason)
        {
            std::lock_guard<std::mutex> lk(calibrationEventMutex);
            calEvents.aborts.push_back(reason);
            PostCalibrationFlushLocked();
        }

        void FlushCalibrationEventsOnWorkerThread()
        {
            CalibrationEventQueue batch{};
            {
                std::lock_guard<std::mutex> lk(calibrationEventMutex);
                batch.hasCursor = calEvents.hasCursor;
                batch.cursorX = calEvents.cursorX;
                batch.cursorY = calEvents.cursorY;
                batch.cursorDragging = calEvents.cursorDragging;
                batch.hasHover = calEvents.hasHover;
                batch.hoveredSeamId = std::move(calEvents.hoveredSeamId);
                batch.hasDragUpdate = calEvents.hasDragUpdate;
                batch.dragUpdateSeamId = std::move(calEvents.dragUpdateSeamId);
                batch.dragUpdateDeltaMm = calEvents.dragUpdateDeltaMm;
                batch.dragEnds.swap(calEvents.dragEnds);
                batch.finishRequested = calEvents.finishRequested;
                batch.escExitRequested = calEvents.escExitRequested;
                batch.aborts.swap(calEvents.aborts);

                calEvents.hasCursor = false;
                calEvents.hasHover = false;
                calEvents.hasDragUpdate = false;
                calEvents.finishRequested = false;
                calEvents.escExitRequested = false;
                calEvents.postPending = false;
            }

            if (batch.hasCursor && callbacks.onCalibrationCursorMoved)
            {
                callbacks.onCalibrationCursorMoved(batch.cursorX, batch.cursorY, batch.cursorDragging);
            }
            if (batch.hasHover && callbacks.onCalibrationHoverChanged)
            {
                callbacks.onCalibrationHoverChanged(batch.hoveredSeamId);
            }
            if (batch.hasDragUpdate && callbacks.onCalibrationSeamDragUpdate)
            {
                callbacks.onCalibrationSeamDragUpdate(batch.dragUpdateSeamId, batch.dragUpdateDeltaMm);
            }
            for (auto const& ended : batch.dragEnds)
            {
                if (callbacks.onCalibrationSeamDragEnd)
                {
                    callbacks.onCalibrationSeamDragEnd(ended.first, ended.second);
                }
            }
            if (batch.finishRequested && callbacks.onCalibrationFinishRequested)
            {
                callbacks.onCalibrationFinishRequested();
            }
            if (batch.escExitRequested && callbacks.onCalibrationEscExitRequested)
            {
                callbacks.onCalibrationEscExitRequested();
            }
            for (auto const& reason : batch.aborts)
            {
                if (callbacks.onCalibrationAbortRequested)
                {
                    callbacks.onCalibrationAbortRequested(reason);
                }
            }
        }

        bool ShouldSwapModifiersWithPeerLocked() const noexcept
        {
            return ShouldSwapPeerModifiers("windows", PeerProtocol::NormalizeOsTag(peerOs));
        }

        SoftKvmConfig ComputeEffectiveConfigLocked() const noexcept
        {
            SoftKvmConfig eff = persistedConfig;
            NormalizeToggleHotkey(eff);
            eff.swapCmdCtrl = ShouldSwapModifiersWithPeerLocked();
            if (calibrationActiveFlag)
            {
                eff.enabled = true;
                if (calibrationRoleOverride.has_value())
                {
                    eff.role = *calibrationRoleOverride;
                }
            }
            return eff;
        }

        KvmControlSyncMessage BuildPersistedRoleSyncMessageLocked() const
        {
            KvmControlSyncMessage msg{};
            msg.sessionId = 0;
            msg.action = std::string(kControlActionRoleSync);
            msg.controllerHostId = (persistedConfig.role == KvmRole::Controller)
                ? localHostId
                : persistedConfig.controllerHostId;
            msg.roleUpdatedAtMs = persistedConfig.roleUpdatedAtMs;
            return msg;
        }

        bool HeldInputsHasAny() const noexcept
        {
            return heldMods.Any()
                || toggleKeyHeld
                || mouseLeftPassedToLocalOs;
        }

        void MaybeLogParkSpikeLocked(
            char const* src,
            POINT pt,
            POINT anchor,
            int32_t dx,
            int32_t dy,
            bool wasAwaiting,
            bool nowAwaiting,
            uint64_t nowMs,
            char const* kind = "abs",
            int32_t rawDx = 0,
            int32_t rawDy = 0,
            bool suppressed = false)
        {
            int64_t const maxAbs = (std::max)(
                std::llabs(static_cast<int64_t>(dx)),
                std::llabs(static_cast<int64_t>(dy)));
            if (maxAbs < ParkSnapFilter::kParkSpikeDiagThresholdPx) return;
            if (lastParkSpikeLogMs != 0 && nowMs >= lastParkSpikeLogMs && (nowMs - lastParkSpikeLogMs) < 200ULL)
            {
                return;
            }
            lastParkSpikeLogMs = nowMs;
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Warn,
                std::string("[KVM-PARK-SPIKE] src=") + src
                + " kind=" + (kind ? kind : "abs")
                + " pt=(" + std::to_string(pt.x) + "," + std::to_string(pt.y) + ")"
                + " anchor=(" + std::to_string(anchor.x) + "," + std::to_string(anchor.y) + ")"
                + " raw=(" + std::to_string(rawDx) + "," + std::to_string(rawDy) + ")"
                + " d=(" + std::to_string(dx) + "," + std::to_string(dy) + ")"
                + " awaiting=" + (wasAwaiting ? "1" : "0") + "->" + (nowAwaiting ? "1" : "0")
                + " suppressed=" + (suppressed ? "1" : "0"));
        }

        void MaybeLogParkFilteredLocked(
            char const* src,
            char const* kind,
            POINT pt,
            POINT anchor,
            int32_t rawDx,
            int32_t rawDy,
            int32_t filteredDx,
            int32_t filteredDy,
            bool awaitingBefore,
            bool awaitingAfter,
            uint64_t nowMs,
            ParkSnapFilterReason reason = ParkSnapFilterReason::None,
            bool suppressed = false)
        {
            int64_t const diffX = std::llabs(static_cast<int64_t>(rawDx) - static_cast<int64_t>(filteredDx));
            int64_t const diffY = std::llabs(static_cast<int64_t>(rawDy) - static_cast<int64_t>(filteredDy));
            if (reason == ParkSnapFilterReason::None && !suppressed && (std::max)(diffX, diffY) < 64)
            {
                return;
            }
            if (lastParkFilteredLogMs != 0 && nowMs >= lastParkFilteredLogMs && (nowMs - lastParkFilteredLogMs) < 200ULL)
            {
                return;
            }
            lastParkFilteredLogMs = nowMs;
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                std::string("[KVM-PARK-FILTERED] src=") + src
                + " kind=" + (kind ? kind : "rel")
                + " reason=" + ParkSnapFilterReasonLabel(reason)
                + " pt=(" + std::to_string(pt.x) + "," + std::to_string(pt.y) + ")"
                + " anchor=(" + std::to_string(anchor.x) + "," + std::to_string(anchor.y) + ")"
                + " raw=(" + std::to_string(rawDx) + "," + std::to_string(rawDy) + ")"
                + " filtered=(" + std::to_string(filteredDx) + "," + std::to_string(filteredDy) + ")"
                + " awaitingBefore=" + (awaitingBefore ? "1" : "0")
                + " awaitingAfter=" + (awaitingAfter ? "1" : "0"));
        }

        static bool HasStateMachineEffects(StateMachineEffects const& fx, bool stateChanged) noexcept
        {
            return stateChanged
                || fx.sendCrossEnter.has_value()
                || fx.sendControlSync.has_value()
                || fx.sendCrossingModeSync.has_value()
                || fx.sendKeyUpSweep.has_value()
                || fx.updatePortalVisual.has_value()
                || fx.setLocalCursorLocked.has_value()
                || fx.crossingActiveChanged.has_value()
                || fx.notifyCrossing.has_value()
                || fx.runLocalKeyUpSweep;
        }

        void RefreshSeamCacheLocked()
        {
            std::lock_guard<std::mutex> lk(seamCacheMutex);
            sharedCrossGeometries = sm.Geometries();
            atomicSeamCacheVersion.fetch_add(1, std::memory_order_release);
            PostSyncServicePolicy();
        }

        void PostEdgeGlowToHookThread(EdgeGlowVisual const& glow, bool immediateHide)
        {
            bool shouldPost = false;
            {
                std::lock_guard<std::mutex> lk(edgeGlowPostMutex);
                pendingEdgeGlow = glow;
                pendingEdgeGlowImmediateHide = immediateHide;
                if (!pendingEdgeGlowDirty)
                {
                    pendingEdgeGlowDirty = true;
                    shouldPost = true;
                }
            }
            if (shouldPost)
            {
                HWND target = postTargetHwnd.load(std::memory_order_acquire);
                if (target)
                {
                    if (PostMessageW(target, kMsgUpdateEdgeGlow, 0, 0) == FALSE)
                    {
                        std::lock_guard<std::mutex> lk(edgeGlowPostMutex);
                        pendingEdgeGlowDirty = false;
                    }
                }
                else
                {
                    std::lock_guard<std::mutex> lk(edgeGlowPostMutex);
                    pendingEdgeGlowDirty = false;
                }
            }
        }

        void PostCrossingToastToHookThread(CrossingToastRequest req)
        {
            if (req.title.empty()) return;
            {
                std::lock_guard<std::mutex> lk(toastPostMutex);
                pendingToastRequest = std::move(req);
            }
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (target)
            {
                PostMessageW(target, kMsgShowCrossingToast, 0, 0);
            }
        }

        static POINT ComputeSafeParkCornerForPoint(
            POINT cur,
            std::optional<PeerProtocol::PeerDisplayDescriptor> const& sourceDisplayRect = std::nullopt) noexcept
        {
            POINT safePt = cur;
            HMONITOR mon = nullptr;
            if (sourceDisplayRect.has_value()
                && sourceDisplayRect->boundsW > 0.0
                && sourceDisplayRect->boundsH > 0.0)
            {
                POINT centerPt{};
                centerPt.x = static_cast<LONG>(std::lround(sourceDisplayRect->boundsX + sourceDisplayRect->boundsW * 0.5));
                centerPt.y = static_cast<LONG>(std::lround(sourceDisplayRect->boundsY + sourceDisplayRect->boundsH * 0.5));
                mon = MonitorFromPoint(centerPt, MONITOR_DEFAULTTONULL);
            }
            if (!mon)
            {
                mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
            }
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
            {
                ParkPointI32 const pt = ComputeSafeParkPointForMonitorRects(
                    static_cast<int32_t>(mi.rcWork.left),
                    static_cast<int32_t>(mi.rcWork.top),
                    static_cast<int32_t>(mi.rcWork.right),
                    static_cast<int32_t>(mi.rcWork.bottom),
                    static_cast<int32_t>(mi.rcMonitor.left),
                    static_cast<int32_t>(mi.rcMonitor.top),
                    static_cast<int32_t>(mi.rcMonitor.right),
                    static_cast<int32_t>(mi.rcMonitor.bottom));
                safePt.x = static_cast<LONG>(pt.x);
                safePt.y = static_cast<LONG>(pt.y);
            }
            else if (sourceDisplayRect.has_value()
                && sourceDisplayRect->boundsW > 0.0
                && sourceDisplayRect->boundsH > 0.0)
            {
                int32_t const l = static_cast<int32_t>(std::lround(sourceDisplayRect->boundsX));
                int32_t const t = static_cast<int32_t>(std::lround(sourceDisplayRect->boundsY));
                int32_t const r = static_cast<int32_t>(std::lround(sourceDisplayRect->boundsX + sourceDisplayRect->boundsW));
                int32_t const b = static_cast<int32_t>(std::lround(sourceDisplayRect->boundsY + sourceDisplayRect->boundsH));
                ParkPointI32 const pt = ComputeSafeParkPointForMonitorRects(l, t, r, b, l, t, r, b);
                safePt.x = static_cast<LONG>(pt.x);
                safePt.y = static_cast<LONG>(pt.y);
            }
            else
            {
                int32_t const vsL = static_cast<int32_t>(GetSystemMetrics(SM_XVIRTUALSCREEN));
                int32_t const vsT = static_cast<int32_t>(GetSystemMetrics(SM_YVIRTUALSCREEN));
                int32_t const vsW = static_cast<int32_t>(GetSystemMetrics(SM_CXVIRTUALSCREEN));
                int32_t const vsH = static_cast<int32_t>(GetSystemMetrics(SM_CYVIRTUALSCREEN));
                if (vsW > 0 && vsH > 0)
                {
                    ParkPointI32 const pt = ComputeSafeParkPointForMonitorRects(
                        vsL, vsT, vsL + vsW, vsT + vsH,
                        vsL, vsT, vsL + vsW, vsT + vsH);
                    safePt.x = static_cast<LONG>(pt.x);
                    safePt.y = static_cast<LONG>(pt.y);
                }
            }
            return safePt;
        }

        std::string EffectivePeerHostIdLocked() const
        {
            if (!peerHostId.empty()) return peerHostId;
            if (auto const& topo = sm.PeerTopology(); topo.has_value() && !topo->hostId.empty())
            {
                return topo->hostId;
            }
            return {};
        }

        std::string EffectivePeerOsLocked() const
        {
            if (!peerOs.empty()) return PeerProtocol::NormalizeOsTag(peerOs);
            if (auto const& topo = sm.PeerTopology(); topo.has_value() && !topo->os.empty())
            {
                return PeerProtocol::NormalizeOsTag(topo->os);
            }
            return "macos";
        }

        PeerProtocol::PeerClockSync CurrentClockSync() const
        {
            if (callbacks.getClockSyncSnapshot)
            {
                return callbacks.getClockSyncSnapshot();
            }
            return {};
        }

        int64_t LocalMonoToUnifiedUsLocked(int64_t localMonoUs, PeerProtocol::PeerClockSync const& clk) const
        {
            std::string const effPeerOs = EffectivePeerOsLocked();
            std::string const effPeerId = EffectivePeerHostIdLocked();
            return clk.LocalToUnifiedUs(
                localMonoUs,
                "windows",
                effPeerOs.empty() ? std::nullopt : std::optional<std::string_view>(effPeerOs),
                localHostId,
                effPeerId);
        }

        int64_t PeerRawToUnifiedUsLocked(int64_t peerRawMonoUs, PeerProtocol::PeerClockSync const& clk) const
        {
            std::string const effPeerOs = EffectivePeerOsLocked();
            std::string const effPeerId = EffectivePeerHostIdLocked();
            return clk.PeerRawToUnifiedUs(
                peerRawMonoUs,
                "windows",
                effPeerOs.empty() ? std::nullopt : std::optional<std::string_view>(effPeerOs),
                localHostId,
                effPeerId);
        }

        bool IsLocalPriorityHostLocked() const
        {
            return UnifiedEventPrecedence::IsHighPriorityHost(
                "windows",
                EffectivePeerOsLocked(),
                localHostId,
                EffectivePeerHostIdLocked());
        }

        void PushOutboundInputLocked(KvmInputRecord const& rec, int64_t unifiedTsUs)
        {
            OutboundInputItem item{};
            item.rec = rec;
            item.unifiedTsUs = unifiedTsUs;
            item.sourceSeq = ++outboundInputSeq;
            outboundQueue.push_back(item);
        }

        void FlushCoalescerToOutboundLocked(uint64_t nowUs, int64_t unifiedTsUs)
        {
            if (auto delta = coalescer.Flush(nowUs))
            {
                PushOutboundInputLocked(KvmInputRecord::MakeMouseMove(delta->first, delta->second), unifiedTsUs);
            }
        }

        void EmitMergedKeyEventLocked(
            MergedKeyEvent const& ev,
            uint32_t sessionId,
            uint64_t enqueueUs,
            std::vector<PendingInjectOp>& outOps)
        {
            KeyTransition const tx = perSourceKeys.OnKey(
                ev.source,
                ev.hidUsage,
                ev.isDown,
                /*isNativePassthrough=*/false);
            if (!tx.shouldInjectToOs)
            {
                return;
            }
            sweepTracker.OnKeyEvent(ev.hidUsage, tx.injectDown, MonotonicNowMs());
            PendingInjectOp op{};
            op.kind = PendingInjectKind::KeyHid;
            op.down = tx.injectDown;
            op.code = ev.hidUsage;
            op.sessionId = sessionId;
            op.enqueueUs = enqueueUs;
            outOps.push_back(op);
        }

        void DrainKeyMergeQueueLocked(int64_t nowMonoUs, std::vector<PendingInjectOp>& outOps)
        {
            if (keyMergeQueue.Empty())
            {
                return;
            }
            auto const clk = CurrentClockSync();
            auto ready = keyMergeQueue.DrainReady(nowMonoUs, clk.MinRttUs());
            if (ready.empty())
            {
                return;
            }
            uint32_t const sid = IsLocalFocusReceivableState(sm.State()) ? sm.ActiveSessionId() : 0u;
            uint64_t const enqueueUs = MonotonicNowUs();
            for (auto const& ev : ready)
            {
                EmitMergedKeyEventLocked(ev, sid, enqueueUs, outOps);
            }
        }

        void ReleaseMouseButtonsMaskLocked(uint8_t buttonsMask)
        {
            if (buttonsMask == 0u) return;
            uint64_t const nowUs = MonotonicNowUs();
            static constexpr std::array<MouseButtonCode, 5> kAllBtns = {
                MouseButtonCode::Left,
                MouseButtonCode::Right,
                MouseButtonCode::Middle,
                MouseButtonCode::Back,
                MouseButtonCode::Forward
            };
            for (auto btn : kAllBtns)
            {
                if ((buttonsMask & MouseButtonMaskBit(btn)) != 0u)
                {
                    PendingInjectOp op{};
                    op.kind = PendingInjectKind::MouseButton;
                    op.down = false;
                    op.code = static_cast<uint16_t>(btn);
                    op.sessionId = 0;
                    op.enqueueUs = nowUs;
                    EnqueueRemoteInject(op);
                }
            }
        }

        void BroadcastMotionLeaseSyncLocked()
        {
            auto msg = MakeMotionLeaseSyncMessage(
                sm.ActiveSessionId(),
                motionLease.HolderHostId(),
                motionLease.LeaseStartUnifiedTsUs(),
                NextOutboundCrossingEpochMsLocked());
            pendingControlJsonQueue.emplace_back(
                PeerProtocol::PeerMessageType::KvmControlSync,
                SerializeKvmControlSync(msg));
            ScheduleAsyncFlushLocked(false);
        }

        void SyncMotionLeaseAndMergeAtomicsLocked(int64_t nowMonoUs)
        {
            bool const inFocus = IsLocalFocusReceivableState(sm.State());
            bool const inRemote = (sm.State() == KvmState::PooledRemoteFocus);
            bool const peerHoldsLease = (inFocus || inRemote) && motionLease.IsHeldByOther(localHostId, nowMonoUs);
            bool const swallowKeys = inFocus
                && (keyMergeQueue.IsSourceActive(KeySource::Remote, nowMonoUs) || !keyMergeQueue.Empty());
            // Keep the last physical source when a short lease expires. A
            // focus change alone must not move the UI marker to the other host.
            if (!sm.IsPooled() || !motionLease.IsIdleAt(nowMonoUs))
            {
                if (peerMouseSource.load(std::memory_order_relaxed) != peerHoldsLease)
                {
                    peerMouseSource.store(peerHoldsLease, std::memory_order_release);
                    if (auto target = postTargetHwnd.load(std::memory_order_acquire))
                        PostMessageW(target, kMsgMouseSourceChanged, 0, 0);
                }
            }
            bool const prevLease = atomicPeerHoldsMouseLease.exchange(peerHoldsLease, std::memory_order_acq_rel);
            bool const prevMerge = atomicSwallowLocalKeysForMerge.exchange(swallowKeys, std::memory_order_acq_rel);
            if (prevLease != peerHoldsLease || prevMerge != swallowKeys)
            {
                PostSyncServicePolicy();
            }
        }

        void SweepRemoteOnlyLocked()
        {
            auto toReleaseKeys = perSourceKeys.SweepSource(KeySource::Remote);
            auto drained = sweepTracker.DrainAll();
            wheelAcc.Reset();
            discreteWheelAcc.Reset();
            remoteMouseButtonsMask = 0u;
            uint64_t const nowUs = MonotonicNowUs();
            for (auto btn : drained.mouseButtons)
            {
                PendingInjectOp op{};
                op.kind = PendingInjectKind::MouseButton;
                op.down = false;
                op.code = static_cast<uint16_t>(btn);
                op.sessionId = 0;
                op.enqueueUs = nowUs;
                EnqueueRemoteInject(op);
            }
            for (uint16_t hid : toReleaseKeys)
            {
                PendingInjectOp op{};
                op.kind = PendingInjectKind::KeyHid;
                op.down = false;
                op.code = hid;
                op.sessionId = 0;
                op.enqueueUs = nowUs;
                EnqueueRemoteInject(op);
            }
            for (uint16_t hid : drained.hidKeys)
            {
                if (perSourceKeys.IsHeld(KeySource::Local, hid))
                {
                    continue;
                }
                bool alreadyEmitted = false;
                for (uint16_t r : toReleaseKeys)
                {
                    if (r == hid) { alreadyEmitted = true; break; }
                }
                if (!alreadyEmitted)
                {
                    PendingInjectOp op{};
                    op.kind = PendingInjectKind::KeyHid;
                    op.down = false;
                    op.code = hid;
                    op.sessionId = 0;
                    op.enqueueUs = nowUs;
                    EnqueueRemoteInject(op);
                }
            }
        }

        static LRESULT CALLBACK CursorShieldWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            switch (msg)
            {
            case WM_SETCURSOR:
                ::SetCursor(nullptr);
                return TRUE;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATEANDEAT;
            default:
                return ::DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }

        void ParkCursorForReverseSourceDragLocked(POINT curPt) noexcept
        {
            POINT const safePt = ComputeSafeParkCornerForPoint(curPt);
            reverseSourceCursorParked = true;
            atomicReverseSourceCursorParked.store(true, std::memory_order_release);
            reverseSourceParkedPt = safePt;
            if (safePt.x != curPt.x || safePt.y != curPt.y)
            {
                PendingInjectOp warpOp{};
                warpOp.kind = PendingInjectKind::WarpAbsolute;
                warpOp.sessionId = 0;
                warpOp.x = static_cast<int32_t>(safePt.x);
                warpOp.y = static_cast<int32_t>(safePt.y);
                warpOp.enqueueUs = MonotonicNowUs();
                EnqueueRemoteInject(warpOp);
            }
            if (!ShouldUseServiceHookRelayLocked())
            {
                QueueReverseParkLocalClipLocked(safePt);
            }
            else
            {
                g_cursorClippedByKvm.store(true, std::memory_order_release);
            }
            PostSyncServicePolicy();
        }

        void UnparkCursorForReverseSourceDragLocked() noexcept
        {
            if (!reverseSourceCursorParked) return;
            reverseSourceCursorParked = false;
            atomicReverseSourceCursorParked.store(false, std::memory_order_release);
            if (!localCursorLocked)
            {
                QueueShieldClipUnlockLocked(/*allowClearLocalClip=*/true);
            }
            PostSyncServicePolicy();
            if (workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgRefreshHooks, 0, 0);
            }
        }

        void ResetLocalDragTrackingLocked() noexcept
        {
            bool const hadValidDrag = dragCache.HasValidCandidate(activeDragGestureId);
            mouseLeftPassedToLocalOs = false;
            dragStartPt = { 0, 0 };
            dragStartMs = 0;
            localDragThresholdMet = false;
            activeDragGestureId = 0;
            dragCache.Invalidate();
            dragMonitor.CancelAndInvalidateGesture();
            sm.ResetLocalDragSeamHysteresis();
            if (hadValidDrag && workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
            }
            PostSyncServicePolicy();
        }

        void ResetRemoteDragTrackingLocked(bool invalidateCache = true) noexcept
        {
            bool const hadValidDrag = (remoteDragGestureId != 0 && dragCache.HasValidCandidate(remoteDragGestureId));
            remoteInjectedLeftDown = false;
            atomicRemoteLeftDown.store(false, std::memory_order_release);
            remoteDragStartPt = { 0, 0 };
            remoteDragThresholdMet = false;
            remoteDragGestureId = 0;
            atomicRemoteDragNeedsThreshold.store(false, std::memory_order_release);
            if (invalidateCache)
            {
                dragCache.Invalidate();
                dragMonitor.CancelAndInvalidateGesture();
            }
            sm.ResetLocalDragSeamHysteresis();
            if (hadValidDrag && workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
            }
        }

        void MaybeSubmitDragProbeLocked(POINT curPt, bool triggerEdge = false) noexcept
        {
            if (atomicCalibrationActive.load(std::memory_order_acquire)) return;
            KvmState const st = sm.State();
            uint64_t gestureId = 0;
            POINT startPt{ 0, 0 };
            bool isRemote = false;

            if (IsLocalFocusReceivableState(st))
            {
                if (mouseLeftPassedToLocalOs && localDragThresholdMet && activeDragGestureId != 0
                    && !reverseInboundCoordinator.HasPendingOrActive())
                {
                    gestureId = activeDragGestureId;
                    startPt = dragStartPt;
                    isRemote = false;
                }
                else if (sm.IsEffectiveCrossingOpen()
                    && !remoteDragVisualActive
                    && remoteInjectedLeftDown && remoteDragThresholdMet && remoteDragGestureId != 0)
                {
                    gestureId = remoteDragGestureId;
                    startPt = remoteDragStartPt;
                    isRemote = true;
                }
                else
                {
                    return;
                }
            }
            else
            {
                return;
            }

            uint64_t const nowMs = MonotonicNowMs();
            if (dragCache.TryBeginProbe(gestureId, static_cast<int>(curPt.x), static_cast<int>(curPt.y), nowMs, triggerEdge))
            {
                dragMonitor.RequestProbeAsync(
                    gestureId,
                    static_cast<int>(startPt.x),
                    static_cast<int>(startPt.y),
                    static_cast<int>(curPt.x),
                    static_cast<int>(curPt.y),
                    isRemote,
                    dragCache.AttemptCount());
            }
            else if (dragCache.HasValidCandidate(gestureId) && workerHwnd)
            {
                // 同手势 10× 按放快捷键 O(1) 缓存复用：0 COM、0 IO、0 网络包，立即刷新浮标
                PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
            }
        }

        void ApplyDeferredDragDecisionLocked(DeferredDragDecision const& d, bool deferNetworkSend)
        {
            if (d.kind == DeferredDragTransitionKind::None) return;
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                "[DRAG-FWD] source_decision kind=" + std::to_string(static_cast<int>(d.kind))
                + " dragId=" + d.dragId
                + " sid=#" + std::to_string(d.kvmSessionId)
                + " cancel=" + (d.sendDragCancel ? "1" : "0")
                + " commit=" + (d.sendDragCommit ? "1" : "0")
                + " revoke=" + (d.revokeDragToken ? "1" : "0")
                + " safeCancel=" + (d.runSafeSourceCancel ? "1" : "0"));
            if (d.revokeDragToken)
            {
                pendingDragTokenRevokes.push_back(d.dragId);
            }
            if (d.runSafeSourceCancel)
            {
                pendingSafeCancels.push_back(PendingSafeCancel{ d.captureHwndValue, d.parkedX, d.parkedY });
            }
            if (d.sendDragCancel)
            {
                ClipboardSync::DragSessionSyncPayload cancelPkt{};
                cancelPkt.dragId = d.dragId;
                cancelPkt.kvmSessionId = d.kvmSessionId;
                cancelPkt.action = "cancel";
                cancelPkt.originHostId = localHostId;
                pendingControlJsonQueue.emplace_back(
                    PeerProtocol::PeerMessageType::DragSessionSync,
                    ClipboardSync::SerializeDragSessionSync(cancelPkt));
            }
            if (d.sendDragCommit)
            {
                ClipboardSync::DragDropCommitPayload commitPkt{};
                commitPkt.dragId = d.dragId;
                commitPkt.kvmSessionId = d.kvmSessionId;
                pendingControlJsonQueue.emplace_back(
                    PeerProtocol::PeerMessageType::DragDropCommit,
                    ClipboardSync::SerializeDragDropCommit(commitPkt));
            }
            if (deferNetworkSend && workerHwnd)
            {
                ScheduleAsyncFlushLocked(false);
            }
            PostSyncServicePolicy();
        }

        void ApplyReverseSourceDecisionLocked(
            ReverseSourceDragDecision const& d,
            char const* reasonTag,
            bool deferNetworkSend,
            bool injectLeftUpInSta = true)
        {
            if (d.kind == ReverseSourceDragActionKind::None) return;
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                "[DRAG-REV] source_action=" + std::string(reasonTag ? reasonTag : "unknown")
                + " dragId=" + d.dragId
                + " sid=#" + std::to_string(d.kvmSessionId)
                + " revokeToken=" + (d.revokeDragToken ? "1" : "0")
                + " unpark=" + (d.unparkCursor ? "1" : "0")
                + " safeCancel=" + (d.runSafeSourceCancel ? "1" : "0")
                + " staLeftUp=" + (injectLeftUpInSta ? "1" : "0")
                + " restoreLeft=" + (d.restoreRemoteLeftDrag ? "1" : "0"));
            if (d.revokeDragToken)
            {
                pendingDragTokenRevokes.push_back(d.dragId);
            }
            if (d.unparkCursor)
            {
                UnparkCursorForReverseSourceDragLocked();
            }
            if (d.runSafeSourceCancel)
            {
                pendingSafeCancels.push_back(PendingSafeCancel{
                    d.captureHwndValue,
                    d.parkedX,
                    d.parkedY,
                    injectLeftUpInSta
                });
            }
            if (d.resetRemoteDragTracking)
            {
                ResetRemoteDragTrackingLocked(/*invalidateCache=*/true);
            }
            if (deferNetworkSend && workerHwnd)
            {
                ScheduleAsyncFlushLocked(false);
            }
        }

        void AbortSuspendedReverseSourceDragLocked(
            char const* reasonTag,
            bool deferNetworkSend,
            bool injectLeftUpInSta = true)
        {
            if (!reverseSourceCoordinator.IsActive()) return;
            auto d = reverseSourceCoordinator.OnSafetyTimeoutOrDisconnect();
            ApplyReverseSourceDecisionLocked(d, reasonTag, deferNetworkSend, injectLeftUpInSta);
        }

        void ApplyReverseInboundDecisionLocked(
            ReverseInboundDragDecision const& d,
            std::optional<POINT> dropPt,
            bool deferNetworkSend)
        {
            if (d.kind == ReverseInboundDragActionKind::None) return;
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                "[DRAG-REV] ctrl_inbound_action=" + std::to_string(static_cast<int>(d.kind))
                + " dragId=" + d.dragId
                + " sid=#" + std::to_string(d.kvmSessionId)
                + " showBadge=" + (d.showDragBadge ? "1" : "0")
                + " hideBadge=" + (d.hideDragBadge ? "1" : "0")
                + " cancel=" + (d.sendDragCancel ? "1" : "0")
                + " resume=" + (d.sendResumeSource ? "1" : "0")
                + " commitCancel=" + (d.sendCommitSourceCancel ? "1" : "0"));

            auto enqueueDragSync = [&](char const* action) {
                ClipboardSync::DragSessionSyncPayload pkt{};
                pkt.dragId = d.dragId;
                pkt.kvmSessionId = d.kvmSessionId;
                pkt.action = action;
                pkt.originHostId = localHostId;
                pendingControlJsonQueue.emplace_back(
                    PeerProtocol::PeerMessageType::DragSessionSync,
                    ClipboardSync::SerializeDragSessionSync(pkt));
            };

            if (d.sendDragCancel)
            {
                enqueueDragSync("cancel");
            }
            if (d.sendResumeSource)
            {
                enqueueDragSync("resume_source");
            }
            if (d.sendCommitSourceCancel)
            {
                enqueueDragSync("commit_source_cancel");
            }
            if (d.triggerDropReceive && d.payload.has_value())
            {
                POINT pt{};
                if (dropPt.has_value())
                {
                    pt = *dropPt;
                }
                else
                {
                    GetCursorPos(&pt);
                }
                pendingReverseInboundCommits.push_back(PendingReverseInboundCommit{
                    *d.payload,
                    static_cast<int>(pt.x),
                    static_cast<int>(pt.y)
                });
            }
            if ((d.showDragBadge || d.hideDragBadge) && workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
            }
            if (deferNetworkSend && workerHwnd)
            {
                ScheduleAsyncFlushLocked(false);
            }
            PostSyncServicePolicy();
        }

        void AbortReverseInboundDragLocked(bool deferNetworkSend)
        {
            if (!reverseInboundCoordinator.HasPendingOrActive()) return;
            bool const leftHeld = physicalLeftDownInRemote || mouseLeftPassedToLocalOs || IsPrimaryLogicalMouseButtonDown();
            auto d = reverseInboundCoordinator.OnSafetyAbort(leftHeld);
            ApplyReverseInboundDecisionLocked(d, std::nullopt, deferNetworkSend);
        }

        void PromoteCrossedDragIfReadyLocked(
            bool onHookThread,
            POINT const* initialHookPt = nullptr,
            std::optional<PeerProtocol::PeerDisplayDescriptor> const& sourceDisplayRect = std::nullopt,
            std::optional<PeerLayout::AdjacencyEdge> const& exitEdge = std::nullopt,
            std::optional<bool> isInternalSeam = std::nullopt)
        {
            if (sm.State() != KvmState::CrossedToPeer) return;
            if (!mouseLeftPassedToLocalOs || dragCoordinator.IsCrossedDragActive()) return;
            auto candOpt = dragCache.GetIfMatches(activeDragGestureId);
            if (!candOpt.has_value() || !candOpt->valid || candOpt->paths.empty()) return;

            if (onHookThread)
            {
                ApplyCursorLockOnWorkerThread(
                    true,
                    /*parkAtSafeCorner=*/true,
                    /*restorePrePark=*/false,
                    initialHookPt,
                    sourceDisplayRect,
                    exitEdge,
                    isInternalSeam);
            }
            else if (workerHwnd)
            {
                pendingLockState.store(true, std::memory_order_release);
                PostMessageW(workerHwnd, kMsgApplyCursorLock, 2, 0);
            }

            std::string dragId = (localHostId.empty() ? std::string("win") : localHostId)
                + "-d-" + std::to_string(MonotonicNowMs())
                + "-" + std::to_string(++dragIdSeq);
            std::string token = ClipboardSync::GenerateCapabilityToken();
            uint32_t const sid = sm.ActiveSessionId();

            CrossedDragSessionState session{};
            session.active = true;
            session.dragId = dragId;
            session.token = token;
            session.kvmSessionId = sid;
            session.gestureId = candOpt->gestureId;
            session.captureHwndValue = candOpt->captureHwndValue;
            session.parkedX = static_cast<int>(lockAnchorPt.x);
            session.parkedY = static_cast<int>(lockAnchorPt.y);
            session.iconKind = candOpt->iconKind;
            session.itemCount = candOpt->itemCount;
            session.hasDirectories = candOpt->hasDirectories;
            session.knownBytes = candOpt->knownBytes;
            session.paths = candOpt->paths;
            session.topEntries = candOpt->topEntries;

            dragCoordinator.BeginCrossedDrag(session);

            // 1) 注册独立 m_dragFileToken（在 DispatchOutboundPayloadsUnlocked 中先于 0x2B(enter) 发出执行）
            pendingDragTokenAuths.push_back(PendingDragTokenAuth{ token, dragId, candOpt->paths });

            // 2) 发送 0x2B DragSessionSync(action="enter")
            ClipboardSync::DragSessionSyncPayload enterPkt{};
            enterPkt.dragId = dragId;
            enterPkt.kvmSessionId = sid;
            enterPkt.action = "enter";
            enterPkt.originHostId = localHostId;
            enterPkt.token = token;
            enterPkt.iconKind = candOpt->iconKind;
            enterPkt.itemCount = candOpt->itemCount;
            enterPkt.hasDirectories = candOpt->hasDirectories;
            enterPkt.knownBytes = candOpt->knownBytes;
            enterPkt.items = candOpt->topEntries;
            pendingControlJsonQueue.emplace_back(
                PeerProtocol::PeerMessageType::DragSessionSync,
                ClipboardSync::SerializeDragSessionSync(enterPkt));
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                "[DRAG-FWD] source_promote_cross dragId=" + dragId
                + " sid=#" + std::to_string(sid)
                + " count=" + std::to_string(candOpt->itemCount)
                + " icon=" + ClipboardSync::DragFileIconKindToString(candOpt->iconKind));
            PostSyncServicePolicy();
            ScheduleAsyncFlushLocked(false);
        }

        void AbortActiveCrossedDragLocked(bool deferNetworkSend)
        {
            if (!dragCoordinator.IsCrossedDragActive()) return;
            bool const leftHeld = mouseLeftPassedToLocalOs;
            auto d = dragCoordinator.OnAbortOrDisconnect(leftHeld);
            ApplyDeferredDragDecisionLocked(d, deferNetworkSend);
            ResetLocalDragTrackingLocked();
        }

        void ClearAllHeldAndDragInputsLocked() noexcept
        {
            heldMods = {};
            toggleKeyHeld = false;
            vkSwallowedToggleUp.fill(false);
            vkSwallowedBrightnessDir.fill(0);
            remoteVolumeTracker.Reset();
            vkPassedToLocalOs.fill(false);
            vkSuppressedAsTrigger.fill(false);
            vkForwardedToRemote.fill(false);
            vkForwardedHid.fill(0);
            vkConsumedDownInRemote.fill(false);
            escKeyHeld = false;
            mouseX1PassedToLocalOs = false;
            mouseX2PassedToLocalOs = false;
            mouseX1ConsumedInRemote = false;
            mouseX2ConsumedInRemote = false;
            physicalLeftDownInRemote = false;
            lastInboundFocusReturnMs = 0;
            lastInboundFocusReturnSid = 0;
            lastUipiFgHwnd = nullptr;
            lastUipiCheckMs = 0;
            cachedUipiOrLocked = false;
            dragCoordinator.ResetAll();
            reverseInboundCoordinator.ResetAll();
            reverseSourceCoordinator.Reset();
            UnparkCursorForReverseSourceDragLocked();
            ResetLocalDragTrackingLocked();
            ResetRemoteDragTrackingLocked(/*invalidateCache=*/true);
        }

        bool IsTriggerRelatedVkLocked(UINT vk) const noexcept
        {
            switch (vk)
            {
            case VK_LCONTROL:
            case VK_RCONTROL:
            case VK_LMENU:
            case VK_RMENU:
            case VK_LSHIFT:
            case VK_RSHIFT:
            case VK_LWIN:
            case VK_RWIN:
                return true;
            default:
                return (config.toggleVk != 0 && vk == config.toggleVk);
            }
        }

        bool CheckUipiOrLockedFallbackLocked(uint64_t nowMs) noexcept
        {
            HWND fg = GetForegroundWindow();
            if (fg != lastUipiFgHwnd
                || lastUipiCheckMs == 0
                || (nowMs >= lastUipiCheckMs && (nowMs - lastUipiCheckMs) >= 150))
            {
                lastUipiFgHwnd = fg;
                lastUipiCheckMs = nowMs;
                cachedUipiOrLocked = IsForegroundWindowUipiInaccessibleOrLocked(fg);
            }
            return cachedUipiOrLocked;
        }

        void ScheduleAsyncFlushLocked(bool forceKeepalive) noexcept
        {
            if (forceKeepalive)
            {
                pendingForceKeepalive = true;
            }
            if (workerHwnd && !flushMessagePosted)
            {
                if (PostMessageW(workerHwnd, kMsgFlushOutbound, 0, 0) != FALSE)
                {
                    flushMessagePosted = true;
                }
            }
        }

        void SyncStateAtomicsLocked() noexcept
        {
            KvmState const st = sm.State();
            atomicState.store(static_cast<int>(st), std::memory_order_release);
            bool const curCrossingActive = sm.IsCrossingToggleActive();
            bool const curLockedOnScreen = sm.IsCursorLockedOnScreen();
            bool const prevCrossingActive = atomicCrossingActive.exchange(curCrossingActive, std::memory_order_acq_rel);
            bool const prevLockedOnScreen = atomicCursorLockedOnPeer.exchange(curLockedOnScreen, std::memory_order_acq_rel);
            if (prevCrossingActive != curCrossingActive || prevLockedOnScreen != curLockedOnScreen)
            {
                pendingCrossingModeNotify = true;
                pendingCrossingActiveVal = curCrossingActive;
                pendingCursorLockedVal = curLockedOnScreen;
                ScheduleAsyncFlushLocked(false);
                PostSyncServicePolicy();
            }
            bool const curPooled = sm.IsPooled();
            bool const prevPooled = atomicPooledClockRate.exchange(curPooled, std::memory_order_acq_rel);
            if (prevPooled != curPooled)
            {
                pendingPooledClockRateNotify = true;
                pendingPooledClockRateVal = curPooled;
                ScheduleAsyncFlushLocked(false);
            }
            if (IsLocalFocusReceivableState(st))
            {
                atomicControlledSid.store(sm.ActiveSessionId(), std::memory_order_release);
                atomicArmedOnRemote.store(sm.IsEffectiveCrossingOpen(), std::memory_order_release);
            }
            else
            {
                atomicControlledSid.store(0, std::memory_order_release);
                atomicArmedOnRemote.store(false, std::memory_order_release);
            }
            SyncRustKvmStateFromStateLocked();
        }

        // 叶子锁 injectMutex：仅保护 pendingRemoteInjectQueue，临界区内绝不调用任何外部函数；
        // 允许在持有 stateMutex 时获取（stateMutex -> injectMutex 单向），injectThread 绝不在持 injectMutex 时再取 stateMutex。
        void EnqueueRemoteInject(PendingInjectOp const& op)
        {
            {
                std::lock_guard<std::mutex> lk(injectMutex);
                pendingRemoteInjectQueue.Enqueue(op);
            }
            injectCv.notify_one();
        }

        // 整批入队并单次唤醒 injectThread（由 HandleControlMessage 在释放 stateMutex 后调用，彻底根治锁护航）
        void EnqueueRemoteInjectBatch(std::vector<PendingInjectOp> const& ops)
        {
            if (ops.empty()) return;
            {
                auto const requested = mouseTrace.buffer.ActiveRun() ? MonotonicNowUs() : 0;
                std::lock_guard<std::mutex> lk(injectMutex);
                auto const waited = requested ? MonotonicNowUs() - requested : 0;
                for (auto const& op : ops)
                {
                    if (op.trace.run)
                        op.Trace(mouseTrace.buffer, GameMouse::Queued, MonotonicNowUs(),
                            static_cast<int64_t>(waited), false, static_cast<uint32_t>(pendingRemoteInjectQueue.Size()));
                    pendingRemoteInjectQueue.Enqueue(op);
                }
            }
            injectCv.notify_one();
        }

        void AckReturnWarpSeqFromInjectThread(uint64_t seq) noexcept
        {
            if (seq == 0ULL) return;
            returnWarpFence.Ack(seq);
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (target != nullptr)
            {
                PostMessageW(target, kMsgApplyCursorLock, 0, 0);
                if (atomicServiceConnected.load(std::memory_order_acquire))
                {
                    PostMessageW(target, kMsgSyncServicePolicy, 0, 0);
                }
            }
        }

        void PurgeStaleInjectOps(uint32_t activeControlledSessionId)
        {
            uint64_t purgedSeq = 0ULL;
            {
                std::lock_guard<std::mutex> lk(injectMutex);
                purgedSeq = pendingRemoteInjectQueue.PurgeStaleSessionOps(activeControlledSessionId);
            }
            if (purgedSeq != 0ULL)
            {
                AckReturnWarpSeqFromInjectThread(purgedSeq);
            }
        }

        bool PostHaloMoveToHookThread(int x, int y) noexcept
        {
            HWND target = postTargetHwnd.load(std::memory_order_acquire);
            if (target != nullptr && haloVisibleHint.load(std::memory_order_acquire))
            {
                return PostMessageW(target, kMsgMoveHalo, static_cast<WPARAM>(static_cast<intptr_t>(x)), static_cast<LPARAM>(y)) != FALSE;
            }
            return false;
        }

        void RecordRemoteBatchTelemetry(
            uint32_t sid,
            uint64_t arrivalUs,
            uint64_t nowMs,
            uint64_t lockWaitUs,
            bool hasMouseMove,
            bool armedFlipped,
            bool curArmed)
        {
            std::lock_guard<std::mutex> lk(telemetryMutex);
            if (!telemetry.active || telemetry.sessionId != sid)
            {
                return;
            }
            bool const hasGap = telemetry.hasLastBatchArrival && arrivalUs >= telemetry.lastBatchArrivalUs;
            double const gapMs = hasGap
                ? static_cast<double>(arrivalUs - telemetry.lastBatchArrivalUs) / 1000.0
                : 0.0;
            telemetry.lastBatchArrivalUs = arrivalUs;
            telemetry.hasLastBatchArrival = true;
            telemetry.window.RecordBatchArrival(hasGap, gapMs);
            if (hasMouseMove)
            {
                bool const hasMoveGap = telemetry.hasLastMoveBatchArrival && arrivalUs >= telemetry.lastMoveBatchArrivalUs;
                double const moveGapMs = hasMoveGap
                    ? static_cast<double>(arrivalUs - telemetry.lastMoveBatchArrivalUs) / 1000.0
                    : 0.0;
                telemetry.lastMoveBatchArrivalUs = arrivalUs;
                telemetry.hasLastMoveBatchArrival = true;
                telemetry.window.RecordMoveBatchArrival(hasMoveGap, moveGapMs);
            }
            telemetry.window.RecordStateLockWaitUs(static_cast<double>(lockWaitUs));
            if (armedFlipped)
            {
                ++telemetry.armedTransitions;
                if (curArmed)
                {
                    telemetry.armedActive = true;
                    telemetry.armedSinceMs = nowMs;
                }
                else
                {
                    if (telemetry.armedActive && nowMs >= telemetry.armedSinceMs)
                    {
                        telemetry.armedDurationMs += (nowMs - telemetry.armedSinceMs);
                    }
                    telemetry.armedActive = false;
                    telemetry.armedSinceMs = 0;
                }
            }
        }

        void MarkHeldTriggerKeysSuppressedLocked(bool emitSyntheticUp)
        {
            std::array<uint16_t, 10> vks{};
            size_t count = 0;
            auto add = [&](uint16_t vk) noexcept {
                if (vk > 0 && vk < 256 && count < vks.size())
                {
                    vks[count++] = vk;
                }
            };
            if (heldMods.leftCtrl) add(VK_LCONTROL);
            if (heldMods.rightCtrl) add(VK_RCONTROL);
            if (heldMods.leftAlt) add(VK_LMENU);
            if (heldMods.rightAlt) add(VK_RMENU);
            if (heldMods.leftShift) add(VK_LSHIFT);
            if (heldMods.rightShift) add(VK_RSHIFT);
            if (heldMods.leftWin) add(VK_LWIN);
            if (heldMods.rightWin) add(VK_RWIN);
            if (config.toggleVk > 0 && config.toggleVk < 256 && toggleKeyHeld)
            {
                add(config.toggleVk);
            }

            bool emittedAny = false;
            for (size_t i = 0; i < count; ++i)
            {
                uint16_t vk = vks[i];
                vkSuppressedAsTrigger[vk] = true;
                if (emitSyntheticUp && vkForwardedToRemote[vk])
                {
                    uint16_t hid = vkForwardedHid[vk];
                    if (hid == 0)
                    {
                        if (auto mapped = Win32ToHid(0, false, vk))
                        {
                            hid = *mapped;
                        }
                    }
                    if (hid != 0)
                    {
                        auto const clk = CurrentClockSync();
                        int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(PeerProtocol::MonotonicNowUs(), clk);
                        FlushCoalescerToOutboundLocked(MonotonicNowUs(), unifiedTsUs);
                        PushOutboundInputLocked(KvmInputRecord::MakeKeyEvent(hid, false, false), unifiedTsUs);
                        emittedAny = true;
                    }
                    vkForwardedToRemote[vk] = false;
                    vkForwardedHid[vk] = 0;
                }
            }
            if (emittedAny)
            {
                ScheduleAsyncFlushLocked(false);
            }
        }

        void OnSessionTransitionLocked(KvmState prev, KvmState cur)
        {
            SyncStateAtomicsLocked();
            uint32_t prevSid = lastLoggedSessionId;
            uint32_t curSid = sm.ActiveSessionId();
            if (prev == cur)
            {
                lastLoggedSessionId = curSid;
                if (IsLocalFocusReceivableState(cur) && prevSid != curSid && curSid != 0)
                {
                    // 受控会话无缝切换至新 sessionId：先落旧会话遥测摘要再开启新会话快照
                    uint64_t const nowMs = MonotonicNowMs();
                    bool const initialArmed = sm.CrossingArmedOnRemote();
                    bool const elevated = IsCurrentProcessElevated();
                    std::string exitSummary;
                    {
                        std::lock_guard<std::mutex> lk(telemetryMutex);
                        if (telemetry.active)
                        {
                            if (telemetry.armedActive && nowMs >= telemetry.armedSinceMs)
                            {
                                telemetry.armedDurationMs += (nowMs - telemetry.armedSinceMs);
                            }
                            double const winSec = (nowMs >= telemetry.windowStartMs)
                                ? static_cast<double>(nowMs - telemetry.windowStartMs) / 1000.0
                                : 0.0;
                            exitSummary = "[KVM-TEL] exit "
                                + telemetry.window.FormatSummary(telemetry.sessionId, winSec)
                                + " armedTrans=" + std::to_string(telemetry.armedTransitions)
                                + " armedDurMs=" + std::to_string(telemetry.armedDurationMs)
                                + " exitSweep=" + std::to_string(telemetry.sessionKeySweepCount);
                        }
                        telemetry = TelemetrySessionState{};
                        telemetry.sessionId = curSid;
                        telemetry.active = true;
                        telemetry.windowStartMs = nowMs;
                        telemetry.armedActive = initialArmed;
                        telemetry.armedSinceMs = initialArmed ? nowMs : 0;
                    }
                    if (!exitSummary.empty())
                    {
                        QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(exitSummary));
                    }
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "[KVM-TEL] enter ControlledByPeer sid=#" + std::to_string(curSid)
                        + " elevated=" + (elevated ? "1" : "0")
                        + " armedOnRemote=" + (initialArmed ? "1" : "0")
                        + " polling=" + std::string(pollingController.ActiveTierLabel())
                        + " pollReason=" + pollingController.LastTransitionReason());
                }
                return;
            }
            lastLoggedSessionId = curSid;
            if (pollingController.ApplyPendingOnSessionBoundary())
            {
                uint64_t const newWinUs = pollingController.ActiveWindowUs();
                coalescer.SetWindowUs(newWinUs);
                atomicCoalesceWindowUs.store(newWinUs, std::memory_order_release);
                SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "[KVM-TEL] polling_tier=" + std::string(pollingController.ActiveTierLabel())
                    + " reason=" + pollingController.LastTransitionReason() + " (session_boundary)");
            }
            if (cur == KvmState::ControlledByPeer || cur == KvmState::ArmedLocal)
            {
                RefreshSeamCacheLocked();
            }
            if (cur != KvmState::ArmedLocal && cur != KvmState::ControlledByPeer)
            {
                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
            }
            QueueAsyncLogLocked(
                MiDisplay::LogLevel::Info,
                "Soft KVM 状态切换: " + FormatKvmStateLabel(prev, prevSid) + " -> " + FormatKvmStateLabel(cur, curSid)
                + " polling=" + std::string(pollingController.ActiveTierLabel()));

            if (prev == KvmState::PooledRemoteFocus && cur != KvmState::PooledRemoteFocus)
            {
                if (crossOutRecorder.HasUnflushedSamples())
                {
                    char const* const srcLabel = atomicServiceHookRelayActive.load(std::memory_order_acquire)
                        ? "input_service"
                        : "hook";
                    std::string summary = crossOutRecorder.FormatAndMarkFlushed(srcLabel);
                    if (!summary.empty())
                    {
                        QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(summary));
                    }
                }
                crossOutRecorder.Reset();
                hasLastRelayedCursor = false;
            }
            else if (cur == KvmState::PooledRemoteFocus)
            {
                hasLastRelayedCursor = false;
            }

            if (IsLocalFocusReceivableState(prev) && !IsLocalFocusReceivableState(cur))
            {
                if (!reverseSourceCoordinator.IsActive())
                {
                    bool const preserveLocalDrag = (prev == KvmState::PooledLocalFocus
                        && cur == KvmState::PooledRemoteFocus
                        && mouseLeftPassedToLocalOs);
                    ResetRemoteDragTrackingLocked(/*invalidateCache=*/!preserveLocalDrag);
                }
                if (remoteDragVisualActive)
                {
                    remoteDragVisualActive = false;
                    remoteDragItemCount = 0;
                    pendingClearRemoteDragSession = true;
                    ScheduleAsyncFlushLocked(false);
                    if (workerHwnd)
                    {
                        PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
                    }
                }
                uint64_t const nowMs = MonotonicNowMs();
                std::string exitSummary;
                {
                    std::lock_guard<std::mutex> lk(telemetryMutex);
                    if (telemetry.active)
                    {
                        if (telemetry.armedActive && nowMs >= telemetry.armedSinceMs)
                        {
                            telemetry.armedDurationMs += (nowMs - telemetry.armedSinceMs);
                        }
                        telemetry.armedActive = false;
                        telemetry.armedSinceMs = 0;
                        double const winSec = (nowMs >= telemetry.windowStartMs)
                            ? static_cast<double>(nowMs - telemetry.windowStartMs) / 1000.0
                            : 0.0;
                        exitSummary = "[KVM-TEL] exit "
                            + telemetry.window.FormatSummary(telemetry.sessionId, winSec)
                            + " armedTrans=" + std::to_string(telemetry.armedTransitions)
                            + " armedDurMs=" + std::to_string(telemetry.armedDurationMs)
                            + " exitSweep=" + std::to_string(telemetry.sessionKeySweepCount);
                        telemetry.active = false;
                        telemetry.sessionId = 0;
                        telemetry.lastBatchArrivalUs = 0;
                        telemetry.hasLastBatchArrival = false;
                        telemetry.lastMoveBatchArrivalUs = 0;
                        telemetry.hasLastMoveBatchArrival = false;
                        telemetry.window.ResetWindow();
                    }
                }
                if (!exitSummary.empty())
                {
                    QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(exitSummary));
                }
            }
            else if (IsLocalFocusReceivableState(cur) && !IsLocalFocusReceivableState(prev))
            {
                uint64_t const nowMs = MonotonicNowMs();
                bool const initialArmed = sm.CrossingArmedOnRemote();
                bool const elevated = IsCurrentProcessElevated();
                {
                    std::lock_guard<std::mutex> lk(telemetryMutex);
                    telemetry = TelemetrySessionState{};
                    telemetry.sessionId = curSid;
                    telemetry.active = true;
                    telemetry.windowStartMs = nowMs;
                    telemetry.armedActive = initialArmed;
                    telemetry.armedSinceMs = initialArmed ? nowMs : 0;
                }
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "[KVM-TEL] enter ControlledByPeer sid=#" + std::to_string(curSid)
                    + " elevated=" + (elevated ? "1" : "0")
                    + " armedOnRemote=" + (initialArmed ? "1" : "0")
                    + " polling=" + std::string(pollingController.ActiveTierLabel())
                    + " pollReason=" + pollingController.LastTransitionReason());
            }

            controlledLocalMoveAccumPx = 0.0;
            bool const prevWasPooled = (prev == KvmState::PooledLocalFocus
                || prev == KvmState::PooledRemoteFocus
                || prev == KvmState::ControlledByPeer);
            bool const curIsPooled = (cur == KvmState::PooledLocalFocus
                || cur == KvmState::PooledRemoteFocus
                || cur == KvmState::ControlledByPeer);
            if (prevWasPooled != curIsPooled && workerHwnd)
            {
                // Symmetric KVM v2：Locked 态 0 鼠标钩子开销；进入合体态立即挂载全量钩子，退出合体态立即卸载鼠标钩子
                PostMessageW(workerHwnd, kMsgRefreshHooks, 0, 0);
            }
            if (!curIsPooled)
            {
                motionLease.Reset();
                keyMergeQueue.Reset();
                perSourceKeys.Reset();
                localMouseButtonsMask = 0u;
                remoteMouseButtonsMask = 0u;
                pendingOutboundLeaseClaim = false;
                pendingOutboundLeaseStartTsUs = 0;
                lastInboundFocusReturnMs = 0;
                lastInboundFocusReturnSid = 0;
            }
            if (!IsLocalFocusReceivableState(cur))
            {
                watchdogSecureDesktopDetector.Reset();
                keyMergeQueue.Reset();
                // 退出本地接收态瞬间立即清理所有尚未注入的旧会话排队位移/按键，仅保留 sessionId == 0 的粘键释放
                PurgeStaleInjectOps(0);
            }
            else
            {
                PurgeStaleInjectOps(curSid);
                if (prev == KvmState::PooledRemoteFocus)
                {
                    lastInboundFocusReturnMs = static_cast<int64_t>(MonotonicNowMs());
                }
            }
            if (prev == KvmState::PooledRemoteFocus
                && cur != KvmState::PooledRemoteFocus
                && atomicServiceHookRelayActive.load(std::memory_order_acquire))
            {
                // 服务中继模式离开远端焦点时，服务侧 keyConsumedRemote_ 会静默吞掉孤儿 KeyUp 而不中继事件；
                // 同步重置本进程锁存状态，防止下次跨屏首次按 Mute 被误判为 repeat。
                remoteVolumeTracker.Reset();
            }
            SyncMotionLeaseAndMergeAtomicsLocked(PeerProtocol::MonotonicNowUs());
            SyncEffectivePollingHzLocked(/*forceBroadcast=*/cur == KvmState::PooledRemoteFocus, /*enqueueBroadcast=*/true);
            if (prev == KvmState::ArmedLocal && cur != KvmState::ArmedLocal)
            {
                returnWarpFence.Reset();
                if (cur != KvmState::CrossedToPeer && reverseInboundCoordinator.IsActive())
                {
                    AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                }
            }
            if (cur == KvmState::CrossedToPeer)
            {
                lastInboundFocusReturnSid = 0;
                vkForwardedToRemote.fill(false);
                vkForwardedHid.fill(0);
                vkSuppressedAsTrigger.fill(false);
                MarkHeldTriggerKeysSuppressedLocked(/*emitSyntheticUp=*/false);
            }
            else if (prev == KvmState::CrossedToPeer)
            {
                if (dragCoordinator.IsCrossedDragActive())
                {
                    // 非 Path A 正常返回（如看门狗/对端 emergency_reclaim/切角/断连）退出 CrossedToPeer 时强制安全取消
                    AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                }
                if (reverseInboundCoordinator.IsPending())
                {
                    // 非正常 0x31 CrossLeave 退出 CrossedToPeer 时清理挂起的反向入站拖拽
                    AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                }
                if (!reverseInboundCoordinator.IsActive()
                    && !(cur == KvmState::PooledLocalFocus && physicalLeftDownInRemote))
                {
                    physicalLeftDownInRemote = false;
                }
                vkForwardedToRemote.fill(false);
                vkForwardedHid.fill(0);
                vkSuppressedAsTrigger.fill(false);
                coalescer.Reset();
                outboundQueue.clear();
                pendingForceKeepalive = false;
            }
            if (cur == KvmState::ArmedLocal
                && !reverseInboundCoordinator.HasPendingOrActive()
                && mouseLeftPassedToLocalOs
                && localDragThresholdMet)
            {
                POINT curPt{};
                if (GetCursorPos(&curPt) != FALSE)
                {
                    MaybeSubmitDragProbeLocked(curPt, /*triggerEdge=*/true);
                }
            }
            PostSyncServicePolicy();
        }

        int64_t CanonicalNowMsLocked() const
        {
            if (callbacks.canonicalNowMs)
            {
                int64_t const canonical = callbacks.canonicalNowMs();
                if (canonical > 0)
                {
                    return canonical;
                }
            }
            return WallClockNowMs();
        }

        void ProbeLocalPhysicalInputFromOsLocked(uint64_t nowMonoMs) noexcept
        {
            int64_t const lastAtomicInputMs =
                atomicLastLocalPhysicalInputMs.load(std::memory_order_acquire);
            if (lastAtomicInputMs > 0)
            {
                sm.RecordLocalPhysicalInput(lastAtomicInputMs);
            }
            LASTINPUTINFO lii{};
            lii.cbSize = sizeof(lii);
            if (::GetLastInputInfo(&lii) != FALSE)
            {
                uint32_t const idleMs = static_cast<uint32_t>(::GetTickCount() - lii.dwTime);
                if (nowMonoMs >= static_cast<uint64_t>(idleMs))
                {
                    int64_t const candidateInputMs =
                        static_cast<int64_t>(nowMonoMs - static_cast<uint64_t>(idleMs));
                    int64_t const lastSyntheticMs =
                        g_lastSyntheticSendInputMonoMs.load(std::memory_order_acquire);
                    if (candidateInputMs > 0
                        && (lastSyntheticMs == 0 || candidateInputMs > lastSyntheticMs + 50))
                    {
                        sm.RecordLocalPhysicalInput(candidateInputMs);
                    }
                }
            }
        }

        int64_t NextOutboundCrossingEpochMsLocked(int64_t minimumEpochMs = 0)
        {
            int64_t const wallNow = CanonicalNowMsLocked();
            int64_t nextEpoch = (std::max)(wallNow, lastOutboundCrossingEpochMs + 1);
            if (minimumEpochMs > nextEpoch)
            {
                nextEpoch = minimumEpochMs;
            }
            lastOutboundCrossingEpochMs = nextEpoch;
            return nextEpoch;
        }

        std::optional<std::string> SyncEffectivePollingHzLocked(
            bool forceBroadcast = false,
            bool enqueueBroadcast = true)
        {
            int const localHz = PollingRateTierNominalHz(pollingController.ActiveTier());
            int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
            bool const isAuthoritativeSender = (sm.State() == KvmState::PooledRemoteFocus)
                && motionLease.IsHeldBy(localHostId, nowQpcUs);
            bool const isReceivingFromPeer = IsLocalFocusReceivableState(sm.State())
                && motionLease.IsHeldByOther(localHostId, nowQpcUs);
            int const displayHz = (isReceivingFromPeer && IsValidPollingRateHz(remoteAuthoritativePollingHz))
                ? remoteAuthoritativePollingHz
                : localHz;
            atomicEffectivePollingHz.store(displayHz, std::memory_order_release);
            if (displayHz > 0 && displayHz <= 65535)
            {
                SyncRustKvmPollingHz(static_cast<uint16_t>(displayHz));
            }

            if (isAuthoritativeSender
                && (forceBroadcast || localHz != lastBroadcastControllerPollingHz))
            {
                lastBroadcastControllerPollingHz = localHz;
                auto msg = MakePollingRateSyncMessage(
                    sm.ActiveSessionId(),
                    localHz,
                    NextOutboundCrossingEpochMsLocked());
                std::string json = SerializeKvmControlSync(msg);
                if (enqueueBroadcast)
                {
                    pendingControlJsonQueue.emplace_back(PeerProtocol::PeerMessageType::KvmControlSync, json);
                    return std::nullopt;
                }
                return json;
            }
            return std::nullopt;
        }

        void ExecuteEffectsLocked(
            StateMachineEffects const& fx,
            bool deferNetworkSend = false,
            bool callerAppliesLockOnWorkerThread = false)
        {
            SyncStateAtomicsLocked();

            if (fx.inheritedLeaseOwnerHostId.has_value())
            {
                int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                if (fx.inheritedLeaseOwnerHostId->empty())
                {
                    motionLease.Reset();
                }
                else
                {
                    bool const ownerIsLocal = UnifiedEventPrecedence::CompareAsciiLower(
                        *fx.inheritedLeaseOwnerHostId, localHostId) == 0;
                    std::string const ownerOs = ownerIsLocal ? std::string("windows") : EffectivePeerOsLocked();
                    auto const clk = CurrentClockSync();
                    int64_t const startUnified = LocalMonoToUnifiedUsLocked(nowQpcUs, clk);
                    motionLease.InheritLease(
                        *fx.inheritedLeaseOwnerHostId,
                        ownerOs,
                        startUnified,
                        nowQpcUs,
                        fx.inheritedHeldButtonsMask.value_or(0u));
                }
                SyncMotionLeaseAndMergeAtomicsLocked(nowQpcUs);
            }

            if (fx.runLocalKeyUpSweep)
            {
                RunLocalKeyUpSweepLocked();
            }
            std::optional<bool> effectiveLock = fx.hideAndParkLocalCursor.has_value()
                ? fx.hideAndParkLocalCursor
                : fx.setLocalCursorLocked;
            uint64_t armedReturnWarpSeq = 0ULL;
            if (fx.warpLocalCursor.has_value())
            {
                returnWarpGate.Reset();
                armedReturnWarpSeq = returnWarpFence.Arm(MonotonicNowMs(), kDefaultReturnWarpFenceTimeoutMs);
                hasLastRelayedCursor = false;
            }
            if (effectiveLock.has_value())
            {
                if (*effectiveLock)
                {
                    pendingParkSourceDisplay = fx.parkSourceDisplay;
                    pendingParkExitEdge = fx.parkExitEdge;
                    pendingParkIsInternalLocalSeam = fx.parkIsInternalLocalSeam;
                    returnWarpFence.Reset();
                    returnWarpGate.Reset();
                }
                else
                {
                    pendingParkSourceDisplay.reset();
                    pendingParkExitEdge.reset();
                    pendingParkIsInternalLocalSeam = false;
                    parkWarpGate.Reset();
                    activeParkWarpEpoch = 0ULL;
                    localCursorLocked = false;
                    hasLastRelayedCursor = false;
                }
                pendingLockState.store(*effectiveLock, std::memory_order_release);
                if (!(*effectiveLock) && !fx.warpLocalCursor.has_value())
                {
                    // 不带 warpLocalCursor 的纯解锁（3xEsc / Toggle OFF / 异常收敛）：立即清围栏并登记锁外解除 ClipCursor
                    returnWarpFence.Reset();
                    returnWarpGate.Reset();
                    QueueShieldClipUnlockLocked(!reverseSourceCursorParked);
                }
                if (workerHwnd && !callerAppliesLockOnWorkerThread)
                {
                    WPARAM const lockParam = *effectiveLock
                        ? 1u
                        : (fx.warpLocalCursor.has_value() ? 0u : 3u); // 3 = 解锁并恢复 preParkCursorPt（Toggle OFF / 3xEsc）
                    PostMessageW(workerHwnd, kMsgApplyCursorLock, lockParam, 0);
                }
            }
            if ((effectiveLock.has_value() && !(*effectiveLock)) || fx.warpLocalCursor.has_value())
            {
                // 返屏/解锁策略先行直入服务写队列：严格早于下方 EnqueueRemoteInject(warpOp) / kMsgWarpCursor，
                // 砍掉原先 kMsgApplyCursorLock -> kMsgSyncServicePolicy 的两次 PostMessageW 绕路。
                EnqueueCapturePolicyToServiceLocked();
            }
            if (fx.warpLocalCursor.has_value())
            {
                pendingWarpPt.x = static_cast<LONG>(std::lround(fx.warpLocalCursor->first));
                pendingWarpPt.y = static_cast<LONG>(std::lround(fx.warpLocalCursor->second));
                if (IsLocalFocusReceivableState(sm.State()))
                {
                    // 与后续 0x32 相对位移进入同一条 FIFO 队列，保证落点 Warp 严格先于首帧 MouseMoveRelative 执行（带 0x4D494453ULL 标签）
                    PendingInjectOp warpOp{};
                    warpOp.kind = PendingInjectKind::WarpAbsolute;
                    warpOp.sessionId = sm.ActiveSessionId();
                    warpOp.x = static_cast<int32_t>(pendingWarpPt.x);
                    warpOp.y = static_cast<int32_t>(pendingWarpPt.y);
                    warpOp.enqueueUs = MonotonicNowUs();
                    warpOp.returnWarpSeq = armedReturnWarpSeq;
                    EnqueueRemoteInject(warpOp);
                    if (workerHwnd)
                    {
                        PostMessageW(workerHwnd, kMsgMoveHalo,
                            static_cast<WPARAM>(static_cast<intptr_t>(pendingWarpPt.x)),
                            static_cast<LPARAM>(pendingWarpPt.y));
                    }
                }
                else if (workerHwnd)
                {
                    int const tx = static_cast<int>(pendingWarpPt.x);
                    int const ty = static_cast<int>(pendingWarpPt.y);
                    pendingWarpQueue.push_back(PendingWarpItem{ tx, ty, armedReturnWarpSeq });
                    if (PostMessageW(workerHwnd, kMsgWarpCursor,
                            static_cast<WPARAM>(tx),
                            static_cast<LPARAM>(ty)) == FALSE)
                    {
                        pendingWarpQueue.pop_back();
                        returnWarpFence.Ack(armedReturnWarpSeq);
                        QueueShieldClipUnlockLocked(!reverseSourceCursorParked);
                    }
                }
                else
                {
                    returnWarpFence.Ack(armedReturnWarpSeq);
                    QueueShieldClipUnlockLocked(!reverseSourceCursorParked);
                }
            }
            else if (fx.clampLocalCursor.has_value())
            {
                int32_t const tx = static_cast<int32_t>(std::lround(fx.clampLocalCursor->first));
                int32_t const ty = static_cast<int32_t>(std::lround(fx.clampLocalCursor->second));
                PendingInjectOp clampOp{};
                clampOp.kind = PendingInjectKind::WarpAbsolute;
                clampOp.sessionId = sm.ActiveSessionId();
                clampOp.x = tx;
                clampOp.y = ty;
                clampOp.enqueueUs = MonotonicNowUs();
                clampOp.returnWarpSeq = 0ULL;
                EnqueueRemoteInject(clampOp);
                if (workerHwnd && IsLocalFocusReceivableState(sm.State()))
                {
                    PostMessageW(workerHwnd, kMsgMoveHalo,
                        static_cast<WPARAM>(static_cast<intptr_t>(tx)),
                        static_cast<LPARAM>(ty));
                }
            }
            if (fx.updatePortalVisual.has_value())
            {
                pendingVisual = *fx.updatePortalVisual;
                if (workerHwnd)
                {
                    PostMessageW(workerHwnd, kMsgApplyVisual, 0, 0);
                }
            }

            auto emitJson = [&](PeerProtocol::PeerMessageType type, std::string json) {
                if (deferNetworkSend && workerHwnd)
                {
                    pendingControlJsonQueue.emplace_back(type, std::move(json));
                    ScheduleAsyncFlushLocked(false);
                }
                else if (callbacks.sendControlJson)
                {
                    callbacks.sendControlJson(type, json);
                }
            };

            if (fx.sendCrossEnter)
            {
                emitJson(PeerProtocol::PeerMessageType::KvmCrossEnter, SerializeKvmCrossEnter(*fx.sendCrossEnter));
                lastSentBatchMs = MonotonicNowMs();
                // 跨入瞬间立即异步补发首帧 0x32 keepalive，刷新对端看门狗基准
                ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
            }
            if (fx.sendCrossLeave)
            {
                emitJson(PeerProtocol::PeerMessageType::KvmCrossLeave, SerializeKvmCrossLeave(*fx.sendCrossLeave));
            }
            if (fx.sendKeyUpSweep)
            {
                emitJson(PeerProtocol::PeerMessageType::KvmKeyUpSweep, SerializeKvmKeyUpSweep(*fx.sendKeyUpSweep));
            }
            auto normalizeOutboundCrossingSync = [this](KvmControlSyncMessage msg) -> KvmControlSyncMessage {
                if (msg.action == kControlActionCrossingModeSync
                    || msg.action == kControlActionCrossingModeReject)
                {
                    msg.epochMs = NextOutboundCrossingEpochMsLocked(msg.epochMs);
                    if (msg.action == kControlActionCrossingModeSync)
                    {
                        sm.AdvancePoolEpochWatermark(msg.epochMs);
                        if (msg.pollingHz <= 0)
                        {
                            msg.pollingHz = PollingRateTierNominalHz(pollingController.ActiveTier());
                        }
                    }
                }
                return msg;
            };
            if (fx.sendControlSync)
            {
                emitJson(
                    PeerProtocol::PeerMessageType::KvmControlSync,
                    SerializeKvmControlSync(normalizeOutboundCrossingSync(*fx.sendControlSync)));
            }
            if (fx.sendCrossingModeSync)
            {
                emitJson(
                    PeerProtocol::PeerMessageType::KvmControlSync,
                    SerializeKvmControlSync(normalizeOutboundCrossingSync(*fx.sendCrossingModeSync)));
            }
            if (fx.crossingActiveChanged.has_value() && !(*fx.crossingActiveChanged))
            {
                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
            }
            if (fx.notifyCrossing.has_value() && fx.notifyCrossing->kind != CrossingNotificationKind::None)
            {
                KvmState const curState = sm.State();
                if (!ShouldSuppressCrossingHud(fx.notifyCrossing->kind, fx.notifyCrossing->reason, curState))
                {
                    bool const isLocalInRemoteFocus = (curState == KvmState::PooledRemoteFocus);
                    std::string focusName = peerDisplayName;
                    if (!isLocalInRemoteFocus
                        && (curState == KvmState::PooledLocalFocus || sm.ActiveFocusHostId() == localHostId))
                    {
                        focusName = "本机";
                    }
                    auto toast = FormatCrossingToast(*fx.notifyCrossing, focusName, localHostId, isLocalInRemoteFocus);
                    PostCrossingToastToHookThread(std::move(toast));
                }
            }
        }

        void NotifyStateChangedIfNeeded(KvmState prev, KvmState cur)
        {
            if (prev != cur && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(cur);
            }
        }

        bool RunLocalKeyUpSweepLocked(bool preserveLeftButton = false)
        {
            keyMergeQueue.ClearQueuedOnly();
            auto perSourceKeysToRelease = perSourceKeys.SweepAll();
            auto drained = sweepTracker.DrainAll();
            wheelAcc.Reset();
            discreteWheelAcc.Reset();
            remoteMouseButtonsMask = 0u;
            if (preserveLeftButton)
            {
                std::erase(drained.mouseButtons, MouseButtonCode::Left);
            }
            for (uint16_t hid : perSourceKeysToRelease)
            {
                bool exists = false;
                for (uint16_t d : drained.hidKeys)
                {
                    if (d == hid) { exists = true; break; }
                }
                if (!exists)
                {
                    drained.hidKeys.push_back(hid);
                }
            }
            uint64_t const sweptCount = static_cast<uint64_t>(drained.mouseButtons.size() + drained.hidKeys.size());
            if (sweptCount > 0)
            {
                std::lock_guard<std::mutex> lk(telemetryMutex);
                telemetry.window.keySweepCount += sweptCount;
                telemetry.sessionKeySweepCount += sweptCount;
            }
            uint64_t const nowUs = MonotonicNowUs();
            // CRITICAL: 绝不在持有 stateMutex 时直接调用 SendInput！
            // 统一排入 injectThread (sessionId = 0 无条件释放)，由独立注入线程在释放所有锁后执行，彻底杜绝 hookThread <-> DIT 死锁。
            for (auto btn : drained.mouseButtons)
            {
                PendingInjectOp op{};
                op.kind = PendingInjectKind::MouseButton;
                op.down = false;
                op.code = static_cast<uint16_t>(btn);
                op.sessionId = 0;
                op.enqueueUs = nowUs;
                EnqueueRemoteInject(op);
            }
            for (uint16_t hid : drained.hidKeys)
            {
                PendingInjectOp op{};
                op.kind = PendingInjectKind::KeyHid;
                op.down = false;
                op.code = hid;
                op.sessionId = 0;
                op.enqueueUs = nowUs;
                EnqueueRemoteInject(op);
            }
            return sweptCount > 0;
        }

        bool HandleLocalEmergencyEscLocked(bool deferNetworkSend)
        {
            KvmState const prev = sm.State();
            bool const wasAnyActive = (prev != KvmState::Locked)
                || sm.IsCrossingToggleActive()
                || sm.IsRemoteCrossingActive()
                || dragCoordinator.IsCrossedDragActive()
                || reverseSourceCoordinator.IsActive()
                || reverseInboundCoordinator.HasPendingOrActive();
            if (!wasAnyActive && !sm.IsPeerConnected())
            {
                return false;
            }
            bool const hadDrag = dragCoordinator.IsCrossedDragActive()
                || reverseSourceCoordinator.IsActive()
                || reverseInboundCoordinator.HasPendingOrActive();
            AbortActiveCrossedDragLocked(deferNetworkSend);
            AbortSuspendedReverseSourceDragLocked("3x_esc", deferNetworkSend);
            AbortReverseInboundDragLocked(deferNetworkSend);
            returnWarpFence.Reset();
            bool const sweptHeld = RunLocalKeyUpSweepLocked();
            auto fx = sm.OnEmergencyReclaim(
                CanonicalNowMsLocked(),
                "emergency_reclaim",
                sweptHeld,
                hadDrag);
            ExecuteEffectsLocked(fx, deferNetworkSend);
            OnSessionTransitionLocked(prev, sm.State());
            if (prev == KvmState::PooledRemoteFocus)
            {
                ApplyCursorLockOnWorkerThread(false, false, /*restorePrePark=*/true);
            }
            else if (cursorShieldVisible && !localCursorLocked)
            {
                CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/false, MonotonicNowMs());
            }
            if (prev != KvmState::PooledRemoteFocus && sm.State() != KvmState::PooledLocalFocus)
            {
                controllerLastGlowVisible = false;
                controllerLastGlowQuantAlpha = 0;
                controllerLastGlowSeamId.clear();
                controllerPrevGlowSeamId.clear();
                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
            }
            return true;
        }

        // injectThread 主循环：独立线程、无钩子、无消息泵；通过 injectMutex + injectCv 专职消费 RemoteInjectQueue。
        void InjectLoop()
        {
            MiDisplay::AppLogger::ScopedAsyncLog const asyncLog(true);
            crossMouseScaler.Reset();
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lk(injectMutex);
                    injectCv.wait(lk, [this] {
                        return injectStop.load(std::memory_order_acquire) || !pendingRemoteInjectQueue.Empty();
                    });
                    if (pendingRemoteInjectQueue.Empty() && injectStop.load(std::memory_order_acquire))
                    {
                        break;
                    }
                }
                ProcessPendingRemoteInjectionsOnInjectThread();
            }
            // 退出前最后一次冲刷残留的 sessionId == 0 粘键释放（此时 hookThread 已卸载钩子，绝无阻塞）
            ProcessPendingRemoteInjectionsOnInjectThread();
        }

        // 仅在 injectThread 上调用：先在叶子锁内一次性取走队列，热路径通过原子镜像零锁校验会话与 armed 状态，
        // 随后在【不持有任何锁】的状态下批量执行 SendInput()；仅在 op.checkReturnSeam || armedOnRemote 慢路径时才取 stateMutex。
        // 同批次内的 MouseMoveRelative 与 MouseWheel 合并为单次原子 SendInput 调用，减少穿越低级钩子链的次数。
        // 光环（CursorPortalOverlay / Direct2D HWND）只允许 hookThread 操作，这里一律 PostMessage(kMsgMoveHalo) 通知。
        void ProcessPendingRemoteInjectionsOnInjectThread()
        {
            uint64_t const startUs = MonotonicNowUs();
            std::vector<PendingInjectOp> ops;
            uint64_t enqueuedMovesInDrain = 0;
            {
                std::lock_guard<std::mutex> lk(injectMutex);
                ops = pendingRemoteInjectQueue.DrainAll(&enqueuedMovesInDrain);
            }
            if (ops.empty())
            {
                return;
            }

            bool const isControlledNow = IsLocalFocusReceivableState(
                static_cast<KvmState>(atomicState.load(std::memory_order_acquire)));
            uint32_t activeControlledSid = isControlledNow ? atomicControlledSid.load(std::memory_order_acquire) : 0;
            bool armedOnRemote = isControlledNow ? atomicArmedOnRemote.load(std::memory_order_acquire) : false;
            bool const calActive = atomicCalibrationActive.load(std::memory_order_acquire);
            uint64_t const calGen = atomicCalibrationGen.load(std::memory_order_acquire);

            // 仅在接缝拓扑版本号变化时以叶子锁刷新只读几何缓存（零 stateMutex 锁争用）
            uint64_t const latestSeamVer = atomicSeamCacheVersion.load(std::memory_order_acquire);
            if (latestSeamVer != injectCachedSeamVersion)
            {
                std::lock_guard<std::mutex> slk(seamCacheMutex);
                injectCachedGeometries = sharedCrossGeometries;
                injectCachedSeamVersion = latestSeamVer;
            }
            if (!isControlledNow)
            {
                injectHasEstCursor = false;
                injectFastPathFrames = 0;
                injectFastPathAccumDist = 0.0;
                if (injectLastGlowVisible)
                {
                    injectLastGlowVisible = false;
                    injectLastGlowQuantAlpha = 0;
                    injectLastGlowSeamId.clear();
                    injectPrevGlowSeamId.clear();
                    PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
                }
            }
            else if (!armedOnRemote && injectLastGlowVisible)
            {
                injectLastGlowVisible = false;
                injectLastGlowQuantAlpha = 0;
                injectLastGlowSeamId.clear();
                injectPrevGlowSeamId.clear();
                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
            }
            if (!calActive || !isControlledNow
                || (remoteSeamDrag.active && (remoteSeamDrag.sessionId != activeControlledSid || remoteSeamDrag.calGen != calGen)))
            {
                remoteSeamDrag = {};
                remoteDoneBtnBlockedDown = false;
                if (!calActive)
                {
                    remoteHoveredSeamId.clear();
                }
            }

            InjectStats stats{};
            stats.traceBuffer = &mouseTrace.buffer;
            bool stateChanged = false;
            KvmState nextState = KvmState::Locked;
            bool sawCursorPosFail = false;

            std::array<INPUT, 8> mouseBatch{};
            UINT mouseBatchCount = 0;
            int32_t batchedMoveDx = 0;
            int32_t batchedMoveDy = 0;

            auto flushMouseBatch = [&]() noexcept {
                FlushMouseInputBatch(mouseBatch, mouseBatchCount, batchedMoveDx, batchedMoveDy, stats);
            };

            // 系统输入服务热路径：服务在线时打包为 InjectBatchPayload（<= 32 条）提交至 SYSTEM+UIAccess 助手，
            // Only replay requests that were never queued. A missing ACK cannot
            // establish whether Windows already consumed the movement or click.
            bool useService = atomicServiceConnected.load(std::memory_order_acquire);
            MiDisplay::InputService::InjectBatchPayload svcBatch{};
            std::vector<PendingInjectOp> svcFallbackOps;
            svcFallbackOps.reserve(MiDisplay::InputService::kMaxInjectOpsPerBatch);

            auto replayFallbackOpsLocal = [&]() {
                for (auto const& fb : svcFallbackOps)
                {
                    switch (fb.kind)
                    {
                    case PendingInjectKind::WarpAbsolute:
                        flushMouseBatch();
                        InjectMouseWarpAbsolute(static_cast<double>(fb.x), static_cast<double>(fb.y), stats);
                        break;
                    case PendingInjectKind::MouseMoveRelative:
                        if (fb.x != 0 || fb.y != 0)
                        {
                            if (mouseBatchCount >= mouseBatch.size())
                            {
                                flushMouseBatch();
                            }
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dx = fb.x;
                            in.mi.dy = fb.y;
                            in.mi.dwFlags = MOUSEEVENTF_MOVE;
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            stats.TraceLocal(mouseBatchCount, fb);
                            mouseBatch[mouseBatchCount++] = in;
                            batchedMoveDx += fb.x;
                            batchedMoveDy += fb.y;
                        }
                        break;
                    case PendingInjectKind::MouseButton:
                        flushMouseBatch();
                        (void)InjectMouseButton(static_cast<MouseButtonCode>(fb.code), fb.down, stats, fb);
                        break;
                    case PendingInjectKind::MouseWheel:
                        if (fb.y != 0)
                        {
                            if (mouseBatchCount >= mouseBatch.size()) flushMouseBatch();
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                            in.mi.mouseData = static_cast<DWORD>(fb.y);
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            mouseBatch[mouseBatchCount++] = in;
                        }
                        if (fb.x != 0)
                        {
                            if (mouseBatchCount >= mouseBatch.size()) flushMouseBatch();
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                            in.mi.mouseData = static_cast<DWORD>(fb.x);
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            mouseBatch[mouseBatchCount++] = in;
                        }
                        break;
                    case PendingInjectKind::KeyHid:
                        flushMouseBatch();
                        InjectKeyHid(fb.code, fb.down, stats);
                        break;
                    }
                }
                flushMouseBatch();
                svcBatch.opCount = 0;
                svcFallbackOps.clear();
            };

            // Only the ordinary, cursor-locked move path can run ahead. A click,
            // warp, mixed drain or cursor query still takes the ordered synchronous
            // path. The helper consumes both kinds of submissions from one FIFO.
            bool const pipelineMove = activeControlledSid && !armedOnRemote && !calActive
                && atomicServiceDesktopAttached.load(std::memory_order_acquire)
                && atomicServiceDesktopKind.load(std::memory_order_acquire) ==
                    static_cast<uint8_t>(MiDisplay::InputService::DesktopKind::Default)
                && atomicCursorLockedOnPeer.load(std::memory_order_acquire)
                && ops.size() == 1 && ops.front().sessionId == activeControlledSid
                && ops.front().kind == PendingInjectKind::MouseMoveRelative
                && !ops.front().checkReturnSeam && !remoteSeamDrag.active
                && !atomicRemoteLeftDown.load(std::memory_order_acquire)
                && !atomicRemoteDragNeedsThreshold.load(std::memory_order_acquire)
                && !haloVisibleHint.load(std::memory_order_acquire);
            bool lastFlushConfirmed = true;
            auto flushServiceOrLocal = [&](
                bool requestCursorSample,
                POINT* outCursor,
                bool* outCursorOk,
                uint32_t* outSendFailDelta = nullptr) {
                if (outSendFailDelta) *outSendFailDelta = 0u;
                if (outCursorOk) *outCursorOk = false;
                lastFlushConfirmed = true;
                if (useService)
                {
                    if (svcBatch.opCount > 0u || requestCursorSample)
                    {
                        svcBatch.sessionId = activeControlledSid;
                        svcBatch.requestCursorSample = requestCursorSample;
                        if (MiDisplay::InputService::IsRelativeMotionOnly(svcBatch)
                            && activeControlledSid != atomicControlledSid.load(std::memory_order_acquire))
                        {
                            // The peer entered another session while we were draining.
                            lastFlushConfirmed = false;
                            svcBatch.opCount = 0;
                            svcFallbackOps.clear();
                            return;
                        }
                        MiDisplay::InputService::InjectAckPayload ack{};
                        NoteSyntheticSendInputAtomic();
                        auto const run = mouseTrace.buffer.ActiveRun();
                        bool const trace = run && std::any_of(svcFallbackOps.begin(), svcFallbackOps.end(),
                            [run](auto const& op) { return op.trace.run == run; });
                        uint64_t const begin = trace ? MonotonicNowUs() : 0;
                        if (pipelineMove && !requestCursorSample && !outSendFailDelta
                            && svcFallbackOps.size() == 1 && svcBatch.opCount == 1)
                        {
                            auto complete = [this, op = svcFallbackOps.front(), begin](
                                MiDisplay::InputService::InjectAckPayload const& result, bool confirmed) {
                                if (begin)
                                {
                                    uint64_t const end = MonotonicNowUs();
                                    op.Trace(mouseTrace.buffer, GameMouse::Submit, begin);
                                    op.Trace(mouseTrace.buffer, GameMouse::Complete, end,
                                        confirmed ? result.maxSendUs : 0, !confirmed || result.sendFailCount != 0, result.seq, !confirmed);
                                    if (confirmed)
                                        GameMouse::RecordHelperBatch(mouseTrace.buffer, op.trace.run, op.sessionId, begin, end, result);
                                }
                                if (confirmed)
                                {
                                    NoteSyntheticSendInputAtomic();
                                    atomicServiceDesktopKind.store(static_cast<uint8_t>(result.desktopKind), std::memory_order_release);
                                    atomicServiceDesktopAttached.store(result.desktopAttached, std::memory_order_release);
                                }
                                // Never wait for telemetry on the pipe reader.
                                std::unique_lock lock(telemetryMutex, std::try_to_lock);
                                if (lock && telemetry.active && telemetry.sessionId == op.sessionId)
                                {
                                    if (confirmed) telemetry.window.RecordSendInputUs(static_cast<double>(result.maxSendUs), true);
                                    telemetry.window.sendInputFailCount += confirmed ? result.sendFailCount : 1u;
                                }
                            };
                            if (inputServiceClient.TrySubmitRelativeAsync(svcBatch, std::move(complete), trace))
                            {
                                svcBatch.opCount = 0u;
                                svcFallbackOps.clear();
                                return;
                            }
                        }
                        bool const submitted = inputServiceClient.SubmitInjectBatch(svcBatch, ack, 100u, trace);
                        // A refused submission may subsequently run locally. In
                        // that case only the local send should produce S7/S8.
                        if (trace && ack.seq)
                        {
                            auto const end = MonotonicNowUs();
                            for (auto const& op : svcFallbackOps)
                            {
                                op.Trace(mouseTrace.buffer, GameMouse::Submit, begin);
                                op.Trace(mouseTrace.buffer, GameMouse::Complete, end, submitted ? ack.maxSendUs : 0,
                                    !submitted || ack.sendFailCount != 0, ack.seq, !submitted);
                            }
                            if (submitted) GameMouse::RecordHelperBatch(mouseTrace.buffer, run, activeControlledSid, begin, end, ack);
                        }
                        if (submitted)
                        {
                            NoteSyntheticSendInputAtomic();
                            ++stats.sendBatches;
                            if (ack.maxSendUs > stats.maxSendUs)
                            {
                                stats.maxSendUs = ack.maxSendUs;
                            }
                            if (stats.sendDurationCount < stats.sendDurationsUs.size())
                            {
                                stats.sendDurationsUs[stats.sendDurationCount++] = ack.maxSendUs;
                            }
                            stats.sendFailCount += ack.sendFailCount;
                            if (outSendFailDelta) *outSendFailDelta = ack.sendFailCount;
                            atomicServiceDesktopKind.store(static_cast<uint8_t>(ack.desktopKind), std::memory_order_release);
                            atomicServiceDesktopAttached.store(ack.desktopAttached, std::memory_order_release);
                            if (requestCursorSample && outCursor != nullptr && outCursorOk != nullptr)
                            {
                                *outCursorOk = ack.cursorOk;
                                if (ack.cursorOk)
                                {
                                    outCursor->x = ack.cursorX;
                                    outCursor->y = ack.cursorY;
                                }
                            }
                            svcBatch.opCount = 0u;
                            svcFallbackOps.clear();
                            return;
                        }
                        // A nonzero sequence has transferred ownership to the
                        // pipe. A late response must never cause a second input.
                        if (!ack.seq && inputServiceClient.WaitForPendingMoves())
                        {
                            useService = false;
                            uint64_t const prevFails = stats.sendFailCount;
                            replayFallbackOpsLocal();
                            if (outSendFailDelta)
                                *outSendFailDelta = static_cast<uint32_t>(stats.sendFailCount - prevFails);
                            if (requestCursorSample && outCursor && outCursorOk)
                                *outCursorOk = GetCursorPos(outCursor) != FALSE;
                        }
                        else
                        {
                            lastFlushConfirmed = false;
                            injectHasEstCursor = false;
                            ++stats.sendFailCount;
                            if (outSendFailDelta) *outSendFailDelta = 1;
                            if (!ack.seq)
                            {
                                // Queue rejected this batch AND the preceding
                                // motion fence timed out. Never lose a release.
                                std::erase_if(svcFallbackOps, [](auto const& op) {
                                    return op.down || (op.kind != PendingInjectKind::KeyHid &&
                                                       op.kind != PendingInjectKind::MouseButton);
                                });
                                replayFallbackOpsLocal();
                            }
                            svcBatch.opCount = 0u;
                            svcFallbackOps.clear();
                        }
                        return;
                    }
                }
                uint64_t const prevFails = stats.sendFailCount;
                flushMouseBatch();
                if (outSendFailDelta && stats.sendFailCount >= prevFails)
                {
                    *outSendFailDelta = static_cast<uint32_t>(stats.sendFailCount - prevFails);
                }
                if (requestCursorSample && outCursor != nullptr && outCursorOk != nullptr)
                {
                    *outCursorOk = (GetCursorPos(outCursor) != FALSE);
                }
            };

            auto enqueueServiceOp = [&](MiDisplay::InputService::InjectOp const& iop, PendingInjectOp const& rawOp) {
                if (svcBatch.opCount >= MiDisplay::InputService::kMaxInjectOpsPerBatch)
                {
                    flushServiceOrLocal(/*requestCursorSample=*/false, nullptr, nullptr);
                }
                if (useService)
                {
                    svcBatch.ops[svcBatch.opCount++] = iop;
                    svcFallbackOps.push_back(rawOp);
                }
                else
                {
                    svcFallbackOps.push_back(rawOp);
                    replayFallbackOpsLocal();
                }
            };

            for (auto& op : ops)
            {
                if (op.sessionId != 0)
                {
                    if (!IsLocalFocusReceivableState(static_cast<KvmState>(atomicState.load(std::memory_order_acquire)))
                        || op.sessionId != activeControlledSid
                        || op.sessionId != atomicControlledSid.load(std::memory_order_acquire))
                    {
                        if (op.returnWarpSeq != 0ULL)
                        {
                            AckReturnWarpSeqFromInjectThread(op.returnWarpSeq);
                        }
                        continue;
                    }
                }

                if (op.enqueueUs > 0 && startUs >= op.enqueueUs && stats.queueDelayCount < stats.queueDelaysUs.size())
                {
                    stats.queueDelaysUs[stats.queueDelayCount++] = startUs - op.enqueueUs;
                }

                switch (op.kind)
                {
                case PendingInjectKind::WarpAbsolute:
                {
                    ++stats.warpOps;
                    crossMouseScaler.Reset();
                    POINT warpSamplePt{ static_cast<LONG>(op.x), static_cast<LONG>(op.y) };
                    bool warpSampleOk = false;
                    if (op.parkWarpEpoch != 0ULL)
                    {
                        // 隐患 5C 闭合：若新跨出 parkWarp 合并继承了旧未消费 returnWarpSeq，仅静默 Ack 防围栏悬挂，
                        // 绝不解锁 ClipCursor、绝不投递解锁消息、绝不写入 returnWarpGate。
                        if (op.returnWarpSeq != 0ULL)
                        {
                            returnWarpFence.Ack(op.returnWarpSeq);
                        }
                        if (useService)
                        {
                            MiDisplay::InputService::InjectOp iop{};
                            iop.kind = MiDisplay::InputService::InjectOpKind::MoveAbsoluteWarp;
                            iop.param1 = op.x;
                            iop.param2 = op.y;
                            enqueueServiceOp(iop, op);
                            flushServiceOrLocal(/*requestCursorSample=*/true, &warpSamplePt, &warpSampleOk);
                            if (useService && lastFlushConfirmed)
                            {
                                int64_t const ackQpcUs = PeerProtocol::MonotonicNowUs();
                                auto eval = parkWarpGate.TryConfirmFromAck(
                                    op.parkWarpEpoch,
                                    warpSampleOk,
                                    static_cast<int32_t>(warpSamplePt.x),
                                    static_cast<int32_t>(warpSamplePt.y),
                                    op.x,
                                    op.y,
                                    ackQpcUs);
                                if (eval.epochMatched && !eval.accepted && !injectStop.load(std::memory_order_acquire))
                                {
                                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                    if (!injectStop.load(std::memory_order_acquire)
                                        && parkWarpGate.ActiveEpoch() == op.parkWarpEpoch)
                                    {
                                        MiDisplay::InputService::InjectOp retryIop{};
                                        retryIop.kind = MiDisplay::InputService::InjectOpKind::MoveAbsoluteWarp;
                                        retryIop.param1 = op.x;
                                        retryIop.param2 = op.y;
                                        enqueueServiceOp(retryIop, op);
                                        warpSampleOk = false;
                                        flushServiceOrLocal(/*requestCursorSample=*/true, &warpSamplePt, &warpSampleOk);
                                        if (useService && lastFlushConfirmed)
                                        {
                                            eval = parkWarpGate.TryConfirmFromAck(
                                                op.parkWarpEpoch,
                                                warpSampleOk,
                                                static_cast<int32_t>(warpSamplePt.x),
                                                static_cast<int32_t>(warpSamplePt.y),
                                                op.x,
                                                op.y,
                                                PeerProtocol::MonotonicNowUs());
                                        }
                                    }
                                    if (eval.epochMatched && !eval.accepted)
                                    {
                                        uint64_t const warnNowMs = MonotonicNowMs();
                                        uint64_t prevWarnMs = g_lastParkWarpWarnMs.load(std::memory_order_relaxed);
                                        if (prevWarnMs == 0ULL
                                            || (warnNowMs >= prevWarnMs && (warnNowMs - prevWarnMs) >= 1000ULL))
                                        {
                                            if (g_lastParkWarpWarnMs.compare_exchange_strong(
                                                    prevWarnMs, warnNowMs, std::memory_order_relaxed))
                                            {
                                                MiDisplay::AppLogger::Shared().Warn(
                                                    std::string("[KVM-PARK-WARP] epoch=") + std::to_string(op.parkWarpEpoch)
                                                    + " target=(" + std::to_string(op.x) + "," + std::to_string(op.y) + ")"
                                                    + " actual=(" + std::to_string(warpSamplePt.x) + "," + std::to_string(warpSamplePt.y) + ")"
                                                    + " cursorOk=" + (warpSampleOk ? "1" : "0")
                                                    + " errPx=" + std::to_string(eval.maxErrorPx));
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        else
                        {
                            flushMouseBatch();
                            InjectMouseWarpAbsolute(static_cast<double>(op.x), static_cast<double>(op.y), stats);
                        }
                        injectHasEstCursor = !useService || lastFlushConfirmed;
                        injectEstCursorX = static_cast<double>(op.x);
                        injectEstCursorY = static_cast<double>(op.y);
                    }
                    else if (op.returnWarpSeq != 0ULL)
                    {
                        if (!atomicReverseSourceCursorParked.load(std::memory_order_acquire))
                        {
                            atomicLocalClipDesired.store(false, std::memory_order_release);
                            atomicLocalClipGen.fetch_add(1ULL, std::memory_order_acq_rel);
                            g_cursorClippedByKvm.store(false, std::memory_order_release);
                            std::lock_guard<std::mutex> clipLk(localClipDesktopMutex);
                            ::ClipCursor(nullptr);
                        }
                        bool recordReturnWarpGate = true;
                        if (useService)
                        {
                            int64_t const warpLoopStartUs = PeerProtocol::MonotonicNowUs();
                            uint32_t warpRetriesDone = 0u;
                            ReturnWarpRetryConfig const retryCfg{};
                            ReturnWarpRetryDecision lastRetryDec{};
                            bool clampBoundsQueried = false;
                            ScreenClampBoundsI32 clampBounds{};

                            MiDisplay::InputService::InjectOp iop{};
                            iop.kind = MiDisplay::InputService::InjectOpKind::MoveAbsoluteWarp;
                            iop.param1 = op.x;
                            iop.param2 = op.y;
                            enqueueServiceOp(iop, op);
                            flushServiceOrLocal(/*requestCursorSample=*/true, &warpSamplePt, &warpSampleOk);

                            while (useService && lastFlushConfirmed)
                            {
                                KvmState const curStateNow = static_cast<KvmState>(atomicState.load(std::memory_order_acquire));
                                uint32_t const curSidNow = atomicControlledSid.load(std::memory_order_acquire);
                                bool const stillInTargetState = (op.sessionId != 0u)
                                    ? (IsLocalFocusReceivableState(curStateNow) && curSidNow == op.sessionId)
                                    : (curStateNow != KvmState::PooledRemoteFocus);
                                int64_t const nowLoopUs = PeerProtocol::MonotonicNowUs();
                                uint64_t const elapsedLoopUs = (nowLoopUs >= warpLoopStartUs)
                                    ? static_cast<uint64_t>(nowLoopUs - warpLoopStartUs)
                                    : 0ULL;

                                if (!clampBoundsQueried && warpSampleOk)
                                {
                                    int64_t const rawErr = (std::max)(
                                        std::llabs(static_cast<int64_t>(warpSamplePt.x) - static_cast<int64_t>(op.x)),
                                        std::llabs(static_cast<int64_t>(warpSamplePt.y) - static_cast<int64_t>(op.y)));
                                    if (rawErr > static_cast<int64_t>(retryCfg.tolerancePx))
                                    {
                                        clampBounds = QueryScreenClampBoundsForPoint(op.x, op.y);
                                        clampBoundsQueried = true;
                                    }
                                }

                                lastRetryDec = EvaluateReturnWarpRetry(
                                    injectStop.load(std::memory_order_acquire),
                                    stillInTargetState,
                                    useService,
                                    warpSampleOk,
                                    op.x,
                                    op.y,
                                    static_cast<int32_t>(warpSamplePt.x),
                                    static_cast<int32_t>(warpSamplePt.y),
                                    warpRetriesDone,
                                    elapsedLoopUs,
                                    clampBounds,
                                    retryCfg);

                                if (!lastRetryDec.shouldRetry)
                                {
                                    break;
                                }

                                std::this_thread::sleep_for(std::chrono::milliseconds(2));

                                KvmState const postSleepState = static_cast<KvmState>(atomicState.load(std::memory_order_acquire));
                                uint32_t const postSleepSid = atomicControlledSid.load(std::memory_order_acquire);
                                bool const postSleepStillValid = (op.sessionId != 0u)
                                    ? (IsLocalFocusReceivableState(postSleepState) && postSleepSid == op.sessionId)
                                    : (postSleepState != KvmState::PooledRemoteFocus);
                                if (injectStop.load(std::memory_order_acquire) || !postSleepStillValid)
                                {
                                    lastRetryDec.shouldRetry = false;
                                    lastRetryDec.reason = ReturnWarpRetryStopReason::EngineStoppingOrLeftState;
                                    break;
                                }

                                ++warpRetriesDone;
                                MiDisplay::InputService::InjectOp retryIop{};
                                retryIop.kind = MiDisplay::InputService::InjectOpKind::MoveAbsoluteWarp;
                                retryIop.param1 = op.x;
                                retryIop.param2 = op.y;
                                enqueueServiceOp(retryIop, op);
                                warpSampleOk = false;
                                flushServiceOrLocal(/*requestCursorSample=*/true, &warpSamplePt, &warpSampleOk);
                            }

                            if (!lastFlushConfirmed) recordReturnWarpGate = false;
                            if ((!useService || !lastFlushConfirmed) && lastRetryDec.reason == ReturnWarpRetryStopReason::Retry)
                            {
                                lastRetryDec.shouldRetry = false;
                                lastRetryDec.reason = ReturnWarpRetryStopReason::ServiceOrSampleUnavailable;
                            }
                            if (lastRetryDec.reason == ReturnWarpRetryStopReason::EngineStoppingOrLeftState)
                            {
                                recordReturnWarpGate = false;
                            }

                            if (warpRetriesDone > 0u
                                || lastRetryDec.reason == ReturnWarpRetryStopReason::MaxRetriesReached
                                || lastRetryDec.reason == ReturnWarpRetryStopReason::TotalBudgetExceeded)
                            {
                                uint64_t const logNowMs = MonotonicNowMs();
                                uint64_t prevLogMs = g_lastReturnWarpRetryLogMs.load(std::memory_order_relaxed);
                                if (prevLogMs == 0ULL
                                    || (logNowMs >= prevLogMs && (logNowMs - prevLogMs) >= 200ULL))
                                {
                                    if (g_lastReturnWarpRetryLogMs.compare_exchange_strong(
                                            prevLogMs, logNowMs, std::memory_order_relaxed))
                                    {
                                        MiDisplay::AppLogger::Shared().Info(
                                            std::string("[KVM-RETURN-WARP] seq=") + std::to_string(op.returnWarpSeq)
                                            + " target=(" + std::to_string(op.x) + "," + std::to_string(op.y) + ")"
                                            + " actual=(" + std::to_string(warpSamplePt.x) + "," + std::to_string(warpSamplePt.y) + ")"
                                            + " retries=" + std::to_string(warpRetriesDone)
                                            + " stop=" + ReturnWarpRetryStopReasonLabel(lastRetryDec.reason));
                                    }
                                }
                            }
                        }
                        else
                        {
                            flushMouseBatch();
                            InjectMouseWarpAbsolute(static_cast<double>(op.x), static_cast<double>(op.y), stats);
                        }
                        // 先 release 写入同域 QPC 完成时间，再 release 释放围栏，确保后续 worker 线程总能看见时间门控
                        if (recordReturnWarpGate)
                        {
                            returnWarpGate.RecordWarpCompleted(
                                op.returnWarpSeq,
                                returnWarpFence.PendingSeq(),
                                PeerProtocol::MonotonicNowUs());
                        }
                        AckReturnWarpSeqFromInjectThread(op.returnWarpSeq);
                        injectHasEstCursor = !useService || lastFlushConfirmed;
                        injectEstCursorX = static_cast<double>(warpSampleOk ? warpSamplePt.x : op.x);
                        injectEstCursorY = static_cast<double>(warpSampleOk ? warpSamplePt.y : op.y);
                    }
                    else
                    {
                        if (useService)
                        {
                            MiDisplay::InputService::InjectOp iop{};
                            iop.kind = MiDisplay::InputService::InjectOpKind::MoveAbsoluteWarp;
                            iop.param1 = op.x;
                            iop.param2 = op.y;
                            enqueueServiceOp(iop, op);
                        }
                        else
                        {
                            flushMouseBatch();
                            InjectMouseWarpAbsolute(static_cast<double>(op.x), static_cast<double>(op.y), stats);
                        }
                        injectHasEstCursor = true;
                        injectEstCursorX = static_cast<double>(op.x);
                        injectEstCursorY = static_cast<double>(op.y);
                    }
                    injectFastPathFrames = 0;
                    injectFastPathAccumDist = 0.0;
                    if (PostHaloMoveToHookThread(op.x, op.y))
                    {
                        ++stats.haloPosts;
                    }
                    break;
                }
                case PendingInjectKind::MouseMoveRelative:
                {
                    ++stats.moveOps;
                    if (stats.stalledSendCount > 0 && !remoteSeamDrag.active && !op.checkReturnSeam)
                    {
                        // 本批已有 SendInput 遭遇 >=300ms 第三方慢钩子阻塞，跳过同批中陈旧的纯相对位移帧
                        break;
                    }
                    op.PrepareMove(crossMouseScaler, crossMouseSpeedScale.load(std::memory_order_acquire));
                    if (calActive && op.sessionId != 0 && remoteSeamDrag.active)
                    {
                        // 方案 #1 受控端预注入蓝带拖拽：拦截 Move（不调用 SendInput）并冻结返程 CrossLeave，
                        // 沿蓝边滑轨平滑移动光标（切向钳位、法向内缩 2px）并实时刷新辅助线与 0x15 广播
                        int32_t const dPx = (remoteSeamDrag.axis == PeerLayout::WorkspaceSeamAxis::Vertical) ? op.y : op.x;
                        remoteSeamDrag.accumTangentPx += static_cast<double>(dPx);
                        double const deltaMm = remoteSeamDrag.accumTangentPx * remoteSeamDrag.mmPerPixel * remoteSeamDrag.tangentSign;
                        int const nextX = remoteSeamDrag.currentRailPt.x
                            + ((remoteSeamDrag.axis == PeerLayout::WorkspaceSeamAxis::Horizontal) ? op.x : 0);
                        int const nextY = remoteSeamDrag.currentRailPt.y
                            + ((remoteSeamDrag.axis == PeerLayout::WorkspaceSeamAxis::Vertical) ? op.y : 0);
                        POINT const railPt = ComputeCalibrationSeamRailPoint(
                            remoteSeamDrag.boundsPx,
                            remoteSeamDrag.edge,
                            nextX,
                            nextY);
                        remoteSeamDrag.currentRailPt = railPt;
                        InjectMouseWarpAbsolute(static_cast<double>(railPt.x), static_cast<double>(railPt.y), stats);
                        QueueCalibrationCursor(railPt.x, railPt.y, true);
                        QueueCalibrationDragUpdate(remoteSeamDrag.seamId, deltaMm);
                        break;
                    }
                    if (op.x != 0 || op.y != 0)
                    {
                        if (useService)
                        {
                            MiDisplay::InputService::InjectOp iop{};
                            iop.kind = MiDisplay::InputService::InjectOpKind::MoveRelative;
                            iop.param1 = op.x;
                            iop.param2 = op.y;
                            enqueueServiceOp(iop, op);
                        }
                        else
                        {
                            if (mouseBatchCount >= mouseBatch.size())
                            {
                                flushMouseBatch();
                            }
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dx = op.x;
                            in.mi.dy = op.y;
                            in.mi.dwFlags = MOUSEEVENTF_MOVE;
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            stats.TraceLocal(mouseBatchCount, op);
                            mouseBatch[mouseBatchCount++] = in;
                            batchedMoveDx += op.x;
                            batchedMoveDy += op.y;
                        }
                        if (injectHasEstCursor)
                        {
                            injectEstCursorX += static_cast<double>(op.x);
                            injectEstCursorY += static_cast<double>(op.y);
                        }
                    }
                    else if (op.IsTracedCancellation())
                    {
                        // Only after session, stall recovery and calibration gates.
                        // This branch submits neither an IPC nor a local input.
                        op.Trace(mouseTrace.buffer, GameMouse::NetZero, MonotonicNowUs());
                    }

                    bool const haloHint = haloVisibleHint.load(std::memory_order_acquire);
                    bool const needRemoteDragThresh = atomicRemoteDragNeedsThreshold.load(std::memory_order_acquire);
                    bool const remoteDraggingNow = atomicRemoteLeftDown.load(std::memory_order_acquire);
                    bool const needCalibrationPath = (calActive && op.sessionId != 0);

                    // 1000Hz 远离跨机接缝 (> 48 DIP) 无锁快路径：
                    // 非校准、非拖拽、无浮标且估算光标距全部跨机接缝 > 48 DIP 时，仅批量注入，
                    // 跳过光标采样 + stateMutex 锁争用 + OnLocalCursorAt；每 64 帧或累计位移逼近警戒带时对账一次。
                    bool takeLockFreeFastPath = false;
                    if (!needCalibrationPath && !haloHint && !needRemoteDragThresh && !remoteDraggingNow)
                    {
                        if (!armedOnRemote && !op.checkReturnSeam)
                        {
                            takeLockFreeFastPath = true;
                        }
                        else if (injectHasEstCursor)
                        {
                            double const estDist = ComputeMinDistanceToCrossSeamsDip(
                                injectEstCursorX,
                                injectEstCursorY,
                                injectCachedGeometries);
                            double const stepDist = std::hypot(static_cast<double>(op.x), static_cast<double>(op.y));
                            if (estDist > kInjectFastPathGuardBandDip)
                            {
                                ++injectFastPathFrames;
                                injectFastPathAccumDist += stepDist;
                                bool const needReconcile = (injectFastPathFrames >= kInjectFastPathReconcileFrames)
                                    || (injectFastPathAccumDist >= (estDist - kInjectFastPathGuardBandDip));
                                if (!needReconcile)
                                {
                                    takeLockFreeFastPath = true;
                                }
                                else
                                {
                                    POINT recPt{};
                                    bool recOk = false;
                                    flushServiceOrLocal(/*requestCursorSample=*/true, &recPt, &recOk);
                                    if (recOk)
                                    {
                                        injectEstCursorX = static_cast<double>(recPt.x);
                                        injectEstCursorY = static_cast<double>(recPt.y);
                                        injectFastPathFrames = 0;
                                        injectFastPathAccumDist = 0.0;
                                        double const realDist = ComputeMinDistanceToCrossSeamsDip(
                                            injectEstCursorX,
                                            injectEstCursorY,
                                            injectCachedGeometries);
                                        if (realDist > kInjectFastPathGuardBandDip)
                                        {
                                            takeLockFreeFastPath = true;
                                        }
                                    }
                                    else
                                    {
                                        sawCursorPosFail = true;
                                        injectHasEstCursor = false;
                                    }
                                }
                            }
                        }
                    }

                    if (takeLockFreeFastPath)
                    {
                        if (injectLastGlowVisible)
                        {
                            injectLastGlowVisible = false;
                            injectLastGlowQuantAlpha = 0;
                            injectLastGlowSeamId.clear();
                            injectPrevGlowSeamId.clear();
                            PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/false);
                        }
                        break;
                    }

                    if (op.checkReturnSeam || armedOnRemote || haloHint || needRemoteDragThresh || needCalibrationPath)
                    {
                        ++stats.armedSlowPathHits;
                        POINT cur{};
                        bool curOk = false;
                        flushServiceOrLocal(/*requestCursorSample=*/true, &cur, &curOk);
                        if (curOk)
                        {
                            injectHasEstCursor = true;
                            injectEstCursorX = static_cast<double>(cur.x);
                            injectEstCursorY = static_cast<double>(cur.y);
                            injectFastPathFrames = 0;
                            injectFastPathAccumDist = 0.0;

                            if (needCalibrationPath)
                            {
                                QueueCalibrationCursor(cur.x, cur.y, false);
                                auto doneRect = ReadDonePillRect();
                                auto hit = HitTestBlueSeam(cur.x, cur.y, doneRect);
                                std::string nextHover = hit ? hit->seamId : std::string{};
                                if (nextHover != remoteHoveredSeamId)
                                {
                                    remoteHoveredSeamId = nextHover;
                                    QueueCalibrationHover(nextHover);
                                }
                            }
                            else if (armedOnRemote)
                            {
                                // 窄带近边辉光判定（零 stateMutex，量化去重防 1000Hz PostMessage 刷屏）
                                auto const eval = SoftKvm::EvaluateEdgeGlow(
                                    static_cast<double>(cur.x),
                                    static_cast<double>(cur.y),
                                    injectCachedGeometries,
                                    true,
                                    injectPrevGlowSeamId);
                                uint8_t const qAlpha = QuantizeEdgeGlowAlpha(eval);
                                bool const glowChanged = (eval.visible != injectLastGlowVisible)
                                    || (eval.visible && (eval.seamId != injectLastGlowSeamId || qAlpha != injectLastGlowQuantAlpha));
                                if (glowChanged)
                                {
                                    injectLastGlowVisible = eval.visible;
                                    injectLastGlowQuantAlpha = qAlpha;
                                    injectLastGlowSeamId = eval.visible ? eval.seamId : std::string{};
                                    injectPrevGlowSeamId = injectLastGlowSeamId;
                                    EdgeGlowVisual gv{};
                                    gv.visible = eval.visible;
                                    gv.alpha = eval.alpha;
                                    gv.seamId = eval.seamId;
                                    gv.seam = eval.seam;
                                    PostEdgeGlowToHookThread(gv, /*immediateHide=*/false);
                                }
                            }
                            if (PostHaloMoveToHookThread(cur.x, cur.y))
                            {
                                ++stats.haloPosts;
                            }
                            if (needRemoteDragThresh || op.checkReturnSeam || armedOnRemote)
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                if (IsLocalFocusReceivableState(sm.State())
                                    && sm.ActiveSessionId() == op.sessionId)
                                {
                                    if (remoteInjectedLeftDown && !remoteDragThresholdMet)
                                    {
                                        int const dragThreshX = (std::max)(1, GetSystemMetrics(SM_CXDRAG));
                                        int const dragThreshY = (std::max)(1, GetSystemMetrics(SM_CYDRAG));
                                        if (std::abs(cur.x - remoteDragStartPt.x) >= dragThreshX
                                            || std::abs(cur.y - remoteDragStartPt.y) >= dragThreshY)
                                        {
                                            remoteDragThresholdMet = true;
                                            atomicRemoteDragNeedsThreshold.store(false, std::memory_order_release);
                                        }
                                    }

                                    if ((op.checkReturnSeam || armedOnRemote) && sm.IsEffectiveCrossingOpen())
                                    {
                                        if (remoteInjectedLeftDown && remoteDragThresholdMet)
                                        {
                                            MaybeSubmitDragProbeLocked(cur, /*triggerEdge=*/false);
                                        }
                                        KvmState prev = sm.State();
                                        uint32_t const prevActiveSid = sm.ActiveSessionId();
                                        bool const isRemoteDragging = remoteInjectedLeftDown && remoteDragThresholdMet;
                                        auto const clk = CurrentClockSync();
                                        int64_t const crossUnifiedTsUs = LocalMonoToUnifiedUsLocked(PeerProtocol::MonotonicNowUs(), clk);
                                        auto retFx = sm.OnLocalCursorAt(
                                            static_cast<double>(cur.x),
                                            static_cast<double>(cur.y),
                                            op.x,
                                            op.y,
                                            CanonicalNowMsLocked(),
                                            MonotonicNowMs(),
                                            isRemoteDragging,
                                            crossUnifiedTsUs,
                                            motionLease.HolderHostId(),
                                            motionLease.HolderButtonsMask(),
                                            /*isPhysicalLocalInput=*/false);

                                        bool const crossedOut = retFx.sendCrossLeave.has_value() || retFx.sendCrossEnter.has_value();
                                        bool const reverseDragCrossOut = crossedOut
                                            && remoteInjectedLeftDown
                                            && dragCache.HasValidCandidate(remoteDragGestureId);
                                        if (reverseDragCrossOut)
                                        {
                                            if (auto candOpt = dragCache.GetIfMatches(remoteDragGestureId);
                                                candOpt.has_value() && candOpt->valid && !candOpt->paths.empty())
                                            {
                                                if (retFx.sendCrossEnter.has_value()
                                                    && retFx.sendCrossEnter->heldButtonsMask.has_value())
                                                {
                                                    *retFx.sendCrossEnter->heldButtonsMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Left));
                                                }
                                                if (retFx.sendCrossLeave.has_value()
                                                    && retFx.sendCrossLeave->heldButtonsMask.has_value())
                                                {
                                                    *retFx.sendCrossLeave->heldButtonsMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Left));
                                                }
                                                // 1) 跳过 Left 的 key-up sweep（其他键/右键仍正常释放），保持 Explorer DoDragDrop 挂起
                                                retFx.runLocalKeyUpSweep = false;
                                                RunLocalKeyUpSweepLocked(/*preserveLeftButton=*/true);

                                                // 2) 将光标停泊并 ClipCursor 至安全工作区右上角 (rcWork.right - 2, rcWork.top + 1)
                                                ParkCursorForReverseSourceDragLocked(cur);

                                                // 3) 签发 30s 一次性 dragToken（DispatchOutboundPayloadsUnlocked 保证先于 0x2B 注册）
                                                uint64_t const nowMs = MonotonicNowMs();
                                                uint32_t const leavingSid = retFx.sendCrossLeave.has_value()
                                                    ? retFx.sendCrossLeave->sessionId
                                                    : (prevActiveSid != 0u ? prevActiveSid : retFx.sendCrossEnter->sessionId);
                                                std::string dragId = (localHostId.empty() ? std::string("win") : localHostId)
                                                    + "-rd-" + std::to_string(nowMs)
                                                    + "-" + std::to_string(++dragIdSeq);
                                                std::string token = ClipboardSync::GenerateCapabilityToken();

                                                SuspendedReverseSourceDragState susp{};
                                                susp.dragId = dragId;
                                                susp.kvmSessionId = leavingSid;
                                                susp.token = token;
                                                susp.gestureId = remoteDragGestureId;
                                                susp.captureHwndValue = candOpt->captureHwndValue;
                                                susp.parkedX = static_cast<int>(reverseSourceParkedPt.x);
                                                susp.parkedY = static_cast<int>(reverseSourceParkedPt.y);
                                                reverseSourceCoordinator.BeginSuspended(std::move(susp), nowMs);

                                                pendingDragTokenAuths.push_back(PendingDragTokenAuth{ token, dragId, candOpt->paths });

                                                // 4) 严格先入队 0x2B(enter)，再由 ExecuteEffectsLocked 入队 0x30/0x31
                                                ClipboardSync::DragSessionSyncPayload enterPkt{};
                                                enterPkt.dragId = dragId;
                                                enterPkt.kvmSessionId = leavingSid;
                                                enterPkt.action = "enter";
                                                enterPkt.originHostId = localHostId;
                                                enterPkt.token = token;
                                                enterPkt.iconKind = candOpt->iconKind;
                                                enterPkt.itemCount = candOpt->itemCount;
                                                enterPkt.hasDirectories = candOpt->hasDirectories;
                                                enterPkt.knownBytes = candOpt->knownBytes;
                                                enterPkt.items = candOpt->topEntries;
                                                pendingControlJsonQueue.emplace_back(
                                                    PeerProtocol::PeerMessageType::DragSessionSync,
                                                    ClipboardSync::SerializeDragSessionSync(enterPkt));

                                                QueueAsyncLogLocked(
                                                    MiDisplay::LogLevel::Info,
                                                    "[DRAG-REV] source_suspend_cross_out dragId=" + dragId
                                                    + " sid=#" + std::to_string(leavingSid)
                                                    + " count=" + std::to_string(candOpt->itemCount)
                                                    + " icon=" + ClipboardSync::DragFileIconKindToString(candOpt->iconKind)
                                                    + " parked=(" + std::to_string(reverseSourceParkedPt.x)
                                                    + "," + std::to_string(reverseSourceParkedPt.y) + ")");
                                            }
                                        }

                                        if (crossedOut)
                                        {
                                            uint32_t const crossSid = retFx.sendCrossEnter.has_value()
                                                ? retFx.sendCrossEnter->sessionId
                                                : retFx.sendCrossLeave->sessionId;
                                            int32_t const entryX = retFx.sendCrossEnter.has_value()
                                                ? static_cast<int32_t>(std::lround(retFx.sendCrossEnter->entryX))
                                                : static_cast<int32_t>(std::lround(retFx.sendCrossLeave->returnX));
                                            int32_t const entryY = retFx.sendCrossEnter.has_value()
                                                ? static_cast<int32_t>(std::lround(retFx.sendCrossEnter->entryY))
                                                : static_cast<int32_t>(std::lround(retFx.sendCrossLeave->returnY));
                                            std::string const& targetKey = retFx.sendCrossEnter.has_value()
                                                ? retFx.sendCrossEnter->targetDisplayKey
                                                : retFx.sendCrossLeave->returnDisplayKey;
                                            QueueAsyncLogLocked(
                                                MiDisplay::LogLevel::Info,
                                                "[KVM-CROSS-OUT] sid=#" + std::to_string(crossSid)
                                                + " src=peer_inject"
                                                + " cross=(" + std::to_string(cur.x) + "," + std::to_string(cur.y) + ")"
                                                + " entry=(" + std::to_string(entryX) + "," + std::to_string(entryY) + ")"
                                                + " target=" + targetKey);
                                        }

                                        // 网络发送一律 deferNetworkSend：由 hookThread 的 kMsgFlushOutbound 在无锁状态下发出，injectThread 不碰网络
                                        ExecuteEffectsLocked(retFx, /*deferNetworkSend=*/true);
                                        OnSessionTransitionLocked(prev, sm.State());
                                        if (prev != sm.State())
                                        {
                                            stateChanged = true;
                                            nextState = sm.State();
                                            activeControlledSid = IsLocalFocusReceivableState(nextState) ? sm.ActiveSessionId() : 0;
                                            armedOnRemote = sm.IsEffectiveCrossingOpen();
                                            if (injectLastGlowVisible)
                                            {
                                                injectLastGlowVisible = false;
                                                injectLastGlowQuantAlpha = 0;
                                                injectLastGlowSeamId.clear();
                                                injectPrevGlowSeamId.clear();
                                                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        else
                        {
                            sawCursorPosFail = true;
                            injectHasEstCursor = false;
                        }
                    }
                    break;
                }
                case PendingInjectKind::MouseButton:
                {
                    ++stats.buttonOps;
                    auto const btn = static_cast<MouseButtonCode>(op.code);
                    if (calActive && op.sessionId != 0 && btn == MouseButtonCode::Left)
                    {
                        if (op.down)
                        {
                            if (remoteSeamDrag.active)
                            {
                                break;
                            }
                            POINT cur{};
                            bool curOk = false;
                            flushServiceOrLocal(/*requestCursorSample=*/true, &cur, &curOk);
                            if (curOk)
                            {
                                auto doneRect = ReadDonePillRect();
                                auto hit = HitTestBlueSeam(cur.x, cur.y, doneRect);
                                if (hit.has_value())
                                {
                                    // 受控端预注入拦截：光标在复合蓝带热区内收到左键按下 -> 注入 OS 前吞掉并冻结返程 CrossLeave
                                    remoteSeamDrag = {};
                                    remoteSeamDrag.active = true;
                                    remoteSeamDrag.sessionId = activeControlledSid;
                                    remoteSeamDrag.calGen = calGen;
                                    remoteSeamDrag.seamId = hit->seamId;
                                    remoteSeamDrag.displayKey = hit->displayKey;
                                    remoteSeamDrag.boundsPx = hit->boundsPx;
                                    remoteSeamDrag.edge = hit->edge;
                                    remoteSeamDrag.axis = hit->axis;
                                    remoteSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    remoteSeamDrag.tangentSign = hit->tangentSign;
                                    remoteSeamDrag.dpiScale = LookupCalibrationDisplayDpiScale(hit->displayKey, hit->boundsPx);
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, cur.x, cur.y);
                                    remoteSeamDrag.anchorPt = startRail;
                                    remoteSeamDrag.currentRailPt = startRail;
                                    remoteSeamDrag.accumTangentPx = 0.0;
                                    InjectMouseWarpAbsolute(static_cast<double>(startRail.x), static_cast<double>(startRail.y), stats);
                                    QueueCalibrationCursor(startRail.x, startRail.y, true);
                                    QueueCalibrationDragUpdate(hit->seamId, 0.0);
                                    break;
                                }
                            }
                        }
                        else if (remoteSeamDrag.active)
                        {
                            double const finalDeltaMm = remoteSeamDrag.accumTangentPx * remoteSeamDrag.mmPerPixel * remoteSeamDrag.tangentSign;
                            std::string finishedSeamId = remoteSeamDrag.seamId;
                            int32_t const releaseInsetPx = ComputeCalibrationSeamReleaseInsetPx(remoteSeamDrag.dpiScale);
                            POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                remoteSeamDrag.boundsPx,
                                remoteSeamDrag.edge,
                                remoteSeamDrag.currentRailPt.x,
                                remoteSeamDrag.currentRailPt.y,
                                releaseInsetPx);
                            remoteSeamDrag = {};
                            InjectMouseWarpAbsolute(static_cast<double>(releasePt.x), static_cast<double>(releasePt.y), stats);
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                sm.SyncCursorAnchor(static_cast<double>(releasePt.x), static_cast<double>(releasePt.y));
                            }
                            QueueCalibrationCursor(releasePt.x, releasePt.y, false);
                            QueueCalibrationDragEnd(finishedSeamId, finalDeltaMm);
                            break;
                        }
                    }

                    UINT sentBtn = 1u;
                    POINT btnCur{};
                    bool btnCurOk = false;
                    if (useService)
                    {
                        MiDisplay::InputService::InjectOp iop{};
                        iop.kind = MiDisplay::InputService::InjectOpKind::MouseButton;
                        iop.param1 = static_cast<int32_t>(btn);
                        iop.param2 = op.down ? 1 : 0;
                        iop.flags = op.down ? 1u : 0u;
                        enqueueServiceOp(iop, op);
                        if (op.sessionId != 0 && btn == MouseButtonCode::Left && (op.down || calActive))
                        {
                            uint32_t btnFails = 0;
                            flushServiceOrLocal(/*requestCursorSample=*/true, &btnCur, &btnCurOk, &btnFails);
                            sentBtn = (btnFails == 0u) ? 1u : 0u;
                        }
                    }
                    else
                    {
                        flushMouseBatch();
                        sentBtn = InjectMouseButton(btn, op.down, stats, op);
                        if (op.sessionId != 0 && btn == MouseButtonCode::Left && (op.down || calActive))
                        {
                            btnCurOk = (GetCursorPos(&btnCur) != FALSE);
                        }
                    }

                    if (!calActive && op.sessionId != 0 && btn == MouseButtonCode::Left)
                    {
                        if (op.down)
                        {
                            if (sentBtn && btnCurOk)
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                if (IsLocalFocusReceivableState(sm.State())
                                    && sm.ActiveSessionId() == op.sessionId)
                                {
                                    dragCache.Invalidate();
                                    dragMonitor.CancelAndInvalidateGesture();
                                    remoteInjectedLeftDown = true;
                                    atomicRemoteLeftDown.store(true, std::memory_order_release);
                                    remoteDragStartPt = btnCur;
                                    remoteDragThresholdMet = false;
                                    remoteDragGestureId = ++nextDragGestureId;
                                    atomicRemoteDragNeedsThreshold.store(true, std::memory_order_release);
                                }
                            }
                        }
                        else
                        {
                            std::lock_guard<std::mutex> lock(stateMutex);
                            if (remoteInjectedLeftDown)
                            {
                                ResetRemoteDragTrackingLocked(/*invalidateCache=*/true);
                            }
                        }
                    }
                    if (calActive && op.sessionId != 0 && btn == MouseButtonCode::Left)
                    {
                        if (op.down)
                        {
                            remoteDoneBtnBlockedDown = (sentBtn == 0 && btnCurOk && HitTestDoneButton(btnCur.x, btnCur.y));
                        }
                        else
                        {
                            bool const wasBlockedDown = remoteDoneBtnBlockedDown;
                            remoteDoneBtnBlockedDown = false;
                            if (sentBtn == 0 || wasBlockedDown)
                            {
                                if (btnCurOk && HitTestDoneButton(btnCur.x, btnCur.y))
                                {
                                    QueueCalibrationFinish();
                                }
                            }
                        }
                    }
                    break;
                }
                case PendingInjectKind::MouseWheel:
                {
                    ++stats.wheelOps;
                    if (useService)
                    {
                        if (op.x != 0 || op.y != 0)
                        {
                            MiDisplay::InputService::InjectOp iop{};
                            iop.kind = MiDisplay::InputService::InjectOpKind::MouseWheel;
                            iop.param1 = op.x;
                            iop.param2 = op.y;
                            enqueueServiceOp(iop, op);
                        }
                    }
                    else
                    {
                        if (op.y != 0)
                        {
                            if (mouseBatchCount >= mouseBatch.size())
                            {
                                flushMouseBatch();
                            }
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                            in.mi.mouseData = static_cast<DWORD>(op.y);
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            mouseBatch[mouseBatchCount++] = in;
                        }
                        if (op.x != 0)
                        {
                            if (mouseBatchCount >= mouseBatch.size())
                            {
                                flushMouseBatch();
                            }
                            INPUT in{};
                            in.type = INPUT_MOUSE;
                            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                            in.mi.mouseData = static_cast<DWORD>(op.x);
                            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                            mouseBatch[mouseBatchCount++] = in;
                        }
                    }
                    break;
                }
                case PendingInjectKind::KeyHid:
                {
                    if (atomicCalibrationActive.load(std::memory_order_acquire)
                        && op.code == HidUsage::kEscape)
                    {
                        break;
                    }
                    ++stats.keyOps;
                    if (useService)
                    {
                        MiDisplay::InputService::InjectOp iop{};
                        iop.kind = MiDisplay::InputService::InjectOpKind::KeyHid;
                        iop.param1 = static_cast<int32_t>(op.code);
                        iop.param2 = op.down ? 1 : 0;
                        iop.flags = op.down ? 1u : 0u;
                        enqueueServiceOp(iop, op);
                    }
                    else
                    {
                        flushMouseBatch();
                        InjectKeyHid(op.code, op.down, stats);
                    }
                    break;
                }
                }
            }

            flushServiceOrLocal(/*requestCursorSample=*/false, nullptr, nullptr);
            flushMouseBatch();

            // 服务未连接且本机 SendInput 失败（如 UIPI 高权窗口拦截）：记录限频诊断日志并点亮 UI 提示
            bool const svcConnectedNow = atomicServiceConnected.load(std::memory_order_acquire);
            if (!svcConnectedNow && stats.sendFailCount > 0)
            {
                ReportLocalUipiBlockedFromInjectThread();
            }

            // UAC / Winlogon 安全桌面不可达自动弹回检测：
            // 接入 DesktopSwitchPolicy —— 当服务在线且已附着当前输入桌面时抑制旧版 secure_desktop_uac 误弹回！
            bool const svcDesktopAttachedNow = atomicServiceDesktopAttached.load(std::memory_order_acquire);
            auto const svcDesktopKindNow = static_cast<MiDisplay::InputService::DesktopKind>(
                atomicServiceDesktopKind.load(std::memory_order_acquire));
            bool const allowLegacySecureDesktopEscape =
                MiDisplay::InputService::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(
                    svcConnectedNow,
                    svcDesktopAttachedNow,
                    svcDesktopKindNow);

            if (!isControlledNow || activeControlledSid == 0 || !allowLegacySecureDesktopEscape)
            {
                injectSecureDesktopDetector.Reset();
            }
            else if (stats.sendFailCount > 0 || sawCursorPosFail)
            {
                POINT probePt{};
                bool const cursorOk = (!sawCursorPosFail) && (GetCursorPos(&probePt) != FALSE);
                bool const deskOk = IsInputDesktopAccessible();
                if (injectSecureDesktopDetector.Observe(
                        KvmState::ControlledByPeer,
                        cursorOk,
                        deskOk,
                        MonotonicNowMs()))
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (IsLocalFocusReceivableState(sm.State())
                        && sm.ActiveSessionId() == activeControlledSid)
                    {
                        KvmState const prev = sm.State();
                        AbortSuspendedReverseSourceDragLocked("secure_desktop_uac", /*deferNetworkSend=*/true);
                        auto escFx = sm.OnControlledDesktopInaccessible(
                            static_cast<uint64_t>(CanonicalNowMsLocked()),
                            MonotonicNowMs(),
                            "secure_desktop_uac");
                        QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Warn,
                            "[KVM] 受控端检测到 UAC/Winlogon 安全桌面不可达，自动弹回控制权至主控机");
                        ExecuteEffectsLocked(escFx, /*deferNetworkSend=*/true);
                        OnSessionTransitionLocked(prev, sm.State());
                        if (prev != sm.State())
                        {
                            stateChanged = true;
                            nextState = sm.State();
                            activeControlledSid = 0;
                            armedOnRemote = false;
                        }
                    }
                }
            }
            else if (stats.moveOps > 0 || stats.buttonOps > 0 || stats.keyOps > 0)
            {
                injectSecureDesktopDetector.Reset();
            }

            // 第三方慢钩子阻塞 (>=300ms) 恢复：返回 InjectLoop 前丢弃/折叠停顿期间积压在 pendingRemoteInjectQueue 的陈旧纯相对位移帧
            if (stats.stalledSendCount > 0)
            {
                RemoteInjectQueue::StallRecoverySummary recovery{};
                {
                    std::lock_guard<std::mutex> lk(injectMutex);
                    recovery = pendingRemoteInjectQueue.CollapseStaleRelativeMovesAfterStall(MonotonicNowUs());
                }
                if (recovery.droppedMoveOps > 0 || recovery.attenuatedMoveOps > 0)
                {
                    char recBuf[192]{};
                    std::snprintf(
                        recBuf,
                        sizeof(recBuf),
                        "[KVM] slow_hook_recovery collapsed_moves=%zu attenuated_moves=%zu preserved_ops=%zu",
                        recovery.droppedMoveOps,
                        recovery.attenuatedMoveOps,
                        recovery.preservedNonMoveOps);
                    MiDisplay::AppLogger::Shared().Warn(recBuf, MiDisplay::LogCategory::Input);
                }
            }

            // 聚合本次排空遥测数据；若 2 秒窗口到期且有活动，则通过异步 pendingLogQueue 输出（绝不在 injectThread 同步落盘）
            std::string periodicSummary;
            {
                uint64_t const nowMs = MonotonicNowMs();
                std::lock_guard<std::mutex> lk(telemetryMutex);
                if (telemetry.active && activeControlledSid != 0 && telemetry.sessionId == activeControlledSid)
                {
                    for (size_t i = 0; i < stats.queueDelayCount; ++i)
                    {
                        telemetry.window.RecordQueueDelayUs(static_cast<double>(stats.queueDelaysUs[i]));
                    }
                    for (size_t i = 0; i < stats.sendDurationCount; ++i)
                    {
                        telemetry.window.RecordSendInputUs(static_cast<double>(stats.sendDurationsUs[i]), true);
                    }
                    telemetry.window.sendInputFailCount += stats.sendFailCount;
                    telemetry.window.RecordMoves(enqueuedMovesInDrain, static_cast<uint64_t>(stats.moveOps));
                    telemetry.window.armedSlowPathHits += stats.armedSlowPathHits;
                    telemetry.window.haloPosts += stats.haloPosts;
                    telemetry.window.keyOps += static_cast<uint64_t>(stats.keyOps);
                    telemetry.window.buttonOps += static_cast<uint64_t>(stats.buttonOps);
                    telemetry.window.wheelOps += static_cast<uint64_t>(stats.wheelOps);

                    if (nowMs >= telemetry.windowStartMs
                        && (nowMs - telemetry.windowStartMs) >= 2000
                        && telemetry.window.HasActivity())
                    {
                        double const winSec = static_cast<double>(nowMs - telemetry.windowStartMs) / 1000.0;
                        uint64_t liveArmedMs = telemetry.armedDurationMs;
                        if (telemetry.armedActive && nowMs >= telemetry.armedSinceMs)
                        {
                            liveArmedMs += (nowMs - telemetry.armedSinceMs);
                        }
                        periodicSummary = telemetry.window.FormatSummary(telemetry.sessionId, winSec)
                            + " armedTrans=" + std::to_string(telemetry.armedTransitions)
                            + " armedDurMs=" + std::to_string(liveArmedMs);
                        telemetry.window.ResetWindow();
                        telemetry.windowStartMs = nowMs;
                    }
                }
            }
            if (!periodicSummary.empty())
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                periodicSummary += " polling=" + std::string(pollingController.ActiveTierLabel())
                    + " pollReason=" + pollingController.LastTransitionReason();
                QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(periodicSummary));
            }

            if (stateChanged && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(nextState);
            }

            NoteSlowInjectBatchIfNeeded(MonotonicNowUs() - startUs, ops.size(), stats);
        }

        OutboundNetworkBatch CollectOutboundPayloadsLocked(bool forceKeepalive)
        {
            OutboundNetworkBatch out{};
            out.dragTokenAuths.swap(pendingDragTokenAuths);
            out.dragTokenRevokes.swap(pendingDragTokenRevokes);
            out.safeCancels.swap(pendingSafeCancels);
            out.clearRemoteDragSession = pendingClearRemoteDragSession;
            pendingClearRemoteDragSession = false;
            out.jsonMessages.swap(pendingControlJsonQueue);
            out.reverseInboundCommits.swap(pendingReverseInboundCommits);
            out.logMessages.swap(pendingLogQueue);
            if (pendingCrossingModeNotify)
            {
                out.hasCrossingModeChange = true;
                out.crossingActive = pendingCrossingActiveVal;
                out.cursorLockedOnPeer = pendingCursorLockedVal;
                pendingCrossingModeNotify = false;
            }
            if (pendingPooledClockRateNotify)
            {
                out.hasPooledClockRateChange = true;
                out.pooledClockRateActive = pendingPooledClockRateVal;
                pendingPooledClockRateNotify = false;
            }

            bool wantKeepalive = forceKeepalive || pendingForceKeepalive;
            pendingForceKeepalive = false;

            if (sm.State() != KvmState::PooledRemoteFocus)
            {
                coalescer.Reset();
                outboundQueue.clear();
                return out;
            }
            int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
            auto const clk = CurrentClockSync();
            int64_t const nowUnifiedTsUs = LocalMonoToUnifiedUsLocked(nowQpcUs, clk);
            FlushCoalescerToOutboundLocked(MonotonicNowUs(), nowUnifiedTsUs);
            if (outboundQueue.empty() && !wantKeepalive)
            {
                return out;
            }

            bool const peerSymV2 = callbacks.getPeerSupportsSymmetricV2 && callbacks.getPeerSupportsSymmetricV2();
            uint16_t baseFlags = 0;
            if (outboundQueue.empty() && wantKeepalive) baseFlags |= kBatchFlagKeepalive;
            if (config.swapCmdCtrl && ShouldSwapModifiersWithPeerLocked()) baseFlags |= kBatchFlagSwapCmdCtrl;
            if (sm.IsEffectiveCrossingOpen()) baseFlags |= kBatchFlagCrossingArmedOnRemote;
            if (peerSymV2)
            {
                baseFlags |= kBatchFlagHasTimingTrailer;
                if (clk.IsSynchronized())
                {
                    baseFlags |= kBatchFlagSenderClockSynced;
                }
            }

            size_t offset = 0;
            do
            {
                size_t chunk = (std::min)(outboundQueue.size() - offset, static_cast<size_t>(kMaxBatchEvents));
                KvmInputBatch batch{};
                batch.sessionId = sm.ActiveSessionId();
                batch.batchFlags = baseFlags;
                bool chunkHasMouse = false;
                if (chunk > 0)
                {
                    batch.events.reserve(chunk);
                    for (size_t i = 0; i < chunk; ++i)
                    {
                        auto const& item = outboundQueue[offset + i];
                        batch.events.push_back(item.rec);
                        if (item.rec.eventKind != InputEventKind::KeyEvent)
                        {
                            chunkHasMouse = true;
                        }
                    }
                }
                if (peerSymV2)
                {
                    KvmInputBatchTimingTrailer tr{};
                    int64_t const baseTs = (chunk > 0) ? outboundQueue[offset].unifiedTsUs : nowUnifiedTsUs;
                    tr.baseUnifiedTsUs = baseTs;
                    if (pendingOutboundLeaseClaim && chunkHasMouse)
                    {
                        batch.batchFlags |= kBatchFlagMotionLeaseClaim;
                        tr.leaseStartUnifiedTsUs = pendingOutboundLeaseStartTsUs != 0
                            ? pendingOutboundLeaseStartTsUs
                            : baseTs;
                        pendingOutboundLeaseClaim = false;
                    }
                    else if (motionLease.IsHeldBy(localHostId, nowQpcUs))
                    {
                        tr.leaseStartUnifiedTsUs = motionLease.LeaseStartUnifiedTsUs();
                    }
                    tr.firstSourceSeq = (chunk > 0) ? outboundQueue[offset].sourceSeq : ++outboundInputSeq;
                    tr.relOffsetUs.reserve(chunk);
                    for (size_t i = 0; i < chunk; ++i)
                    {
                        int64_t const delta = outboundQueue[offset + i].unifiedTsUs - baseTs;
                        uint32_t const rel = (delta <= 0)
                            ? 0u
                            : static_cast<uint32_t>((std::min)(delta, static_cast<int64_t>(UINT32_MAX)));
                        tr.relOffsetUs.push_back(rel);
                    }
                    batch.timingTrailer = std::move(tr);
                }
                if (auto bytes = EncodeKvmInputBatch(batch))
                {
                    out.binaryBatches.push_back(std::move(*bytes));
                }
                offset += chunk;
            } while (offset < outboundQueue.size());

            outboundQueue.clear();
            lastSentBatchMs = MonotonicNowMs();
            return out;
        }

        void DispatchOutboundPayloadsUnlocked(OutboundNetworkBatch const& out)
        {
            for (auto const& [level, line] : out.logMessages)
            {
                MiDisplay::AppLogger::Shared().Log(level, MiDisplay::LogCategory::Input, line);
            }
            // 关键顺序：先于 0x2B(enter) 网络包注册独立 m_dragFileToken，防止对端竞态拉流时报无效令牌
            if (callbacks.onAuthorizeDragToken)
            {
                for (auto const& auth : out.dragTokenAuths)
                {
                    callbacks.onAuthorizeDragToken(auth.token, auth.dragId, auth.paths);
                }
            }
            if (callbacks.onRevokeDragToken)
            {
                for (auto const& dragId : out.dragTokenRevokes)
                {
                    callbacks.onRevokeDragToken(dragId);
                }
            }
            if (out.clearRemoteDragSession && callbacks.onClearRemoteDragSession)
            {
                callbacks.onClearRemoteDragSession();
            }
            for (auto const& sc : out.safeCancels)
            {
                dragMonitor.ExecuteSafeSourceCancelAsync(
                    sc.captureHwndValue,
                    sc.parkedX,
                    sc.parkedY,
                    sc.injectSyntheticLeftUp);
            }
            if (callbacks.sendControlJson)
            {
                for (auto const& [msgType, json] : out.jsonMessages)
                {
                    callbacks.sendControlJson(msgType, json);
                }
            }
            if (callbacks.onCommitReverseInboundDrag)
            {
                for (auto const& commit : out.reverseInboundCommits)
                {
                    callbacks.onCommitReverseInboundDrag(commit.drag, commit.dropX, commit.dropY);
                }
            }
            if (out.hasCrossingModeChange && callbacks.onCrossingModeChanged)
            {
                callbacks.onCrossingModeChanged(out.crossingActive, out.cursorLockedOnPeer);
            }
            if (out.hasPooledClockRateChange && callbacks.onPooledModeForClockSync)
            {
                callbacks.onPooledModeForClockSync(out.pooledClockRateActive);
            }
            if (callbacks.sendControlBinary)
            {
                for (auto const& bytes : out.binaryBatches)
                {
                    uint64_t const t0 = MonotonicNowUs();
                    callbacks.sendControlBinary(
                        PeerProtocol::PeerMessageType::KvmInputBatch,
                        bytes.data(),
                        bytes.size());
                    uint64_t const t1 = MonotonicNowUs();
                    double const sendMs = (t1 >= t0) ? (static_cast<double>(t1 - t0) / 1000.0) : 0.0;
                    bool const slowSend = (sendMs >= AdaptivePollingRateController::kSendBlockThresholdMs);
                    if (slowSend || atomicHasSlowSendStreak.load(std::memory_order_acquire))
                    {
                        std::string downLog;
                        {
                            std::lock_guard<std::mutex> lk(stateMutex);
                            bool const downgraded = pollingController.RecordSendDurationMs(sendMs, static_cast<int64_t>(MonotonicNowMs()));
                            atomicHasSlowSendStreak.store(slowSend && !downgraded, std::memory_order_release);
                            if (downgraded)
                            {
                                uint64_t const newWinUs = pollingController.ActiveWindowUs();
                                coalescer.SetWindowUs(newWinUs);
                                atomicCoalesceWindowUs.store(newWinUs, std::memory_order_release);
                                SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                                downLog = "[KVM-TEL] polling_tier=" + std::string(pollingController.ActiveTierLabel())
                                    + " reason=" + pollingController.LastTransitionReason()
                                    + " sendMs=" + std::to_string(sendMs);
                            }
                        }
                        if (!downLog.empty())
                        {
                            MiDisplay::AppLogger::Shared().Warn(downLog, MiDisplay::LogCategory::Input);
                        }
                    }
                }
            }
        }

        void QueueShieldClipLockLocked(POINT anchorPt) noexcept
        {
            bool const wantLocalClip = !ShouldUseServiceHookRelayLocked();
            cursorShieldVisible = (cursorShieldHwnd != nullptr);
            shieldClipAction.pending = true;
            shieldClipAction.desiredShieldVisible = true;
            shieldClipAction.desiredShieldPt = anchorPt;
            shieldClipAction.desiredLocalClipActive = wantLocalClip;
            shieldClipAction.desiredLocalClipRect = RECT{ anchorPt.x, anchorPt.y, anchorPt.x + 1, anchorPt.y + 1 };
            shieldClipAction.clearLocalClip = false;
            uint64_t const gen = atomicLocalClipGen.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
            shieldClipAction.generation = gen;
            atomicLocalClipDesired.store(wantLocalClip, std::memory_order_release);
            g_cursorClippedByKvm.store(true, std::memory_order_release);
            if (!shieldClipMsgPosted && workerHwnd != nullptr)
            {
                if (PostMessageW(workerHwnd, kMsgSyncCursorShield, 0, 0) != FALSE)
                {
                    shieldClipMsgPosted = true;
                }
            }
        }

        void QueueReverseParkLocalClipLocked(POINT anchorPt) noexcept
        {
            bool const wantLocalClip = !ShouldUseServiceHookRelayLocked();
            shieldClipAction.pending = true;
            shieldClipAction.desiredShieldVisible = false;
            shieldClipAction.desiredShieldPt = anchorPt;
            shieldClipAction.desiredLocalClipActive = wantLocalClip;
            shieldClipAction.desiredLocalClipRect = RECT{ anchorPt.x, anchorPt.y, anchorPt.x + 1, anchorPt.y + 1 };
            shieldClipAction.clearLocalClip = false;
            uint64_t const gen = atomicLocalClipGen.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
            shieldClipAction.generation = gen;
            atomicLocalClipDesired.store(wantLocalClip, std::memory_order_release);
            g_cursorClippedByKvm.store(true, std::memory_order_release);
            if (!shieldClipMsgPosted && workerHwnd != nullptr)
            {
                if (PostMessageW(workerHwnd, kMsgSyncCursorShield, 0, 0) != FALSE)
                {
                    shieldClipMsgPosted = true;
                }
            }
        }

        void QueueShieldClipUnlockLocked(bool allowClearLocalClip) noexcept
        {
            cursorShieldVisible = false;
            shieldClipAction.pending = true;
            shieldClipAction.desiredShieldVisible = false;
            shieldClipAction.desiredLocalClipActive = false;
            shieldClipAction.clearLocalClip = allowClearLocalClip;
            uint64_t const gen = atomicLocalClipGen.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
            shieldClipAction.generation = gen;
            if (allowClearLocalClip)
            {
                atomicLocalClipDesired.store(false, std::memory_order_release);
                g_cursorClippedByKvm.store(false, std::memory_order_release);
            }
            if (!shieldClipMsgPosted && workerHwnd != nullptr)
            {
                if (PostMessageW(workerHwnd, kMsgSyncCursorShield, 0, 0) != FALSE)
                {
                    shieldClipMsgPosted = true;
                }
            }
        }

        // 仅在 workerThread 且【严禁持有 stateMutex】时调用：
        // 1) 加锁/隐形（Hide-Before-Clip）：先显示 16x16 停泊盾窗，再持独立叶子锁 localClipDesktopMutex 复核原子代次执行本地 ClipCursor(&clipRect)；
        // 2) 解锁：先持 localClipDesktopMutex 解除本地 ClipCursor(nullptr)，再隐藏停泊盾窗。
        void SyncCursorShieldAndClipOnWorkerThreadUnlocked() noexcept
        {
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                PendingShieldClipAction action{};
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (!shieldClipAction.pending)
                    {
                        return;
                    }
                    action = shieldClipAction;
                    shieldClipAction.pending = false;
                }

                if (action.desiredShieldVisible)
                {
                    // Hide-Before-Clip：先在锁外置顶显示 16x16 隐形停泊盾窗，避免 ClipCursor 先落位而光标未隐藏导致闪鼠
                    if (cursorShieldHwnd != nullptr)
                    {
                        ::SetWindowPos(
                            cursorShieldHwnd,
                            HWND_TOPMOST,
                            action.desiredShieldPt.x - 8,
                            action.desiredShieldPt.y - 8,
                            16,
                            16,
                            SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    }
                    bool stillCurrent = false;
                    bool hasNewPending = false;
                    bool stillLocked = false;
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        stillLocked = localCursorLocked;
                        hasNewPending = shieldClipAction.pending;
                        stillCurrent = (shieldClipAction.generation == action.generation)
                            && !hasNewPending
                            && stillLocked;
                    }
                    if (stillCurrent)
                    {
                        if (action.desiredLocalClipActive)
                        {
                            RECT clipRect = action.desiredLocalClipRect;
                            std::lock_guard<std::mutex> clipLk(localClipDesktopMutex);
                            if (atomicLocalClipDesired.load(std::memory_order_acquire)
                                && atomicLocalClipGen.load(std::memory_order_acquire) == action.generation)
                            {
                                ::ClipCursor(&clipRect);
                            }
                        }
                        return;
                    }
                    if (!hasNewPending)
                    {
                        // SetWindowPos 期间另一线程已解锁（localCursorLocked 变 false）：跳过过期 ClipCursor 并收回盾窗
                        if (!stillLocked && cursorShieldHwnd != nullptr)
                        {
                            ::ShowWindow(cursorShieldHwnd, SW_HIDE);
                        }
                        return;
                    }
                    // 有更新的待决动作：继续下一轮立即同步最新快照
                }
                else if (action.desiredLocalClipActive)
                {
                    // 反向源端拖拽纯本地停泊（非服务中继模式）：隐藏盾窗并持 localClipDesktopMutex 复核代次夹持
                    if (cursorShieldHwnd != nullptr)
                    {
                        ::ShowWindow(cursorShieldHwnd, SW_HIDE);
                    }
                    RECT clipRect = action.desiredLocalClipRect;
                    std::lock_guard<std::mutex> clipLk(localClipDesktopMutex);
                    if (atomicLocalClipDesired.load(std::memory_order_acquire)
                        && atomicLocalClipGen.load(std::memory_order_acquire) == action.generation)
                    {
                        ::ClipCursor(&clipRect);
                    }
                    return;
                }
                else
                {
                    // 解锁顺序：先持 localClipDesktopMutex 解除本地 ClipCursor(nullptr)，再隐藏 16x16 停泊盾窗
                    if (action.clearLocalClip)
                    {
                        std::lock_guard<std::mutex> clipLk(localClipDesktopMutex);
                        if (!atomicLocalClipDesired.load(std::memory_order_acquire))
                        {
                            ::ClipCursor(nullptr);
                        }
                    }
                    if (cursorShieldHwnd != nullptr)
                    {
                        ::ShowWindow(cursorShieldHwnd, SW_HIDE);
                    }
                    return;
                }
            }
        }

        // 仅在 workerThread（持 stateMutex）调用：登记收尾解除 ClipCursor 与隐藏 16x16 停泊盾窗动作（锁外同步执行），
        // 若系统输入服务在线则同步策略以清除服务侧 kPolicyFlagSwallowLocalMouseForPeerLease，并在超时自愈时打限频告警日志。
        void CompleteDeferredCursorUnlockOnWorkerThread(bool timedOut, uint64_t nowMs)
        {
            bool const allowClearClip = !localCursorLocked && !reverseSourceCursorParked;
            QueueShieldClipUnlockLocked(allowClearClip);
            if (atomicServiceConnected.load(std::memory_order_acquire))
            {
                PostSyncServicePolicy();
            }
            if (timedOut)
            {
                if (lastReturnWarpTimeoutLogMs == 0ULL
                    || (nowMs >= lastReturnWarpTimeoutLogMs && (nowMs - lastReturnWarpTimeoutLogMs) >= 1000ULL))
                {
                    lastReturnWarpTimeoutLogMs = nowMs;
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Warn,
                        "[KVM-RETURN-FENCE] return warp fence timed out (>="
                        + std::to_string(kDefaultReturnWarpFenceTimeoutMs)
                        + "ms), auto-healed cursor unlock, shield hide, and service policy sync");
                }
            }
        }

        // 崩溃安全 16x16 隐形停泊盾窗 CursorParkingShieldHwnd（SYMMETRIC_KVM_SPEC §3.3.1）：
        // 进入 PooledRemoteFocus 时保存 preParkCursorPt，将 16x16 分层盾窗(Alpha=1, 无 WS_EX_TRANSPARENT, WM_SETCURSOR->nullptr)
        // 移至当前显示器安全停泊点并用 0x4D494453ULL 标记 SendInput 停泊 + 1x1 ClipCursor（锁外 Hide-Before-Clip 同步执行）；
        // 退出时按返屏围栏协调解锁、隐藏盾窗并按需恢复坐标。
        // 线程与锁契约：仅在 workerThread 上调用，且调用方必须已持有 stateMutex；调用方须在释放 stateMutex 后立即调用 SyncCursorShieldAndClipOnWorkerThreadUnlocked()。
        void ApplyCursorLockOnWorkerThread(
            bool lock,
            bool parkAtSafeCorner = false,
            bool restorePrePark = false,
            POINT const* initialHookPt = nullptr,
            std::optional<PeerProtocol::PeerDisplayDescriptor> const& sourceDisplayRect = std::nullopt,
            std::optional<PeerLayout::AdjacencyEdge> const& exitEdge = std::nullopt,
            std::optional<bool> isInternalSeam = std::nullopt)
        {
            (void)parkAtSafeCorner;
            if (lock)
            {
                returnWarpFence.Reset();
                returnWarpGate.Reset();
                hasLastRelayedCursor = false;
                if (localCursorLocked)
                {
                    QueueShieldClipLockLocked(lockAnchorPt);
                    EnqueueCapturePolicyToServiceLocked();
                    return;
                }

                POINT cur{};
                bool const hasCur = (GetCursorPos(&cur) != FALSE);
                if (hasCur)
                {
                    preParkCursorPt = cur;
                    hasPreParkCursorPt = true;
                }

                POINT const parkBasisPt = (initialHookPt != nullptr) ? *initialHookPt : cur;
                // 隐患 5A 闭合：在 src=input_service 下，CrossingArmed 放行了跨出帧及后续队列帧，
                // GetCursorPos(&cur) 已超前反映未来帧坐标；故服务中继模式下优先以当前中继事件坐标 *initialHookPt
                // 作为滤波基线，本地 WH_MOUSE_LL 模式保持真实静止内核光标 cur。
                bool const useServiceInitialPt = atomicServiceHookRelayActive.load(std::memory_order_acquire)
                    && (initialHookPt != nullptr);
                bool const hasFilterInitPt = useServiceInitialPt || hasCur || (initialHookPt != nullptr);
                POINT const filterInitPt = useServiceInitialPt
                    ? *initialHookPt
                    : (hasCur ? cur : parkBasisPt);
                std::optional<PeerProtocol::PeerDisplayDescriptor> const& effectiveSourceDisplay =
                    sourceDisplayRect.has_value() ? sourceDisplayRect : pendingParkSourceDisplay;
                std::optional<PeerLayout::AdjacencyEdge> const effectiveExitEdge =
                    exitEdge.has_value() ? exitEdge : pendingParkExitEdge;
                bool const effectiveIsInternalSeam =
                    isInternalSeam.has_value() ? *isInternalSeam : pendingParkIsInternalLocalSeam;
                POINT const parkPt = ComputeSafeParkCornerForPoint(parkBasisPt, effectiveSourceDisplay);
                lockAnchorPt = parkPt;
                localCursorLocked = true;
                if (effectiveSourceDisplay.has_value() && effectiveExitEdge.has_value())
                {
                    bool const isVert = (*effectiveExitEdge == PeerLayout::AdjacencyEdge::Left
                        || *effectiveExitEdge == PeerLayout::AdjacencyEdge::Right);
                    int32_t exitBoundary = 0;
                    switch (*effectiveExitEdge)
                    {
                    case PeerLayout::AdjacencyEdge::Left:
                        exitBoundary = static_cast<int32_t>(std::llround(effectiveSourceDisplay->boundsX));
                        break;
                    case PeerLayout::AdjacencyEdge::Right:
                        exitBoundary = static_cast<int32_t>(std::llround(effectiveSourceDisplay->boundsX + effectiveSourceDisplay->boundsW));
                        break;
                    case PeerLayout::AdjacencyEdge::Top:
                        exitBoundary = static_cast<int32_t>(std::llround(effectiveSourceDisplay->boundsY));
                        break;
                    case PeerLayout::AdjacencyEdge::Bottom:
                        exitBoundary = static_cast<int32_t>(std::llround(effectiveSourceDisplay->boundsY + effectiveSourceDisplay->boundsH));
                        break;
                    }
                    parkSnapFilter.Arm(
                        hasFilterInitPt,
                        static_cast<int32_t>(filterInitPt.x),
                        static_cast<int32_t>(filterInitPt.y),
                        /*seamCtx=*/true,
                        isVert,
                        effectiveIsInternalSeam,
                        exitBoundary);
                }
                else
                {
                    parkSnapFilter.Arm(
                        hasFilterInitPt,
                        static_cast<int32_t>(filterInitPt.x),
                        static_cast<int32_t>(filterInitPt.y));
                }
                activeParkWarpEpoch = parkWarpGate.BeginNewPark();
                if (crossOutRecorder.HasUnflushedSamples())
                {
                    char const* const prevSrcLabel = atomicServiceHookRelayActive.load(std::memory_order_acquire)
                        ? "input_service"
                        : "hook";
                    std::string prevSummary = crossOutRecorder.FormatAndMarkFlushed(prevSrcLabel);
                    if (!prevSummary.empty())
                    {
                        QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(prevSummary));
                    }
                }
                crossOutRecorder.Arm(sm.ActiveSessionId(), MonotonicNowMs());
                lastParkFilteredLogMs = 0;
                atomicParkAnchorX.store(static_cast<int32_t>(parkPt.x), std::memory_order_relaxed);
                atomicParkAnchorY.store(static_cast<int32_t>(parkPt.y), std::memory_order_relaxed);
                localParkWarpLandedPending.store(false, std::memory_order_relaxed);
                awaitingLocalParkWarpHook.store(true, std::memory_order_relaxed);

                QueueShieldClipLockLocked(parkPt);

                // 第一步（策略先行）：将 UpdateCapturePolicy(CrossedToPeer, clip={parkPt}) 立即推入服务写队列，
                // 严格早于 parkWarp 唤醒 injectThread 与后续阻塞 TCP/UI 回调。
                EnqueueCapturePolicyToServiceLocked();

                // 第二步（再排 parkWarp）：通过带 0x4D494453ULL 标记的 SendInput 绝对定位停泊（彻底零 SetCursorPos）
                PendingInjectOp parkWarp{};
                parkWarp.kind = PendingInjectKind::WarpAbsolute;
                parkWarp.sessionId = 0;
                parkWarp.x = static_cast<int32_t>(parkPt.x);
                parkWarp.y = static_cast<int32_t>(parkPt.y);
                parkWarp.enqueueUs = MonotonicNowUs();
                parkWarp.parkWarpEpoch = activeParkWarpEpoch;
                EnqueueRemoteInject(parkWarp);
            }
            else
            {
                localCursorLocked = false;
                pendingParkSourceDisplay.reset();
                pendingParkExitEdge.reset();
                pendingParkIsInternalLocalSeam = false;
                parkSnapFilter.Reset();
                parkWarpGate.Reset();
                activeParkWarpEpoch = 0ULL;
                hasLastRelayedCursor = false;
                awaitingLocalParkWarpHook.store(false, std::memory_order_relaxed);
                localParkWarpLandedPending.store(false, std::memory_order_relaxed);
                DisarmCoalesceTimerOnWorkerThread();
                uint64_t const nowMs = MonotonicNowMs();
                bool fenceTimedOut = false;
                if (!returnWarpFence.ShouldBlockHardwareMove(nowMs, &fenceTimedOut))
                {
                    CompleteDeferredCursorUnlockOnWorkerThread(fenceTimedOut, nowMs);
                }
                if (restorePrePark && hasPreParkCursorPt)
                {
                    POINT const restorePt = preParkCursorPt;
                    hasPreParkCursorPt = false;
                    PendingInjectOp restoreWarp{};
                    restoreWarp.kind = PendingInjectKind::WarpAbsolute;
                    restoreWarp.sessionId = 0;
                    restoreWarp.x = static_cast<int32_t>(restorePt.x);
                    restoreWarp.y = static_cast<int32_t>(restorePt.y);
                    restoreWarp.enqueueUs = MonotonicNowUs();
                    EnqueueRemoteInject(restoreWarp);
                }
                else
                {
                    hasPreParkCursorPt = false;
                }
                PostSyncServicePolicy();
            }
        }

        void ReconcilePhysicalHeldInputsLocked(uint64_t nowMs, bool /*deferNetworkSend*/)
        {
            KvmState curState = sm.State();
            bool checkedUipi = false;
            bool uipiOrLocked = false;

            auto isUipiOrLockedFallback = [&]() noexcept -> bool {
                if (!checkedUipi)
                {
                    checkedUipi = true;
                    uipiOrLocked = CheckUipiOrLockedFallbackLocked(nowMs);
                }
                return uipiOrLocked;
            };

            auto canReconcileVk = [&](uint16_t vk) noexcept -> bool {
                if (vk >= 256) return true;
                if (vkPassedToLocalOs[vk]) return true;
                if (!vkConsumedDownInRemote[vk]) return true;
                // 该键在 CrossedToPeer 期间按下并被 WH_KEYBOARD_LL 返回 1 消费（未进 win32k gafAsyncKeyState），
                // 严禁用 GetAsyncKeyState(vk) == 0 盲清；仅在前台切至 UIPI 高权不可访问窗口或检测到锁屏时兜底清理。
                return isUipiOrLockedFallback();
            };

            auto reconcileVk = [&](bool& field, uint16_t vk) noexcept {
                if (!field) return;
                if (!canReconcileVk(vk)) return;
                if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) == 0)
                {
                    field = false;
                    if (vk < 256)
                    {
                        vkPassedToLocalOs[vk] = false;
                        vkSuppressedAsTrigger[vk] = false;
                        vkConsumedDownInRemote[vk] = false;
                    }
                }
            };

            reconcileVk(heldMods.leftCtrl, VK_LCONTROL);
            reconcileVk(heldMods.rightCtrl, VK_RCONTROL);
            reconcileVk(heldMods.leftAlt, VK_LMENU);
            reconcileVk(heldMods.rightAlt, VK_RMENU);
            reconcileVk(heldMods.leftShift, VK_LSHIFT);
            reconcileVk(heldMods.rightShift, VK_RSHIFT);
            reconcileVk(heldMods.leftWin, VK_LWIN);
            reconcileVk(heldMods.rightWin, VK_RWIN);

            if (toggleKeyHeld && config.toggleVk > 0 && config.toggleVk < 256)
            {
                if (canReconcileVk(config.toggleVk)
                    && (GetAsyncKeyState(static_cast<int>(config.toggleVk)) & 0x8000) == 0)
                {
                    toggleKeyHeld = false;
                    vkSwallowedToggleUp[config.toggleVk] = false;
                }
            }

            // 源端左键已放行给本地 OS 时，若因 UAC/焦点变化漏掉 WM_LBUTTONUP，按逻辑主键物理状态兜底清零拖拽跟踪
            if (mouseLeftPassedToLocalOs
                && curState != KvmState::CrossedToPeer
                && nowMs >= dragStartMs
                && (nowMs - dragStartMs) >= 100
                && !IsPrimaryLogicalMouseButtonDown())
            {
                ResetLocalDragTrackingLocked();
            }
            if (physicalLeftDownInRemote
                && curState != KvmState::CrossedToPeer
                && !reverseInboundCoordinator.HasPendingOrActive())
            {
                int64_t const nowSignedMs = static_cast<int64_t>(nowMs);
                bool const withinReturnGrace =
                    (curState == KvmState::PooledLocalFocus)
                    && (lastInboundFocusReturnMs > 0)
                    && (nowSignedMs >= lastInboundFocusReturnMs)
                    && ((nowSignedMs - lastInboundFocusReturnMs) <= 500);
                if (!withinReturnGrace && !IsPrimaryLogicalMouseButtonDown())
                {
                    physicalLeftDownInRemote = false;
                }
            }
        }

        uint32_t EffectiveLocalModMaskLocked(KvmState curState) const noexcept
        {
            uint32_t mask = heldMods.ActiveModMask();
            if (curState != KvmState::CrossedToPeer)
            {
                if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mask |= kTriggerModCtrl;
                if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) mask |= kTriggerModAlt;
                if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) mask |= kTriggerModShift;
                if (((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) || ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0))
                {
                    mask |= kTriggerModWin;
                }
            }
            return mask;
        }

        static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
        {
            auto* self = s_threadSelf;
            if (code == HC_ACTION && self && lParam != 0)
            {
                auto const& kb = *reinterpret_cast<KBDLLHOOKSTRUCT const*>(lParam);
                // CRITICAL: 绝不重拦截本进程通过 SendInput 注入的事件（0x4D494453ULL 零锁放行，防回环死锁）
                if (static_cast<uint64_t>(kb.dwExtraInfo) == kSelfInjectedExtraInfo)
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
                if (isDown || isUp)
                {
                    if ((kb.flags & LLKHF_INJECTED) == 0)
                    {
                        self->NoteLocalPhysicalInputAtomic();
                    }
                    bool consume = false;
                    bool stateChanged = false;
                    KvmState nextState = KvmState::Locked;
                    std::vector<PendingInjectOp> mergeInjectOps;
                    bool shouldArmMergeTimer = false;
                    struct RemoteBrightnessDispatch
                    {
                        bool fire{ false };
                        int direction{ 0 };
                        bool isRepeat{ false };
                        bool released{ false };
                    };
                    RemoteBrightnessDispatch remoteBrightnessEv{};
                    std::function<void(int, bool, bool)> remoteBrightnessCb;
                    struct RemoteVolumeDispatch
                    {
                        bool fire{ false };
                        uint32_t vk{ 0u };
                        bool isRepeat{ false };
                        bool isRemoteFocus{ true };
                    };
                    RemoteVolumeDispatch remoteVolumeEv{};
                    std::function<void(uint32_t, bool, bool)> remoteVolumeCb;
                    bool hideGlowAfterLock = false;
                    uint64_t nowMs = MonotonicNowMs();
                    bool extended = (kb.flags & LLKHF_EXTENDED) != 0;
                    UINT vk = kb.vkCode;

                    {
                        std::lock_guard lock(self->stateMutex);
                        KvmState initialState = self->sm.State();
                        int64_t const eventMonoUs = ComputeHookEventMonoUs(kb.time, self->lastLocalKeyHookUs);

                        // 1. 更新物理修饰键状态（CrossedToPeer / PooledRemoteFocus 期间低级钩子先于消费可见所有真实物理修饰键）
                        switch (vk)
                        {
                        case VK_LCONTROL: self->heldMods.leftCtrl = isDown; break;
                        case VK_RCONTROL: self->heldMods.rightCtrl = isDown; break;
                        case VK_LMENU:    self->heldMods.leftAlt = isDown; break;
                        case VK_RMENU:    self->heldMods.rightAlt = isDown; break;
                        case VK_LSHIFT:   self->heldMods.leftShift = isDown; break;
                        case VK_RSHIFT:   self->heldMods.rightShift = isDown; break;
                        case VK_LWIN:     self->heldMods.leftWin = isDown; break;
                        case VK_RWIN:     self->heldMods.rightWin = isDown; break;
                        default:
                            break;
                        }

                        // 2a. 校准模式单按 ESC 前置拦截（优先于跨屏转发与 3×Esc）
                        bool isEscRepeat = (vk == VK_ESCAPE && isDown && self->escKeyHeld);
                        if (vk == VK_ESCAPE)
                        {
                            self->escKeyHeld = isDown;
                        }
                        bool const calActiveNow = self->calibrationActiveFlag
                            || self->atomicCalibrationActive.load(std::memory_order_acquire);
                        CalibrationEscDecision const calEscDecision = self->calibrationEscInterceptor.HandleKey(
                            static_cast<uint32_t>(vk),
                            isDown,
                            isUp,
                            isEscRepeat,
                            calActiveNow,
                            static_cast<int64_t>(nowMs));
                        self->atomicCalibrationEscPendingUp.store(
                            self->calibrationEscInterceptor.pendingUp,
                            std::memory_order_release);
                        if (calEscDecision != CalibrationEscDecision::PassThrough)
                        {
                            if (calEscDecision == CalibrationEscDecision::SwallowAndExitCalibration)
                            {
                                self->localSeamDrag = {};
                                self->QueueCalibrationEscExit();
                            }
                            else if (calEscDecision == CalibrationEscDecision::SwallowAndRefreshHooks)
                            {
                                HWND target = self->postTargetHwnd.load(std::memory_order_acquire);
                                if (target)
                                {
                                    PostMessageW(target, kMsgRefreshHooks, 0, 0);
                                }
                            }
                            return 1;
                        }

                        // 2b. 非校准态：任意一端 3× Esc (800ms) 紧急释放退出合体态并广播显式通知
                        bool handledByShortcut = false;
                        if (isDown && vk == VK_ESCAPE)
                        {
                            if (self->escDetector.RecordEscPress(nowMs, isEscRepeat))
                            {
                                if (self->HandleLocalEmergencyEscLocked(/*deferNetworkSend=*/true))
                                {
                                    handledByShortcut = true;
                                    consume = true;
                                }
                            }
                        }

                        // 2c. 方案 A 单一快捷键：Pooled 下切换 PooledOpen <-> PooledCursorLocked；Locked 下恢复入池
                        if (!handledByShortcut && !calActiveNow)
                        {
                            if (isUp && vk < 256 && self->vkSwallowedToggleUp[vk])
                            {
                                self->vkSwallowedToggleUp[vk] = false;
                                if (vk == self->config.toggleVk)
                                {
                                    self->toggleKeyHeld = false;
                                }
                                self->vkForwardedToRemote[vk] = false;
                                self->vkForwardedHid[vk] = 0;
                                self->vkConsumedDownInRemote[vk] = false;
                                self->vkPassedToLocalOs[vk] = false;
                                self->vkSuppressedAsTrigger[vk] = false;
                                handledByShortcut = true;
                                consume = true;
                            }
                            else if (isUp && vk == self->config.toggleVk)
                            {
                                self->toggleKeyHeld = false;
                            }
                            else if (isDown && self->config.enabled && vk > 0 && vk < 256
                                && vk == self->config.toggleVk)
                            {
                                uint32_t const activeMods = self->EffectiveLocalModMaskLocked(self->sm.State());
                                if (self->config.MatchesToggleHotkey(activeMods, static_cast<uint16_t>(vk)))
                                {
                                    bool const isRepeat = self->toggleKeyHeld;
                                    self->toggleKeyHeld = true;
                                    self->vkSwallowedToggleUp[vk] = true;
                                    handledByShortcut = true;
                                    consume = true;

                                    if (!isRepeat)
                                    {
                                        KvmState const prev = self->sm.State();
                                        if (self->sm.IsPooled())
                                        {
                                            auto fx = self->sm.ToggleCursorLock(self->CanonicalNowMsLocked());
                                            self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                            self->OnSessionTransitionLocked(prev, self->sm.State());
                                            if (!self->sm.IsEffectiveCrossingOpen())
                                            {
                                                self->controllerLastGlowVisible = false;
                                                self->controllerLastGlowQuantAlpha = 0;
                                                self->controllerLastGlowSeamId.clear();
                                                self->controllerPrevGlowSeamId.clear();
                                                hideGlowAfterLock = true;
                                            }
                                        }
                                        else
                                        {
                                            auto fx = self->sm.ToggleCrossingMode(self->CanonicalNowMsLocked());
                                            self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                            self->OnSessionTransitionLocked(prev, self->sm.State());
                                            if (self->sm.State() == KvmState::PooledRemoteFocus)
                                            {
                                                self->ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
                                            }
                                            else if (self->sm.State() != KvmState::PooledLocalFocus)
                                            {
                                                self->controllerLastGlowVisible = false;
                                                self->controllerLastGlowQuantAlpha = 0;
                                                self->controllerLastGlowSeamId.clear();
                                                self->controllerPrevGlowSeamId.clear();
                                                hideGlowAfterLock = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        if (!handledByShortcut)
                        {
                            // 3. 根据当前状态决定本地放行、双盘定序合并或远端转发
                            if (self->sm.State() == KvmState::PooledRemoteFocus)
                            {
                                consume = true;

                                // 3a. 凡是跨屏前已下发给本地 Windows 的 KEYDOWN，其配对 KEYUP 必须无条件放行给本地 OS
                                if (isUp && vk < 256)
                                {
                                    if (self->vkPassedToLocalOs[vk])
                                    {
                                        self->vkPassedToLocalOs[vk] = false;
                                        consume = false;
                                    }
                                    self->vkConsumedDownInRemote[vk] = false;
                                }
                                else if (isDown && vk < 256)
                                {
                                    if (!self->vkPassedToLocalOs[vk])
                                    {
                                        self->vkConsumedDownInRemote[vk] = true;
                                    }
                                }

                                // 3b. 触发键抑制：严禁将触发组合残留键的 KEYUP/repeat 转发给对端
                                if (vk < 256 && self->vkSuppressedAsTrigger[vk])
                                {
                                    if (isUp)
                                    {
                                        self->vkSuppressedAsTrigger[vk] = false;
                                    }
                                }
                                else if (isUp && vk < 256 && self->vkSwallowedBrightnessDir[vk] != 0)
                                {
                                    int const dir = static_cast<int>(self->vkSwallowedBrightnessDir[vk]);
                                    self->vkSwallowedBrightnessDir[vk] = 0;
                                    self->vkForwardedToRemote[vk] = false;
                                    self->vkForwardedHid[vk] = 0;
                                    consume = true;
                                    remoteBrightnessEv = { true, dir, false, true };
                                    remoteBrightnessCb = self->callbacks.onRemoteBrightnessKey;
                                }
                                else if (isDown && MatchRemoteBrightnessHotkey(
                                             self->brightnessHotkeyMatcher,
                                             static_cast<uint32_t>(vk),
                                             self->EffectiveLocalModMaskLocked(self->sm.State())) != 0)
                                {
                                    int const dir = MatchRemoteBrightnessHotkey(
                                        self->brightnessHotkeyMatcher,
                                        static_cast<uint32_t>(vk),
                                        self->EffectiveLocalModMaskLocked(self->sm.State()));
                                    bool const isRepeat = (vk < 256)
                                        && (self->vkSwallowedBrightnessDir[vk] == static_cast<int8_t>(dir));
                                    if (vk < 256)
                                    {
                                        self->vkSwallowedBrightnessDir[vk] = static_cast<int8_t>(dir);
                                        self->vkForwardedToRemote[vk] = false;
                                        self->vkForwardedHid[vk] = 0;
                                    }
                                    consume = true;
                                    remoteBrightnessEv = { true, dir, isRepeat, false };
                                    remoteBrightnessCb = self->callbacks.onRemoteBrightnessKey;
                                }
                                else if (auto const volDec = self->remoteVolumeTracker.DecideInRemoteFocus(
                                             static_cast<uint32_t>(vk),
                                             isDown,
                                             self->EffectiveLocalModMaskLocked(self->sm.State()),
                                             self->atomicCaptureVolumeKeys.load(std::memory_order_acquire));
                                         volDec.consume)
                                {
                                    consume = true;
                                    if (vk < 256)
                                    {
                                        self->vkForwardedToRemote[vk] = false;
                                        self->vkForwardedHid[vk] = 0;
                                    }
                                    if (volDec.action.has_value())
                                    {
                                        remoteVolumeEv = {
                                            true,
                                            RemoteVolumeKeyTracker::VolumeKeyToVk(volDec.action->key),
                                            volDec.action->repeat,
                                            true
                                        };
                                        remoteVolumeCb = self->callbacks.onRemoteVolumeKey;
                                    }
                                }
                                else if (auto hid = Win32ToHid(static_cast<uint16_t>(kb.scanCode), extended, static_cast<uint16_t>(vk)))
                                {
                                    auto const clk = self->CurrentClockSync();
                                    int64_t const unifiedTsUs = self->LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                    if (isDown)
                                    {
                                        bool isRepeat = (vk < 256) ? self->vkForwardedToRemote[vk] : false;
                                        if (vk < 256)
                                        {
                                            self->vkForwardedToRemote[vk] = true;
                                            self->vkForwardedHid[vk] = *hid;
                                        }
                                        self->FlushCoalescerToOutboundLocked(MonotonicNowUs(), unifiedTsUs);
                                        self->PushOutboundInputLocked(KvmInputRecord::MakeKeyEvent(*hid, true, isRepeat), unifiedTsUs);
                                        self->ScheduleAsyncFlushLocked(false);
                                    }
                                    else
                                    {
                                        bool shouldForwardUp = (vk >= 256) || self->vkForwardedToRemote[vk];
                                        if (vk < 256)
                                        {
                                            self->vkForwardedToRemote[vk] = false;
                                            self->vkForwardedHid[vk] = 0;
                                        }
                                        if (shouldForwardUp)
                                        {
                                            self->FlushCoalescerToOutboundLocked(MonotonicNowUs(), unifiedTsUs);
                                            self->PushOutboundInputLocked(KvmInputRecord::MakeKeyEvent(*hid, false, false), unifiedTsUs);
                                            self->ScheduleAsyncFlushLocked(false);
                                        }
                                    }
                                }
                            }
                            else if (self->sm.State() == KvmState::PooledLocalFocus && !calActiveNow)
                            {
                                // 3c. PooledLocalFocus 双盘协同（§4.2）：单盘 0ms 直通，500ms 双盘共现走 UnifiedKeyMergeQueue 微滑窗定序
                                consume = false;
                                bool orphanConsumed = false;
                                if (vk < 256 && isUp && self->vkSwallowedBrightnessDir[vk] != 0)
                                {
                                    int const dir = static_cast<int>(self->vkSwallowedBrightnessDir[vk]);
                                    self->vkSwallowedBrightnessDir[vk] = 0;
                                    self->vkConsumedDownInRemote[vk] = false;
                                    self->vkPassedToLocalOs[vk] = false;
                                    self->vkSuppressedAsTrigger[vk] = false;
                                    consume = true;
                                    orphanConsumed = true;
                                    remoteBrightnessEv = { true, dir, false, true };
                                    remoteBrightnessCb = self->callbacks.onRemoteBrightnessKey;
                                }
                                else if (isUp && self->remoteVolumeTracker.ConsumeOrphanKeyUp(static_cast<uint32_t>(vk), isDown))
                                {
                                    if (vk < 256)
                                    {
                                        self->vkConsumedDownInRemote[vk] = false;
                                        self->vkPassedToLocalOs[vk] = false;
                                        self->vkSuppressedAsTrigger[vk] = false;
                                    }
                                    consume = true;
                                    orphanConsumed = true;
                                }
                                else if (vk < 256 && isUp && self->vkConsumedDownInRemote[vk])
                                {
                                    self->vkConsumedDownInRemote[vk] = false;
                                    self->vkPassedToLocalOs[vk] = false;
                                    self->vkSuppressedAsTrigger[vk] = false;
                                    consume = true;
                                    orphanConsumed = true;
                                }
                                else if (vk < 256 && isDown && self->vkConsumedDownInRemote[vk] && self->IsTriggerRelatedVkLocked(vk))
                                {
                                    consume = true;
                                    orphanConsumed = true;
                                }

                                if (!orphanConsumed)
                                {
                                    if (auto hid = Win32ToHid(static_cast<uint16_t>(kb.scanCode), extended, static_cast<uint16_t>(vk)))
                                    {
                                        auto const clk = self->CurrentClockSync();
                                        int64_t const unifiedTsUs = self->LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                        bool const isPrio = self->IsLocalPriorityHostLocked();
                                        bool const fastPath = self->keyMergeQueue.ShouldFastPath(KeySource::Local, eventMonoUs)
                                            && !(isUp && !self->perSourceKeys.IsNativePassthroughDown(*hid)
                                                && self->perSourceKeys.IsHeld(KeySource::Local, *hid));
                                        if (fastPath || (isUp && self->perSourceKeys.IsNativePassthroughDown(*hid)))
                                        {
                                            // 单盘快径 A 或过渡期原生按下键的配对 Up：0ms 原生放行，仅同步追踪器与水位
                                            consume = false;
                                            if (vk < 256)
                                            {
                                                self->vkPassedToLocalOs[vk] = isDown;
                                                self->vkConsumedDownInRemote[vk] = false;
                                                if (isUp) self->vkSuppressedAsTrigger[vk] = false;
                                            }
                                            self->keyMergeQueue.RecordNativePassthroughArrival(
                                                KeySource::Local,
                                                unifiedTsUs,
                                                eventMonoUs,
                                                ++self->localKeySeq,
                                                isPrio,
                                                clk.EpsilonUs());
                                            (void)self->perSourceKeys.OnKey(
                                                KeySource::Local,
                                                *hid,
                                                isDown,
                                                /*isNativePassthrough=*/true);
                                        }
                                        else
                                        {
                                            // 双盘 500ms 共现微滑窗定序态：吞掉原始硬件键，推入 UnifiedKeyMergeQueue 排序后带 0x4D494453ULL 注入
                                            consume = true;
                                            if (vk < 256)
                                            {
                                                self->vkPassedToLocalOs[vk] = false;
                                                if (isUp) self->vkSuppressedAsTrigger[vk] = false;
                                            }
                                            bool const isRepeat = isDown && self->perSourceKeys.IsHeld(KeySource::Local, *hid);
                                            auto res = self->keyMergeQueue.Push(
                                                KeySource::Local,
                                                *hid,
                                                isDown,
                                                isRepeat,
                                                unifiedTsUs,
                                                eventMonoUs,
                                                ++self->localKeySeq,
                                                isPrio,
                                                clk.EpsilonUs(),
                                                clk.MinRttUs());
                                            uint32_t const sid = self->sm.ActiveSessionId();
                                            uint64_t const enqueueUs = MonotonicNowUs();
                                            for (auto const& readyEv : res.readyToEmit)
                                            {
                                                self->EmitMergedKeyEventLocked(readyEv, sid, enqueueUs, mergeInjectOps);
                                            }
                                            shouldArmMergeTimer = !self->keyMergeQueue.Empty();
                                        }
                                        self->SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                                    }
                                    else if (vk < 256)
                                    {
                                        self->vkPassedToLocalOs[vk] = isDown;
                                        if (isUp) self->vkSuppressedAsTrigger[vk] = false;
                                    }
                                }
                            }
                            else
                            {
                                consume = false;
                                if (vk < 256)
                                {
                                    if (isDown)
                                    {
                                        if (self->vkConsumedDownInRemote[vk] && self->IsTriggerRelatedVkLocked(vk))
                                        {
                                            consume = true;
                                        }
                                        else
                                        {
                                            self->vkPassedToLocalOs[vk] = true;
                                            self->vkConsumedDownInRemote[vk] = false;
                                        }
                                    }
                                    else if (isUp)
                                    {
                                        if (self->vkSwallowedBrightnessDir[vk] != 0)
                                        {
                                            int const dir = static_cast<int>(self->vkSwallowedBrightnessDir[vk]);
                                            self->vkSwallowedBrightnessDir[vk] = 0;
                                            self->vkConsumedDownInRemote[vk] = false;
                                            consume = true;
                                            remoteBrightnessEv = { true, dir, false, true };
                                            remoteBrightnessCb = self->callbacks.onRemoteBrightnessKey;
                                        }
                                        else if (self->remoteVolumeTracker.ConsumeOrphanKeyUp(static_cast<uint32_t>(vk), isDown))
                                        {
                                            self->vkConsumedDownInRemote[vk] = false;
                                            consume = true;
                                        }
                                        else if (self->vkConsumedDownInRemote[vk])
                                        {
                                            // 消费配对孤儿 WM_KEYUP / WM_SYSKEYUP，防止孤儿 Alt Up 误激活本地窗口菜单栏
                                            self->vkConsumedDownInRemote[vk] = false;
                                            consume = true;
                                        }
                                        self->vkPassedToLocalOs[vk] = false;
                                        self->vkSuppressedAsTrigger[vk] = false;
                                    }
                                }
                            }
                        }

                        stateChanged = (initialState != self->sm.State());
                        nextState = self->sm.State();
                    }

                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                    if (hideGlowAfterLock)
                    {
                        self->overlay.HideEdgeGlowImmediately();
                    }

                    if (!mergeInjectOps.empty())
                    {
                        self->EnqueueRemoteInjectBatch(mergeInjectOps);
                    }
                    if (shouldArmMergeTimer)
                    {
                        self->ArmKeyMergeTimerOnWorkerThread();
                    }

                    if (stateChanged && self->callbacks.onStateChanged)
                    {
                        self->callbacks.onStateChanged(nextState);
                    }
                    if (remoteBrightnessEv.fire && remoteBrightnessCb)
                    {
                        remoteBrightnessCb(
                            remoteBrightnessEv.direction,
                            remoteBrightnessEv.isRepeat,
                            remoteBrightnessEv.released);
                    }
                    if (remoteVolumeEv.fire && remoteVolumeCb)
                    {
                        remoteVolumeCb(
                            remoteVolumeEv.vk,
                            remoteVolumeEv.isRepeat,
                            remoteVolumeEv.isRemoteFocus);
                    }

                    if (consume)
                    {
                        return 1;
                    }
                }
            }
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam)
        {
            auto* self = s_threadSelf;
            if (code == HC_ACTION && self && lParam != 0)
            {
                auto const& ms = *reinterpret_cast<MSLLHOOKSTRUCT const*>(lParam);
                // 真值表行 1（§3.3.2）：0x4D494453ULL ("MIDS") 自注入零锁放行
                if (static_cast<uint64_t>(ms.dwExtraInfo) == kSelfInjectedExtraInfo)
                {
                    if (wParam == WM_MOUSEMOVE
                        && self->awaitingLocalParkWarpHook.load(std::memory_order_relaxed))
                    {
                        int32_t const ax = self->atomicParkAnchorX.load(std::memory_order_relaxed);
                        int32_t const ay = self->atomicParkAnchorY.load(std::memory_order_relaxed);
                        if (std::llabs(static_cast<int64_t>(ms.pt.x) - static_cast<int64_t>(ax)) <= 4
                            && std::llabs(static_cast<int64_t>(ms.pt.y) - static_cast<int64_t>(ay)) <= 4)
                        {
                            self->awaitingLocalParkWarpHook.store(false, std::memory_order_relaxed);
                            self->localParkWarpLandedPending.store(true, std::memory_order_relaxed);
                        }
                    }
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }
                // 防残留 SetCursorPos (LLMHF_INJECTED != 0 && dwExtraInfo == 0 && WM_MOUSEMOVE) 误触发租约/状态跳变
                if ((ms.flags & LLMHF_INJECTED) != 0 && ms.dwExtraInfo == 0 && wParam == WM_MOUSEMOVE)
                {
                    if (self->atomicPeerHoldsMouseLease.load(std::memory_order_acquire)
                        && self->atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::Locked))
                    {
                        return 1;
                    }
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                if ((ms.flags & LLMHF_INJECTED) == 0)
                {
                    self->NoteLocalPhysicalInputAtomic();
                }

                bool consume = false;
                bool stateChanged = false;
                KvmState nextState = KvmState::Locked;
                std::optional<POINT> deferredHaloPt;
                std::optional<std::pair<EdgeGlowVisual, bool>> deferredGlow;
                uint64_t nowMs = MonotonicNowMs();
                uint64_t nowUs = MonotonicNowUs();

                {
                    std::lock_guard lock(self->stateMutex);
                    KvmState initialState = self->sm.State();
                    int64_t const eventMonoUs = ComputeHookEventMonoUs(ms.time, self->lastLocalMouseHookUs);

                    // 0. 每次鼠标移动先对账物理按键状态（防止 UIPI / 系统热键漏掉 KEYUP）
                    if (wParam == WM_MOUSEMOVE && (self->sm.State() != KvmState::Locked || self->HeldInputsHasAny()))
                    {
                        self->ReconcilePhysicalHeldInputsLocked(nowMs, /*deferNetworkSend=*/true);
                    }

                    // 0b. 解析本机物理鼠按键掩码与物理动作标记（用于 MotionLeaseArbiter）
                    uint8_t nextLocalBtnMask = self->localMouseButtonsMask;
                    bool isMouseBtnDown = false;
                    bool isMouseBtnUp = false;
                    MouseButtonCode eventBtn = MouseButtonCode::Left;
                    switch (wParam)
                    {
                    case WM_LBUTTONDOWN: isMouseBtnDown = true; eventBtn = MouseButtonCode::Left; nextLocalBtnMask |= MouseButtonMaskBit(MouseButtonCode::Left); break;
                    case WM_LBUTTONUP:   isMouseBtnUp = true; eventBtn = MouseButtonCode::Left; nextLocalBtnMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Left)); break;
                    case WM_RBUTTONDOWN: isMouseBtnDown = true; eventBtn = MouseButtonCode::Right; nextLocalBtnMask |= MouseButtonMaskBit(MouseButtonCode::Right); break;
                    case WM_RBUTTONUP:   isMouseBtnUp = true; eventBtn = MouseButtonCode::Right; nextLocalBtnMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Right)); break;
                    case WM_MBUTTONDOWN: isMouseBtnDown = true; eventBtn = MouseButtonCode::Middle; nextLocalBtnMask |= MouseButtonMaskBit(MouseButtonCode::Middle); break;
                    case WM_MBUTTONUP:   isMouseBtnUp = true; eventBtn = MouseButtonCode::Middle; nextLocalBtnMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Middle)); break;
                    case WM_XBUTTONDOWN:
                        isMouseBtnDown = true;
                        eventBtn = (HIWORD(ms.mouseData) == XBUTTON2) ? MouseButtonCode::Forward : MouseButtonCode::Back;
                        nextLocalBtnMask |= MouseButtonMaskBit(eventBtn);
                        break;
                    case WM_XBUTTONUP:
                        isMouseBtnUp = true;
                        eventBtn = (HIWORD(ms.mouseData) == XBUTTON2) ? MouseButtonCode::Forward : MouseButtonCode::Back;
                        nextLocalBtnMask &= static_cast<uint8_t>(~MouseButtonMaskBit(eventBtn));
                        break;
                    default: break;
                    }
                    bool const isWheelNonZero = (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL)
                        && (static_cast<int16_t>(HIWORD(ms.mouseData)) != 0);

                    // 1. 追踪鼠标侧键配对抬起（保护跨屏前后配对抬起）
                    bool xButtonPassedUpToLocal = false;
                    if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP)
                    {
                        WORD xbtn = HIWORD(ms.mouseData);
                        bool down = (wParam == WM_XBUTTONDOWN);
                        bool& passedFlag = (xbtn == XBUTTON2) ? self->mouseX2PassedToLocalOs : self->mouseX1PassedToLocalOs;
                        bool& consumedFlag = (xbtn == XBUTTON2) ? self->mouseX2ConsumedInRemote : self->mouseX1ConsumedInRemote;
                        if (self->sm.State() != KvmState::PooledRemoteFocus)
                        {
                            if (!down && consumedFlag)
                            {
                                consumedFlag = false;
                                passedFlag = false;
                                consume = true;
                            }
                            else
                            {
                                passedFlag = down;
                                consumedFlag = false;
                            }
                        }
                        else
                        {
                            if (!down && passedFlag)
                            {
                                passedFlag = false;
                                consumedFlag = false;
                                xButtonPassedUpToLocal = true;
                            }
                            else
                            {
                                consumedFlag = down;
                            }
                        }
                    }

                    KvmState curState = self->sm.State();
                    bool const calActive = self->atomicCalibrationActive.load(std::memory_order_acquire);
                    bool calibrationHandled = false;
                    bool inDonePillRect = false;

                    // 1a. 方案 #1 实屏校准四象限仲裁（仅本地态生效；优先检查「完成」轻浮层 100% 放行点击）
                    if (calActive
                        && (curState == KvmState::Locked
                            || curState == KvmState::PooledLocalFocus
                            || curState == KvmState::BlockedNoPeerDisplay))
                    {
                        auto const doneRect = self->ReadDonePillRect();
                        inDonePillRect = !doneRect.IsEmpty() && doneRect.Contains(ms.pt.x, ms.pt.y);

                        if (self->localSeamDrag.active)
                        {
                            if (wParam == WM_MOUSEMOVE)
                            {
                                int32_t const dPx = (self->localSeamDrag.axis == PeerLayout::WorkspaceSeamAxis::Vertical)
                                    ? static_cast<int32_t>(ms.pt.y - self->localSeamDrag.currentRailPt.y)
                                    : static_cast<int32_t>(ms.pt.x - self->localSeamDrag.currentRailPt.x);
                                self->localSeamDrag.accumTangentPx += static_cast<double>(dPx);
                                double const deltaMm = self->localSeamDrag.accumTangentPx
                                    * self->localSeamDrag.mmPerPixel
                                    * self->localSeamDrag.tangentSign;
                                POINT const railPt = ComputeCalibrationSeamRailPoint(
                                    self->localSeamDrag.boundsPx,
                                    self->localSeamDrag.edge,
                                    ms.pt.x,
                                    ms.pt.y);
                                self->localSeamDrag.currentRailPt = railPt;
                                PendingInjectOp railWarp{};
                                railWarp.kind = PendingInjectKind::WarpAbsolute;
                                railWarp.sessionId = 0;
                                railWarp.x = static_cast<int32_t>(railPt.x);
                                railWarp.y = static_cast<int32_t>(railPt.y);
                                railWarp.enqueueUs = nowUs;
                                self->EnqueueRemoteInject(railWarp);
                                self->QueueCalibrationCursor(railPt.x, railPt.y, true);
                                self->QueueCalibrationDragUpdate(self->localSeamDrag.seamId, deltaMm);
                                consume = true;
                                calibrationHandled = true;
                            }
                            else if (wParam == WM_LBUTTONUP)
                            {
                                double const finalDeltaMm = self->localSeamDrag.accumTangentPx
                                    * self->localSeamDrag.mmPerPixel
                                    * self->localSeamDrag.tangentSign;
                                std::string finishedSeamId = self->localSeamDrag.seamId;
                                int32_t const releaseInsetPx = ComputeCalibrationSeamReleaseInsetPx(self->localSeamDrag.dpiScale);
                                POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                    self->localSeamDrag.boundsPx,
                                    self->localSeamDrag.edge,
                                    self->localSeamDrag.currentRailPt.x,
                                    self->localSeamDrag.currentRailPt.y,
                                    releaseInsetPx);
                                self->localSeamDrag = {};
                                PendingInjectOp relWarp{};
                                relWarp.kind = PendingInjectKind::WarpAbsolute;
                                relWarp.sessionId = 0;
                                relWarp.x = static_cast<int32_t>(releasePt.x);
                                relWarp.y = static_cast<int32_t>(releasePt.y);
                                relWarp.enqueueUs = nowUs;
                                self->EnqueueRemoteInject(relWarp);
                                self->sm.SyncCursorAnchor(static_cast<double>(releasePt.x), static_cast<double>(releasePt.y));
                                self->QueueCalibrationCursor(releasePt.x, releasePt.y, false);
                                self->QueueCalibrationDragEnd(finishedSeamId, finalDeltaMm);
                                consume = true;
                                calibrationHandled = true;
                            }
                            else if (wParam == WM_LBUTTONDOWN)
                            {
                                consume = true;
                                calibrationHandled = true;
                            }
                        }
                        else if (wParam == WM_MOUSEMOVE)
                        {
                            self->QueueCalibrationCursor(ms.pt.x, ms.pt.y, false);
                            auto hit = self->HitTestBlueSeam(ms.pt.x, ms.pt.y, doneRect);
                            std::string nextHover = hit ? hit->seamId : std::string{};
                            if (nextHover != self->localHoveredSeamId)
                            {
                                self->localHoveredSeamId = nextHover;
                                self->QueueCalibrationHover(nextHover);
                            }
                        }
                        else if (wParam == WM_LBUTTONDOWN)
                        {
                            if (inDonePillRect)
                            {
                                consume = false;
                            }
                            else
                            {
                                auto hit = self->HitTestBlueSeam(ms.pt.x, ms.pt.y, doneRect);
                                if (hit.has_value())
                                {
                                    self->localSeamDrag = {};
                                    self->localSeamDrag.active = true;
                                    self->localSeamDrag.seamId = hit->seamId;
                                    self->localSeamDrag.displayKey = hit->displayKey;
                                    self->localSeamDrag.boundsPx = hit->boundsPx;
                                    self->localSeamDrag.edge = hit->edge;
                                    self->localSeamDrag.axis = hit->axis;
                                    self->localSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    self->localSeamDrag.tangentSign = hit->tangentSign;
                                    self->localSeamDrag.dpiScale = self->LookupCalibrationDisplayDpiScale(hit->displayKey, hit->boundsPx);
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, ms.pt.x, ms.pt.y);
                                    self->localSeamDrag.anchorPt = startRail;
                                    self->localSeamDrag.currentRailPt = startRail;
                                    self->localSeamDrag.accumTangentPx = 0.0;
                                    PendingInjectOp startWarp{};
                                    startWarp.kind = PendingInjectKind::WarpAbsolute;
                                    startWarp.sessionId = 0;
                                    startWarp.x = static_cast<int32_t>(startRail.x);
                                    startWarp.y = static_cast<int32_t>(startRail.y);
                                    startWarp.enqueueUs = nowUs;
                                    self->EnqueueRemoteInject(startWarp);
                                    self->QueueCalibrationCursor(startRail.x, startRail.y, true);
                                    self->QueueCalibrationDragUpdate(hit->seamId, 0.0);
                                    consume = true;
                                    calibrationHandled = true;
                                }
                            }
                        }
                    }

                    // 1a-fence. 跨线程返屏落位围栏（位于 MotionLease 与拖拽采样之前）：
                    //           返屏 WarpAbsolute 尚未在 injectThread 完成前，拦截停泊点硬件 WM_MOUSEMOVE，
                    //           防止污染 sm.m_lastCursor、误抢 MotionLease 或触发本地拖拽/光环/辉光；按键抬起 100% 放行。
                    bool blockedByReturnWarpFence = false;
                    if (!calibrationHandled && curState != KvmState::PooledRemoteFocus)
                    {
                        bool fenceTimedOut = false;
                        bool const blockMove = self->returnWarpFence.ShouldBlockHardwareMove(nowMs, &fenceTimedOut);
                        if (fenceTimedOut)
                        {
                            self->CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/true, nowMs);
                        }
                        if (blockMove)
                        {
                            blockedByReturnWarpFence = true;
                            if (wParam == WM_MOUSEMOVE)
                            {
                                consume = true;
                            }
                        }
                    }

                    // 1b. 真值表行 2 / 行 3（§3.3.2）：PooledLocalFocus 下通过 MotionLeaseArbiter 裁决双鼠互斥
                    bool swallowedByPeerMouseLease = false;
                    int64_t eventUnifiedTsUs = 0;
                    if (!calibrationHandled && !calActive && !(blockedByReturnWarpFence && wParam == WM_MOUSEMOVE)
                        && IsLocalFocusReceivableState(curState))
                    {
                        POINT curPtForLease{};
                        bool const gotCurPt = (wParam == WM_MOUSEMOVE) && (GetCursorPos(&curPtForLease) != FALSE);
                        bool const moveNonZero = (wParam == WM_MOUSEMOVE)
                            && (!gotCurPt || ms.pt.x != curPtForLease.x || ms.pt.y != curPtForLease.y);
                        bool const isPhysicalAction = moveNonZero || isMouseBtnDown || isWheelNonZero;
                        auto const clk = self->CurrentClockSync();
                        eventUnifiedTsUs = self->LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                        auto const leaseDec = self->motionLease.TryAcquireOrContinue(
                            self->localHostId,
                            "windows",
                            self->EffectivePeerHostIdLocked(),
                            self->EffectivePeerOsLocked(),
                            eventUnifiedTsUs,
                            eventMonoUs,
                            nextLocalBtnMask,
                            isPhysicalAction,
                            clk.EpsilonUs(),
                            MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                        if (!leaseDec.Allowed() && leaseDec.action != MotionLeaseAction::IgnoreNonPhysical)
                        {
                            // 真值表行 2：对端鼠标持锁期间，100% 吞掉本机物理鼠与第三方宏（已按下的本地键配对 Up 除外）
                            swallowedByPeerMouseLease = true;
                            bool const passPairedLocalUp = isMouseBtnUp
                                && ((eventBtn == MouseButtonCode::Left && self->mouseLeftPassedToLocalOs)
                                    || (eventBtn == MouseButtonCode::Back && self->mouseX1PassedToLocalOs)
                                    || (eventBtn == MouseButtonCode::Forward && self->mouseX2PassedToLocalOs));
                            if (passPairedLocalUp)
                            {
                                consume = false;
                                self->localMouseButtonsMask = nextLocalBtnMask;
                                if (eventBtn == MouseButtonCode::Left) self->ResetLocalDragTrackingLocked();
                            }
                            else
                            {
                                consume = true;
                            }
                            if (leaseDec.shouldBroadcastLeaseSync)
                            {
                                self->BroadcastMotionLeaseSyncLocked();
                            }
                        }
                        else
                        {
                            // 真值表行 3：本机物理鼠或第三方驱动宏获锁/续期，放行并参与接缝检测
                            self->localMouseButtonsMask = nextLocalBtnMask;
                            if (leaseDec.action == MotionLeaseAction::PreemptPrevious && leaseDec.buttonsToReleaseOnPreempt != 0u)
                            {
                                self->ReleaseMouseButtonsMaskLocked(leaseDec.buttonsToReleaseOnPreempt);
                            }
                            if (leaseDec.shouldBroadcastLeaseSync)
                            {
                                self->BroadcastMotionLeaseSyncLocked();
                            }
                        }
                        self->SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                    }
                    else if (curState == KvmState::Locked)
                    {
                        self->localMouseButtonsMask = nextLocalBtnMask;
                    }

                    // 1c. 本地态（Locked / PooledLocalFocus / BlockedNoPeerDisplay）<5µs 纯内存拖拽手势跟踪
                    //     以及反向入站拖拽 Path C 处理（WM_LBUTTONUP 吞掉并落点拉流）
                    if (!calibrationHandled && !swallowedByPeerMouseLease
                        && !(blockedByReturnWarpFence && wParam == WM_MOUSEMOVE)
                        && (curState == KvmState::Locked
                            || curState == KvmState::PooledLocalFocus
                            || curState == KvmState::BlockedNoPeerDisplay))
                    {
                        if (self->reverseInboundCoordinator.IsActive())
                        {
                            if (wParam == WM_LBUTTONUP)
                            {
                                auto dec = self->reverseInboundCoordinator.OnPhysicalLeftUp();
                                self->ApplyReverseInboundDecisionLocked(dec, ms.pt, /*deferNetworkSend=*/true);
                                self->physicalLeftDownInRemote = false;
                                self->ResetLocalDragTrackingLocked();
                                consume = true;
                            }
                            else if (wParam == WM_LBUTTONDOWN)
                            {
                                consume = true;
                            }
                        }
                        else if (wParam == WM_LBUTTONDOWN)
                        {
                            self->physicalLeftDownInRemote = false;
                            self->dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->dragCache.Invalidate();
                            self->dragMonitor.CancelAndInvalidateGesture();
                            self->mouseLeftPassedToLocalOs = true;
                            self->dragStartPt = blockedByReturnWarpFence ? self->pendingWarpPt : ms.pt;
                            self->dragStartMs = nowMs;
                            self->localDragThresholdMet = false;
                            self->activeDragGestureId = ++self->nextDragGestureId;
                        }
                        else if (wParam == WM_LBUTTONUP)
                        {
                            self->physicalLeftDownInRemote = false;
                            if (self->dragCoordinator.ConsumePendingPhysicalLeftUp()
                                || self->reverseInboundCoordinator.ConsumePendingPhysicalLeftUp())
                            {
                                consume = true;
                            }
                            self->ResetLocalDragTrackingLocked();
                        }
                        else if (wParam == WM_MOUSEMOVE && self->mouseLeftPassedToLocalOs)
                        {
                            if (!self->localDragThresholdMet)
                            {
                                int const dragThreshX = (std::max)(1, GetSystemMetrics(SM_CXDRAG));
                                int const dragThreshY = (std::max)(1, GetSystemMetrics(SM_CYDRAG));
                                if (std::abs(ms.pt.x - self->dragStartPt.x) >= dragThreshX
                                    || std::abs(ms.pt.y - self->dragStartPt.y) >= dragThreshY)
                                {
                                    self->localDragThresholdMet = true;
                                }
                            }
                            if (self->localDragThresholdMet && curState == KvmState::PooledLocalFocus)
                            {
                                self->MaybeSubmitDragProbeLocked(ms.pt, /*triggerEdge=*/false);
                            }
                        }
                    }

                    // 2. PooledLocalFocus 状态下：移动光标光环，并检测是否推过或线段穿越重叠边缝
                    if (!calibrationHandled && !swallowedByPeerMouseLease && !inDonePillRect
                        && !blockedByReturnWarpFence
                        && (curState == KvmState::PooledLocalFocus || curState == KvmState::BlockedNoPeerDisplay))
                    {
                        if (wParam == WM_MOUSEMOVE)
                        {
                            {
                                deferredHaloPt = ms.pt;
                                if (curState == KvmState::PooledLocalFocus)
                                {
                                    POINT curPt{};
                                    GetCursorPos(&curPt);
                                    int32_t dx = static_cast<int32_t>(ms.pt.x - curPt.x);
                                    int32_t dy = static_cast<int32_t>(ms.pt.y - curPt.y);
                                    bool const isReverseInboundActive = self->reverseInboundCoordinator.IsActive();
                                    bool const isLocalDragging = isReverseInboundActive
                                        || (self->mouseLeftPassedToLocalOs && self->localDragThresholdMet);
                                    auto const clk = self->CurrentClockSync();
                                    int64_t const crossUnifiedTs = (eventUnifiedTsUs != 0)
                                        ? eventUnifiedTsUs
                                        : self->LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                    auto fx = self->sm.OnLocalCursorAt(
                                        static_cast<double>(ms.pt.x),
                                        static_cast<double>(ms.pt.y),
                                        dx,
                                        dy,
                                        self->CanonicalNowMsLocked(),
                                        nowMs,
                                        isLocalDragging,
                                        crossUnifiedTs,
                                        self->localHostId,
                                        self->localMouseButtonsMask);

                                    bool resumedReverseInbound = false;
                                    if (fx.sendCrossEnter.has_value() && isReverseInboundActive)
                                    {
                                        auto dec = self->reverseInboundCoordinator.OnRecrossToPeer(fx.sendCrossEnter->sessionId);
                                        self->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                                        self->physicalLeftDownInRemote = true;
                                        resumedReverseInbound = true;
                                    }

                                    bool const carryingFiles = !resumedReverseInbound
                                        && self->mouseLeftPassedToLocalOs
                                        && self->dragCache.HasValidCandidate(self->activeDragGestureId);
                                    if (carryingFiles
                                        && fx.sendCrossEnter.has_value()
                                        && fx.sendCrossEnter->heldButtonsMask.has_value())
                                    {
                                        *fx.sendCrossEnter->heldButtonsMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Left));
                                    }

                                    bool const willLockSyncOnWorker = (self->sm.State() == KvmState::PooledRemoteFocus);
                                    self->ExecuteEffectsLocked(
                                        fx,
                                        /*deferNetworkSend=*/true,
                                        /*callerAppliesLockOnWorkerThread=*/willLockSyncOnWorker);
                                    self->OnSessionTransitionLocked(curState, self->sm.State());
                                    if (self->sm.State() == KvmState::PooledRemoteFocus)
                                    {
                                        if (fx.sendCrossEnter.has_value())
                                        {
                                            self->QueueAsyncLogLocked(
                                                MiDisplay::LogLevel::Info,
                                                "[KVM-CROSS-OUT] sid=#" + std::to_string(fx.sendCrossEnter->sessionId)
                                                + " src=hook"
                                                + " cross=(" + std::to_string(ms.pt.x) + "," + std::to_string(ms.pt.y) + ")"
                                                + " entry=(" + std::to_string(static_cast<int32_t>(std::lround(fx.sendCrossEnter->entryX)))
                                                + "," + std::to_string(static_cast<int32_t>(std::lround(fx.sendCrossEnter->entryY))) + ")"
                                                + " target=" + fx.sendCrossEnter->targetDisplayKey);
                                        }
                                        self->controllerLastGlowVisible = false;
                                        self->controllerLastGlowQuantAlpha = 0;
                                        self->controllerLastGlowSeamId.clear();
                                        self->controllerPrevGlowSeamId.clear();
                                        deferredGlow = std::make_pair(EdgeGlowVisual{}, true);

                                        if (carryingFiles)
                                        {
                                            self->PromoteCrossedDragIfReadyLocked(
                                                /*onHookThread=*/true,
                                                &ms.pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        else
                                        {
                                            self->ApplyCursorLockOnWorkerThread(
                                                true,
                                                false,
                                                false,
                                                &ms.pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        if (!self->localCursorLocked)
                                        {
                                            self->ApplyCursorLockOnWorkerThread(
                                                true,
                                                self->dragCoordinator.IsCrossedDragActive(),
                                                false,
                                                &ms.pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        consume = true;
                                    }
                                    else if (self->sm.State() == KvmState::PooledLocalFocus && !calActive)
                                    {
                                        auto const eval = self->sm.EvaluateEdgeGlow(
                                            static_cast<double>(ms.pt.x),
                                            static_cast<double>(ms.pt.y),
                                            self->controllerPrevGlowSeamId);
                                        uint8_t const qAlpha = QuantizeEdgeGlowAlpha(eval);
                                        bool const glowChanged = (eval.visible != self->controllerLastGlowVisible)
                                            || (eval.visible && (eval.seamId != self->controllerLastGlowSeamId
                                                || qAlpha != self->controllerLastGlowQuantAlpha));
                                        if (glowChanged)
                                        {
                                            self->controllerLastGlowVisible = eval.visible;
                                            self->controllerLastGlowQuantAlpha = qAlpha;
                                            self->controllerLastGlowSeamId = eval.visible ? eval.seamId : std::string{};
                                            self->controllerPrevGlowSeamId = self->controllerLastGlowSeamId;
                                            EdgeGlowVisual gv{};
                                            gv.visible = eval.visible;
                                            gv.alpha = eval.alpha;
                                            gv.seamId = eval.seamId;
                                            gv.seam = eval.seam;
                                            deferredGlow = std::make_pair(std::move(gv), false);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // 3. 真值表行 4（§3.3.2）：PooledRemoteFocus 状态下 100% 吞掉本地鼠标输入；
                    //    若对端鼠持锁则静默丢弃不发包，否则按 MotionLease 乐观获锁并打包 0x32 v2 发往对端
                    else if (curState == KvmState::PooledRemoteFocus)
                    {
                        if (!self->localCursorLocked)
                        {
                            self->ApplyCursorLockOnWorkerThread(true, self->dragCoordinator.IsCrossedDragActive(), false, &ms.pt);
                        }
                        bool leftButtonPassedUpToLocal = false;
                        bool suppressRemoteLeftEvent = false;
                        if (wParam == WM_LBUTTONUP && self->dragCoordinator.IsCrossedDragActive())
                        {
                            auto d = self->dragCoordinator.OnPhysicalLeftUpWhileCrossed();
                            self->ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                            self->ResetLocalDragTrackingLocked();
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONUP
                            && (self->dragCoordinator.ConsumePendingPhysicalLeftUp()
                                || self->reverseInboundCoordinator.ConsumePendingPhysicalLeftUp()))
                        {
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONDOWN && self->dragCoordinator.IsCrossedDragActive())
                        {
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONUP && self->mouseLeftPassedToLocalOs)
                        {
                            self->ResetLocalDragTrackingLocked();
                            leftButtonPassedUpToLocal = true;
                        }
                        else if (wParam == WM_LBUTTONDOWN)
                        {
                            self->dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->physicalLeftDownInRemote = true;
                        }
                        if (wParam == WM_LBUTTONUP)
                        {
                            self->physicalLeftDownInRemote = false;
                        }
                        consume = !xButtonPassedUpToLocal && !leftButtonPassedUpToLocal;

                        int32_t moveDx = 0;
                        int32_t moveDy = 0;
                        if (wParam == WM_MOUSEMOVE)
                        {
                            if (self->localParkWarpLandedPending.exchange(false, std::memory_order_relaxed))
                            {
                                self->parkSnapFilter.MarkParked();
                            }
                            bool const wasAwaitingPark = self->parkSnapFilter.awaitingParkSnap;
                            auto const delta = self->parkSnapFilter.ComputeDelta(
                                static_cast<int32_t>(ms.pt.x),
                                static_cast<int32_t>(ms.pt.y),
                                static_cast<int32_t>(self->lockAnchorPt.x),
                                static_cast<int32_t>(self->lockAnchorPt.y),
                                ParkSnapFilter::kDefaultMaxSnapDist,
                                ParkSnapFilter::kDefaultRearmDist,
                                /*cursorStationary=*/true);
                            ParkSnapFilterReason const filterReason = self->parkSnapFilter.lastFilterReason;
                            moveDx = delta.first;
                            moveDy = delta.second;
                            int64_t const maxAbsDelta = (std::max)(
                                std::llabs(static_cast<int64_t>(moveDx)),
                                std::llabs(static_cast<int64_t>(moveDy)));
                            bool const suppressParkSpike = (wasAwaitingPark || self->parkSnapFilter.awaitingParkSnap)
                                && maxAbsDelta >= ParkSnapFilter::kDefaultRearmDist;
                            self->MaybeLogParkFilteredLocked(
                                "hook",
                                "abs",
                                ms.pt,
                                self->lockAnchorPt,
                                moveDx,
                                moveDy,
                                suppressParkSpike ? 0 : moveDx,
                                suppressParkSpike ? 0 : moveDy,
                                wasAwaitingPark,
                                self->parkSnapFilter.awaitingParkSnap,
                                nowMs,
                                filterReason,
                                suppressParkSpike);
                            self->MaybeLogParkSpikeLocked(
                                "hook",
                                ms.pt,
                                self->lockAnchorPt,
                                moveDx,
                                moveDy,
                                wasAwaitingPark,
                                self->parkSnapFilter.awaitingParkSnap,
                                nowMs,
                                "abs",
                                0,
                                0,
                                suppressParkSpike);
                            if (suppressParkSpike)
                            {
                                moveDx = 0;
                                moveDy = 0;
                            }
                            if (self->crossOutRecorder.RecordFrame(
                                    /*isRel=*/false,
                                    static_cast<int32_t>(ms.pt.x),
                                    static_cast<int32_t>(ms.pt.y),
                                    static_cast<int32_t>(self->lockAnchorPt.x),
                                    static_cast<int32_t>(self->lockAnchorPt.y),
                                    moveDx,
                                    moveDy,
                                    wasAwaitingPark,
                                    self->parkSnapFilter.awaitingParkSnap,
                                    nowMs))
                            {
                                std::string crossOutSummary = self->crossOutRecorder.FormatAndMarkFlushed("hook");
                                if (!crossOutSummary.empty())
                                {
                                    self->QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(crossOutSummary));
                                }
                            }
                        }
                        bool const isPhysicalAction = (moveDx != 0 || moveDy != 0)
                            || (isMouseBtnDown && !suppressRemoteLeftEvent)
                            || isWheelNonZero;
                        auto const clk = self->CurrentClockSync();
                        int64_t const remoteUnifiedTsUs = self->LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                        auto const leaseDec = self->motionLease.TryAcquireOrContinue(
                            self->localHostId,
                            "windows",
                            self->EffectivePeerHostIdLocked(),
                            self->EffectivePeerOsLocked(),
                            remoteUnifiedTsUs,
                            eventMonoUs,
                            nextLocalBtnMask,
                            isPhysicalAction,
                            clk.EpsilonUs(),
                            MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                        self->SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);

                        if (leaseDec.Allowed())
                        {
                            self->localMouseButtonsMask = nextLocalBtnMask;
                            if (leaseDec.action == MotionLeaseAction::AcquireNew
                                || leaseDec.action == MotionLeaseAction::PreemptPrevious)
                            {
                                self->pendingOutboundLeaseClaim = true;
                                self->pendingOutboundLeaseStartTsUs = self->motionLease.LeaseStartUnifiedTsUs();
                                self->SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                            }
                            switch (wParam)
                            {
                            case WM_MOUSEMOVE:
                            {
                                if (moveDx != 0 || moveDy != 0)
                                {
                                    self->pollingController.RecordMouseActivity(static_cast<int64_t>(nowMs));
                                    self->coalescer.AddDelta(moveDx, moveDy, nowUs);
                                    if (self->coalescer.ShouldFlush(nowUs))
                                    {
                                        self->ScheduleAsyncFlushLocked(false);
                                    }
                                    else
                                    {
                                        self->ArmCoalesceTimerOnWorkerThread();
                                    }
                                }
                                break;
                            }
                            case WM_LBUTTONDOWN:
                            case WM_LBUTTONUP:
                            case WM_RBUTTONDOWN:
                            case WM_RBUTTONUP:
                            case WM_MBUTTONDOWN:
                            case WM_MBUTTONUP:
                            case WM_XBUTTONDOWN:
                            case WM_XBUTTONUP:
                            {
                                if (xButtonPassedUpToLocal || leftButtonPassedUpToLocal || suppressRemoteLeftEvent)
                                {
                                    break;
                                }
                                MouseButtonCode btn = MouseButtonCode::Left;
                                bool down = false;
                                if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP)
                                {
                                    btn = MouseButtonCode::Left;
                                    down = (wParam == WM_LBUTTONDOWN);
                                }
                                else if (wParam == WM_RBUTTONDOWN || wParam == WM_RBUTTONUP)
                                {
                                    btn = MouseButtonCode::Right;
                                    down = (wParam == WM_RBUTTONDOWN);
                                }
                                else if (wParam == WM_MBUTTONDOWN || wParam == WM_MBUTTONUP)
                                {
                                    btn = MouseButtonCode::Middle;
                                    down = (wParam == WM_MBUTTONDOWN);
                                }
                                else
                                {
                                    btn = (HIWORD(ms.mouseData) == XBUTTON2) ? MouseButtonCode::Forward : MouseButtonCode::Back;
                                    down = (wParam == WM_XBUTTONDOWN);
                                }
                                self->FlushCoalescerToOutboundLocked(nowUs, remoteUnifiedTsUs);
                                self->PushOutboundInputLocked(KvmInputRecord::MakeMouseButton(btn, down), remoteUnifiedTsUs);
                                self->ScheduleAsyncFlushLocked(false);
                                break;
                            }
                            case WM_MOUSEWHEEL:
                            case WM_MOUSEHWHEEL:
                            {
                                int16_t raw = static_cast<int16_t>(HIWORD(ms.mouseData));
                                int32_t hUnits = (wParam == WM_MOUSEHWHEEL) ? static_cast<int32_t>(raw) : 0;
                                int32_t vUnits = (wParam == WM_MOUSEWHEEL) ? static_cast<int32_t>(raw) : 0;
                                self->FlushCoalescerToOutboundLocked(nowUs, remoteUnifiedTsUs);
                                if (!self->outboundQueue.empty()
                                    && self->outboundQueue.back().rec.eventKind == InputEventKind::MouseWheel)
                                {
                                    self->outboundQueue.back().rec.valX += hUnits;
                                    self->outboundQueue.back().rec.valY += vUnits;
                                }
                                else
                                {
                                    self->PushOutboundInputLocked(
                                        KvmInputRecord::MakeMouseWheel(hUnits, vUnits, false),
                                        remoteUnifiedTsUs);
                                }
                                self->ScheduleAsyncFlushLocked(false);
                                break;
                            }
                            default:
                                break;
                            }
                        }
                    }

                    stateChanged = (initialState != self->sm.State());
                    nextState = self->sm.State();
                }

                self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                if (deferredHaloPt.has_value())
                {
                    self->overlay.MoveHaloToCursor(deferredHaloPt->x, deferredHaloPt->y);
                }
                if (deferredGlow.has_value())
                {
                    if (deferredGlow->second)
                    {
                        self->overlay.HideEdgeGlowImmediately();
                    }
                    else
                    {
                        self->overlay.UpdateEdgeGlow(deferredGlow->first, /*immediateHide=*/false);
                    }
                }

                if (stateChanged && self->callbacks.onStateChanged)
                {
                    self->callbacks.onStateChanged(nextState);
                }

                if (consume)
                {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        // 在 workerThread 消费系统输入服务 Helper 推送的 HookEventBatch，驱动同一套 SoftKvmStateMachine
        // （对称 Toggle / Shift+Toggle 锁屏 / 3xEsc / 双鼠 MotionLease / 双盘 UnifiedKeyMergeQueue 零重零漏协同）
        void ProcessRelayedHookEventsOnWorkerThread()
        {
            using namespace MiDisplay::InputService;
            std::vector<RelayedHookEntry> batch;
            {
                std::lock_guard<std::mutex> lk(relayedHookMutex);
                relayedHookPostPending = false;
                if (relayedHookQueue.empty())
                {
                    return;
                }
                batch.assign(relayedHookQueue.begin(), relayedHookQueue.end());
                relayedHookQueue.clear();
            }

            auto decodeRelayedButton = [](HookEvent const& ev, MouseButtonCode& outBtn, bool& outDown) noexcept -> bool {
                if (ev.code >= 1u && ev.code <= 5u)
                {
                    outBtn = static_cast<MouseButtonCode>(ev.code);
                    outDown = ((ev.flags & 1u) != 0u) || (ev.flags == 0u && ev.dx != 0);
                    return true;
                }
                switch (ev.code)
                {
                case WM_LBUTTONDOWN: outBtn = MouseButtonCode::Left; outDown = true; return true;
                case WM_LBUTTONUP:   outBtn = MouseButtonCode::Left; outDown = false; return true;
                case WM_RBUTTONDOWN: outBtn = MouseButtonCode::Right; outDown = true; return true;
                case WM_RBUTTONUP:   outBtn = MouseButtonCode::Right; outDown = false; return true;
                case WM_MBUTTONDOWN: outBtn = MouseButtonCode::Middle; outDown = true; return true;
                case WM_MBUTTONUP:   outBtn = MouseButtonCode::Middle; outDown = false; return true;
                case WM_XBUTTONDOWN:
                    outBtn = (HIWORD(ev.flags) == XBUTTON2 || ev.dx == 2) ? MouseButtonCode::Forward : MouseButtonCode::Back;
                    outDown = true;
                    return true;
                case WM_XBUTTONUP:
                    outBtn = (HIWORD(ev.flags) == XBUTTON2 || ev.dx == 2) ? MouseButtonCode::Forward : MouseButtonCode::Back;
                    outDown = false;
                    return true;
                default:
                    return false;
                }
            };

            bool stateChanged = false;
            KvmState nextState = KvmState::Locked;
            OutboundNetworkBatch out{};
            std::vector<PendingInjectOp> mergeInjectOps;
            bool shouldArmMergeTimer = false;
            bool policyMayHaveChanged = false;
            struct RelayedBrightnessEvent
            {
                int direction{ 0 };
                bool isRepeat{ false };
                bool released{ false };
            };
            std::vector<RelayedBrightnessEvent> relayedBrightnessEvents;
            std::function<void(int, bool, bool)> relayedBrightnessCb;
            struct RelayedVolumeEvent
            {
                uint32_t vk{ 0u };
                bool isRepeat{ false };
                bool isRemoteFocus{ true };
            };
            std::vector<RelayedVolumeEvent> relayedVolumeEvents;
            std::function<void(uint32_t, bool, bool)> relayedVolumeCb;
            std::vector<std::pair<uint16_t, bool>> passthroughVkKeys;
            std::optional<POINT> deferredHaloPt;
            std::optional<std::pair<EdgeGlowVisual, bool>> deferredGlow;

            // Phase 3 Rust core-rs 协同引擎：在获取 stateMutex 之前先喂入本地钩子事件（避免与 on_inject_ready 形成锁环）
            if (IsRustCoreActive())
            {
                for (auto const& entry : batch)
                {
                    int64_t const rustMonoUs = entry.microsecondTimestamps
                        ? static_cast<int64_t>(entry.event.timestampMs)
                        : MiDisplay::Synergy::NowHostMonoUs();
                    FeedRelayedHookEventToRust(entry.event, rustMonoUs);
                }
            }

            {
                std::lock_guard<std::mutex> lock(stateMutex);
                KvmState const initialState = sm.State();
                uint64_t const nowMs = MonotonicNowMs();
                uint64_t const nowUs = MonotonicNowUs();
                bool const calActive = atomicCalibrationActive.load(std::memory_order_acquire);

                for (auto const& entry : batch)
                {
                    auto const& ev = entry.event;
                    int64_t const eventMonoUs = entry.microsecondTimestamps
                        ? static_cast<int64_t>(ev.timestampMs)
                        : PeerProtocol::MonotonicNowUs();

                    switch (ev.kind)
                    {
                    case HookEventKind::ToggleHotkeyTriggered:
                    {
                        if (calActive || !config.enabled)
                        {
                            break;
                        }
                        KvmState const prev = sm.State();
                        if (sm.IsPooled())
                        {
                            auto fx = sm.ToggleCursorLock(CanonicalNowMsLocked());
                            ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            OnSessionTransitionLocked(prev, sm.State());
                            if (!sm.IsEffectiveCrossingOpen())
                            {
                                controllerLastGlowVisible = false;
                                controllerLastGlowQuantAlpha = 0;
                                controllerLastGlowSeamId.clear();
                                controllerPrevGlowSeamId.clear();
                                deferredGlow = std::make_pair(EdgeGlowVisual{}, true);
                            }
                        }
                        else
                        {
                            auto fx = sm.ToggleCrossingMode(CanonicalNowMsLocked());
                            ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            OnSessionTransitionLocked(prev, sm.State());
                            if (sm.State() == KvmState::PooledRemoteFocus)
                            {
                                ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
                            }
                            else if (sm.State() != KvmState::PooledLocalFocus)
                            {
                                controllerLastGlowVisible = false;
                                controllerLastGlowQuantAlpha = 0;
                                controllerLastGlowSeamId.clear();
                                controllerPrevGlowSeamId.clear();
                                deferredGlow = std::make_pair(EdgeGlowVisual{}, true);
                            }
                        }
                        policyMayHaveChanged = true;
                        break;
                    }
                    case HookEventKind::EmergencyEscTriggered:
                    {
                        if (HandleLocalEmergencyEscLocked(/*deferNetworkSend=*/true))
                        {
                            policyMayHaveChanged = true;
                        }
                        break;
                    }
                    case HookEventKind::KeyDown:
                    case HookEventKind::KeyUp:
                    {
                        NoteLocalPhysicalInputAtomic();
                        bool const isDown = (ev.kind == HookEventKind::KeyDown);
                        UINT const vk = static_cast<UINT>(ev.code);
                        uint16_t const scanCode = static_cast<uint16_t>(ev.dx & 0xFFFF);
                        bool const extended = (ev.flags & kHookKeyFlagExtended) != 0u;
                        bool const alreadyPassed = (ev.flags & kHookEventFlagAlreadyPassedThrough) != 0u;

                        switch (vk)
                        {
                        case VK_LCONTROL: heldMods.leftCtrl = isDown; break;
                        case VK_RCONTROL: heldMods.rightCtrl = isDown; break;
                        case VK_LMENU:    heldMods.leftAlt = isDown; break;
                        case VK_RMENU:    heldMods.rightAlt = isDown; break;
                        case VK_LSHIFT:   heldMods.leftShift = isDown; break;
                        case VK_RSHIFT:   heldMods.rightShift = isDown; break;
                        case VK_LWIN:     heldMods.leftWin = isDown; break;
                        case VK_RWIN:     heldMods.rightWin = isDown; break;
                        default: break;
                        }

                        if (sm.State() == KvmState::PooledRemoteFocus)
                        {
                            if (!isDown && vk < 256)
                            {
                                vkPassedToLocalOs[vk] = false;
                                vkConsumedDownInRemote[vk] = false;
                            }
                            else if (isDown && vk < 256 && !vkPassedToLocalOs[vk])
                            {
                                vkConsumedDownInRemote[vk] = true;
                            }

                            if (vk < 256 && vkSuppressedAsTrigger[vk])
                            {
                                if (!isDown)
                                {
                                    vkSuppressedAsTrigger[vk] = false;
                                }
                            }
                            else if (!isDown && vk < 256 && vkSwallowedBrightnessDir[vk] != 0)
                            {
                                int const dir = static_cast<int>(vkSwallowedBrightnessDir[vk]);
                                vkSwallowedBrightnessDir[vk] = 0;
                                vkForwardedToRemote[vk] = false;
                                vkForwardedHid[vk] = 0;
                                relayedBrightnessEvents.push_back(RelayedBrightnessEvent{ dir, false, true });
                                if (!relayedBrightnessCb) relayedBrightnessCb = callbacks.onRemoteBrightnessKey;
                            }
                            else if (isDown && MatchRemoteBrightnessHotkey(
                                         brightnessHotkeyMatcher,
                                         static_cast<uint32_t>(vk),
                                         EffectiveLocalModMaskLocked(sm.State())) != 0)
                            {
                                int const dir = MatchRemoteBrightnessHotkey(
                                    brightnessHotkeyMatcher,
                                    static_cast<uint32_t>(vk),
                                    EffectiveLocalModMaskLocked(sm.State()));
                                bool const isRepeat = (vk < 256)
                                    && (vkSwallowedBrightnessDir[vk] == static_cast<int8_t>(dir));
                                if (vk < 256)
                                {
                                    vkSwallowedBrightnessDir[vk] = static_cast<int8_t>(dir);
                                    vkForwardedToRemote[vk] = false;
                                    vkForwardedHid[vk] = 0;
                                }
                                relayedBrightnessEvents.push_back(RelayedBrightnessEvent{ dir, isRepeat, false });
                                if (!relayedBrightnessCb) relayedBrightnessCb = callbacks.onRemoteBrightnessKey;
                            }
                            else if (auto const volDec = remoteVolumeTracker.DecideInRemoteFocus(
                                         static_cast<uint32_t>(vk),
                                         isDown,
                                         EffectiveLocalModMaskLocked(sm.State()),
                                         atomicCaptureVolumeKeys.load(std::memory_order_acquire));
                                     volDec.consume)
                            {
                                if (vk < 256)
                                {
                                    vkForwardedToRemote[vk] = false;
                                    vkForwardedHid[vk] = 0;
                                }
                                if (volDec.action.has_value())
                                {
                                    relayedVolumeEvents.push_back(RelayedVolumeEvent{
                                        RemoteVolumeKeyTracker::VolumeKeyToVk(volDec.action->key),
                                        volDec.action->repeat,
                                        true
                                    });
                                    if (!relayedVolumeCb) relayedVolumeCb = callbacks.onRemoteVolumeKey;
                                }
                            }
                            else if (auto hid = Win32ToHid(scanCode, extended, static_cast<uint16_t>(vk)))
                            {
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                if (isDown)
                                {
                                    bool const isRepeat = (vk < 256) ? vkForwardedToRemote[vk] : false;
                                    if (vk < 256)
                                    {
                                        vkForwardedToRemote[vk] = true;
                                        vkForwardedHid[vk] = *hid;
                                    }
                                    FlushCoalescerToOutboundLocked(nowUs, unifiedTsUs);
                                    PushOutboundInputLocked(KvmInputRecord::MakeKeyEvent(*hid, true, isRepeat), unifiedTsUs);
                                    ScheduleAsyncFlushLocked(false);
                                }
                                else
                                {
                                    bool const shouldForwardUp = (vk >= 256) || vkForwardedToRemote[vk];
                                    if (vk < 256)
                                    {
                                        vkForwardedToRemote[vk] = false;
                                        vkForwardedHid[vk] = 0;
                                    }
                                    if (shouldForwardUp)
                                    {
                                        FlushCoalescerToOutboundLocked(nowUs, unifiedTsUs);
                                        PushOutboundInputLocked(KvmInputRecord::MakeKeyEvent(*hid, false, false), unifiedTsUs);
                                        ScheduleAsyncFlushLocked(false);
                                    }
                                }
                            }
                        }
                        else if (IsLocalFocusReceivableState(sm.State()) && !calActive)
                        {
                            if (!isDown && vk < 256 && vkSwallowedBrightnessDir[vk] != 0)
                            {
                                int const dir = static_cast<int>(vkSwallowedBrightnessDir[vk]);
                                vkSwallowedBrightnessDir[vk] = 0;
                                relayedBrightnessEvents.push_back(RelayedBrightnessEvent{ dir, false, true });
                                if (!relayedBrightnessCb) relayedBrightnessCb = callbacks.onRemoteBrightnessKey;
                                break;
                            }
                            if (!isDown && remoteVolumeTracker.ConsumeOrphanKeyUp(static_cast<uint32_t>(vk), isDown))
                            {
                                break;
                            }
                            // 双盘 500ms 合并窗口期间服务已吞并按键（alreadyPassed == false），本机 AudioAwareVolumeKeys 收不到，
                            // 在此直接兜底消费并按本地焦点派发音量步进，避免音量键掉黑洞
                            if (!alreadyPassed)
                            {
                                auto const volDec = remoteVolumeTracker.DecideInRemoteFocus(
                                    static_cast<uint32_t>(vk),
                                    isDown,
                                    EffectiveLocalModMaskLocked(sm.State()),
                                    atomicCaptureVolumeKeys.load(std::memory_order_acquire));
                                if (volDec.consume)
                                {
                                    if (volDec.action.has_value())
                                    {
                                        relayedVolumeEvents.push_back(RelayedVolumeEvent{
                                            RemoteVolumeKeyTracker::VolumeKeyToVk(volDec.action->key),
                                            volDec.action->repeat,
                                            false
                                        });
                                        if (!relayedVolumeCb) relayedVolumeCb = callbacks.onRemoteVolumeKey;
                                    }
                                    break;
                                }
                                if (RemoteVolumeKeyTracker::VkToVolumeKey(static_cast<uint32_t>(vk)).has_value())
                                {
                                    // 关闭音量键接管或带修饰键（如 Alt+音量键）时，服务在合并窗口已吞下原生键，补注入还给本机系统
                                    passthroughVkKeys.emplace_back(static_cast<uint16_t>(vk), isDown);
                                    break;
                                }
                            }
                            // 高权/UAC 零重零漏协同（§4.3）：
                            // - alreadyPassed == true：Helper 已放行原生按键，仅同步 PerSourceKeyTracker[Local] 与水位，绝不二次入队！
                            // - alreadyPassed == false：Helper 已吞并按键，送入 UnifiedKeyMergeQueue 排序并经 SubmitInjectBatch 注入！
                            if (auto hid = Win32ToHid(scanCode, extended, static_cast<uint16_t>(vk)))
                            {
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                bool const isPrio = IsLocalPriorityHostLocked();
                                if (alreadyPassed)
                                {
                                    keyMergeQueue.RecordNativePassthroughArrival(
                                        KeySource::Local,
                                        unifiedTsUs,
                                        eventMonoUs,
                                        ++localKeySeq,
                                        isPrio,
                                        clk.EpsilonUs());
                                    (void)perSourceKeys.OnKey(
                                        KeySource::Local,
                                        *hid,
                                        isDown,
                                        /*isNativePassthrough=*/true);
                                }
                                else
                                {
                                    bool const isRepeat = isDown && perSourceKeys.IsHeld(KeySource::Local, *hid);
                                    auto res = keyMergeQueue.Push(
                                        KeySource::Local,
                                        *hid,
                                        isDown,
                                        isRepeat,
                                        unifiedTsUs,
                                        eventMonoUs,
                                        ++localKeySeq,
                                        isPrio,
                                        clk.EpsilonUs(),
                                        clk.MinRttUs());
                                    uint32_t const sid = sm.ActiveSessionId();
                                    for (auto const& readyEv : res.readyToEmit)
                                    {
                                        EmitMergedKeyEventLocked(readyEv, sid, nowUs, mergeInjectOps);
                                    }
                                    if (!keyMergeQueue.Empty())
                                    {
                                        shouldArmMergeTimer = true;
                                    }
                                }
                                SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                            }
                        }
                        else if (!isDown)
                        {
                            (void)remoteVolumeTracker.ConsumeOrphanKeyUp(static_cast<uint32_t>(vk), isDown);
                        }
                        break;
                    }
                    case HookEventKind::MouseMoveAbs:
                    case HookEventKind::MouseMoveRel:
                    {
                        KvmState const curState = sm.State();
                        bool const isRelMoveEvent = (ev.kind == HookEventKind::MouseMoveRel);
                        if (curState != KvmState::PooledRemoteFocus)
                        {
                            bool fenceTimedOut = false;
                            int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                            auto const moveGateDec = EvaluateRelayedLocalMoveGate(
                                /*inPooledRemoteFocus=*/false,
                                isRelMoveEvent,
                                entry.microsecondTimestamps,
                                ev.timestampMs,
                                nowMs,
                                nowQpcUs,
                                returnWarpFence,
                                returnWarpGate,
                                &fenceTimedOut);
                            if (fenceTimedOut)
                            {
                                CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/true, nowMs);
                                policyMayHaveChanged = true;
                            }
                            if (moveGateDec != RelayedLocalMoveGateDecision::Allow)
                            {
                                // 拦截非远端焦点态在途 MouseMoveRel、返屏围栏阻断帧与返屏落位前陈旧 MouseMoveAbs，
                                // 绝不触碰 NoteLocalPhysicalInputAtomic、BounceGuard、sm.OnLocalCursorAt 或 lastRelayedCursorX/Y。
                                break;
                            }
                        }
                        NoteLocalPhysicalInputAtomic();
                        POINT const pt{ static_cast<LONG>(ev.x), static_cast<LONG>(ev.y) };
                        bool calibrationHandled = false;
                        bool inDonePillRect = false;

                        if (calActive
                            && (curState == KvmState::Locked
                                || curState == KvmState::PooledLocalFocus
                                || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            auto const doneRect = ReadDonePillRect();
                            inDonePillRect = !doneRect.IsEmpty() && doneRect.Contains(pt.x, pt.y);
                            if (localSeamDrag.active)
                            {
                                int32_t const dPx = (localSeamDrag.axis == PeerLayout::WorkspaceSeamAxis::Vertical)
                                    ? static_cast<int32_t>(pt.y - localSeamDrag.currentRailPt.y)
                                    : static_cast<int32_t>(pt.x - localSeamDrag.currentRailPt.x);
                                localSeamDrag.accumTangentPx += static_cast<double>(dPx);
                                double const deltaMm = localSeamDrag.accumTangentPx
                                    * localSeamDrag.mmPerPixel
                                    * localSeamDrag.tangentSign;
                                POINT const railPt = ComputeCalibrationSeamRailPoint(
                                    localSeamDrag.boundsPx,
                                    localSeamDrag.edge,
                                    pt.x,
                                    pt.y);
                                localSeamDrag.currentRailPt = railPt;
                                PendingInjectOp railWarp{};
                                railWarp.kind = PendingInjectKind::WarpAbsolute;
                                railWarp.sessionId = 0;
                                railWarp.x = static_cast<int32_t>(railPt.x);
                                railWarp.y = static_cast<int32_t>(railPt.y);
                                railWarp.enqueueUs = nowUs;
                                EnqueueRemoteInject(railWarp);
                                QueueCalibrationCursor(railPt.x, railPt.y, true);
                                QueueCalibrationDragUpdate(localSeamDrag.seamId, deltaMm);
                                calibrationHandled = true;
                            }
                            else
                            {
                                QueueCalibrationCursor(pt.x, pt.y, false);
                                auto hit = HitTestBlueSeam(pt.x, pt.y, doneRect);
                                std::string nextHover = hit ? hit->seamId : std::string{};
                                if (nextHover != localHoveredSeamId)
                                {
                                    localHoveredSeamId = nextHover;
                                    QueueCalibrationHover(nextHover);
                                }
                            }
                        }

                        if (!calibrationHandled
                            && mouseLeftPassedToLocalOs
                            && !reverseInboundCoordinator.IsActive()
                            && (curState == KvmState::Locked
                                || curState == KvmState::PooledLocalFocus
                                || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            if (!localDragThresholdMet)
                            {
                                int const dragThreshX = (std::max)(1, GetSystemMetrics(SM_CXDRAG));
                                int const dragThreshY = (std::max)(1, GetSystemMetrics(SM_CYDRAG));
                                if (std::abs(pt.x - dragStartPt.x) >= dragThreshX
                                    || std::abs(pt.y - dragStartPt.y) >= dragThreshY)
                                {
                                    localDragThresholdMet = true;
                                }
                            }
                            if (localDragThresholdMet && curState == KvmState::PooledLocalFocus)
                            {
                                MaybeSubmitDragProbeLocked(pt, /*triggerEdge=*/false);
                            }
                        }

                        if (!calibrationHandled && !inDonePillRect
                            && (curState == KvmState::PooledLocalFocus || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            if (curState == KvmState::PooledLocalFocus)
                            {
                                int32_t dx = ev.dx;
                                int32_t dy = ev.dy;
                                if (dx == 0 && dy == 0 && hasLastRelayedCursor)
                                {
                                    dx = ev.x - lastRelayedCursorX;
                                    dy = ev.y - lastRelayedCursorY;
                                }
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                auto const leaseDec = motionLease.TryAcquireOrContinue(
                                    localHostId,
                                    "windows",
                                    EffectivePeerHostIdLocked(),
                                    EffectivePeerOsLocked(),
                                    unifiedTsUs,
                                    eventMonoUs,
                                    localMouseButtonsMask,
                                    (dx != 0 || dy != 0),
                                    clk.EpsilonUs(),
                                    MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                                SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                                if (!leaseDec.Allowed() && leaseDec.action != MotionLeaseAction::IgnoreNonPhysical)
                                {
                                    if (leaseDec.shouldBroadcastLeaseSync)
                                    {
                                        BroadcastMotionLeaseSyncLocked();
                                    }
                                    policyMayHaveChanged = true;
                                }
                                else
                                {
                                    if (leaseDec.action == MotionLeaseAction::PreemptPrevious && leaseDec.buttonsToReleaseOnPreempt != 0u)
                                    {
                                        ReleaseMouseButtonsMaskLocked(leaseDec.buttonsToReleaseOnPreempt);
                                    }
                                    if (leaseDec.shouldBroadcastLeaseSync)
                                    {
                                        BroadcastMotionLeaseSyncLocked();
                                    }
                                    deferredHaloPt = pt;
                                    bool const isReverseInboundActive = reverseInboundCoordinator.IsActive();
                                    bool const isLocalDragging = isReverseInboundActive
                                        || (mouseLeftPassedToLocalOs && localDragThresholdMet);
                                    auto fx = sm.OnLocalCursorAt(
                                        static_cast<double>(pt.x),
                                        static_cast<double>(pt.y),
                                        dx,
                                        dy,
                                        CanonicalNowMsLocked(),
                                        nowMs,
                                        isLocalDragging,
                                        unifiedTsUs,
                                        localHostId,
                                        localMouseButtonsMask);

                                    bool resumedReverseInbound = false;
                                    if (fx.sendCrossEnter.has_value() && isReverseInboundActive)
                                    {
                                        auto dec = reverseInboundCoordinator.OnRecrossToPeer(fx.sendCrossEnter->sessionId);
                                        ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                                        physicalLeftDownInRemote = true;
                                        resumedReverseInbound = true;
                                    }

                                    bool const carryingFiles = !resumedReverseInbound
                                        && mouseLeftPassedToLocalOs
                                        && dragCache.HasValidCandidate(activeDragGestureId);
                                    if (carryingFiles
                                        && fx.sendCrossEnter.has_value()
                                        && fx.sendCrossEnter->heldButtonsMask.has_value())
                                    {
                                        *fx.sendCrossEnter->heldButtonsMask &= static_cast<uint8_t>(~MouseButtonMaskBit(MouseButtonCode::Left));
                                    }

                                    bool const willLockSyncOnWorker = (sm.State() == KvmState::PooledRemoteFocus);
                                    ExecuteEffectsLocked(
                                        fx,
                                        /*deferNetworkSend=*/true,
                                        /*callerAppliesLockOnWorkerThread=*/willLockSyncOnWorker);
                                    OnSessionTransitionLocked(curState, sm.State());
                                    if (sm.State() == KvmState::PooledRemoteFocus)
                                    {
                                        if (fx.sendCrossEnter.has_value())
                                        {
                                            QueueAsyncLogLocked(
                                                MiDisplay::LogLevel::Info,
                                                "[KVM-CROSS-OUT] sid=#" + std::to_string(fx.sendCrossEnter->sessionId)
                                                + " src=input_service"
                                                + " cross=(" + std::to_string(pt.x) + "," + std::to_string(pt.y) + ")"
                                                + " entry=(" + std::to_string(static_cast<int32_t>(std::lround(fx.sendCrossEnter->entryX)))
                                                + "," + std::to_string(static_cast<int32_t>(std::lround(fx.sendCrossEnter->entryY))) + ")"
                                                + " target=" + fx.sendCrossEnter->targetDisplayKey);
                                        }
                                        controllerLastGlowVisible = false;
                                        controllerLastGlowQuantAlpha = 0;
                                        controllerLastGlowSeamId.clear();
                                        controllerPrevGlowSeamId.clear();
                                        deferredGlow = std::make_pair(EdgeGlowVisual{}, true);

                                        if (carryingFiles)
                                        {
                                            PromoteCrossedDragIfReadyLocked(
                                                /*onHookThread=*/true,
                                                &pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        else
                                        {
                                            ApplyCursorLockOnWorkerThread(
                                                true,
                                                false,
                                                false,
                                                &pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        if (!localCursorLocked)
                                        {
                                            ApplyCursorLockOnWorkerThread(
                                                true,
                                                dragCoordinator.IsCrossedDragActive(),
                                                false,
                                                &pt,
                                                fx.parkSourceDisplay,
                                                fx.parkExitEdge,
                                                fx.parkIsInternalLocalSeam);
                                        }
                                        policyMayHaveChanged = true;
                                    }
                                    else if (sm.State() == KvmState::PooledLocalFocus && !calActive)
                                    {
                                        auto const eval = sm.EvaluateEdgeGlow(
                                            static_cast<double>(pt.x),
                                            static_cast<double>(pt.y),
                                            controllerPrevGlowSeamId);
                                        uint8_t const qAlpha = QuantizeEdgeGlowAlpha(eval);
                                        bool const glowChanged = (eval.visible != controllerLastGlowVisible)
                                            || (eval.visible && (eval.seamId != controllerLastGlowSeamId
                                                || qAlpha != controllerLastGlowQuantAlpha));
                                        if (glowChanged)
                                        {
                                            controllerLastGlowVisible = eval.visible;
                                            controllerLastGlowQuantAlpha = qAlpha;
                                            controllerLastGlowSeamId = eval.visible ? eval.seamId : std::string{};
                                            controllerPrevGlowSeamId = controllerLastGlowSeamId;
                                            EdgeGlowVisual gv{};
                                            gv.visible = eval.visible;
                                            gv.alpha = eval.alpha;
                                            gv.seamId = eval.seamId;
                                            gv.seam = eval.seam;
                                            deferredGlow = std::make_pair(std::move(gv), false);
                                        }
                                    }
                                }
                            }
                        }
                        else if (curState == KvmState::PooledRemoteFocus)
                        {
                            if (!localCursorLocked)
                            {
                                ApplyCursorLockOnWorkerThread(true, dragCoordinator.IsCrossedDragActive(), false, &pt);
                                policyMayHaveChanged = true;
                            }
                            // 彻底丢弃 InputHelper 基于 GetCursorPos() 计算的不可靠 ev.dx/ev.dy；
                            // 无论是 MouseMoveAbs 还是 MouseMoveRel，统一交由 parkSnapFilter 基于 pt 与 lockAnchorPt 计算安全增量。
                            int32_t const rawDx = ev.dx;
                            int32_t const rawDy = ev.dy;
                            bool const isStationaryRel = (ev.kind == HookEventKind::MouseMoveRel);
                            char const* const kindStr = isStationaryRel ? "rel" : "abs";
                            bool const wasAwaitingPark = parkSnapFilter.awaitingParkSnap;
                            if (isStationaryRel
                                && parkSnapFilter.awaitingParkSnap
                                && parkWarpGate.ShouldMarkParkedOnRelMove(
                                    activeParkWarpEpoch,
                                    entry.microsecondTimestamps,
                                    ev.timestampMs))
                            {
                                parkSnapFilter.MarkParked();
                            }
                            auto const delta = parkSnapFilter.ComputeDelta(
                                static_cast<int32_t>(pt.x),
                                static_cast<int32_t>(pt.y),
                                static_cast<int32_t>(lockAnchorPt.x),
                                static_cast<int32_t>(lockAnchorPt.y),
                                ParkSnapFilter::kDefaultMaxSnapDist,
                                ParkSnapFilter::kDefaultRearmDist,
                                /*cursorStationary=*/isStationaryRel);
                            ParkSnapFilterReason const filterReason = parkSnapFilter.lastFilterReason;
                            int32_t dx = delta.first;
                            int32_t dy = delta.second;
                            int64_t const maxAbsDelta = (std::max)(
                                std::llabs(static_cast<int64_t>(dx)),
                                std::llabs(static_cast<int64_t>(dy)));
                            bool const suppressParkSpike = (wasAwaitingPark || parkSnapFilter.awaitingParkSnap)
                                && maxAbsDelta >= ParkSnapFilter::kDefaultRearmDist;
                            MaybeLogParkFilteredLocked(
                                "input_service",
                                kindStr,
                                pt,
                                lockAnchorPt,
                                isStationaryRel ? rawDx : dx,
                                isStationaryRel ? rawDy : dy,
                                suppressParkSpike ? 0 : dx,
                                suppressParkSpike ? 0 : dy,
                                wasAwaitingPark,
                                parkSnapFilter.awaitingParkSnap,
                                nowMs,
                                filterReason,
                                suppressParkSpike);
                            MaybeLogParkSpikeLocked(
                                "input_service",
                                pt,
                                lockAnchorPt,
                                dx,
                                dy,
                                wasAwaitingPark,
                                parkSnapFilter.awaitingParkSnap,
                                nowMs,
                                kindStr,
                                rawDx,
                                rawDy,
                                suppressParkSpike);
                            if (suppressParkSpike)
                            {
                                dx = 0;
                                dy = 0;
                            }
                            if (crossOutRecorder.RecordFrame(
                                    isStationaryRel,
                                    static_cast<int32_t>(pt.x),
                                    static_cast<int32_t>(pt.y),
                                    static_cast<int32_t>(lockAnchorPt.x),
                                    static_cast<int32_t>(lockAnchorPt.y),
                                    dx,
                                    dy,
                                    wasAwaitingPark,
                                    parkSnapFilter.awaitingParkSnap,
                                    nowMs))
                            {
                                std::string crossOutSummary = crossOutRecorder.FormatAndMarkFlushed("input_service");
                                if (!crossOutSummary.empty())
                                {
                                    QueueAsyncLogLocked(MiDisplay::LogLevel::Info, std::move(crossOutSummary));
                                }
                            }
                            if (dx != 0 || dy != 0)
                            {
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                auto const leaseDec = motionLease.TryAcquireOrContinue(
                                    localHostId,
                                    "windows",
                                    EffectivePeerHostIdLocked(),
                                    EffectivePeerOsLocked(),
                                    unifiedTsUs,
                                    eventMonoUs,
                                    localMouseButtonsMask,
                                    true,
                                    clk.EpsilonUs(),
                                    MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                                SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                                if (leaseDec.Allowed())
                                {
                                    if (leaseDec.action == MotionLeaseAction::AcquireNew
                                        || leaseDec.action == MotionLeaseAction::PreemptPrevious)
                                    {
                                        pendingOutboundLeaseClaim = true;
                                        pendingOutboundLeaseStartTsUs = motionLease.LeaseStartUnifiedTsUs();
                                        SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                                    }
                                    pollingController.RecordMouseActivity(static_cast<int64_t>(nowMs));
                                    coalescer.AddDelta(dx, dy, nowUs);
                                    if (coalescer.ShouldFlush(nowUs))
                                    {
                                        ScheduleAsyncFlushLocked(false);
                                    }
                                    else
                                    {
                                        ArmCoalesceTimerOnWorkerThread();
                                    }
                                }
                            }
                        }

                        // 隐患 5B 闭合：仅在非 PooledRemoteFocus 下记录 lastRelayedCursorX/Y，
                        // 防止停泊坐标污染导致经非 warpLocalCursor 路径返屏时合成千像素假推力。
                        if (sm.State() != KvmState::PooledRemoteFocus)
                        {
                            hasLastRelayedCursor = true;
                            lastRelayedCursorX = ev.x;
                            lastRelayedCursorY = ev.y;
                        }
                        else
                        {
                            hasLastRelayedCursor = false;
                        }
                        break;
                    }
                    case HookEventKind::MouseButton:
                    {
                        MouseButtonCode btn = MouseButtonCode::Left;
                        bool down = false;
                        if (!decodeRelayedButton(ev, btn, down))
                        {
                            break;
                        }
                        NoteLocalPhysicalInputAtomic();
                        POINT const pt{ static_cast<LONG>(ev.x), static_cast<LONG>(ev.y) };
                        KvmState const curState = sm.State();
                        uint8_t nextLocalBtnMask = localMouseButtonsMask;
                        if (down) nextLocalBtnMask |= MouseButtonMaskBit(btn);
                        else nextLocalBtnMask &= static_cast<uint8_t>(~MouseButtonMaskBit(btn));
                        bool calibrationHandled = false;

                        if (calActive && btn == MouseButtonCode::Left
                            && (curState == KvmState::Locked
                                || curState == KvmState::PooledLocalFocus
                                || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            auto const doneRect = ReadDonePillRect();
                            bool const inDonePillRect = !doneRect.IsEmpty() && doneRect.Contains(pt.x, pt.y);
                            if (localSeamDrag.active)
                            {
                                if (!down)
                                {
                                    double const finalDeltaMm = localSeamDrag.accumTangentPx
                                        * localSeamDrag.mmPerPixel
                                        * localSeamDrag.tangentSign;
                                    std::string finishedSeamId = localSeamDrag.seamId;
                                    int32_t const releaseInsetPx = ComputeCalibrationSeamReleaseInsetPx(localSeamDrag.dpiScale);
                                    POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                        localSeamDrag.boundsPx,
                                        localSeamDrag.edge,
                                        localSeamDrag.currentRailPt.x,
                                        localSeamDrag.currentRailPt.y,
                                        releaseInsetPx);
                                    localSeamDrag = {};
                                    PendingInjectOp relWarp{};
                                    relWarp.kind = PendingInjectKind::WarpAbsolute;
                                    relWarp.sessionId = 0;
                                    relWarp.x = static_cast<int32_t>(releasePt.x);
                                    relWarp.y = static_cast<int32_t>(releasePt.y);
                                    relWarp.enqueueUs = nowUs;
                                    EnqueueRemoteInject(relWarp);
                                    sm.SyncCursorAnchor(static_cast<double>(releasePt.x), static_cast<double>(releasePt.y));
                                    QueueCalibrationCursor(releasePt.x, releasePt.y, false);
                                    QueueCalibrationDragEnd(finishedSeamId, finalDeltaMm);
                                }
                                calibrationHandled = true;
                            }
                            else if (down && !inDonePillRect)
                            {
                                auto hit = HitTestBlueSeam(pt.x, pt.y, doneRect);
                                if (hit.has_value())
                                {
                                    localSeamDrag = {};
                                    localSeamDrag.active = true;
                                    localSeamDrag.seamId = hit->seamId;
                                    localSeamDrag.displayKey = hit->displayKey;
                                    localSeamDrag.boundsPx = hit->boundsPx;
                                    localSeamDrag.edge = hit->edge;
                                    localSeamDrag.axis = hit->axis;
                                    localSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    localSeamDrag.tangentSign = hit->tangentSign;
                                    localSeamDrag.dpiScale = LookupCalibrationDisplayDpiScale(hit->displayKey, hit->boundsPx);
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, pt.x, pt.y);
                                    localSeamDrag.anchorPt = startRail;
                                    localSeamDrag.currentRailPt = startRail;
                                    localSeamDrag.accumTangentPx = 0.0;
                                    PendingInjectOp startWarp{};
                                    startWarp.kind = PendingInjectKind::WarpAbsolute;
                                    startWarp.sessionId = 0;
                                    startWarp.x = static_cast<int32_t>(startRail.x);
                                    startWarp.y = static_cast<int32_t>(startRail.y);
                                    startWarp.enqueueUs = nowUs;
                                    EnqueueRemoteInject(startWarp);
                                    QueueCalibrationCursor(startRail.x, startRail.y, true);
                                    QueueCalibrationDragUpdate(hit->seamId, 0.0);
                                    calibrationHandled = true;
                                }
                            }
                        }

                        if (!calibrationHandled
                            && (curState == KvmState::PooledLocalFocus || curState == KvmState::ControlledByPeer))
                        {
                            auto const clk = CurrentClockSync();
                            int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                            auto const leaseDec = motionLease.TryAcquireOrContinue(
                                localHostId,
                                "windows",
                                EffectivePeerHostIdLocked(),
                                EffectivePeerOsLocked(),
                                unifiedTsUs,
                                eventMonoUs,
                                nextLocalBtnMask,
                                down,
                                clk.EpsilonUs(),
                                MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                            SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                            if (!leaseDec.Allowed() && leaseDec.action != MotionLeaseAction::IgnoreNonPhysical)
                            {
                                if (leaseDec.shouldBroadcastLeaseSync)
                                {
                                    BroadcastMotionLeaseSyncLocked();
                                }
                                bool const bypassSwallowForLeftUp = (btn == MouseButtonCode::Left && !down)
                                    && (reverseInboundCoordinator.IsActive()
                                        || physicalLeftDownInRemote
                                        || mouseLeftPassedToLocalOs);
                                if (!bypassSwallowForLeftUp)
                                {
                                    break;
                                }
                                localMouseButtonsMask = nextLocalBtnMask;
                            }
                            else
                            {
                                localMouseButtonsMask = nextLocalBtnMask;
                                if (leaseDec.shouldBroadcastLeaseSync)
                                {
                                    BroadcastMotionLeaseSyncLocked();
                                }
                            }
                        }
                        else if (curState == KvmState::Locked)
                        {
                            localMouseButtonsMask = nextLocalBtnMask;
                        }

                        if (!calibrationHandled && btn == MouseButtonCode::Left
                            && (curState == KvmState::Locked
                                || curState == KvmState::PooledLocalFocus
                                || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            if (reverseInboundCoordinator.IsActive())
                            {
                                if (!down)
                                {
                                    auto dec = reverseInboundCoordinator.OnPhysicalLeftUp();
                                    ApplyReverseInboundDecisionLocked(dec, pt, /*deferNetworkSend=*/true);
                                    physicalLeftDownInRemote = false;
                                    ResetLocalDragTrackingLocked();
                                    policyMayHaveChanged = true;
                                }
                            }
                            else if (down)
                            {
                                physicalLeftDownInRemote = false;
                                dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                dragCache.Invalidate();
                                dragMonitor.CancelAndInvalidateGesture();
                                mouseLeftPassedToLocalOs = true;
                                dragStartPt = returnWarpFence.IsPending() ? pendingWarpPt : pt;
                                dragStartMs = nowMs;
                                localDragThresholdMet = false;
                                activeDragGestureId = ++nextDragGestureId;
                            }
                            else
                            {
                                physicalLeftDownInRemote = false;
                                (void)dragCoordinator.ConsumePendingPhysicalLeftUp();
                                (void)reverseInboundCoordinator.ConsumePendingPhysicalLeftUp();
                                ResetLocalDragTrackingLocked();
                            }
                        }
                        else if (curState == KvmState::PooledRemoteFocus)
                        {
                            bool suppressRemoteLeftEvent = false;
                            if (btn == MouseButtonCode::Left)
                            {
                                if (!down && dragCoordinator.IsCrossedDragActive())
                                {
                                    auto d = dragCoordinator.OnPhysicalLeftUpWhileCrossed();
                                    ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                                    ResetLocalDragTrackingLocked();
                                    suppressRemoteLeftEvent = true;
                                }
                                else if (!down
                                    && (dragCoordinator.ConsumePendingPhysicalLeftUp()
                                        || reverseInboundCoordinator.ConsumePendingPhysicalLeftUp()))
                                {
                                    suppressRemoteLeftEvent = true;
                                }
                                else if (down && dragCoordinator.IsCrossedDragActive())
                                {
                                    suppressRemoteLeftEvent = true;
                                }
                                else if (!down && mouseLeftPassedToLocalOs)
                                {
                                    ResetLocalDragTrackingLocked();
                                    suppressRemoteLeftEvent = true;
                                }
                                else if (down)
                                {
                                    dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                    reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                    physicalLeftDownInRemote = true;
                                }
                                if (!down)
                                {
                                    physicalLeftDownInRemote = false;
                                }
                            }
                            if (!suppressRemoteLeftEvent)
                            {
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                auto const leaseDec = motionLease.TryAcquireOrContinue(
                                    localHostId,
                                    "windows",
                                    EffectivePeerHostIdLocked(),
                                    EffectivePeerOsLocked(),
                                    unifiedTsUs,
                                    eventMonoUs,
                                    nextLocalBtnMask,
                                    down,
                                    clk.EpsilonUs(),
                                    MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                                SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                                if (leaseDec.Allowed())
                                {
                                    localMouseButtonsMask = nextLocalBtnMask;
                                    if (leaseDec.action == MotionLeaseAction::AcquireNew
                                        || leaseDec.action == MotionLeaseAction::PreemptPrevious)
                                    {
                                        pendingOutboundLeaseClaim = true;
                                        pendingOutboundLeaseStartTsUs = motionLease.LeaseStartUnifiedTsUs();
                                        SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                                    }
                                    FlushCoalescerToOutboundLocked(nowUs, unifiedTsUs);
                                    PushOutboundInputLocked(KvmInputRecord::MakeMouseButton(btn, down), unifiedTsUs);
                                    ScheduleAsyncFlushLocked(false);
                                }
                            }
                        }
                        break;
                    }
                    case HookEventKind::MouseWheel:
                    {
                        if (ev.dx != 0 || ev.dy != 0)
                        {
                            NoteLocalPhysicalInputAtomic();
                        }
                        if (sm.State() == KvmState::PooledRemoteFocus)
                        {
                            int32_t const hUnits = ev.dx;
                            int32_t const vUnits = ev.dy;
                            if (hUnits != 0 || vUnits != 0)
                            {
                                auto const clk = CurrentClockSync();
                                int64_t const unifiedTsUs = LocalMonoToUnifiedUsLocked(eventMonoUs, clk);
                                auto const leaseDec = motionLease.TryAcquireOrContinue(
                                    localHostId,
                                    "windows",
                                    EffectivePeerHostIdLocked(),
                                    EffectivePeerOsLocked(),
                                    unifiedTsUs,
                                    eventMonoUs,
                                    localMouseButtonsMask,
                                    true,
                                    clk.EpsilonUs(),
                                    MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs()));
                                SyncMotionLeaseAndMergeAtomicsLocked(eventMonoUs);
                                if (leaseDec.Allowed())
                                {
                                    if (leaseDec.action == MotionLeaseAction::AcquireNew
                                        || leaseDec.action == MotionLeaseAction::PreemptPrevious)
                                    {
                                        pendingOutboundLeaseClaim = true;
                                        pendingOutboundLeaseStartTsUs = motionLease.LeaseStartUnifiedTsUs();
                                        SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                                    }
                                    FlushCoalescerToOutboundLocked(nowUs, unifiedTsUs);
                                    if (!outboundQueue.empty()
                                        && outboundQueue.back().rec.eventKind == InputEventKind::MouseWheel)
                                    {
                                        outboundQueue.back().rec.valX += hUnits;
                                        outboundQueue.back().rec.valY += vUnits;
                                    }
                                    else
                                    {
                                        PushOutboundInputLocked(
                                            KvmInputRecord::MakeMouseWheel(hUnits, vUnits, false),
                                            unifiedTsUs);
                                    }
                                    ScheduleAsyncFlushLocked(false);
                                }
                            }
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }

                stateChanged = (initialState != sm.State());
                nextState = sm.State();
                if (stateChanged || flushMessagePosted)
                {
                    flushMessagePosted = false;
                    out = CollectOutboundPayloadsLocked(false);
                }
            }

            SyncCursorShieldAndClipOnWorkerThreadUnlocked();
            if (deferredHaloPt.has_value())
            {
                overlay.MoveHaloToCursor(deferredHaloPt->x, deferredHaloPt->y);
            }
            if (deferredGlow.has_value())
            {
                if (deferredGlow->second)
                {
                    overlay.HideEdgeGlowImmediately();
                }
                else
                {
                    overlay.UpdateEdgeGlow(deferredGlow->first, /*immediateHide=*/false);
                }
            }

            if (!mergeInjectOps.empty())
            {
                EnqueueRemoteInjectBatch(mergeInjectOps);
            }
            if (shouldArmMergeTimer)
            {
                ArmKeyMergeTimerOnWorkerThread();
            }
            if (!out.Empty())
            {
                DisarmCoalesceTimerOnWorkerThread();
                DispatchOutboundPayloadsUnlocked(out);
            }
            if (stateChanged && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(nextState);
            }
            if (!relayedBrightnessEvents.empty() && relayedBrightnessCb)
            {
                for (auto const& bev : relayedBrightnessEvents)
                {
                    relayedBrightnessCb(bev.direction, bev.isRepeat, bev.released);
                }
            }
            if (!relayedVolumeEvents.empty() && relayedVolumeCb)
            {
                for (auto const& vev : relayedVolumeEvents)
                {
                    relayedVolumeCb(vev.vk, vev.isRepeat, vev.isRemoteFocus);
                }
            }
            if (!passthroughVkKeys.empty())
            {
                for (auto const& [passVk, passDown] : passthroughVkKeys)
                {
                    INPUT in{};
                    in.type = INPUT_KEYBOARD;
                    in.ki.wVk = passVk;
                    in.ki.dwFlags = passDown ? 0u : KEYEVENTF_KEYUP;
                    in.ki.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                    NoteSyntheticSendInputAtomic();
                    (void)SendInput(1, &in, sizeof(INPUT));
                    NoteSyntheticSendInputAtomic();
                }
            }
            if (stateChanged || policyMayHaveChanged)
            {
                SyncCapturePolicyToService(/*force=*/false);
            }
        }

        static LRESULT CALLBACK WorkerWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (msg == WM_NCCREATE)
            {
                auto* cs = reinterpret_cast<CREATESTRUCTW const*>(lParam);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return TRUE;
            }
            if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

            switch (msg)
            {
            case kMsgApplyVisual:
            {
                if (self->atomicCalibrationActive.load(std::memory_order_acquire))
                {
                    self->haloVisibleHint.store(false, std::memory_order_release);
                    self->overlay.HideImmediately();
                    return 0;
                }
                PortalVisualState vis{};
                bool showDrag = false;
                ClipboardSync::DragFileIconKind dragIcon = ClipboardSync::DragFileIconKind::Generic;
                int dragCount = 0;
                {
                    std::lock_guard lock(self->stateMutex);
                    vis = self->pendingVisual;
                    if (self->remoteDragVisualActive && IsLocalFocusReceivableState(self->sm.State()))
                    {
                        // 1) 正向 Mac->Win 入站拖拽浮标
                        showDrag = true;
                        dragIcon = self->remoteDragIconKind;
                        dragCount = self->remoteDragItemCount;
                    }
                    else if (IsLocalFocusReceivableState(self->sm.State())
                        && self->sm.IsEffectiveCrossingOpen()
                        && self->remoteInjectedLeftDown
                        && self->dragCache.HasValidCandidate(self->remoteDragGestureId))
                    {
                        // 2) 反向 Win->Mac 拖出文件徽标 + Glacier Teal 返回接缝
                        if (auto cand = self->dragCache.GetIfMatches(self->remoteDragGestureId))
                        {
                            showDrag = true;
                            dragIcon = cand->iconKind;
                            dragCount = cand->itemCount;
                        }
                    }
                    else if (self->sm.State() == KvmState::ArmedLocal
                        && vis.mode == PortalVisualMode::ArmedJade
                        && self->reverseInboundCoordinator.IsActive())
                    {
                        // 3) 对称主控端反向入站（Mac->Win 主控）文件徽标
                        if (auto const& payload = self->reverseInboundCoordinator.Payload())
                        {
                            showDrag = true;
                            dragIcon = payload->iconKind;
                            dragCount = (std::max)(1, payload->itemCount);
                        }
                    }
                    else if (self->sm.State() == KvmState::ArmedLocal
                        && vis.mode == PortalVisualMode::ArmedJade
                        && self->mouseLeftPassedToLocalOs
                        && self->dragCache.HasValidCandidate(self->activeDragGestureId))
                    {
                        // 4) 正向 Win(主控)->Mac 拖出文件徽标
                        if (auto cand = self->dragCache.GetIfMatches(self->activeDragGestureId))
                        {
                            showDrag = true;
                            dragIcon = cand->iconKind;
                            dragCount = cand->itemCount;
                        }
                    }
                }
                POINT cur{};
                GetCursorPos(&cur);
                if (showDrag)
                {
                    self->haloVisibleHint.store(true, std::memory_order_release);
                    self->overlay.ShowArmedDragWithSeam(vis, cur.x, cur.y, dragIcon, dragCount);
                }
                else
                {
                    // Toggle 模式无常态跟手药丸：仅在拖拽徽标激活时点亮 haloVisibleHint，确保 1000Hz 无锁快路径零干扰
                    self->haloVisibleHint.store(false, std::memory_order_release);
                    self->overlay.UpdateVisual(vis, cur.x, cur.y);
                }
                return 0;
            }
            case kMsgUpdateEdgeGlow:
            {
                EdgeGlowVisual gv{};
                bool immediateHide = false;
                {
                    std::lock_guard<std::mutex> lk(self->edgeGlowPostMutex);
                    gv = self->pendingEdgeGlow;
                    immediateHide = self->pendingEdgeGlowImmediateHide;
                    self->pendingEdgeGlowDirty = false;
                }
                if (self->atomicCalibrationActive.load(std::memory_order_acquire))
                {
                    self->overlay.HideEdgeGlowImmediately();
                }
                else
                {
                    self->overlay.UpdateEdgeGlow(gv, immediateHide);
                }
                return 0;
            }
            case kMsgShowCrossingToast:
            {
                std::optional<CrossingToastRequest> req;
                {
                    std::lock_guard<std::mutex> lk(self->toastPostMutex);
                    req = std::move(self->pendingToastRequest);
                    self->pendingToastRequest.reset();
                }
                if (req.has_value() && !req->title.empty())
                {
                    self->overlay.ShowCrossingNotification(req->title, req->subtitle, req->active, req->isWarning);
                }
                return 0;
            }
            case kMsgApplyCursorLock:
            {
                bool shouldSyncShieldClip = false;
                {
                    std::lock_guard lock(self->stateMutex);
                    bool const stateWantsLock = self->pendingLockState.load(std::memory_order_acquire)
                        && (self->sm.State() == KvmState::PooledRemoteFocus);
                    if ((wParam == 0 || wParam == 3) && stateWantsLock)
                    {
                        // 迟到的旧解锁/围栏收尾消息遇上已重新进入 PooledRemoteFocus：忽略旧解锁，绝不破坏当前远端停泊锁
                        return 0;
                    }
                    bool wantLock = (wParam == 1 || wParam == 2) && stateWantsLock;
                    bool parkSafe = (wParam == 2) || self->dragCoordinator.IsCrossedDragActive();
                    bool restorePrePark = (!wantLock) && (wParam == 3);
                    self->ApplyCursorLockOnWorkerThread(
                        wantLock,
                        parkSafe,
                        restorePrePark,
                        nullptr,
                        self->pendingParkSourceDisplay,
                        self->pendingParkExitEdge,
                        self->pendingParkIsInternalLocalSeam);
                    shouldSyncShieldClip = true;
                }
                if (shouldSyncShieldClip)
                {
                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                }
                return 0;
            }
            case kMsgSyncCursorShield:
            {
                {
                    std::lock_guard lock(self->stateMutex);
                    self->shieldClipMsgPosted = false;
                }
                self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                return 0;
            }
            case kMsgDragProbeReady:
            {
                std::optional<LocalDragCandidateIndex> result;
                {
                    std::lock_guard<std::mutex> lk(self->dragProbeResultMutex);
                    result = std::move(self->pendingDragProbeResult);
                    self->pendingDragProbeResult.reset();
                }
                if (!result.has_value())
                {
                    return 0;
                }
                bool refreshVisual = false;
                OutboundNetworkBatch out{};
                {
                    std::lock_guard lock(self->stateMutex);
                    if (result->gestureId == self->activeDragGestureId && self->mouseLeftPassedToLocalOs)
                    {
                        self->dragCache.StoreResult(*result);
                        if (result->valid)
                        {
                            self->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[DRAG-FWD] local_probe_hit gesture=" + std::to_string(result->gestureId)
                                + " count=" + std::to_string(result->itemCount)
                                + " icon=" + ClipboardSync::DragFileIconKindToString(result->iconKind));
                            if (self->sm.State() == KvmState::ArmedLocal)
                            {
                                refreshVisual = true;
                            }
                            else if (self->sm.State() == KvmState::CrossedToPeer && !self->dragCoordinator.IsCrossedDragActive())
                            {
                                self->PromoteCrossedDragIfReadyLocked(
                                    /*onHookThread=*/true,
                                    nullptr,
                                    self->pendingParkSourceDisplay,
                                    self->pendingParkExitEdge,
                                    self->pendingParkIsInternalLocalSeam);
                                out = self->CollectOutboundPayloadsLocked(false);
                            }
                        }
                        // 无论探测命中或落空（inFlight 结束需立即清除 0x0004），均即时刷新服务侧策略
                        self->EnqueueCapturePolicyToServiceLocked();
                    }
                    else if (result->gestureId == self->remoteDragGestureId && self->remoteInjectedLeftDown)
                    {
                        self->dragCache.StoreResult(*result);
                        if (result->valid)
                        {
                            self->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[DRAG-REV] remote_probe_hit gesture=" + std::to_string(result->gestureId)
                                + " count=" + std::to_string(result->itemCount)
                                + " icon=" + ClipboardSync::DragFileIconKindToString(result->iconKind));
                            if (IsLocalFocusReceivableState(self->sm.State()) && self->sm.IsEffectiveCrossingOpen())
                            {
                                refreshVisual = true;
                            }
                        }
                    }
                    if (out.Empty() && !self->pendingLogQueue.empty())
                    {
                        out = self->CollectOutboundPayloadsLocked(false);
                    }
                }
                self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                if (!out.Empty())
                {
                    self->DispatchOutboundPayloadsUnlocked(out);
                }
                if (refreshVisual && self->workerHwnd)
                {
                    PostMessageW(self->workerHwnd, kMsgApplyVisual, 0, 0);
                }
                return 0;
            }
            case kMsgWarpCursor:
            {
                PendingWarpItem item{};
                bool hasItem = false;
                {
                    std::lock_guard lock(self->stateMutex);
                    if (!self->pendingWarpQueue.empty())
                    {
                        uint64_t maxQueuedSeq = 0ULL;
                        for (auto const& queued : self->pendingWarpQueue)
                        {
                            if (queued.seq > maxQueuedSeq)
                            {
                                maxQueuedSeq = queued.seq;
                            }
                        }
                        item = self->pendingWarpQueue.back();
                        item.seq = (std::max)(item.seq, maxQueuedSeq);
                        self->pendingWarpQueue.clear();
                        hasItem = true;
                    }
                    if (self->localCursorLocked && self->sm.State() != KvmState::CrossedToPeer)
                    {
                        self->ApplyCursorLockOnWorkerThread(false);
                    }
                }
                self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                if (!hasItem)
                {
                    // 已被更晚的 Warp 合并消费，直接返回避免回跳到旧坐标
                    return 0;
                }
                // 彻底无 SetCursorPos 回退：绝对坐标 SendInput（带 0x4D494453ULL 标签）交由 injectThread 执行
                if (self->overlay.IsVisible())
                {
                    self->overlay.MoveHaloToCursor(item.x, item.y);
                }
                {
                    std::lock_guard lock(self->stateMutex);
                    if (IsLocalFocusReceivableState(self->sm.State()))
                    {
                        self->sm.SyncCursorAnchor(static_cast<double>(item.x), static_cast<double>(item.y));
                    }
                }
                PendingInjectOp warpOp{};
                warpOp.kind = PendingInjectKind::WarpAbsolute;
                warpOp.sessionId = 0;
                warpOp.x = static_cast<int32_t>(item.x);
                warpOp.y = static_cast<int32_t>(item.y);
                warpOp.enqueueUs = MonotonicNowUs();
                warpOp.returnWarpSeq = item.seq;
                self->EnqueueRemoteInject(warpOp);
                return 0;
            }
            case kMsgArmKeyMergeTimer:
            {
                self->ArmKeyMergeTimerOnWorkerThread();
                return 0;
            }
            case kMsgRefreshHooks:
            {
                self->SyncHookInstallation();
                return 0;
            }
            case kMsgMoveHalo:
            {
                int cx = static_cast<int>(static_cast<intptr_t>(wParam));
                int cy = static_cast<int>(static_cast<intptr_t>(lParam));
                self->overlay.MoveHaloToCursor(cx, cy);
                return 0;
            }
            case kMsgFlushOutbound:
            {
                OutboundNetworkBatch out{};
                {
                    std::lock_guard lock(self->stateMutex);
                    self->flushMessagePosted = false;
                    out = self->CollectOutboundPayloadsLocked(false);
                }
                self->DisarmCoalesceTimerOnWorkerThread();
                self->DispatchOutboundPayloadsUnlocked(out);
                return 0;
            }
            case kMsgFlushCalibrationEvents:
            {
                self->FlushCalibrationEventsOnWorkerThread();
                return 0;
            }
            case kMsgProcessRelayedHooks:
            {
                self->ProcessRelayedHookEventsOnWorkerThread();
                return 0;
            }
            case kMsgMouseSourceChanged:
                if (self->callbacks.onMouseSourceChanged) self->callbacks.onMouseSourceChanged();
                return 0;
            case kMsgSyncServicePolicy:
            {
                self->SyncCapturePolicyToService(/*force=*/false);
                return 0;
            }
            case kMsgServiceStatusChanged:
            {
                bool const nowConnected = (wParam != 0);
                if (!nowConnected)
                {
                    {
                        std::lock_guard<std::mutex> rlk(self->relayedHookMutex);
                        self->relayedHookQueue.clear();
                        self->relayedHookPostPending = false;
                    }

                    OutboundNetworkBatch out{};
                    bool stateChanged = false;
                    KvmState nextState = KvmState::Locked;
                    {
                        std::lock_guard<std::mutex> lock(self->stateMutex);
                        self->hasLastRelayedCursor = false;
                        self->returnWarpFence.Reset();
                        self->returnWarpGate.Reset();
                        KvmState const prev = self->sm.State();
                        if (prev == KvmState::CrossedToPeer)
                        {
                            self->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                            self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                            self->ClearAllHeldAndDragInputsLocked();
                            auto fx = self->sm.OnAbortOrDisconnect("input_service_disconnected");
                            self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            self->OnSessionTransitionLocked(prev, self->sm.State());
                            self->ApplyCursorLockOnWorkerThread(false);
                            self->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Warn,
                                "[KVM] 系统输入服务已断开，已解锁光标并恢复本机控制与本地钩子");
                            out = self->CollectOutboundPayloadsLocked(false);
                            stateChanged = (prev != self->sm.State());
                            nextState = self->sm.State();
                        }
                        else if (self->cursorShieldVisible && !self->localCursorLocked)
                        {
                            self->CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/false, MonotonicNowMs());
                        }
                    }
                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                    if (!out.Empty())
                    {
                        self->DispatchOutboundPayloadsUnlocked(out);
                    }
                    if (stateChanged && self->callbacks.onStateChanged)
                    {
                        self->callbacks.onStateChanged(nextState);
                    }
                    self->SyncHookInstallation();
                }
                else
                {
                    self->SyncHookInstallation();
                    self->SyncCapturePolicyToService(/*force=*/true);
                }
                return 0;
            }
            case WM_TIMER:
            {
                if (wParam == kTimerFlushCoalescer
                    && self->atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::CrossedToPeer))
                {
                    return 0;
                }
                if (wParam == kTimerWatchdog)
                {
                    bool const localReceivable = IsLocalFocusReceivableState(
                        static_cast<KvmState>(self->atomicState.load(std::memory_order_acquire)));
                    uint64_t const reevalAt = self->atomicPendingCalibrationAutoPoolReevalAtMs.load(std::memory_order_acquire);
                    if (!localReceivable && (reevalAt == 0ULL || MonotonicNowMs() < reevalAt))
                    {
                        return 0;
                    }
                }
                OutboundNetworkBatch out{};
                std::vector<PendingInjectOp> mergeInjectOps;
                bool stateChanged = false;
                KvmState nextState = KvmState::Locked;
                {
                    std::lock_guard lock(self->stateMutex);
                    if (wParam == kTimerFlushCoalescer)
                    {
                        if (self->sm.State() == KvmState::PooledRemoteFocus
                            && self->coalescer.ShouldFlush(MonotonicNowUs()))
                        {
                            out = self->CollectOutboundPayloadsLocked(false);
                        }
                    }
                    else if (wParam == kTimerKeepalive)
                    {
                        uint64_t nowMs = MonotonicNowMs();
                        if ((self->cursorShieldVisible || self->returnWarpFence.IsPending()) && !self->localCursorLocked)
                        {
                            bool fenceTimedOut = false;
                            if (!self->returnWarpFence.ShouldBlockHardwareMove(nowMs, &fenceTimedOut))
                            {
                                self->CompleteDeferredCursorUnlockOnWorkerThread(fenceTimedOut, nowMs);
                            }
                        }
                        int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                        self->DrainKeyMergeQueueLocked(nowQpcUs, mergeInjectOps);
                        self->SyncMotionLeaseAndMergeAtomicsLocked(nowQpcUs);
                        if (self->atomicCalibrationEscPendingUp.load(std::memory_order_acquire)
                            && !self->calibrationEscInterceptor.IsPendingUp(static_cast<int64_t>(nowMs)))
                        {
                            self->atomicCalibrationEscPendingUp.store(false, std::memory_order_release);
                            if (self->workerHwnd)
                            {
                                PostMessageW(self->workerHwnd, kMsgRefreshHooks, 0, 0);
                            }
                        }
                        KvmState prev = self->sm.State();
                        if (prev != KvmState::Locked || self->HeldInputsHasAny())
                        {
                            self->ReconcilePhysicalHeldInputsLocked(nowMs, /*deferNetworkSend=*/true);
                            if (prev != self->sm.State())
                            {
                                stateChanged = true;
                                nextState = self->sm.State();
                            }
                        }
                        if (self->pollingController.TryApplyPendingOnIdle(static_cast<int64_t>(nowMs)))
                        {
                            uint64_t const newWinUs = self->pollingController.ActiveWindowUs();
                            self->coalescer.SetWindowUs(newWinUs);
                            self->atomicCoalesceWindowUs.store(newWinUs, std::memory_order_release);
                            self->SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                            self->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[KVM-TEL] polling_tier=" + std::string(self->pollingController.ActiveTierLabel())
                                + " reason=" + self->pollingController.LastTransitionReason() + " (idle_gap)");
                        }
                        if (self->sm.State() == KvmState::CrossedToPeer)
                        {
                            if (nowMs >= self->lastSentBatchMs && (nowMs - self->lastSentBatchMs) >= kKeepaliveIntervalMs)
                            {
                                self->pendingForceKeepalive = true;
                            }
                        }
                        if (self->reverseSourceCoordinator.IsActive())
                        {
                            auto revTimeout = self->reverseSourceCoordinator.TickTimeout(nowMs);
                            if (revTimeout.kind != ReverseSourceDragActionKind::None)
                            {
                                self->ApplyReverseSourceDecisionLocked(revTimeout, "timeout", /*deferNetworkSend=*/false);
                            }
                        }
                        if (self->reverseInboundCoordinator.IsPending())
                        {
                            auto pendTimeout = self->reverseInboundCoordinator.TickPendingTimeout(nowMs);
                            if (pendTimeout.kind != ReverseInboundDragActionKind::None)
                            {
                                self->ApplyReverseInboundDecisionLocked(pendTimeout, std::nullopt, /*deferNetworkSend=*/false);
                            }
                        }
                        if (!self->pendingControlJsonQueue.empty()
                            || !self->pendingLogQueue.empty()
                            || !self->pendingDragTokenAuths.empty()
                            || !self->pendingDragTokenRevokes.empty()
                            || !self->pendingSafeCancels.empty()
                            || !self->pendingReverseInboundCommits.empty()
                            || self->pendingClearRemoteDragSession
                            || self->pendingForceKeepalive
                            || !self->outboundQueue.empty())
                        {
                            out = self->CollectOutboundPayloadsLocked(false);
                        }
                    }
                    else if (wParam == kTimerWatchdog)
                    {
                        uint64_t const nowMonoMs = MonotonicNowMs();
                        KvmState prev = self->sm.State();
                        if (IsLocalFocusReceivableState(prev))
                        {
                            uint32_t expiredSid = self->sm.ActiveSessionId();
                            auto fx = self->sm.TickWatchdog(nowMonoMs, self->CanonicalNowMsLocked());
                            if (prev != self->sm.State())
                            {
                                self->returnWarpFence.Reset();
                                self->QueueAsyncLogLocked(
                                    MiDisplay::LogLevel::Warn,
                                    "Soft KVM 会话看门狗超时 (#" + std::to_string(expiredSid)
                                    + " > " + std::to_string(kWatchdogTimeoutMs) + "ms)，已释放粘键并回发 emergency_reclaim 解锁对端");
                            }
                            self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            self->OnSessionTransitionLocked(prev, self->sm.State());
                            if (prev != self->sm.State())
                            {
                                if (self->cursorShieldVisible && !self->localCursorLocked)
                                {
                                    self->CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/false, nowMonoMs);
                                }
                                stateChanged = true;
                                nextState = self->sm.State();
                            }
                            else if (IsLocalFocusReceivableState(self->sm.State())
                                && (self->sm.State() == KvmState::ControlledByPeer
                                    || self->motionLease.IsHeldByOther(self->localHostId, PeerProtocol::MonotonicNowUs())))
                            {
                                // 看门狗 100ms 兜底检测 UAC / Winlogon 安全桌面：
                                // 接入 DesktopSwitchPolicy —— 系统输入服务在线且已附着当前输入桌面时抑制旧版误弹回！
                                bool const svcConnected = self->atomicServiceConnected.load(std::memory_order_acquire);
                                bool const svcDesktopAttached = self->atomicServiceDesktopAttached.load(std::memory_order_acquire);
                                auto const svcDesktopKind = static_cast<MiDisplay::InputService::DesktopKind>(
                                    self->atomicServiceDesktopKind.load(std::memory_order_acquire));
                                if (!MiDisplay::InputService::DesktopSwitchPolicy::ShouldAllowLegacySecureDesktopEscape(
                                        svcConnected, svcDesktopAttached, svcDesktopKind))
                                {
                                    self->watchdogSecureDesktopDetector.Reset();
                                }
                                else
                                {
                                    POINT probePt{};
                                    bool const cursorOk = (GetCursorPos(&probePt) != FALSE);
                                    bool const deskOk = IsInputDesktopAccessible();
                                    if (self->watchdogSecureDesktopDetector.Observe(
                                            KvmState::ControlledByPeer,
                                            cursorOk,
                                            deskOk,
                                            nowMonoMs))
                                    {
                                        KvmState const prevEsc = self->sm.State();
                                        self->returnWarpFence.Reset();
                                        self->AbortSuspendedReverseSourceDragLocked("secure_desktop_uac", /*deferNetworkSend=*/true);
                                        auto escFx = self->sm.OnControlledDesktopInaccessible(
                                            static_cast<uint64_t>(self->CanonicalNowMsLocked()),
                                            nowMonoMs,
                                            "secure_desktop_uac");
                                        self->QueueAsyncLogLocked(
                                            MiDisplay::LogLevel::Warn,
                                            "[KVM] 看门狗检测到受控端 UAC/Winlogon 安全桌面不可达，自动弹回控制权至主控机");
                                        self->ExecuteEffectsLocked(escFx, /*deferNetworkSend=*/true);
                                        self->OnSessionTransitionLocked(prevEsc, self->sm.State());
                                        if (self->cursorShieldVisible && !self->localCursorLocked)
                                        {
                                            self->CompleteDeferredCursorUnlockOnWorkerThread(/*timedOut=*/false, nowMonoMs);
                                        }
                                        if (prevEsc != self->sm.State())
                                        {
                                            stateChanged = true;
                                            nextState = self->sm.State();
                                        }
                                    }
                                }
                            }
                        }
                        if (self->pendingCalibrationAutoPoolReevalAtMs > 0ULL
                            && nowMonoMs >= self->pendingCalibrationAutoPoolReevalAtMs)
                        {
                            self->pendingCalibrationAutoPoolReevalAtMs = 0ULL;
                            self->atomicPendingCalibrationAutoPoolReevalAtMs.store(0ULL, std::memory_order_release);
                            if (!self->calibrationActiveFlag
                                && self->config.enabled
                                && self->sm.State() == KvmState::Locked
                                && nowMonoMs >= self->autoPoolBackoffUntilMs)
                            {
                                KvmState const beforeReeval = self->sm.State();
                                self->ProbeLocalPhysicalInputFromOsLocked(nowMonoMs);
                                auto autoFx = self->sm.ReconcileAutoPool(
                                    static_cast<int64_t>(nowMonoMs),
                                    self->CanonicalNowMsLocked());
                                if (Impl::HasStateMachineEffects(autoFx, beforeReeval != self->sm.State()))
                                {
                                    self->QueueAsyncLogLocked(
                                        MiDisplay::LogLevel::Info,
                                        "Soft KVM 实屏校准冷却结束，已重新自动进入共享池");
                                    self->ExecuteEffectsLocked(autoFx, /*deferNetworkSend=*/true);
                                    self->OnSessionTransitionLocked(beforeReeval, self->sm.State());
                                    if (beforeReeval != self->sm.State())
                                    {
                                        stateChanged = true;
                                        nextState = self->sm.State();
                                    }
                                }
                            }
                        }
                        if (!self->pendingControlJsonQueue.empty()
                            || !self->pendingLogQueue.empty()
                            || !self->pendingDragTokenRevokes.empty()
                            || !self->pendingSafeCancels.empty()
                            || self->pendingClearRemoteDragSession
                            || self->pendingCrossingModeNotify
                            || self->pendingPooledClockRateNotify)
                        {
                            out = self->CollectOutboundPayloadsLocked(false);
                        }
                    }
                }
                self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                if (!mergeInjectOps.empty())
                {
                    self->EnqueueRemoteInjectBatch(mergeInjectOps);
                }
                self->DispatchOutboundPayloadsUnlocked(out);
                if (stateChanged && self->callbacks.onStateChanged)
                {
                    self->callbacks.onStateChanged(nextState);
                }
                return 0;
            }
            case WM_WTSSESSION_CHANGE:
            {
                if (wParam == WTS_SESSION_LOCK)
                {
                    self->atomicWtsSessionLocked.store(true, std::memory_order_release);
                    bool const svcConnected = self->atomicServiceConnected.load(std::memory_order_acquire);
                    bool notifyCalAbort = false;
                    bool needServiceUnlock = false;
                    bool needServiceSweep = false;
                    KvmState prevState = KvmState::Locked;
                    KvmState nextState = KvmState::Locked;
                    OutboundNetworkBatch out{};
                    {
                        std::lock_guard lock(self->stateMutex);
                        self->returnWarpFence.Reset();
                        self->SyncSessionSecurityStateToSmLocked();
                        prevState = self->sm.State();
                        auto const lockAction = MiDisplay::InputService::DesktopSwitchPolicy::EvaluateSessionLock(
                            prevState == KvmState::PooledRemoteFocus,
                            IsLocalFocusReceivableState(prevState),
                            svcConnected);

                        if (lockAction.unlockAndAbortController)
                        {
                            if (self->calibrationActiveFlag)
                            {
                                self->localSeamDrag = {};
                                notifyCalAbort = true;
                            }
                            self->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                            self->AbortSuspendedReverseSourceDragLocked("session_lock", /*deferNetworkSend=*/false);
                            self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                            self->ClearAllHeldAndDragInputsLocked();
                            auto fx = self->sm.OnAbortOrDisconnect("session_lock");
                            self->ExecuteEffectsLocked(fx);
                            self->OnSessionTransitionLocked(prevState, self->sm.State());
                            self->ApplyCursorLockOnWorkerThread(false);
                            needServiceUnlock = svcConnected;
                        }
                        else if (IsLocalFocusReceivableState(prevState))
                        {
                            if (lockAction.abortDragAndCalibration)
                            {
                                if (self->calibrationActiveFlag)
                                {
                                    self->localSeamDrag = {};
                                    notifyCalAbort = true;
                                }
                                self->AbortSuspendedReverseSourceDragLocked("session_lock", /*deferNetworkSend=*/false);
                                self->ResetRemoteDragTrackingLocked(/*invalidateCache=*/true);
                            }
                            if (lockAction.sendKeyUpSweep)
                            {
                                self->RunLocalKeyUpSweepLocked(/*preserveLeftButton=*/false);
                                needServiceSweep = svcConnected;
                            }
                            if (lockAction.abortControlledSession)
                            {
                                self->ClearAllHeldAndDragInputsLocked();
                                auto fx = self->sm.OnAbortOrDisconnect("session_lock");
                                self->ExecuteEffectsLocked(fx);
                                self->OnSessionTransitionLocked(prevState, self->sm.State());
                                self->ApplyCursorLockOnWorkerThread(false);
                            }
                            else
                            {
                                self->QueueAsyncLogLocked(
                                    MiDisplay::LogLevel::Info,
                                    "[KVM] 检测到系统锁屏（系统输入服务在线），已执行防粘键扫尾并保持受控会话以支持跨屏解锁");
                            }
                        }
                        else
                        {
                            if (self->calibrationActiveFlag)
                            {
                                self->localSeamDrag = {};
                                notifyCalAbort = true;
                            }
                            self->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                            self->AbortSuspendedReverseSourceDragLocked("session_lock", /*deferNetworkSend=*/false);
                            self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                            self->ClearAllHeldAndDragInputsLocked();
                            if (!svcConnected)
                            {
                                auto fx = self->sm.OnAbortOrDisconnect("session_lock");
                                self->ExecuteEffectsLocked(fx);
                                self->OnSessionTransitionLocked(prevState, self->sm.State());
                                self->ApplyCursorLockOnWorkerThread(false);
                            }
                        }
                        out = self->CollectOutboundPayloadsLocked(false);
                        nextState = self->sm.State();
                    }
                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                    if (needServiceUnlock)
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
                        self->SyncCapturePolicyToService(/*force=*/false);
                    }
                    if (needServiceSweep)
                    {
                        NoteSyntheticSendInputAtomic();
                        (void)self->inputServiceClient.SendKeyUpSweep(0);
                    }
                    if (!out.Empty())
                    {
                        self->DispatchOutboundPayloadsUnlocked(out);
                    }
                    self->NotifyStateChangedIfNeeded(prevState, nextState);
                    if (notifyCalAbort && self->callbacks.onCalibrationAbortRequested)
                    {
                        self->callbacks.onCalibrationAbortRequested("abort_safety");
                    }
                }
                else if (wParam == WTS_SESSION_UNLOCK)
                {
                    self->atomicWtsSessionLocked.store(false, std::memory_order_release);
                    std::lock_guard lock(self->stateMutex);
                    self->SyncSessionSecurityStateToSmLocked();
                }
                else if (wParam == WTS_CONSOLE_DISCONNECT || wParam == WTS_REMOTE_DISCONNECT)
                {
                    bool notifyCalAbort = false;
                    KvmState prevState = KvmState::Locked;
                    KvmState nextState = KvmState::Locked;
                    OutboundNetworkBatch out{};
                    {
                        std::lock_guard lock(self->stateMutex);
                        self->returnWarpFence.Reset();
                        if (self->calibrationActiveFlag)
                        {
                            self->localSeamDrag = {};
                            notifyCalAbort = true;
                        }
                        prevState = self->sm.State();
                        self->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                        self->AbortSuspendedReverseSourceDragLocked("session_lock", /*deferNetworkSend=*/false);
                        self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                        self->ClearAllHeldAndDragInputsLocked();
                        auto fx = self->sm.OnAbortOrDisconnect("session_lock");
                        self->ExecuteEffectsLocked(fx);
                        self->OnSessionTransitionLocked(prevState, self->sm.State());
                        self->ApplyCursorLockOnWorkerThread(false);
                        out = self->CollectOutboundPayloadsLocked(false);
                        nextState = self->sm.State();
                    }
                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                    if (self->atomicServiceConnected.load(std::memory_order_acquire))
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
                        NoteSyntheticSendInputAtomic();
                        (void)self->inputServiceClient.SendKeyUpSweep(0);
                        self->SyncCapturePolicyToService(/*force=*/false);
                    }
                    if (!out.Empty())
                    {
                        self->DispatchOutboundPayloadsUnlocked(out);
                    }
                    self->NotifyStateChangedIfNeeded(prevState, nextState);
                    if (notifyCalAbort && self->callbacks.onCalibrationAbortRequested)
                    {
                        self->callbacks.onCalibrationAbortRequested("abort_safety");
                    }
                }
                return 0;
            }
            case WM_POWERBROADCAST:
            {
                if (wParam == PBT_APMSUSPEND)
                {
                    bool notifyCalAbort = false;
                    KvmState prevState = KvmState::Locked;
                    KvmState nextState = KvmState::Locked;
                    OutboundNetworkBatch out{};
                    {
                        std::lock_guard lock(self->stateMutex);
                        self->returnWarpFence.Reset();
                        if (self->calibrationActiveFlag)
                        {
                            self->localSeamDrag = {};
                            notifyCalAbort = true;
                        }
                        prevState = self->sm.State();
                        self->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                        self->AbortSuspendedReverseSourceDragLocked("power_suspend", /*deferNetworkSend=*/false);
                        self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                        self->ClearAllHeldAndDragInputsLocked();
                        auto fx = self->sm.OnAbortOrDisconnect("power_suspend");
                        self->ExecuteEffectsLocked(fx);
                        self->OnSessionTransitionLocked(prevState, self->sm.State());
                        self->ApplyCursorLockOnWorkerThread(false);
                        out = self->CollectOutboundPayloadsLocked(false);
                        nextState = self->sm.State();
                    }
                    self->SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                    if (self->atomicServiceConnected.load(std::memory_order_acquire))
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
                        NoteSyntheticSendInputAtomic();
                        (void)self->inputServiceClient.SendKeyUpSweep(0);
                        self->SyncCapturePolicyToService(/*force=*/false);
                    }
                    if (!out.Empty())
                    {
                        self->DispatchOutboundPayloadsUnlocked(out);
                    }
                    self->NotifyStateChangedIfNeeded(prevState, nextState);
                    if (notifyCalAbort && self->callbacks.onCalibrationAbortRequested)
                    {
                        self->callbacks.onCalibrationAbortRequested("abort_safety");
                    }
                }
                return TRUE;
            }
            default:
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }

        void NotePeerIdentityLocked(
            std::string_view hostId,
            std::string_view os,
            std::string_view displayName = {})
        {
            std::string const normOs = PeerProtocol::NormalizeOsTag(os);
            if (!hostId.empty())
            {
                if (!peerHostId.empty() && peerHostId != hostId && normOs.empty())
                {
                    peerOs.clear();
                }
                peerHostId = std::string(hostId);
            }
            if (!normOs.empty())
            {
                peerOs = normOs;
            }
            if (!displayName.empty())
            {
                peerDisplayName = std::string(displayName);
            }
            bool const nextSwap = ShouldSwapModifiersWithPeerLocked();
            if (config.swapCmdCtrl != nextSwap)
            {
                config.swapCmdCtrl = nextSwap;
                sm.Configure(config, localHostId);
            }
        }

        void NotePeerTopologyLocked(
            std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
            PeerProtocol::UnifiedWorkspaceLayout const* unifiedLayout = nullptr)
        {
            std::string resolvedHostId;
            std::string resolvedOs;
            std::string resolvedName;
            if (peerTopology)
            {
                resolvedHostId = peerTopology->hostId;
                resolvedOs = PeerProtocol::NormalizeOsTag(peerTopology->os);
                resolvedName = peerTopology->hostName;
            }
            if ((resolvedOs.empty() || resolvedHostId.empty() || resolvedName.empty()) && unifiedLayout != nullptr)
            {
                for (auto const& disp : unifiedLayout->displays)
                {
                    if (!disp.hostId.empty() && disp.hostId != localHostId)
                    {
                        if (resolvedHostId.empty()) resolvedHostId = disp.hostId;
                        std::string const dispOs = PeerProtocol::NormalizeOsTag(disp.hostOs);
                        if (resolvedOs.empty() && !dispOs.empty()) resolvedOs = dispOs;
                        if (resolvedName.empty() && !disp.hostName.empty()) resolvedName = disp.hostName;
                        if (!resolvedHostId.empty() && !resolvedOs.empty() && !resolvedName.empty()) break;
                    }
                }
            }
            if (!resolvedHostId.empty() || !resolvedOs.empty() || !resolvedName.empty())
            {
                NotePeerIdentityLocked(resolvedHostId, resolvedOs, resolvedName);
            }
        }

        void ReconcileActiveTopologyLocked(KvmState prev, OutboundNetworkBatch& out)
        {
            uint64_t const nowMonoMs = MonotonicNowMs();
            int64_t const canonicalNowMs = CanonicalNowMsLocked();
            auto fx = sm.ReconcileActiveTopology(nowMonoMs, canonicalNowMs);
            bool hasEffects = HasStateMachineEffects(fx, prev != sm.State());
            bool autoPooled = false;
            if (!hasEffects
                && !calibrationActiveFlag
                && sm.State() == KvmState::Locked
                && nowMonoMs >= autoPoolBackoffUntilMs)
            {
                ProbeLocalPhysicalInputFromOsLocked(nowMonoMs);
                fx = sm.ReconcileAutoPool(static_cast<int64_t>(nowMonoMs), canonicalNowMs);
                hasEffects = HasStateMachineEffects(fx, prev != sm.State());
                autoPooled = hasEffects;
            }
            KvmState const next = sm.State();
            if (!hasEffects)
            {
                return;
            }
            if (autoPooled)
            {
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "Soft KVM 已自动进入共享池");
            }
            else if (prev == KvmState::CrossedToPeer && next != KvmState::CrossedToPeer)
            {
                AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                std::string const reason = fx.sendCrossingModeSync.has_value()
                    ? fx.sendCrossingModeSync->reason
                    : std::string{};
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    reason == "no_overlapping_seam"
                        ? "Soft KVM 当前已无有效跨屏接缝，自动收回本机控制权"
                        : "Soft KVM 对端无活跃可见屏，自动收回本机控制权");
            }
            else if (IsLocalFocusReceivableState(prev) && next != prev)
            {
                std::string const reason = fx.sendControlSync.has_value()
                    ? fx.sendControlSync->reason
                    : std::string{};
                if (reason == "local_no_active_display")
                {
                    AbortSuspendedReverseSourceDragLocked("no_local_display", /*deferNetworkSend=*/true);
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "Soft KVM 本机已无活跃可见屏，自动结束受控态并归还控制权");
                }
                else if (reason == "peer_disconnected")
                {
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "Soft KVM 对端已断连，自动退出共享池并回到锁定态");
                }
                else if (reason == "no_active_peer_display")
                {
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "Soft KVM 对端无活跃可见屏，自动退出共享池并回到锁定态");
                }
                else if (reason == "no_overlapping_seam")
                {
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "Soft KVM 无有效跨屏接缝，自动退出共享池并回到锁定态");
                }
                else
                {
                    std::string const displayReason = reason.empty() ? std::string("topology_gate") : reason;
                    QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "Soft KVM 拓扑门禁触发 (" + displayReason + ")，自动退出共享池并回到锁定态");
                }
            }
            else if (prev == KvmState::Locked && next == KvmState::CrossedToPeer)
            {
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "Soft KVM 对端活跃屏上线，完成待决切源焦点移交");
            }
            ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
            OnSessionTransitionLocked(prev, next);
            out = CollectOutboundPayloadsLocked(false);
        }

        // 应用新配置（持有 stateMutex）。Symmetric KVM v2 已废除主从角色切换中止逻辑。
        bool ApplyConfigLocked(SoftKvmConfig const& next)
        {
            persistedConfig = next;
            NormalizeToggleHotkey(persistedConfig);
            persistedConfig.swapCmdCtrl = true;

            SoftKvmConfig eff = ComputeEffectiveConfigLocked();
            config = eff;
            atomicRole.store(static_cast<int>(config.role), std::memory_order_release);
            sm.Configure(config, localHostId);
            SyncStateAtomicsLocked();
            if (!config.enabled)
            {
                KvmState prev = sm.State();
                returnWarpFence.Reset();
                AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                AbortSuspendedReverseSourceDragLocked("disabled", /*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                auto fx = sm.OnAbortOrDisconnect("disabled");
                ExecuteEffectsLocked(fx);
                OnSessionTransitionLocked(prev, sm.State());
                NotifyStateChangedIfNeeded(prev, sm.State());
            }
            else if (!calibrationActiveFlag
                && sm.State() == KvmState::Locked
                && MonotonicNowMs() >= autoPoolBackoffUntilMs)
            {
                KvmState prev = sm.State();
                uint64_t const nowMonoMs = MonotonicNowMs();
                ProbeLocalPhysicalInputFromOsLocked(nowMonoMs);
                auto fx = sm.ReconcileAutoPool(static_cast<int64_t>(nowMonoMs), CanonicalNowMsLocked());
                if (HasStateMachineEffects(fx, prev != sm.State()))
                {
                    ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
                    OnSessionTransitionLocked(prev, sm.State());
                    NotifyStateChangedIfNeeded(prev, sm.State());
                }
            }
            if (workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgRefreshHooks, 0, 0);
            }
            return false;
        }

        // 全对称最小钩子策略（仅在 hookThread 上调用）：
        //   系统输入服务钩子中继激活时：卸载本机重复的 WH_MOUSE_LL / WH_KEYBOARD_LL（单一钩子宿主互斥律 §4.3）
        //   非服务态 Locked：仅挂载 WH_KEYBOARD_LL 监听本机 Toggle 快捷键，0 鼠标钩子开销（§1.1 / §1.3.2）
        //   非服务态 Pooled / 校准期：挂载全量 WH_MOUSE_LL + WH_KEYBOARD_LL
        void SyncHookInstallation()
        {
            bool enabled = false;
            bool calActive = false;
            bool wantMouse = false;
            bool wantKeyboard = false;
            bool useServiceRelay = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                enabled = config.enabled;
                calActive = calibrationActiveFlag;
                bool const escPending = calibrationEscInterceptor.IsPendingUp(static_cast<int64_t>(MonotonicNowMs()));
                atomicCalibrationEscPendingUp.store(escPending, std::memory_order_release);
                useServiceRelay = ShouldUseServiceHookRelayLocked();
                atomicServiceHookRelayActive.store(useServiceRelay, std::memory_order_release);
                if (useServiceRelay)
                {
                    wantMouse = false;
                    wantKeyboard = false;
                }
                else
                {
                    bool const isPooled = sm.IsPooled()
                        || sm.State() == KvmState::PooledLocalFocus
                        || sm.State() == KvmState::PooledRemoteFocus
                        || sm.State() == KvmState::ControlledByPeer
                        || reverseSourceCoordinator.IsActive();
                    wantMouse = calActive || (enabled && isPooled);
                    wantKeyboard = calActive || escPending || enabled;
                }
            }

            HINSTANCE inst = GetModuleHandleW(nullptr);
            if (wantKeyboard && kbHook == nullptr)
            {
                kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &Impl::KeyboardHookProc, inst, 0);
            }
            else if (!wantKeyboard && kbHook != nullptr)
            {
                UnhookWindowsHookEx(kbHook);
                kbHook = nullptr;
            }

            if (wantMouse && mouseHook == nullptr)
            {
                mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &Impl::MouseHookProc, inst, 0);
            }
            else if (!wantMouse && mouseHook != nullptr)
            {
                UnhookWindowsHookEx(mouseHook);
                mouseHook = nullptr;
                if (!useServiceRelay)
                {
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        if (sm.State() != KvmState::PooledRemoteFocus)
                        {
                            ApplyCursorLockOnWorkerThread(false);
                        }
                    }
                    SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                }
            }

            hooksInstalled.store(kbHook != nullptr || mouseHook != nullptr);
            if (!enabled && !calActive)
            {
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    if (!config.enabled && !calibrationActiveFlag)
                    {
                        ApplyCursorLockOnWorkerThread(false);
                    }
                }
                SyncCursorShieldAndClipOnWorkerThreadUnlocked();
                overlay.HideImmediately();
            }

            SyncCapturePolicyToService(/*force=*/false);
        }

        void ArmCoalesceTimerOnWorkerThread() noexcept
        {
            uint64_t const winUs = atomicCoalesceWindowUs.load(std::memory_order_acquire);
            // 1000Hz 双端有线直通（0us）：立即发送，绝不武装 WaitableTimer
            if (winUs == 0ULL || coalesceTimerHandle == nullptr || coalesceTimerArmed)
            {
                return;
            }
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(winUs * 10ULL); // 100ns 单位（500Hz -> 20000, 250Hz -> 40000）
            if (SetWaitableTimer(coalesceTimerHandle, &due, 0, nullptr, nullptr, FALSE) != FALSE)
            {
                coalesceTimerArmed = true;
            }
        }

        void DisarmCoalesceTimerOnWorkerThread() noexcept
        {
            if (coalesceTimerHandle != nullptr && coalesceTimerArmed)
            {
                CancelWaitableTimer(coalesceTimerHandle);
                coalesceTimerArmed = false;
            }
        }

        void FlushCoalescerOnTimerFire()
        {
            coalesceTimerArmed = false;
            if (atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::PooledRemoteFocus))
            {
                return;
            }
            OutboundNetworkBatch out{};
            {
                std::lock_guard lock(stateMutex);
                if (sm.State() == KvmState::PooledRemoteFocus && coalescer.HasPending())
                {
                    out = CollectOutboundPayloadsLocked(false);
                }
            }
            if (!out.Empty())
            {
                DispatchOutboundPayloadsUnlocked(out);
            }
        }

        void ArmKeyMergeTimerOnWorkerThread() noexcept
        {
            if (keyMergeTimerHandle == nullptr || keyMergeTimerArmed)
            {
                return;
            }
            LARGE_INTEGER due{};
            due.QuadPart = -10'000LL; // 1.0ms 高精定时器驱动 UnifiedKeyMergeQueue Δ_hold (2~8ms) 冲刷
            if (SetWaitableTimer(keyMergeTimerHandle, &due, 0, nullptr, nullptr, FALSE) != FALSE)
            {
                keyMergeTimerArmed = true;
            }
        }

        void DisarmKeyMergeTimerOnWorkerThread() noexcept
        {
            if (keyMergeTimerHandle != nullptr && keyMergeTimerArmed)
            {
                CancelWaitableTimer(keyMergeTimerHandle);
                keyMergeTimerArmed = false;
            }
        }

        void FlushKeyMergeQueueOnTimerFire()
        {
            keyMergeTimerArmed = false;
            std::vector<PendingInjectOp> mergeInjectOps;
            bool stillPending = false;
            {
                std::lock_guard lock(stateMutex);
                int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                DrainKeyMergeQueueLocked(nowQpcUs, mergeInjectOps);
                stillPending = !keyMergeQueue.Empty();
                SyncMotionLeaseAndMergeAtomicsLocked(nowQpcUs);
            }
            if (!mergeInjectOps.empty())
            {
                EnqueueRemoteInjectBatch(mergeInjectOps);
            }
            if (stillPending)
            {
                ArmKeyMergeTimerOnWorkerThread();
            }
        }

        void WorkerLoop()
        {
            workerThreadId = GetCurrentThreadId();
            s_threadSelf = this;
            // hookThread 绝不调用 SendInput，只做轻量钩子回调：提升优先级确保低级钩子在 LowLevelHooksTimeout 内返回
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            HINSTANCE inst = GetModuleHandleW(nullptr);
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &Impl::WorkerWindowProc;
            wc.hInstance = inst;
            wc.lpszClassName = kHiddenWindowClass;
            RegisterClassExW(&wc);

            workerHwnd = CreateWindowExW(
                0,
                kHiddenWindowClass,
                L"",
                0,
                0, 0, 0, 0,
                HWND_MESSAGE,
                nullptr,
                inst,
                this);
            postTargetHwnd.store(workerHwnd, std::memory_order_release);

            // 创建 16x16 崩溃安全隐形停泊盾窗 CursorParkingShieldHwnd（§3.3.1，严禁加 WS_EX_TRANSPARENT）
            WNDCLASSEXW shieldWc{};
            shieldWc.cbSize = sizeof(shieldWc);
            shieldWc.lpfnWndProc = &Impl::CursorShieldWindowProc;
            shieldWc.hInstance = inst;
            shieldWc.hCursor = nullptr;
            shieldWc.hbrBackground = nullptr;
            shieldWc.lpszClassName = kCursorParkingShieldClass;
            RegisterClassExW(&shieldWc);

            cursorShieldHwnd = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                kCursorParkingShieldClass,
                L"",
                WS_POPUP,
                -100, -100, 16, 16,
                nullptr,
                nullptr,
                inst,
                nullptr);
            if (cursorShieldHwnd != nullptr)
            {
                SetLayeredWindowAttributes(cursorShieldHwnd, 0, 1, LWA_ALPHA);
                ShowWindow(cursorShieldHwnd, SW_HIDE);
            }

            // 1ms 高精尾包与双盘定序 WaitableTimer
            constexpr DWORD kCreateWaitableTimerHighResolution = 0x00000002u;
            HANDLE hCoalesceTimer = CreateWaitableTimerExW(
                nullptr, nullptr, kCreateWaitableTimerHighResolution, TIMER_ALL_ACCESS);
            if (hCoalesceTimer == nullptr)
            {
                hCoalesceTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
            coalesceTimerHandle = hCoalesceTimer;
            coalesceTimerArmed = false;

            HANDLE hKeyMergeTimer = CreateWaitableTimerExW(
                nullptr, nullptr, kCreateWaitableTimerHighResolution, TIMER_ALL_ACCESS);
            if (hKeyMergeTimer == nullptr)
            {
                hKeyMergeTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
            keyMergeTimerHandle = hKeyMergeTimer;
            keyMergeTimerArmed = false;

            bool wtsRegistered = false;
            if (workerHwnd)
            {
                wtsRegistered = (WTSRegisterSessionNotification(workerHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE);
                if (hCoalesceTimer == nullptr)
                {
                    SetTimer(workerHwnd, kTimerFlushCoalescer, 2, nullptr);
                }
                SetTimer(workerHwnd, kTimerKeepalive, 50, nullptr);
                SetTimer(workerHwnd, kTimerWatchdog, 100, nullptr);
                std::lock_guard lock(stateMutex);
                if (!pendingControlJsonQueue.empty() || !pendingLogQueue.empty() || pendingForceKeepalive || !outboundQueue.empty())
                {
                    ScheduleAsyncFlushLocked(false);
                }
            }

            SyncHookInstallation();

            MSG msg{};
            if (hCoalesceTimer != nullptr || hKeyMergeTimer != nullptr)
            {
                std::array<HANDLE, 2> waitHandles{};
                DWORD waitCount = 0;
                DWORD coalesceIdx = 99;
                DWORD keyMergeIdx = 99;
                if (hCoalesceTimer != nullptr)
                {
                    coalesceIdx = waitCount;
                    waitHandles[waitCount++] = hCoalesceTimer;
                }
                if (hKeyMergeTimer != nullptr)
                {
                    keyMergeIdx = waitCount;
                    waitHandles[waitCount++] = hKeyMergeTimer;
                }

                bool loopRunning = true;
                while (loopRunning)
                {
                    DWORD const waitRes = MsgWaitForMultipleObjectsEx(
                        waitCount,
                        waitHandles.data(),
                        INFINITE,
                        QS_ALLINPUT,
                        MWMO_INPUTAVAILABLE);
                    if (waitRes == WAIT_FAILED)
                    {
                        break;
                    }
                    if (waitRes == WAIT_OBJECT_0 + coalesceIdx)
                    {
                        FlushCoalescerOnTimerFire();
                    }
                    else if (waitRes == WAIT_OBJECT_0 + keyMergeIdx)
                    {
                        FlushKeyMergeQueueOnTimerFire();
                    }
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE)
                    {
                        // CRITICAL: PeekMessageW 抽到 WM_QUIT 时返回 TRUE（不同于 GetMessageW 返回 0），
                        // 必须显式置 loopRunning = false 跳出外层循环，否则 Engine::Stop() 的 workerThread.join() 会永久死锁！
                        if (msg.message == WM_QUIT)
                        {
                            loopRunning = false;
                            break;
                        }
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                }
            }
            else
            {
                while (GetMessageW(&msg, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            if (hKeyMergeTimer != nullptr)
            {
                DisarmKeyMergeTimerOnWorkerThread();
                CloseHandle(hKeyMergeTimer);
                keyMergeTimerHandle = nullptr;
                hKeyMergeTimer = nullptr;
            }
            if (hCoalesceTimer != nullptr)
            {
                DisarmCoalesceTimerOnWorkerThread();
                CloseHandle(hCoalesceTimer);
                coalesceTimerHandle = nullptr;
                hCoalesceTimer = nullptr;
            }

            if (kbHook) { UnhookWindowsHookEx(kbHook); kbHook = nullptr; }
            if (mouseHook) { UnhookWindowsHookEx(mouseHook); mouseHook = nullptr; }
            hooksInstalled.store(false);
            // 钩子已卸载：残留的 sessionId == 0 粘键释放由 Engine::Stop 在 hookThread 退出后通知 injectThread 冲刷
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                returnWarpFence.Reset();
                returnWarpGate.Reset();
                ApplyCursorLockOnWorkerThread(false);
            }
            SyncCursorShieldAndClipOnWorkerThreadUnlocked();
            if (cursorShieldHwnd != nullptr)
            {
                DestroyWindow(cursorShieldHwnd);
                cursorShieldHwnd = nullptr;
            }
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                cursorShieldVisible = false;
            }
            overlay.HideImmediately();
            overlay.HideNotificationImmediately();

            postTargetHwnd.store(nullptr, std::memory_order_release);
            HWND hwndToDestroy = nullptr;
            {
                std::lock_guard lock(stateMutex);
                hwndToDestroy = workerHwnd;
                workerHwnd = nullptr;
            }
            if (hwndToDestroy)
            {
                if (wtsRegistered) WTSUnRegisterSessionNotification(hwndToDestroy);
                DestroyWindow(hwndToDestroy);
            }
            s_threadSelf = nullptr;
        }
    };

    thread_local Engine::Impl* Engine::Impl::s_threadSelf = nullptr;

    Engine::Engine() : m_impl(std::make_unique<Impl>()) {}

    Engine::~Engine()
    {
        Stop();
    }

    bool Engine::Start(
        SoftKvmConfig const& config,
        std::string localHostId,
        EngineCallbacks callbacks)
    {
        Stop();
        {
            std::lock_guard lock(m_impl->stateMutex);
            m_impl->persistedConfig = config;
            NormalizeToggleHotkey(m_impl->persistedConfig);
            m_impl->persistedConfig.swapCmdCtrl = true;
            m_impl->pollingController.Reset();
            m_impl->remoteAuthoritativePollingHz = 0;
            m_impl->lastBroadcastControllerPollingHz = 0;
            m_impl->coalescer.SetWindowUs(m_impl->pollingController.ActiveWindowUs());
            m_impl->atomicCoalesceWindowUs.store(m_impl->pollingController.ActiveWindowUs(), std::memory_order_release);
            m_impl->atomicEffectivePollingHz.store(
                PollingRateTierNominalHz(m_impl->pollingController.ActiveTier()),
                std::memory_order_release);
            m_impl->atomicHasSlowSendStreak.store(false, std::memory_order_release);
            m_impl->calibrationActiveFlag = false;
            m_impl->calibrationRoleOverride.reset();
            m_impl->autoPoolBackoffUntilMs = 0ULL;
            m_impl->calibrationAbortCooldownUntilMs = 0ULL;
            m_impl->pendingCalibrationAutoPoolReevalAtMs = 0ULL;
            m_impl->atomicPendingCalibrationAutoPoolReevalAtMs.store(0ULL, std::memory_order_release);
            m_impl->atomicCalibrationActive.store(false, std::memory_order_release);
            m_impl->localSeamDrag = {};
            m_impl->localHoveredSeamId.clear();
            m_impl->config = m_impl->ComputeEffectiveConfigLocked();
            m_impl->localHostId = std::move(localHostId);
            m_impl->callbacks = std::move(callbacks);
            m_impl->ClearAllHeldAndDragInputsLocked();
            m_impl->watchdogSecureDesktopDetector.Reset();
            m_impl->injectSecureDesktopDetector.Reset();
            m_impl->returnWarpFence.ResetAllForColdStart();
            m_impl->lastReturnWarpTimeoutLogMs = 0;
            m_impl->pendingWarpQueue.clear();
            m_impl->reverseSourceCursorParked = false;
            m_impl->atomicReverseSourceCursorParked.store(false, std::memory_order_release);
            m_impl->controlledLocalMoveAccumPx = 0.0;
            m_impl->motionLease.Reset();
            m_impl->keyMergeQueue.Reset();
            m_impl->perSourceKeys.Reset();
            m_impl->localMouseButtonsMask = 0u;
            m_impl->remoteMouseButtonsMask = 0u;
            m_impl->localKeySeq = 0u;
            m_impl->remoteKeyFallbackSeq = 0u;
            m_impl->outboundInputSeq = 0u;
            m_impl->lastLocalKeyHookUs = 0;
            m_impl->lastLocalMouseHookUs = 0;
            m_impl->lastInboundFocusReturnMs = 0;
            m_impl->lastInboundFocusReturnSid = 0;
            m_impl->pendingOutboundLeaseClaim = false;
            m_impl->pendingOutboundLeaseStartTsUs = 0;
            m_impl->localCursorLocked = false;
            m_impl->cursorShieldVisible = false;
            m_impl->shieldClipAction = {};
            m_impl->shieldClipMsgPosted = false;
            m_impl->atomicLocalClipDesired.store(false, std::memory_order_release);
            m_impl->atomicLocalClipGen.fetch_add(1ULL, std::memory_order_acq_rel);
            m_impl->hasLastRelayedCursor = false;
            m_impl->pendingParkSourceDisplay.reset();
            m_impl->pendingParkExitEdge.reset();
            m_impl->pendingParkIsInternalLocalSeam = false;
            m_impl->parkSnapFilter.Reset();
            m_impl->parkWarpGate.ResetAllForColdStart();
            m_impl->activeParkWarpEpoch = 0ULL;
            m_impl->returnWarpGate.Reset();
            m_impl->crossOutRecorder.Reset();
            m_impl->atomicParkAnchorX.store(0, std::memory_order_relaxed);
            m_impl->atomicParkAnchorY.store(0, std::memory_order_relaxed);
            m_impl->awaitingLocalParkWarpHook.store(false, std::memory_order_relaxed);
            m_impl->localParkWarpLandedPending.store(false, std::memory_order_relaxed);
            m_impl->lastParkSpikeLogMs = 0;
            m_impl->lastParkFilteredLogMs = 0;
            m_impl->hasPreParkCursorPt = false;
            m_impl->pendingPooledClockRateNotify = false;
            m_impl->atomicPooledClockRate.store(false, std::memory_order_release);
            m_impl->atomicPeerHoldsMouseLease.store(false, std::memory_order_release);
            m_impl->peerMouseSource.store(false, std::memory_order_release);
            m_impl->atomicSwallowLocalKeysForMerge.store(false, std::memory_order_release);
            m_impl->outboundQueue.clear();
            m_impl->pendingControlJsonQueue.clear();
            m_impl->pendingLogQueue.clear();
            m_impl->pendingDragTokenAuths.clear();
            m_impl->pendingDragTokenRevokes.clear();
            m_impl->pendingSafeCancels.clear();
            m_impl->pendingReverseInboundCommits.clear();
            m_impl->pendingClearRemoteDragSession = false;
            m_impl->remoteDragVisualActive = false;
            m_impl->remoteDragItemCount = 0;
            {
                std::lock_guard<std::mutex> probeLock(m_impl->dragProbeResultMutex);
                m_impl->pendingDragProbeResult.reset();
            }
            {
                std::lock_guard<std::mutex> injectLock(m_impl->injectMutex);
                m_impl->pendingRemoteInjectQueue.Clear();
            }
            {
                std::lock_guard<std::mutex> telLock(m_impl->telemetryMutex);
                m_impl->telemetry = Impl::TelemetrySessionState{};
            }
            m_impl->flushMessagePosted = false;
            m_impl->pendingForceKeepalive = false;
            m_impl->atomicRole.store(static_cast<int>(m_impl->config.role), std::memory_order_release);
            m_impl->haloVisibleHint.store(false, std::memory_order_release);
            m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
            m_impl->SyncStateAtomicsLocked();
        }
        m_impl->running.store(true);
        m_impl->injectStop.store(false, std::memory_order_release);

        // Phase 3：解析 KVM 引擎后端（默认 RustCoreV3，支持 MIDISPLAY_KVM_BACKEND 与持久化开关回退 Legacy）
        {
            std::lock_guard<std::mutex> lifeLk(m_impl->rustLifecycleMutex);
            m_impl->rustBackendAllowed.store(true, std::memory_order_release);
            m_impl->ApplyBackendPreferenceLocked(
                m_impl->persistedV3Enabled.load(std::memory_order_acquire));
        }

        m_impl->dragMonitor.Start(
            [impl = m_impl.get()](LocalDragCandidateIndex const& candidate) {
                {
                    std::lock_guard<std::mutex> lk(impl->dragProbeResultMutex);
                    impl->pendingDragProbeResult = candidate;
                }
                HWND target = impl->postTargetHwnd.load(std::memory_order_acquire);
                if (target)
                {
                    PostMessageW(target, kMsgDragProbeReady, 0, 0);
                }
            },
            [impl = m_impl.get()]() {
                // 若当前已处于新的本地焦点远端拖拽会话，跳过迟到的旧拖拽异步 LEFTUP 防止污染新会话
                if (IsLocalFocusReceivableState(static_cast<KvmState>(impl->atomicState.load(std::memory_order_acquire)))
                    && impl->atomicRemoteLeftDown.load(std::memory_order_acquire))
                {
                    MiDisplay::AppLogger::Shared().Info(
                        "[DRAG-CANCEL] skip_delayed_leftup_in_active_controlled_session",
                        MiDisplay::LogCategory::Input);
                    return;
                }
                // 在 injectThread 上发送带 kSelfInjectedExtraInfo 的 MOUSEEVENTF_LEFTUP 收尾源端左键状态
                PendingInjectOp upOp{};
                upOp.kind = PendingInjectKind::MouseButton;
                upOp.down = false;
                upOp.code = static_cast<uint16_t>(MouseButtonCode::Left);
                upOp.sessionId = 0;
                upOp.enqueueUs = MonotonicNowUs();
                impl->EnqueueRemoteInject(upOp);
            });
        m_impl->atomicServiceConnected.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopAttached.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopKind.store(0, std::memory_order_release);
        m_impl->atomicServiceHookRelayActive.store(false, std::memory_order_release);
        m_impl->atomicUipiBlockedHint.store(false, std::memory_order_release);
        m_impl->atomicServiceSessionLocked.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> rlk(m_impl->relayedHookMutex);
            m_impl->relayedHookQueue.clear();
            m_impl->relayedHookPostPending = false;
        }
        m_impl->hasLastRelayedCursor = false;
        {
            std::lock_guard<std::mutex> plk(m_impl->policySendMutex);
            m_impl->hasLastSentPolicy = false;
            m_impl->lastSentPolicyFlags = 0u;
        }
        try
        {
            // Thread 2：独立 injectThread（不装钩子、不跑消息泵）；Thread 3：纯净 hookThread
            m_impl->injectThread = std::thread([this] { m_impl->InjectLoop(); });
            m_impl->workerThread = std::thread([this] { m_impl->WorkerLoop(); });

            // 启动系统输入服务客户端（未安装服务时零轮询休眠，已安装时自动握手并无缝升级双向热路径）
            MiDisplay::InputService::InputServiceClientCallbacks svcCb{};
            svcCb.onLateInjectAck = [impl = m_impl.get()](auto const& ack) {
                auto& buffer = impl->mouseTrace.buffer;
                if (auto run = buffer.ActiveRun())
                {
                    GameMouse::Record late{};
                    late.stage = GameMouse::LateAck;
                    late.monoUs = MonotonicNowUs();
                    late.reserved = ack.seq;
                    late.dx = static_cast<int32_t>(ack.sendOkCount);
                    late.dy = static_cast<int32_t>(ack.sendFailCount);
                    late.auxUs = ack.maxSendUs;
                    buffer.Push(run, late);
                }
            };
            svcCb.onHookEventsEx = [impl = m_impl.get()](
                MiDisplay::InputService::HookEventBatchPayload const& batch,
                uint16_t frameFlags) {
                impl->EnqueueRelayedHookEvents(batch, frameFlags);
            };
            svcCb.onHookEvents = [impl = m_impl.get()](MiDisplay::InputService::HookEventBatchPayload const& batch) {
                impl->EnqueueRelayedHookEvents(batch, 0u);
            };
            svcCb.onDesktopChanged = [impl = m_impl.get()](MiDisplay::InputService::DesktopChangedPayload const& dc) {
                impl->HandleInputServiceDesktopChanged(dc);
            };
            svcCb.onStatusChanged = [impl = m_impl.get()](InputServiceStatus const& st) {
                impl->HandleInputServiceStatusChanged(st);
            };
            m_impl->inputServiceClient.Start(std::move(svcCb));
        }
        catch (...)
        {
            m_impl->inputServiceClient.Stop();
            m_impl->dragMonitor.Stop();
            if (m_impl->workerThread.joinable())
            {
                for (int i = 0; i < 50 && m_impl->workerThreadId == 0; ++i)
                {
                    Sleep(5);
                }
                if (m_impl->workerThreadId != 0)
                {
                    PostThreadMessageW(m_impl->workerThreadId, WM_QUIT, 0, 0);
                }
                m_impl->workerThread.join();
            }
            m_impl->workerThreadId = 0;
            {
                std::lock_guard<std::mutex> injectLock(m_impl->injectMutex);
                m_impl->injectStop.store(true, std::memory_order_release);
            }
            m_impl->injectCv.notify_all();
            if (m_impl->injectThread.joinable())
            {
                m_impl->injectThread.join();
            }
            m_impl->running.store(false);
            return false;
        }
        try
        {
            m_impl->mouseTrace.Launch(MiDisplay::AppLogger::DefaultLogDirectory() / "GameMouse");
        }
        catch (...) { /* Optional diagnostics cannot prevent KVM startup. */ }
        return true;
    }

    void Engine::Stop()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        {
            std::lock_guard lock(m_impl->stateMutex);
            KvmState prev = m_impl->sm.State();
            m_impl->returnWarpFence.Reset();
            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
            m_impl->AbortSuspendedReverseSourceDragLocked("shutdown", /*deferNetworkSend=*/false);
            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
            auto fx = m_impl->sm.OnAbortOrDisconnect("shutdown");
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            out = m_impl->CollectOutboundPayloadsLocked(false);
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }

        // 先停止系统输入服务客户端（确保 Helper 立即释放钩子、解锁 ClipCursor 并触发服务端防粘键自愈），
        // 再按既有安全顺序依次 join hookThread 与 injectThread。
        if (m_impl->atomicServiceConnected.load(std::memory_order_acquire))
        {
            (void)m_impl->inputServiceClient.SendEmergencyUnlock(0);
            NoteSyntheticSendInputAtomic();
            (void)m_impl->inputServiceClient.SendKeyUpSweep(0);
        }
        m_impl->inputServiceClient.Stop();
        m_impl->atomicServiceConnected.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopAttached.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopKind.store(0, std::memory_order_release);
        m_impl->atomicServiceHookRelayActive.store(false, std::memory_order_release);
        m_impl->atomicServiceSessionLocked.store(false, std::memory_order_release);

        m_impl->dragMonitor.Stop();
        EmergencyUnlockCursorAtomic();
        if (m_impl->workerThread.joinable())
        {
            // 等待 workerThreadId 初始化完成再发 WM_QUIT
            for (int i = 0; i < 50 && m_impl->workerThreadId == 0; ++i)
            {
                Sleep(5);
            }
            if (m_impl->workerThreadId != 0)
            {
                PostThreadMessageW(m_impl->workerThreadId, WM_QUIT, 0, 0);
            }
            m_impl->workerThread.join();
        }
        m_impl->workerThreadId = 0;

        // 停止 RustSynergyBridge（hookThread 已停止，无新钩子事件进入；清理回调后销毁运行时）
        {
            std::lock_guard<std::mutex> lifeLk(m_impl->rustLifecycleMutex);
            m_impl->rustBackendAllowed.store(false, std::memory_order_release);
            m_impl->activeBackend.store(MiDisplay::Synergy::KvmEngineBackend::Legacy, std::memory_order_release);
            m_impl->rustBridge.SetInjectReadyCallback({});
            m_impl->rustBridge.SetDdcExecuteCallback({});
            m_impl->rustBridge.Shutdown();
            m_impl->ClearRustHeldLocalKeys();
            m_impl->ClearRustAgentHeldState();
            m_impl->ResetRustSyncStateCache();
        }

        // 安全退出顺序：hookThread 已先卸钩子（上方 join）→ 再停 injectThread（设停止标志 + notify_all + join，
        // 退出前冲刷 sessionId == 0 粘键释放）→ 最后原子解锁光标。
        if (m_impl->injectThread.joinable())
        {
            {
                std::lock_guard<std::mutex> injectLock(m_impl->injectMutex);
                m_impl->injectStop.store(true, std::memory_order_release);
            }
            m_impl->injectCv.notify_all();
            m_impl->injectThread.join();
        }
        m_impl->mouseTrace.Shutdown();
        EmergencyUnlockCursorAtomic();
        {
            std::lock_guard lock(m_impl->stateMutex);
            m_impl->returnWarpFence.Reset();
            m_impl->calibrationEscInterceptor.Reset();
            m_impl->atomicCalibrationEscPendingUp.store(false, std::memory_order_release);
            m_impl->remoteVolumeTracker.Reset();
        }
        m_impl->running.store(false);
    }

    void Engine::UpdateConfig(SoftKvmConfig const& config)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        m_impl->ApplyConfigLocked(config);
    }

    void Engine::SetBrightnessHotkeyMatcher(BrightnessHotkeyMatcher const& matcher)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        m_impl->brightnessHotkeyMatcher = matcher;
    }

    void Engine::SetCaptureVolumeKeys(bool enabled)
    {
        if (!m_impl) return;
        m_impl->atomicCaptureVolumeKeys.store(enabled, std::memory_order_release);
    }

    void Engine::SetLocalRole(KvmRole, std::string, int64_t)
    {
        // Symmetric KVM v2：已废除运行时主从设备角色，保留无操作兼容桩
    }

    void Engine::SendRoleSyncToPeer()
    {
        // Symmetric KVM v2：不再主动广播 0x34 role_sync，保留无操作兼容桩
    }

    void Engine::SetKnownPeerInfo(std::string_view peerHostId, std::string_view peerOs, std::string_view peerName)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        if (peerHostId.empty() && peerOs.empty() && peerName.empty())
        {
            m_impl->peerHostId.clear();
            m_impl->peerOs.clear();
            m_impl->peerDisplayName.clear();
            bool const nextSwap = m_impl->ShouldSwapModifiersWithPeerLocked();
            if (m_impl->config.swapCmdCtrl != nextSwap)
            {
                m_impl->config.swapCmdCtrl = nextSwap;
                m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
            }
            return;
        }
        m_impl->NotePeerIdentityLocked(peerHostId, peerOs, peerName);
    }

    void Engine::UpdateLinkPollingQuality(LinkPollingInput const& input)
    {
        if (!m_impl) return;
        std::string changeLog;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view)> sender;
        std::optional<std::string> pollSyncJson;
        {
            std::lock_guard lock(m_impl->stateMutex);
            auto const decision = m_impl->pollingController.Evaluate(input);
            uint64_t const winUs = m_impl->pollingController.ActiveWindowUs();
            m_impl->coalescer.SetWindowUs(winUs);
            m_impl->atomicCoalesceWindowUs.store(winUs, std::memory_order_release);
            pollSyncJson = m_impl->SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/false);
            if (pollSyncJson.has_value())
            {
                sender = m_impl->callbacks.sendControlJson;
            }
            if (decision.activeChanged)
            {
                changeLog = "[KVM-TEL] polling_tier=" + std::string(PollingRateTierLabel(decision.activeTier))
                    + " reason=" + decision.reason
                    + " immediate=" + (decision.appliedImmediately ? "1" : "0")
                    + " wired=(" + (input.localWired ? "1" : "0") + "," + (input.peerWired ? "1" : "0") + ")"
                    + " ll=" + (input.isLinkLocal ? "1" : "0")
                    + " rttMed=" + std::to_string(input.rttStats.medianMs)
                    + " rttMax=" + std::to_string(input.rttStats.maxMs)
                    + " spikes=" + std::to_string(input.rttStats.spikeCount)
                    + "/" + std::to_string(input.rttStats.sampleCount);
            }
        }
        if (sender && pollSyncJson.has_value())
        {
            sender(PeerProtocol::PeerMessageType::KvmControlSync, *pollSyncJson);
        }
        if (!changeLog.empty())
        {
            MiDisplay::AppLogger::Shared().Info(changeLog, MiDisplay::LogCategory::Input);
        }
    }

    void Engine::ToggleCrossingMode()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            if (m_impl->sm.IsPooled())
            {
                auto fx = m_impl->sm.ToggleCursorLock(m_impl->CanonicalNowMsLocked());
                m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
                m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
                cur = m_impl->sm.State();
                out = m_impl->CollectOutboundPayloadsLocked(false);
            }
            else
            {
                auto fx = m_impl->sm.ToggleCrossingMode(m_impl->CanonicalNowMsLocked());
                m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
                m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
                cur = m_impl->sm.State();
                out = m_impl->CollectOutboundPayloadsLocked(cur == KvmState::CrossedToPeer);
            }
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::ToggleCursorLock()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            auto fx = m_impl->sm.ToggleCursorLock(m_impl->CanonicalNowMsLocked());
            m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            cur = m_impl->sm.State();
            out = m_impl->CollectOutboundPayloadsLocked(false);
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::ReclaimCursorToController()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            bool const hadDrag = m_impl->dragCoordinator.IsCrossedDragActive()
                || m_impl->reverseSourceCoordinator.IsActive()
                || m_impl->reverseInboundCoordinator.HasPendingOrActive();
            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
            m_impl->AbortSuspendedReverseSourceDragLocked("tray_reclaim", /*deferNetworkSend=*/false);
            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
            bool const sweptHeld = m_impl->RunLocalKeyUpSweepLocked();
            auto fx = m_impl->sm.OnEmergencyReclaim(
                m_impl->CanonicalNowMsLocked(),
                "tray_reclaim",
                sweptHeld,
                hadDrag,
                static_cast<int64_t>(MonotonicNowMs()));
            m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            cur = m_impl->sm.State();
            out = m_impl->CollectOutboundPayloadsLocked(false);
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    bool Engine::IsCrossingActive() const noexcept
    {
        if (!m_impl) return false;
        return m_impl->atomicCrossingActive.load(std::memory_order_acquire);
    }

    bool Engine::IsCursorLockedOnScreen() const noexcept
    {
        if (!m_impl) return false;
        return m_impl->atomicCursorLockedOnPeer.load(std::memory_order_acquire);
    }

    bool Engine::IsCursorLockedOnPeer() const noexcept
    {
        return IsCursorLockedOnScreen();
    }

    std::string Engine::ActiveFocusHostId() const
    {
        if (!m_impl) return {};
        std::lock_guard lock(m_impl->stateMutex);
        return m_impl->sm.ActiveFocusHostId();
    }

    std::string Engine::ActiveLeaseOwnerHostId() const
    {
        if (!m_impl) return {};
        std::lock_guard lock(m_impl->stateMutex);
        auto holder = m_impl->motionLease.ActiveHolder(PeerProtocol::MonotonicNowUs());
        return holder.value_or(std::string{});
    }

    bool Engine::IsPeerHoldingMouseLease() const noexcept
    {
        if (!m_impl) return false;
        return m_impl->atomicPeerHoldsMouseLease.load(std::memory_order_acquire);
    }

    bool Engine::IsPeerMouseSource() const noexcept
    {
        return m_impl && m_impl->peerMouseSource.load(std::memory_order_acquire);
    }

    void Engine::SetCrossMouseSpeedScale(double scale) noexcept
    {
        if (m_impl) m_impl->crossMouseSpeedScale.store(CrossMouseScaler::Normalize(scale), std::memory_order_release);
    }

    int Engine::EffectivePollingRateHz() const noexcept
    {
        if (!m_impl) return 0;
        return m_impl->atomicEffectivePollingHz.load(std::memory_order_acquire);
    }

    bool Engine::IsPointHittingCrossDeviceSeam(double cursorX, double cursorY) const noexcept
    {
        if (!m_impl) return false;
        KvmState const st = static_cast<KvmState>(m_impl->atomicState.load(std::memory_order_acquire));
        bool const crossingOpen = m_impl->atomicCrossingActive.load(std::memory_order_acquire)
            || m_impl->atomicCalibrationActive.load(std::memory_order_acquire);
        if (st != KvmState::ArmedLocal && !crossingOpen)
        {
            return false;
        }
        std::lock_guard<std::mutex> lk(m_impl->seamCacheMutex);
        return ComputeMinDistanceToCrossSeamsDip(cursorX, cursorY, m_impl->sharedCrossGeometries)
            <= kEdgeHitThresholdLogical;
    }

    void Engine::UpdateTopologyContext(
        bool peerConnected,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        PeerProtocol::SharedPeerLayout const& sharedLayout)
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            if (peerConnected)
            {
                m_impl->NotePeerTopologyLocked(peerTopology);
            }
            if (!localTopology.hostId.empty())
            {
                m_impl->localHostId = localTopology.hostId;
                m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
            }
            m_impl->sm.UpdateContext(peerConnected, localTopology, peerTopology, sharedLayout);
            m_impl->RefreshSeamCacheLocked();
            if (!peerConnected)
            {
                m_impl->remoteAuthoritativePollingHz = 0;
                m_impl->lastBroadcastControllerPollingHz = 0;
                m_impl->pollingController.Reset();
                m_impl->coalescer.SetWindowUs(m_impl->pollingController.ActiveWindowUs());
                m_impl->atomicCoalesceWindowUs.store(m_impl->pollingController.ActiveWindowUs(), std::memory_order_release);
                m_impl->atomicEffectivePollingHz.store(
                    PollingRateTierNominalHz(m_impl->pollingController.ActiveTier()),
                    std::memory_order_release);
                bool const hadReverse = m_impl->reverseSourceCoordinator.IsActive()
                    || m_impl->reverseInboundCoordinator.HasPendingOrActive();
                m_impl->AbortSuspendedReverseSourceDragLocked("disconnect", /*deferNetworkSend=*/false);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                m_impl->returnWarpFence.Reset();
                if (m_impl->workerHwnd)
                {
                    PostMessageW(m_impl->workerHwnd, kMsgApplyCursorLock, 0, 0);
                }
                if (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer || prev == KvmState::ArmedLocal
                    || m_impl->sm.HasResidualCrossingSyncState())
                {
                    m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                    auto fx = m_impl->sm.OnAbortOrDisconnect("disconnect");
                    m_impl->ExecuteEffectsLocked(fx);
                    m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
                    out = m_impl->CollectOutboundPayloadsLocked(false);
                }
                else if (hadReverse)
                {
                    out = m_impl->CollectOutboundPayloadsLocked(false);
                }
            }
            else
            {
                m_impl->ReconcileActiveTopologyLocked(prev, out);
            }
            cur = m_impl->sm.State();
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::UpdateUnifiedTopologyContext(
        bool peerConnected,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout)
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            if (peerConnected)
            {
                m_impl->NotePeerTopologyLocked(peerTopology, &unifiedLayout);
            }
            if (!localTopology.hostId.empty())
            {
                m_impl->localHostId = localTopology.hostId;
                m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
            }
            m_impl->sm.UpdateUnifiedContext(peerConnected, localTopology, peerTopology, unifiedLayout);
            m_impl->RefreshSeamCacheLocked();
            if (!peerConnected)
            {
                m_impl->remoteAuthoritativePollingHz = 0;
                m_impl->lastBroadcastControllerPollingHz = 0;
                m_impl->pollingController.Reset();
                m_impl->coalescer.SetWindowUs(m_impl->pollingController.ActiveWindowUs());
                m_impl->atomicCoalesceWindowUs.store(m_impl->pollingController.ActiveWindowUs(), std::memory_order_release);
                m_impl->atomicEffectivePollingHz.store(
                    PollingRateTierNominalHz(m_impl->pollingController.ActiveTier()),
                    std::memory_order_release);
                bool const hadReverse = m_impl->reverseSourceCoordinator.IsActive()
                    || m_impl->reverseInboundCoordinator.HasPendingOrActive();
                m_impl->AbortSuspendedReverseSourceDragLocked("disconnect", /*deferNetworkSend=*/false);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
                m_impl->returnWarpFence.Reset();
                if (m_impl->workerHwnd)
                {
                    PostMessageW(m_impl->workerHwnd, kMsgApplyCursorLock, 0, 0);
                }
                if (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer || prev == KvmState::ArmedLocal
                    || m_impl->sm.HasResidualCrossingSyncState())
                {
                    m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
                    auto fx = m_impl->sm.OnAbortOrDisconnect("disconnect");
                    m_impl->ExecuteEffectsLocked(fx);
                    m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
                    out = m_impl->CollectOutboundPayloadsLocked(false);
                }
                else if (hadReverse)
                {
                    out = m_impl->CollectOutboundPayloadsLocked(false);
                }
            }
            else
            {
                m_impl->ReconcileActiveTopologyLocked(prev, out);
            }
            cur = m_impl->sm.State();
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::HandleControlMessage(
        PeerProtocol::PeerMessageType msgType,
        std::vector<uint8_t> const& payload)
    {
        if (!m_impl) return;
        uint64_t const recvNowUs = MonotonicNowUs();
        uint64_t nowMs = MonotonicNowMs();

        Impl::OutboundNetworkBatch out{};
        std::vector<PendingInjectOp> batchInjectOps;
        bool shouldArmMergeTimer = false;
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            uint64_t const lockReqUs = MonotonicNowUs();
            std::lock_guard lock(m_impl->stateMutex);
            uint64_t const lockAcqUs = MonotonicNowUs();
            uint64_t const lockWaitUs = (lockAcqUs >= lockReqUs) ? (lockAcqUs - lockReqUs) : 0;
            prev = m_impl->sm.State();

            switch (msgType)
            {
            case PeerProtocol::PeerMessageType::KvmCrossEnter:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmCrossEnter(json))
                {
                    if (ShouldSuppressIncomingPoolSyncDuringAbortCooldown(
                            /*crossingActive=*/true,
                            nowMs,
                            m_impl->calibrationAbortCooldownUntilMs))
                    {
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Info,
                            "Soft KVM 校准异常退出冷却期内拒收并发滞后远端跨入 (#"
                            + std::to_string(msg->sessionId)
                            + ", remainingMs=" + std::to_string(m_impl->calibrationAbortCooldownUntilMs - nowMs)
                            + ")，回发 emergency_reclaim 收敛");
                        auto reclaimMsg = MakeEmergencyReclaimMessage(msg->sessionId, "calibration_end");
                        m_impl->pendingControlJsonQueue.emplace_back(
                            PeerProtocol::PeerMessageType::KvmControlSync,
                            SerializeKvmControlSync(reclaimMsg));
                        break;
                    }
                    std::string fallbackOs;
                    if (m_impl->peerOs.empty())
                    {
                        if (auto const& knownTopo = m_impl->sm.PeerTopology(); knownTopo.has_value())
                        {
                            fallbackOs = PeerProtocol::NormalizeOsTag(knownTopo->os);
                        }
                    }
                    if (!msg->fromHostId.empty() || !fallbackOs.empty())
                    {
                        m_impl->NotePeerIdentityLocked(msg->fromHostId, fallbackOs);
                    }

                    bool const hadSuspendedReverse = m_impl->reverseSourceCoordinator.IsActive();
                    bool const wasAwaitingResume = m_impl->reverseSourceCoordinator.IsAwaitingResumeCrossEnter();
                    auto const clk = m_impl->CurrentClockSync();
                    uint32_t const prevActiveSid = m_impl->sm.ActiveSessionId();

                    m_impl->PurgeStaleInjectOps(0);
                    auto fx = m_impl->sm.OnRemoteCrossEnter(*msg, nowMs, clk.EpsilonUs());
                    if (fx.glareRejectedRemoteEnter)
                    {
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Info,
                            "[KVM-GLARE] local_cross_won ignored peer 0x30 sid=#" + std::to_string(msg->sessionId)
                            + " activeSid=#" + std::to_string(m_impl->sm.ActiveSessionId())
                            + " remoteTsUs=" + (msg->unifiedTsUs.has_value()
                                ? std::to_string(*msg->unifiedTsUs)
                                : std::string("none")));
                    }
                    bool const enteredLocalFocus = IsLocalFocusReceivableState(m_impl->sm.State());
                    if (!enteredLocalFocus
                        && !fx.glareRejectedRemoteEnter
                        && fx.sendControlSync.has_value()
                        && !fx.sendControlSync->reason.empty())
                    {
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Info,
                            "Soft KVM 拓扑门禁拒收远端跨入 0x30 (sid=#" + std::to_string(msg->sessionId)
                            + ", prev=" + FormatKvmStateLabel(prev, prevActiveSid)
                            + ", next=" + FormatKvmStateLabel(m_impl->sm.State(), m_impl->sm.ActiveSessionId())
                            + ", action=" + fx.sendControlSync->action
                            + ", reason=" + fx.sendControlSync->reason + ")");
                    }
                    if (prev == KvmState::PooledRemoteFocus && enteredLocalFocus)
                    {
                        m_impl->lastInboundFocusReturnMs = static_cast<int64_t>(nowMs);
                        m_impl->lastInboundFocusReturnSid = prevActiveSid;
                    }

                    if (hadSuspendedReverse)
                    {
                        if (wasAwaitingResume && enteredLocalFocus)
                        {
                            auto resDec = m_impl->reverseSourceCoordinator.OnCrossEnterAfterResume(msg->sessionId);
                            m_impl->ApplyReverseSourceDecisionLocked(resDec, "resume_cross_enter", /*deferNetworkSend=*/true);
                            fx.runLocalKeyUpSweep = false;
                            m_impl->RunLocalKeyUpSweepLocked(/*preserveLeftButton=*/true);
                            m_impl->sweepTracker.OnMouseButtonEvent(MouseButtonCode::Left, true, nowMs);
                            m_impl->remoteInjectedLeftDown = true;
                            m_impl->atomicRemoteLeftDown.store(true, std::memory_order_release);
                            m_impl->remoteDragThresholdMet = true;
                            m_impl->atomicRemoteDragNeedsThreshold.store(false, std::memory_order_release);
                        }
                        else if (wasAwaitingResume)
                        {
                            m_impl->AbortSuspendedReverseSourceDragLocked(
                                "resume_cross_enter_rejected",
                                /*deferNetworkSend=*/true,
                                /*injectLeftUpInSta=*/true);
                        }
                        else if (enteredLocalFocus)
                        {
                            m_impl->AbortSuspendedReverseSourceDragLocked(
                                "unexpected_cross_enter",
                                /*deferNetworkSend=*/true,
                                /*injectLeftUpInSta=*/false);
                            PendingInjectOp preWarpLeftUp{};
                            preWarpLeftUp.kind = PendingInjectKind::MouseButton;
                            preWarpLeftUp.down = false;
                            preWarpLeftUp.code = static_cast<uint16_t>(MouseButtonCode::Left);
                            preWarpLeftUp.sessionId = 0;
                            preWarpLeftUp.enqueueUs = MonotonicNowUs();
                            m_impl->EnqueueRemoteInject(preWarpLeftUp);
                        }
                        else
                        {
                            m_impl->AbortSuspendedReverseSourceDragLocked(
                                "unexpected_cross_enter_rejected",
                                /*deferNetworkSend=*/true,
                                /*injectLeftUpInSta=*/true);
                        }
                    }

                    // 若本机刚从 PooledRemoteFocus 经 0x30 返回 PooledLocalFocus：
                    // 1) 正向文件拖拽处于激活态时，走对称 Path A 正常返回源端恢复本地拖拽
                    // 2) 反向入站拖拽处于 pending 时，激活之
                    if (prev == KvmState::PooledRemoteFocus
                        && enteredLocalFocus
                        && m_impl->dragCoordinator.IsCrossedDragActive())
                    {
                        auto d = m_impl->dragCoordinator.OnReturnedToSourceViaCrossLeave();
                        m_impl->ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                    }
                    else if (prev == KvmState::PooledRemoteFocus
                        && enteredLocalFocus
                        && m_impl->reverseInboundCoordinator.IsPending())
                    {
                        bool const triggerHeld = m_impl->sm.IsEffectiveCrossingOpen();
                        bool const physicalLeftDown = m_impl->physicalLeftDownInRemote
                            || m_impl->mouseLeftPassedToLocalOs
                            || IsPrimaryLogicalMouseButtonDown();
                        auto dec = m_impl->reverseInboundCoordinator.OnRemoteCrossLeave(triggerHeld, physicalLeftDown);
                        if (dec.kind == ReverseInboundDragActionKind::Activated
                            || dec.kind == ReverseInboundDragActionKind::AbortInFlight)
                        {
                            m_impl->physicalLeftDownInRemote = false;
                            m_impl->lastInboundFocusReturnSid = 0;
                        }
                        m_impl->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                    }

                    m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmCrossLeave:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmCrossLeave(json))
                {
                    uint32_t const prevActiveSid = m_impl->sm.ActiveSessionId();
                    auto fx = m_impl->sm.OnRemoteCrossLeave(*msg, nowMs);
                    if (prev == KvmState::PooledRemoteFocus
                        && m_impl->sm.State() == KvmState::PooledLocalFocus)
                    {
                        m_impl->lastInboundFocusReturnMs = static_cast<int64_t>(nowMs);
                        m_impl->lastInboundFocusReturnSid = prevActiveSid;
                    }
                    if (prev == KvmState::PooledRemoteFocus
                        && m_impl->sm.State() != KvmState::PooledRemoteFocus
                        && m_impl->dragCoordinator.IsCrossedDragActive())
                    {
                        auto d = m_impl->dragCoordinator.OnReturnedToSourceViaCrossLeave();
                        m_impl->ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                    }
                    else if (prev == KvmState::PooledRemoteFocus
                        && m_impl->sm.State() != KvmState::PooledRemoteFocus
                        && m_impl->reverseInboundCoordinator.IsPending())
                    {
                        bool const triggerHeld = (m_impl->sm.State() == KvmState::PooledLocalFocus)
                            && m_impl->sm.IsEffectiveCrossingOpen();
                        bool const physicalLeftDown = m_impl->physicalLeftDownInRemote
                            || m_impl->mouseLeftPassedToLocalOs
                            || IsPrimaryLogicalMouseButtonDown();
                        auto dec = m_impl->reverseInboundCoordinator.OnRemoteCrossLeave(triggerHeld, physicalLeftDown);
                        if (dec.kind == ReverseInboundDragActionKind::Activated
                            || dec.kind == ReverseInboundDragActionKind::AbortInFlight)
                        {
                            m_impl->physicalLeftDownInRemote = false;
                            m_impl->lastInboundFocusReturnSid = 0;
                        }
                        m_impl->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                    }
                    m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmInputBatch:
            {
                auto batchOpt = m_impl->IsRustCoreActive()
                    ? DecodeNativeBatchWithRust(payload.data(), payload.size())
                    : DecodeKvmInputBatch(payload.data(), payload.size());
                if (!batchOpt) break;
                auto const& batch = *batchOpt;
                // Take the wire timestamp before arbitration, including moves
                // rejected by the dual-mouse lease or the current focus state.
                auto& trace = m_impl->mouseTrace.buffer;
                auto const run = trace.ActiveRun();
                bool traceSynced = false;
                int64_t traceOffset = 0;
                uint32_t traceEpsilon = 0;
                auto const traceTag = [&](size_t i) noexcept {
                    return MouseTraceTag(batch, i, run, traceSynced, traceOffset, traceEpsilon);
                };
                if (run)
                {
                    auto const clock = m_impl->CurrentClockSync();
                    traceSynced = clock.IsSynchronized() && batch.IsSenderClockSynced();
                    if (traceSynced)
                    {
                        auto const reference = static_cast<int64_t>(MonotonicNowUs());
                        traceOffset = m_impl->LocalMonoToUnifiedUsLocked(PeerProtocol::MonotonicNowUs(), clock) - reference;
                        traceEpsilon = static_cast<uint32_t>(clock.EpsilonUs());
                    }
                    for (size_t i = 0; i < batch.events.size(); ++i)
                    {
                        auto const tag = traceTag(i);
                        if (!tag.run) continue;
                        auto const& rec = batch.events[i];
                        bool const button = rec.eventKind == InputEventKind::MouseButton;
                        auto const stamp = traceSynced ? batch.EventUnifiedTsUs(i).value_or(0) : 0;
                        auto record = tag.At(GameMouse::Received, batch.sessionId,
                            button ? rec.code : rec.valX, button ? 0 : rec.valY, recvNowUs, stamp);
                        record.reserved = static_cast<uint32_t>((std::min<uint64_t>)(lockWaitUs, UINT32_MAX));
                        trace.Push(run, record);
                    }
                }
                bool const wasLocalFocus = IsLocalFocusReceivableState(m_impl->sm.State());
                bool const prevArmed = wasLocalFocus && m_impl->sm.IsEffectiveCrossingOpen();
                auto fx = m_impl->sm.OnRemoteInputBatch(batch, nowMs);
                m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);

                if (!IsLocalFocusReceivableState(m_impl->sm.State()))
                {
                    break;
                }
                m_impl->sweepTracker.TouchHeartbeat(nowMs);
                uint32_t activeSid = m_impl->sm.ActiveSessionId();
                bool armedRemote = m_impl->sm.IsEffectiveCrossingOpen();
                if (armedRemote && !prevArmed
                    && m_impl->remoteInjectedLeftDown
                    && m_impl->remoteDragThresholdMet)
                {
                    POINT curPt{};
                    if (GetCursorPos(&curPt) != FALSE)
                    {
                        m_impl->MaybeSubmitDragProbeLocked(curPt, /*triggerEdge=*/true);
                    }
                }

                bool hasMouseMove = false;
                for (auto const& rec : batch.events)
                {
                    if (rec.eventKind == InputEventKind::MouseMoveRelative)
                    {
                        hasMouseMove = true;
                        break;
                    }
                }

                m_impl->RecordRemoteBatchTelemetry(
                    activeSid,
                    recvNowUs,
                    nowMs,
                    lockWaitUs,
                    hasMouseMove,
                    wasLocalFocus && (armedRemote != prevArmed),
                    armedRemote);

                uint64_t const batchNowUs = MonotonicNowUs();
                int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                auto const clk = m_impl->CurrentClockSync();
                int64_t const epsilonUs = clk.EpsilonUs();
                int64_t const minRttUs = clk.MinRttUs();
                int64_t const raceWindowUs = MotionLeaseArbiter::ComputeRaceWindowUs(clk.MinRttUs());
                std::string const effPeerId = m_impl->EffectivePeerHostIdLocked();
                std::string const effPeerOs = m_impl->EffectivePeerOsLocked();
                bool const peerIsPrio = !m_impl->IsLocalPriorityHostLocked();
                bool const hasTrailer = batch.HasTimingTrailer();
                bool const senderSynced = batch.IsSenderClockSynced();

                std::optional<int64_t> batchLeaseStartOpt;
                if (hasTrailer && batch.IsMotionLeaseClaim() && batch.timingTrailer->leaseStartUnifiedTsUs != 0)
                {
                    int64_t const rawLeaseStart = batch.timingTrailer->leaseStartUnifiedTsUs;
                    batchLeaseStartOpt = senderSynced
                        ? rawLeaseStart
                        : m_impl->PeerRawToUnifiedUsLocked(rawLeaseStart, clk);
                }

                // CRITICAL: 仅在 stateMutex 内收集待入队事件，待 stateMutex 释放后再统一入队并单次 notify_one()
                batchInjectOps.reserve(batch.events.size());
                for (size_t i = 0; i < batch.events.size(); ++i)
                {
                    auto const& rec = batch.events[i];
                    int64_t eventUnifiedTsUs = m_impl->LocalMonoToUnifiedUsLocked(nowQpcUs, clk);
                    if (hasTrailer)
                    {
                        if (auto rawTs = batch.EventUnifiedTsUs(i))
                        {
                            eventUnifiedTsUs = senderSynced
                                ? *rawTs
                                : m_impl->PeerRawToUnifiedUsLocked(*rawTs, clk);
                        }
                    }

                    switch (rec.eventKind)
                    {
                    case InputEventKind::MouseMoveRelative:
                    {
                        if (rec.valX != 0 || rec.valY != 0)
                        {
                            auto const leaseDec = m_impl->motionLease.TryAcquireOrContinue(
                                effPeerId,
                                effPeerOs,
                                m_impl->localHostId,
                                "windows",
                                eventUnifiedTsUs,
                                nowQpcUs,
                                m_impl->remoteMouseButtonsMask,
                                /*isPhysicalAction=*/true,
                                epsilonUs,
                                raceWindowUs,
                                batchLeaseStartOpt);
                            if (leaseDec.Allowed())
                            {
                                if (leaseDec.action == MotionLeaseAction::PreemptPrevious && leaseDec.buttonsToReleaseOnPreempt != 0u)
                                {
                                    m_impl->ReleaseMouseButtonsMaskLocked(leaseDec.buttonsToReleaseOnPreempt);
                                }
                                PendingInjectOp op{};
                                op.kind = PendingInjectKind::MouseMoveRelative;
                                op.checkReturnSeam = armedRemote;
                                op.rawUnscaledMouseDelta = batch.HasRawUnscaledMouseDelta();
                                op.sessionId = activeSid;
                                op.x = rec.valX;
                                op.y = rec.valY;
                                op.enqueueUs = batchNowUs;
                                if (run) op.trace = traceTag(i);
                                batchInjectOps.push_back(op);
                            }
                            else if (leaseDec.shouldBroadcastLeaseSync)
                            {
                                m_impl->BroadcastMotionLeaseSyncLocked();
                            }
                        }
                        break;
                    }
                    case InputEventKind::MouseButton:
                    {
                        auto btn = static_cast<MouseButtonCode>(rec.code);
                        bool down = (rec.argU8 & 0x01u) != 0;
                        uint8_t nextRemoteMask = m_impl->remoteMouseButtonsMask;
                        if (down) nextRemoteMask |= MouseButtonMaskBit(btn);
                        else nextRemoteMask &= static_cast<uint8_t>(~MouseButtonMaskBit(btn));
                        auto const leaseDec = m_impl->motionLease.TryAcquireOrContinue(
                            effPeerId,
                            effPeerOs,
                            m_impl->localHostId,
                            "windows",
                            eventUnifiedTsUs,
                            nowQpcUs,
                            nextRemoteMask,
                            /*isPhysicalAction=*/down,
                            epsilonUs,
                            raceWindowUs,
                            batchLeaseStartOpt);
                        if (leaseDec.Allowed() || (!down && (m_impl->remoteMouseButtonsMask & MouseButtonMaskBit(btn)) != 0u))
                        {
                            m_impl->remoteMouseButtonsMask = nextRemoteMask;
                            if (leaseDec.action == MotionLeaseAction::PreemptPrevious && leaseDec.buttonsToReleaseOnPreempt != 0u)
                            {
                                m_impl->ReleaseMouseButtonsMaskLocked(leaseDec.buttonsToReleaseOnPreempt);
                            }
                            m_impl->sweepTracker.OnMouseButtonEvent(btn, down, nowMs);
                            PendingInjectOp op{};
                            op.kind = PendingInjectKind::MouseButton;
                            op.down = down;
                            op.code = static_cast<uint16_t>(btn);
                            op.sessionId = activeSid;
                            op.enqueueUs = batchNowUs;
                            if (run) op.trace = traceTag(i);
                            batchInjectOps.push_back(op);
                        }
                        else if (leaseDec.shouldBroadcastLeaseSync)
                        {
                            m_impl->BroadcastMotionLeaseSyncLocked();
                        }
                        break;
                    }
                    case InputEventKind::MouseWheel:
                    {
                        bool const isContinuous = (rec.argU8 & 0x01u) != 0;
                        auto emitted = isContinuous
                            ? m_impl->wheelAcc.Accumulate(rec.valX, rec.valY, nowMs)
                            : m_impl->discreteWheelAcc.Accumulate(rec.valX, rec.valY, nowMs);
                        if (emitted.horizontal != 0 || emitted.vertical != 0)
                        {
                            auto const leaseDec = m_impl->motionLease.TryAcquireOrContinue(
                                effPeerId,
                                effPeerOs,
                                m_impl->localHostId,
                                "windows",
                                eventUnifiedTsUs,
                                nowQpcUs,
                                m_impl->remoteMouseButtonsMask,
                                /*isPhysicalAction=*/true,
                                epsilonUs,
                                raceWindowUs,
                                batchLeaseStartOpt);
                            if (leaseDec.Allowed())
                            {
                                if (leaseDec.action == MotionLeaseAction::PreemptPrevious && leaseDec.buttonsToReleaseOnPreempt != 0u)
                                {
                                    m_impl->ReleaseMouseButtonsMaskLocked(leaseDec.buttonsToReleaseOnPreempt);
                                }
                                PendingInjectOp op{};
                                op.kind = PendingInjectKind::MouseWheel;
                                op.sessionId = activeSid;
                                op.x = emitted.horizontal;
                                op.y = emitted.vertical;
                                op.enqueueUs = batchNowUs;
                                batchInjectOps.push_back(op);
                            }
                            else if (leaseDec.shouldBroadcastLeaseSync)
                            {
                                m_impl->BroadcastMotionLeaseSyncLocked();
                            }
                        }
                        break;
                    }
                    case InputEventKind::KeyEvent:
                    {
                        bool const down = (rec.argU8 & kKeyArgDownBit) != 0;
                        bool const isRepeat = (rec.argU8 & kKeyArgRepeatBit) != 0;
                        uint16_t const mappedHid = batch.SwapCmdCtrl()
                            ? ApplyPeerModifierMap(rec.code, "windows", effPeerOs)
                            : rec.code;
                        uint32_t const srcSeq = batch.EventSourceSeq(i).value_or(++m_impl->remoteKeyFallbackSeq);
                        auto res = m_impl->keyMergeQueue.Push(
                            KeySource::Remote,
                            mappedHid,
                            down,
                            isRepeat,
                            eventUnifiedTsUs,
                            nowQpcUs,
                            srcSeq,
                            peerIsPrio,
                            epsilonUs,
                            minRttUs);
                        for (auto const& readyEv : res.readyToEmit)
                        {
                            m_impl->EmitMergedKeyEventLocked(readyEv, activeSid, batchNowUs, batchInjectOps);
                        }
                        if (!m_impl->keyMergeQueue.Empty())
                        {
                            shouldArmMergeTimer = true;
                        }
                        break;
                    }
                    }
                }
                m_impl->SyncMotionLeaseAndMergeAtomicsLocked(nowQpcUs);
                break;
            }
            case PeerProtocol::PeerMessageType::KvmKeyUpSweep:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmKeyUpSweep(json))
                {
                    (void)msg;
                    // §4.4 分源精准 KeyUpSweep：仅释放 heldKeys[Remote] \ heldKeys[Local]，保留本机物理正按住的键！
                    m_impl->SweepRemoteOnlyLocked();
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmControlSync:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmControlSync(json))
                {
                    if (IsValidPollingRateHz(msg->pollingHz))
                    {
                        m_impl->remoteAuthoritativePollingHz = msg->pollingHz;
                        m_impl->SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                    }
                    if (msg->action == kControlActionPollingRateSync)
                    {
                        break;
                    }
                    if (msg->action == kControlActionRoleSync)
                    {
                        // Symmetric KVM v2（§1.2 & §5.3.1）：旧版 role_sync 静默忽略，保向后兼容
                        break;
                    }
                    if (msg->action == kControlActionMotionLeaseSync)
                    {
                        int64_t const nowQpcUs = PeerProtocol::MonotonicNowUs();
                        std::string const owner = msg->leaseOwnerHostId.value_or(std::string{});
                        bool const ownerIsLocal = !owner.empty()
                            && UnifiedEventPrecedence::CompareAsciiLower(owner, m_impl->localHostId) == 0;
                        std::string const ownerOs = ownerIsLocal
                            ? std::string("windows")
                            : m_impl->EffectivePeerOsLocked();
                        auto const clock = m_impl->CurrentClockSync();
                        auto const release = m_impl->motionLease.ApplyRemoteLeaseSync(
                            owner,
                            ownerOs,
                            msg->leaseStartUnifiedTsUs.value_or(0),
                            nowQpcUs, clock.EpsilonUs(), MotionLeaseArbiter::ComputeRaceWindowUs(clock.MinRttUs()));
                        if (release) m_impl->ReleaseMouseButtonsMaskLocked(release);
                        m_impl->SyncMotionLeaseAndMergeAtomicsLocked(nowQpcUs);
                        m_impl->SyncEffectivePollingHzLocked(/*forceBroadcast=*/false, /*enqueueBroadcast=*/true);
                        break;
                    }
                    if (msg->action == kControlActionCrossingModeSync
                        && msg->crossingActive.value_or(false)
                        && !m_impl->config.enabled)
                    {
                        auto rejectMsg = MakeCrossingModeRejectMessage(msg->sessionId, "peer_disabled", msg->epochMs);
                        m_impl->pendingControlJsonQueue.emplace_back(
                            PeerProtocol::PeerMessageType::KvmControlSync,
                            SerializeKvmControlSync(rejectMsg));
                    }
                    else if (msg->action == kControlActionCrossingModeSync
                        && ShouldSuppressIncomingPoolSyncDuringAbortCooldown(
                            msg->crossingActive.value_or(false),
                            nowMs,
                            m_impl->calibrationAbortCooldownUntilMs))
                    {
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Info,
                            "Soft KVM 实屏校准异常退出冷却期内抑制并发滞后 crossing_mode_sync(active=true) (remainingMs="
                            + std::to_string(m_impl->calibrationAbortCooldownUntilMs - nowMs)
                            + ")，回发 emergency_reclaim 收敛对端");
                        auto reclaimMsg = MakeEmergencyReclaimMessage(msg->sessionId, "calibration_end");
                        m_impl->pendingControlJsonQueue.emplace_back(
                            PeerProtocol::PeerMessageType::KvmControlSync,
                            SerializeKvmControlSync(reclaimMsg));
                    }
                    else if (msg->action == "emergency_reclaim")
                    {
                        m_impl->SyncSessionSecurityStateToSmLocked();
                        int64_t const lastAtomicInputMs =
                            m_impl->atomicLastLocalPhysicalInputMs.load(std::memory_order_acquire);
                        if (lastAtomicInputMs > 0)
                        {
                            m_impl->sm.RecordLocalPhysicalInput(lastAtomicInputMs);
                        }
                        bool const isUserEmergency = !IsInternalEmergencyReclaimReason(msg->reason);
                        bool const hadDrag = m_impl->dragCoordinator.IsCrossedDragActive()
                            || m_impl->reverseSourceCoordinator.IsActive()
                            || m_impl->reverseInboundCoordinator.HasPendingOrActive();
                        bool sweptHeld = false;
                        if (isUserEmergency && m_impl->sm.ShouldAcceptEmergencyReclaim(*msg))
                        {
                            m_impl->returnWarpFence.Reset();
                            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                            m_impl->AbortSuspendedReverseSourceDragLocked("emergency_reclaim", /*deferNetworkSend=*/true);
                            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                            sweptHeld = m_impl->RunLocalKeyUpSweepLocked();
                            if (m_impl->workerHwnd)
                            {
                                PostMessageW(m_impl->workerHwnd, kMsgApplyCursorLock, 0, 0);
                            }
                        }
                        auto fx = m_impl->sm.OnRemoteControlSync(
                            *msg,
                            nowMs,
                            sweptHeld,
                            hadDrag,
                            m_impl->CanonicalNowMsLocked());
                        m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                    }
                    else
                    {
                        m_impl->SyncSessionSecurityStateToSmLocked();
                        int64_t const lastAtomicInputMs =
                            m_impl->atomicLastLocalPhysicalInputMs.load(std::memory_order_acquire);
                        if (lastAtomicInputMs > 0)
                        {
                            m_impl->sm.RecordLocalPhysicalInput(lastAtomicInputMs);
                        }
                        std::string const normSyncReason = SoftKvmStateMachine::NormalizeAsciiTrimLower(msg->reason);
                        bool const isAutoPoolSync = (msg->action == kControlActionCrossingModeSync
                            && msg->crossingActive.value_or(false)
                            && (normSyncReason == "auto_pool" || normSyncReason == "auto_pool_keep_focus"));
                        if (isAutoPoolSync
                            || (m_impl->sm.State() == KvmState::Locked
                                && msg->action == kControlActionCrossingModeSync
                                && msg->crossingActive.value_or(false)))
                        {
                            m_impl->ProbeLocalPhysicalInputFromOsLocked(nowMs);
                        }
                        uint32_t const prevSid = m_impl->sm.ActiveSessionId();
                        int64_t const prevLocalEpochMs = m_impl->sm.Ledger().poolEpochMs;
                        int64_t const canonicalEpochNowMs = m_impl->CanonicalNowMsLocked();
                        auto fx = m_impl->sm.OnRemoteControlSync(
                            *msg,
                            nowMs,
                            false,
                            false,
                            canonicalEpochNowMs);
                        if (msg->action == kControlActionCrossingModeSync
                            && prev != KvmState::PooledRemoteFocus
                            && m_impl->sm.State() == KvmState::PooledRemoteFocus)
                        {
                            m_impl->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[KVM] 入站 0x34 crossing_mode_sync 切入 PooledRemoteFocus: reason=" + msg->reason
                                + " epochMs=" + std::to_string(msg->epochMs)
                                + " localEpochMs=" + std::to_string(prevLocalEpochMs)
                                + " activeFocusHostId=" + m_impl->sm.ActiveFocusHostId()
                                + " senderIdleMs=" + (msg->senderIdleMs.has_value()
                                    ? std::to_string(*msg->senderIdleMs)
                                    : std::string("none"))
                                + " prevState=" + FormatKvmStateLabel(prev, prevSid)
                                + " poolMode=" + std::to_string(static_cast<int>(m_impl->sm.CurrentPoolMode())));
                        }
                        if (msg->action == kControlActionCrossingModeSync
                            && msg->epochMs > m_impl->lastOutboundCrossingEpochMs
                            && m_impl->sm.LastCrossingSyncEpochMs() >= msg->epochMs)
                        {
                            m_impl->lastOutboundCrossingEpochMs = msg->epochMs;
                        }
                        m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                    }
                }
                break;
            }
            default:
                break;
            }

            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            cur = m_impl->sm.State();
            if (!m_impl->pendingControlJsonQueue.empty()
                || !m_impl->pendingLogQueue.empty()
                || !m_impl->pendingDragTokenAuths.empty()
                || !m_impl->pendingDragTokenRevokes.empty()
                || !m_impl->pendingSafeCancels.empty()
                || !m_impl->pendingReverseInboundCommits.empty()
                || m_impl->pendingClearRemoteDragSession
                || m_impl->pendingCrossingModeNotify
                || m_impl->pendingPooledClockRateNotify)
            {
                out = m_impl->CollectOutboundPayloadsLocked(false);
            }
        }

        if (!batchInjectOps.empty())
        {
            m_impl->EnqueueRemoteInjectBatch(batchInjectOps);
        }
        if (shouldArmMergeTimer)
        {
            m_impl->PostArmKeyMergeTimer();
        }

        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    bool Engine::HandleDragSessionSync(std::vector<uint8_t> const& payload)
    {
        if (!m_impl) return false;
        std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
        auto pktOpt = ClipboardSync::ParseDragSessionSync(json);
        if (!pktOpt) return false;
        auto const& pkt = *pktOpt;
        uint64_t const nowMs = MonotonicNowMs();

        bool handled = false;
        Impl::OutboundNetworkBatch out{};
        {
            std::lock_guard lock(m_impl->stateMutex);
            if (pkt.action == "commit_source_cancel")
            {
                if (m_impl->reverseSourceCoordinator.IsActive())
                {
                    auto d = m_impl->reverseSourceCoordinator.OnCommitSourceCancel(pkt.dragId);
                    m_impl->ApplyReverseSourceDecisionLocked(d, "reverse_commit_source_cancel", /*deferNetworkSend=*/false);
                }
                else
                {
                    m_impl->QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "[DRAG-REV] source_commit_source_cancel_ignored no_suspended_drag dragId=" + pkt.dragId);
                }
                handled = true;
            }
            else if (pkt.action == "resume_source")
            {
                if (m_impl->reverseSourceCoordinator.IsActive())
                {
                    auto d = m_impl->reverseSourceCoordinator.OnResumeSource(pkt.dragId, nowMs);
                    m_impl->ApplyReverseSourceDecisionLocked(d, "reverse_resume_source", /*deferNetworkSend=*/false);
                }
                else
                {
                    m_impl->QueueAsyncLogLocked(
                        MiDisplay::LogLevel::Info,
                        "[DRAG-REV] source_resume_ignored no_suspended_drag dragId=" + pkt.dragId);
                }
                handled = true;
            }
            else if (pkt.action == "cancel")
            {
                if (m_impl->reverseSourceCoordinator.IsActive())
                {
                    auto d = m_impl->reverseSourceCoordinator.OnCancel(pkt.dragId);
                    if (d.kind != ReverseSourceDragActionKind::None)
                    {
                        m_impl->ApplyReverseSourceDecisionLocked(d, "reverse_cancel", /*deferNetworkSend=*/false);
                        handled = true;
                    }
                }
                if (!handled && m_impl->reverseInboundCoordinator.HasPendingOrActive())
                {
                    auto d = m_impl->reverseInboundCoordinator.OnRemoteCancel(pkt.dragId);
                    if (d.kind != ReverseInboundDragActionKind::None)
                    {
                        m_impl->ApplyReverseInboundDecisionLocked(d, std::nullopt, /*deferNetworkSend=*/false);
                        handled = true;
                    }
                }
            }
            else if (pkt.action == "enter")
            {
                // Symmetric KVM v2（§6.1.1）：彻底去除 config.role == Controller 门控，使用对称谓词区分反向拖拽与正向拖拽
                KvmState const curState = m_impl->sm.State();
                bool const isReverseDragBackToLocal = ShouldRouteIncomingDragToReverseInbound(
                    curState,
                    m_impl->physicalLeftDownInRemote,
                    static_cast<int64_t>(nowMs),
                    m_impl->lastInboundFocusReturnMs);
                if (isReverseDragBackToLocal)
                {
                    if (curState == KvmState::PooledRemoteFocus)
                    {
                        uint32_t const activeSid = m_impl->sm.ActiveSessionId();
                        if (IsValidReverseInboundDragEnterPayload(pkt, activeSid))
                        {
                            m_impl->reverseInboundCoordinator.OnRemoteEnterWhileCrossed(pkt, nowMs);
                            m_impl->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[DRAG-REV] sym_recv_enter_pending dragId=" + pkt.dragId
                                + " sid=#" + std::to_string(pkt.kvmSessionId)
                                + " count=" + std::to_string(pkt.itemCount)
                                + " icon=" + ClipboardSync::DragFileIconKindToString(pkt.iconKind));
                        }
                        else
                        {
                            m_impl->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Warn,
                                "[DRAG-REV] sym_drop_invalid_enter dragId=" + pkt.dragId
                                + " state=" + std::to_string(static_cast<int>(curState))
                                + " pktSid=#" + std::to_string(pkt.kvmSessionId)
                                + " activeSid=#" + std::to_string(activeSid)
                                + " tokenEmpty=" + (pkt.token.empty() ? "1" : "0")
                                + " items=" + std::to_string(pkt.items.size()));
                        }
                    }
                    else if (curState == KvmState::PooledLocalFocus)
                    {
                        uint32_t const expectedSid = m_impl->lastInboundFocusReturnSid;
                        if (expectedSid != 0u && IsValidReverseInboundDragEnterPayload(pkt, expectedSid))
                        {
                            m_impl->reverseInboundCoordinator.OnRemoteEnterWhileCrossed(pkt, nowMs);
                            bool const triggerHeld = m_impl->sm.IsEffectiveCrossingOpen();
                            bool const physicalLeftDown = m_impl->physicalLeftDownInRemote
                                || m_impl->mouseLeftPassedToLocalOs
                                || IsPrimaryLogicalMouseButtonDown();
                            auto dec = m_impl->reverseInboundCoordinator.OnRemoteCrossLeave(triggerHeld, physicalLeftDown);
                            if (dec.kind == ReverseInboundDragActionKind::Activated
                                || dec.kind == ReverseInboundDragActionKind::AbortInFlight)
                            {
                                m_impl->physicalLeftDownInRemote = false;
                            }
                            m_impl->lastInboundFocusReturnSid = 0;
                            m_impl->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/false);
                            m_impl->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Info,
                                "[DRAG-REV] sym_recv_late_enter dragId=" + pkt.dragId
                                + " sid=#" + std::to_string(pkt.kvmSessionId)
                                + " returnSid=#" + std::to_string(expectedSid)
                                + " action=" + std::to_string(static_cast<int>(dec.kind))
                                + " count=" + std::to_string(pkt.itemCount)
                                + " icon=" + ClipboardSync::DragFileIconKindToString(pkt.iconKind));
                        }
                        else
                        {
                            m_impl->QueueAsyncLogLocked(
                                MiDisplay::LogLevel::Warn,
                                "[DRAG-REV] sym_drop_invalid_late_enter dragId=" + pkt.dragId
                                + " state=" + std::to_string(static_cast<int>(curState))
                                + " pktSid=#" + std::to_string(pkt.kvmSessionId)
                                + " returnSid=#" + std::to_string(expectedSid)
                                + " tokenEmpty=" + (pkt.token.empty() ? "1" : "0")
                                + " items=" + std::to_string(pkt.items.size()));
                        }
                    }
                    handled = true;
                }
            }

            if (handled && (!m_impl->pendingControlJsonQueue.empty()
                || !m_impl->pendingLogQueue.empty()
                || !m_impl->pendingDragTokenAuths.empty()
                || !m_impl->pendingDragTokenRevokes.empty()
                || !m_impl->pendingSafeCancels.empty()
                || !m_impl->pendingReverseInboundCommits.empty()
                || m_impl->pendingClearRemoteDragSession))
            {
                out = m_impl->CollectOutboundPayloadsLocked(false);
            }
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        return handled;
    }

    void Engine::HandleSystemSuspendOrLock()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            m_impl->returnWarpFence.Reset();
            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
            m_impl->AbortSuspendedReverseSourceDragLocked("system_suspend", /*deferNetworkSend=*/false);
            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
            m_impl->ClearAllHeldAndDragInputsLocked();
            m_impl->ClearRustHeldLocalKeys();
            m_impl->watchdogSecureDesktopDetector.Reset();
            auto fx = m_impl->sm.OnAbortOrDisconnect("system_suspend");
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            if (m_impl->workerHwnd)
            {
                PostMessageW(m_impl->workerHwnd, kMsgApplyCursorLock, 0, 0);
            }
            out = m_impl->CollectOutboundPayloadsLocked(false);
            cur = m_impl->sm.State();
        }
        EmergencyUnlockCursorAtomic();
        if (m_impl->atomicServiceConnected.load(std::memory_order_acquire))
        {
            (void)m_impl->inputServiceClient.SendEmergencyUnlock(0);
            NoteSyntheticSendInputAtomic();
            (void)m_impl->inputServiceClient.SendKeyUpSweep(0);
            m_impl->SyncCapturePolicyToService(/*force=*/false);
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::NotifyLocalSwitchedDisplayToPeer(
        std::string_view targetDisplayKey,
        bool forceHandoff)
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            auto fx = m_impl->sm.OnLocalSwitchedDisplayToPeer(
                m_impl->CanonicalNowMsLocked(),
                targetDisplayKey,
                forceHandoff,
                MonotonicNowMs());
            if (prev != m_impl->sm.State()
                || fx.sendCrossEnter.has_value()
                || fx.setLocalCursorLocked.has_value()
                || fx.updatePortalVisual.has_value())
            {
                m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
                out = m_impl->CollectOutboundPayloadsLocked(false);
            }
            cur = m_impl->sm.State();
        }
        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::SetCalibrationFreeCrossActive(bool active)
    {
        if (!m_impl) return;
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        {
            std::lock_guard lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            bool const prevArmedRemote = m_impl->sm.CrossingArmedOnRemote();
            auto fx = m_impl->sm.SetCalibrationFreeCross(active, MonotonicNowMs());
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            if (m_impl->sm.State() == KvmState::CrossedToPeer
                && m_impl->sm.CrossingArmedOnRemote() != prevArmedRemote)
            {
                m_impl->ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
            }
            cur = m_impl->sm.State();
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::SetCalibrationSession(
        bool active,
        bool localIsDriver,
        Calibration::OverlayScene const& scene,
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        bool preserveActiveSession)
    {
        if (!m_impl) return;
        m_impl->atomicCalibrationGen.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> calLock(m_impl->calibrationMutex);
            m_impl->calibrationScene = active ? scene : Calibration::OverlayScene{};
            m_impl->calibrationLayout = active ? layout : PeerProtocol::UnifiedWorkspaceLayout{};
        }

        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        std::string abortCooldownLog;
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            m_impl->localSeamDrag = {};
            m_impl->localHoveredSeamId.clear();

            bool const prevActive = m_impl->calibrationActiveFlag;
            m_impl->calibrationActiveFlag = active;
            m_impl->calibrationLocalIsDriver = localIsDriver;
            m_impl->calibrationRoleOverride.reset();
            m_impl->atomicCalibrationActive.store(active, std::memory_order_release);

            uint64_t const nowMs = MonotonicNowMs();
            SoftKvmConfig eff = m_impl->ComputeEffectiveConfigLocked();
            CalibrationExitPoolPlan const exitPlan = !active
                ? ResolveCalibrationExitPoolPlan(preserveActiveSession, eff.enabled)
                : CalibrationExitPoolPlan{};

            if (active)
            {
                m_impl->calibrationAbortCooldownUntilMs = 0ULL;
                m_impl->pendingCalibrationAutoPoolReevalAtMs = 0ULL;
                m_impl->atomicPendingCalibrationAutoPoolReevalAtMs.store(0ULL, std::memory_order_release);
            }
            else if (!exitPlan.shouldReconcileAutoPoolImmediately && exitPlan.autoPoolBackoffMs > 0ULL)
            {
                m_impl->autoPoolBackoffUntilMs = (std::max)(
                    m_impl->autoPoolBackoffUntilMs,
                    nowMs + exitPlan.autoPoolBackoffMs);
                m_impl->calibrationAbortCooldownUntilMs = (std::max)(
                    m_impl->calibrationAbortCooldownUntilMs,
                    nowMs + exitPlan.incomingSyncCooldownMs);
                if (exitPlan.shouldAutoReevaluateAfterBackoff)
                {
                    uint64_t const reevalAt = nowMs + exitPlan.autoPoolBackoffMs + 50ULL;
                    m_impl->pendingCalibrationAutoPoolReevalAtMs = reevalAt;
                    m_impl->atomicPendingCalibrationAutoPoolReevalAtMs.store(reevalAt, std::memory_order_release);
                }
                else
                {
                    m_impl->pendingCalibrationAutoPoolReevalAtMs = 0ULL;
                    m_impl->atomicPendingCalibrationAutoPoolReevalAtMs.store(0ULL, std::memory_order_release);
                }
                abortCooldownLog = "Soft KVM 实屏校准异常退出，已禁止立即重入自动合池并设置 "
                    + std::to_string(exitPlan.autoPoolBackoffMs) + "ms 冷却窗口（冷却后不自动重入）";
            }
            else
            {
                m_impl->pendingCalibrationAutoPoolReevalAtMs = 0ULL;
                m_impl->atomicPendingCalibrationAutoPoolReevalAtMs.store(0ULL, std::memory_order_release);
            }

            bool const shouldAbort = !active && prevActive && (!preserveActiveSession || !eff.enabled);
            if (shouldAbort && (m_impl->sm.State() != KvmState::Locked
                || m_impl->reverseSourceCoordinator.IsActive()
                || m_impl->reverseInboundCoordinator.HasPendingOrActive()))
            {
                KvmState beforeAbort = m_impl->sm.State();
                m_impl->returnWarpFence.Reset();
                m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                m_impl->AbortSuspendedReverseSourceDragLocked("calibration_end", /*deferNetworkSend=*/true);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                m_impl->ClearAllHeldAndDragInputsLocked();
                m_impl->watchdogSecureDesktopDetector.Reset();
                auto abortFx = m_impl->sm.OnAbortOrDisconnect("calibration_end");
                m_impl->ExecuteEffectsLocked(abortFx);
                m_impl->OnSessionTransitionLocked(beforeAbort, m_impl->sm.State());
                EmergencyUnlockCursorAtomic();
            }

            m_impl->config = eff;
            m_impl->atomicRole.store(static_cast<int>(m_impl->config.role), std::memory_order_release);
            m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
            m_impl->SyncStateAtomicsLocked();

            KvmState const beforeFreeCross = m_impl->sm.State();
            bool const prevArmedRemote = m_impl->sm.CrossingArmedOnRemote();
            auto fx = m_impl->sm.SetCalibrationFreeCross(active, nowMs);
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(beforeFreeCross, m_impl->sm.State());
            if (!active
                && !preserveActiveSession
                && exitPlan.autoPoolBackoffMs > 0ULL)
            {
                m_impl->sm.ArmRecentLocalFocusGuard(
                    static_cast<int64_t>(nowMs + exitPlan.autoPoolBackoffMs + kAutoPoolLocalFocusGuardMs));
            }
            if (m_impl->sm.State() == KvmState::PooledRemoteFocus
                && m_impl->sm.CrossingArmedOnRemote() != prevArmedRemote)
            {
                m_impl->ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
            }
            if (!active
                && exitPlan.shouldReconcileAutoPoolImmediately
                && !m_impl->calibrationActiveFlag
                && m_impl->sm.State() == KvmState::Locked
                && nowMs >= m_impl->autoPoolBackoffUntilMs)
            {
                KvmState const beforeAutoPool = m_impl->sm.State();
                m_impl->ProbeLocalPhysicalInputFromOsLocked(nowMs);
                auto autoFx = m_impl->sm.ReconcileAutoPool(
                    static_cast<int64_t>(nowMs),
                    m_impl->CanonicalNowMsLocked());
                if (Impl::HasStateMachineEffects(autoFx, beforeAutoPool != m_impl->sm.State()))
                {
                    m_impl->ExecuteEffectsLocked(autoFx, /*deferNetworkSend=*/false);
                    m_impl->OnSessionTransitionLocked(beforeAutoPool, m_impl->sm.State());
                }
            }
            cur = m_impl->sm.State();

            if (m_impl->workerHwnd)
            {
                PostMessageW(m_impl->workerHwnd, kMsgRefreshHooks, 0, 0);
                PostMessageW(m_impl->workerHwnd, kMsgApplyVisual, 0, 0);
            }
        }
        if (!abortCooldownLog.empty())
        {
            MiDisplay::AppLogger::Shared().Info(abortCooldownLog, MiDisplay::LogCategory::Input);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
    }

    void Engine::SetCalibrationSession(
        bool active,
        std::optional<KvmRole> runtimeRoleOverride,
        Calibration::OverlayScene const& scene,
        PeerProtocol::UnifiedWorkspaceLayout const& layout,
        bool preserveActiveSession)
    {
        bool const localIsDriver = !runtimeRoleOverride.has_value() || (*runtimeRoleOverride == KvmRole::Controller);
        SetCalibrationSession(active, localIsDriver, scene, layout, preserveActiveSession);
    }

    void Engine::UpdateCalibrationGeometry(
        Calibration::OverlayScene const& scene,
        PeerProtocol::UnifiedWorkspaceLayout const& layout)
    {
        if (!m_impl) return;
        std::lock_guard<std::mutex> calLock(m_impl->calibrationMutex);
        m_impl->calibrationScene = scene;
        m_impl->calibrationLayout = layout;
    }

    void Engine::SetRemoteDragVisual(
        bool active,
        ClipboardSync::DragFileIconKind iconKind,
        int itemCount)
    {
        if (!m_impl) return;
        HWND target = nullptr;
        {
            std::lock_guard lock(m_impl->stateMutex);
            m_impl->remoteDragVisualActive = active;
            m_impl->remoteDragIconKind = iconKind;
            m_impl->remoteDragItemCount = active ? (std::max)(1, itemCount) : 0;
            target = m_impl->workerHwnd;
        }
        if (target)
        {
            PostMessageW(target, kMsgApplyVisual, 0, 0);
        }
    }

    KvmState Engine::CurrentState() const noexcept
    {
        if (!m_impl) return KvmState::Locked;
        return static_cast<KvmState>(m_impl->atomicState.load(std::memory_order_acquire));
    }

    InputServiceStatus Engine::GetInputServiceStatus() const
    {
        if (!m_impl)
        {
            return QueryInputServiceStatus();
        }
        if (!m_impl->running.load(std::memory_order_acquire))
        {
            InputServiceStatus st = QueryInputServiceStatus();
            st.uipiBlockedHint = m_impl->atomicUipiBlockedHint.load(std::memory_order_acquire);
            return st;
        }
        std::lock_guard<std::mutex> lk(m_impl->serviceStatusMutex);
        InputServiceStatus st = m_impl->cachedServiceStatus;
        if (!st.connected)
        {
            st.uipiBlockedHint = st.uipiBlockedHint
                || m_impl->atomicUipiBlockedHint.load(std::memory_order_acquire);
        }
        return st;
    }

    void Engine::RefreshInputServiceConnection()
    {
        if (!m_impl) return;
        if (m_impl->running.load(std::memory_order_acquire))
        {
            m_impl->inputServiceClient.RefreshConnection();
            return;
        }
        InputServiceStatus const st = QueryInputServiceStatus();
        {
            std::lock_guard<std::mutex> lk(m_impl->serviceStatusMutex);
            m_impl->cachedServiceStatus = st;
        }
        if (m_impl->callbacks.onInputServiceStatusChanged)
        {
            m_impl->callbacks.onInputServiceStatusChanged(st);
        }
    }

    void Engine::SetBackendPreference(bool persistedV3Enabled) noexcept
    {
        if (!m_impl) return;
        std::lock_guard<std::mutex> lifeLk(m_impl->rustLifecycleMutex);
        m_impl->persistedV3Enabled.store(persistedV3Enabled, std::memory_order_release);
        if (!m_impl->rustBackendAllowed.load(std::memory_order_acquire))
        {
            return;
        }
        m_impl->ApplyBackendPreferenceLocked(persistedV3Enabled);
    }

    MiDisplay::Synergy::KvmEngineBackend Engine::ActiveBackend() const noexcept
    {
        if (!m_impl) return MiDisplay::Synergy::KvmEngineBackend::Legacy;
        return m_impl->activeBackend.load(std::memory_order_acquire);
    }

    MiDisplay::Synergy::RustSynergyBridge* Engine::SynergyBridge() noexcept
    {
        if (!m_impl) return nullptr;
        return &m_impl->rustBridge;
    }

    MiDisplay::Synergy::RustSynergyBridge const* Engine::SynergyBridge() const noexcept
    {
        if (!m_impl) return nullptr;
        return &m_impl->rustBridge;
    }

    void Engine::SetRustDdcExecuteCallback(MiDisplay::Synergy::RustSynergyBridge::DdcExecuteFn cb)
    {
        if (!m_impl) return;
        {
            std::lock_guard<std::mutex> lk(m_impl->rustDdcCbMutex);
            m_impl->rustDdcCb = cb;
        }
        m_impl->rustBridge.SetDdcExecuteCallback(std::move(cb));
    }
} // namespace SoftKvm

#else

namespace SoftKvm
{
    bool IsCurrentProcessElevated() noexcept { return false; }
    bool IsElevatedStartupTaskInstalled() noexcept { return false; }
    bool SetElevatedStartupTaskEnabled(bool) noexcept { return false; }
    bool RelaunchSelfElevatedIfTaskInstalled() noexcept { return false; }
    bool IsInputServiceInstalled() { return false; }
    bool IsInputServiceRunning() { return false; }
    InputServiceStatus QueryInputServiceStatus() { return {}; }
    bool InstallOrUpdateInputService(std::wstring*) { return false; }
    bool UninstallInputService(std::wstring*) { return false; }
    bool IsFirewallRulesAllowed() { return false; }
    bool AllowFirewallRules(std::wstring*) { return false; }
    bool InstallInputServiceAndAllowFirewall(std::wstring*, bool* outCancelled)
    {
        if (outCancelled) *outCancelled = false;
        return false;
    }
    void Engine::EmergencyUnlockCursorAtomic() noexcept {}

    struct Engine::Impl
    {
        KvmState state{ KvmState::Locked };
    };

    Engine::Engine() : m_impl(std::make_unique<Impl>()) {}
    Engine::~Engine() = default;
    bool Engine::Start(SoftKvmConfig const&, std::string, EngineCallbacks) { return true; }
    void Engine::Stop() {}
    void Engine::UpdateConfig(SoftKvmConfig const&) {}
    void Engine::SetBrightnessHotkeyMatcher(BrightnessHotkeyMatcher const&) {}
    void Engine::SetCaptureVolumeKeys(bool) {}
    void Engine::SetLocalRole(KvmRole, std::string, int64_t) {}
    void Engine::SendRoleSyncToPeer() {}
    void Engine::SetKnownPeerInfo(std::string_view, std::string_view, std::string_view) {}
    void Engine::UpdateLinkPollingQuality(LinkPollingInput const&) {}
    void Engine::ToggleCrossingMode() {}
    void Engine::ToggleCursorLock() {}
    void Engine::ReclaimCursorToController() {}
    bool Engine::IsCrossingActive() const noexcept { return false; }
    bool Engine::IsCursorLockedOnScreen() const noexcept { return false; }
    bool Engine::IsCursorLockedOnPeer() const noexcept { return false; }
    std::string Engine::ActiveFocusHostId() const { return {}; }
    std::string Engine::ActiveLeaseOwnerHostId() const { return {}; }
    bool Engine::IsPeerHoldingMouseLease() const noexcept { return false; }
    bool Engine::IsPeerMouseSource() const noexcept { return false; }
    void Engine::SetCrossMouseSpeedScale(double) noexcept {}
    int Engine::EffectivePollingRateHz() const noexcept { return 0; }
    bool Engine::IsPointHittingCrossDeviceSeam(double, double) const noexcept { return false; }
    void Engine::UpdateTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::SharedPeerLayout const&) {}
    void Engine::UpdateUnifiedTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::UnifiedWorkspaceLayout const&) {}
    void Engine::HandleControlMessage(PeerProtocol::PeerMessageType, std::vector<uint8_t> const&) {}
    void Engine::HandleSystemSuspendOrLock() {}
    void Engine::NotifyLocalSwitchedDisplayToPeer(std::string_view, bool) {}
    void Engine::SetCalibrationFreeCrossActive(bool) {}
    void Engine::SetCalibrationSession(bool, bool, Calibration::OverlayScene const&, PeerProtocol::UnifiedWorkspaceLayout const&, bool) {}
    void Engine::SetCalibrationSession(bool, std::optional<KvmRole>, Calibration::OverlayScene const&, PeerProtocol::UnifiedWorkspaceLayout const&, bool) {}
    void Engine::UpdateCalibrationGeometry(Calibration::OverlayScene const&, PeerProtocol::UnifiedWorkspaceLayout const&) {}
    bool Engine::HandleDragSessionSync(std::vector<uint8_t> const&) { return false; }
    void Engine::SetRemoteDragVisual(bool, ClipboardSync::DragFileIconKind, int) {}
    KvmState Engine::CurrentState() const noexcept { return m_impl ? m_impl->state : KvmState::Locked; }
    InputServiceStatus Engine::GetInputServiceStatus() const { return {}; }
    void Engine::RefreshInputServiceConnection() {}
    void Engine::SetBackendPreference(bool) noexcept {}
    MiDisplay::Synergy::KvmEngineBackend Engine::ActiveBackend() const noexcept { return MiDisplay::Synergy::KvmEngineBackend::Legacy; }
    MiDisplay::Synergy::RustSynergyBridge* Engine::SynergyBridge() noexcept { return nullptr; }
    MiDisplay::Synergy::RustSynergyBridge const* Engine::SynergyBridge() const noexcept { return nullptr; }
    void Engine::SetRustDdcExecuteCallback(MiDisplay::Synergy::RustSynergyBridge::DdcExecuteFn) {}
} // namespace SoftKvm

#endif
