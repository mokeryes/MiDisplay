#include "SoftKvmEngine.h"
#include "InputServiceClient.h"
#include "InputServiceProtocol.h"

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
#include "Startup.h"
#include "Util.h"
#include "WinDragSessionMonitor.h"
#include <windows.h>
#include <shellapi.h>
#include <wtsapi32.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace SoftKvm
{
    namespace
    {
        constexpr wchar_t kHiddenWindowClass[] = L"MiDisplaySoftKvmWorkerWindow";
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
        constexpr size_t kMaxRelayedHookQueueSize = 512u;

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

        CrossingToastRequest FormatCrossingToast(
            CrossingNotification const& notif,
            std::string const& peerNameUtf8)
        {
            CrossingToastRequest req{};
            std::wstring const peerNameW = peerNameUtf8.empty()
                ? std::wstring(L"对端设备")
                : Util::Utf8ToWide(peerNameUtf8);

            switch (notif.kind)
            {
            case CrossingNotificationKind::Activated:
                req.title = L"MiDisplay 跨屏已激活";
                req.active = true;
                break;
            case CrossingNotificationKind::Deactivated:
                req.title = L"MiDisplay 跨屏已关闭";
                req.active = false;
                break;
            case CrossingNotificationKind::DeactivatedCursorLockedOnPeer:
                req.title = L"MiDisplay 跨屏已关闭";
                req.subtitle = L"光标已锁定在 " + peerNameW;
                req.active = false;
                break;
            case CrossingNotificationKind::DeactivatedReclaimedToController:
                req.title = L"MiDisplay 跨屏已关闭";
                req.subtitle = L"已收回光标至主控端";
                req.active = false;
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

        std::string FormatKvmStateLabel(KvmState state, uint32_t sessionId)
        {
            switch (state)
            {
            case KvmState::Locked: return "locked";
            case KvmState::ArmedLocal: return "armedLocal";
            case KvmState::BlockedNoPeerDisplay: return "blockedNoPeerDisplay";
            case KvmState::CrossedToPeer: return "crossedToPeer(#" + std::to_string(sessionId) + ")";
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

        std::wstring GetSchtasksExePath() noexcept
        {
            wchar_t sysDir[MAX_PATH]{};
            UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
            return (n > 0 && n < MAX_PATH)
                ? (std::wstring(sysDir, n) + L"\\schtasks.exe")
                : L"schtasks.exe";
        }

        std::wstring GetCmdExePath() noexcept
        {
            wchar_t sysDir[MAX_PATH]{};
            UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
            return (n > 0 && n < MAX_PATH)
                ? (std::wstring(sysDir, n) + L"\\cmd.exe")
                : L"cmd.exe";
        }

        bool RunSchtasksHidden(std::wstring const& args, DWORD* outExitCode = nullptr) noexcept
        {
            std::wstring const exe = GetSchtasksExePath();
            std::wstring cmdLine = L"\"" + exe + L"\" " + args;

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(
                    exe.c_str(),
                    cmdLine.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_NO_WINDOW,
                    nullptr,
                    nullptr,
                    &si,
                    &pi) == FALSE)
            {
                return false;
            }
            WaitForSingleObject(pi.hProcess, 8000);
            DWORD exitCode = 1;
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            if (outExitCode) *outExitCode = exitCode;
            return exitCode == 0;
        }

        bool RunSchtasksElevated(std::wstring const& args, DWORD* outExitCode = nullptr) noexcept
        {
            std::wstring const exe = GetSchtasksExePath();
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = exe.c_str();
            sei.lpParameters = args.c_str();
            sei.nShow = SW_HIDE;
            if (ShellExecuteExW(&sei) == FALSE)
            {
                return false;
            }
            DWORD exitCode = 1;
            if (sei.hProcess != nullptr)
            {
                DWORD const waitRes = WaitForSingleObject(sei.hProcess, 30000);
                if (waitRes == WAIT_OBJECT_0)
                {
                    GetExitCodeProcess(sei.hProcess, &exitCode);
                }
                CloseHandle(sei.hProcess);
            }
            if (outExitCode) *outExitCode = exitCode;
            return exitCode == 0;
        }

        bool WriteUtf16LeFileWithBom(std::wstring const& path, std::wstring const& content) noexcept
        {
            HANDLE hFile = CreateFileW(
                path.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_TEMPORARY,
                nullptr);
            if (hFile == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            uint16_t const bom = 0xFEFFu;
            DWORD written = 0;
            BOOL ok = WriteFile(hFile, &bom, sizeof(bom), &written, nullptr);
            if (ok != FALSE && written == sizeof(bom))
            {
                if (!content.empty())
                {
                    DWORD const bytes = static_cast<DWORD>(content.size() * sizeof(wchar_t));
                    written = 0;
                    ok = WriteFile(hFile, content.data(), bytes, &written, nullptr);
                    ok = (ok != FALSE && written == bytes) ? TRUE : FALSE;
                }
            }
            else
            {
                ok = FALSE;
            }
            CloseHandle(hFile);
            return ok != FALSE;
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
        };

        UINT TimedSendInput(UINT count, INPUT* inputs, InjectStats& stats) noexcept
        {
            uint64_t const t0 = MonotonicNowUs();
            UINT const sent = SendInput(count, inputs, sizeof(INPUT));
            uint64_t const t1 = MonotonicNowUs();
            uint64_t const dt = (t1 >= t0) ? (t1 - t0) : 0;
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
                if (batchedMoveDx != 0 || batchedMoveDy != 0)
                {
                    POINT pt{};
                    if (GetCursorPos(&pt) != FALSE)
                    {
                        SetCursorPos(pt.x + batchedMoveDx, pt.y + batchedMoveDy);
                    }
                }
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

        UINT InjectMouseButton(MouseButtonCode button, bool down, InjectStats& stats) noexcept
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
        void PostGracefulTrayQuit() noexcept
        {
            HWND trayHwnd = FindWindowW(L"MiDisplayTrayWindow", nullptr);
            DWORD trayTid = trayHwnd ? GetWindowThreadProcessId(trayHwnd, nullptr) : 0;
            if (trayTid != 0)
            {
                PostThreadMessageW(trayTid, WM_QUIT, 0, 0);
            }
            else
            {
                PostQuitMessage(0);
            }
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
        std::wstring args = Util::Utf8ToWide(BuildQueryElevatedTaskArgsUtf8());
        DWORD exitCode = 1;
        return RunSchtasksHidden(args, &exitCode) && exitCode == 0;
    }

    bool RelaunchSelfElevatedIfTaskInstalled() noexcept
    {
        if (IsCurrentProcessElevated())
        {
            return true;
        }
        if (!IsElevatedStartupTaskInstalled())
        {
            return false;
        }

        DWORD const pid = GetCurrentProcessId();
        std::wstring const pidStr = std::to_wstring(pid);
        std::wstring const schtasksExe = GetSchtasksExePath();
        std::wstring const cmdExe = GetCmdExePath();
        // 等待当前非提权进程退出释放 Local\MiDisplay.Tray.SingleInstance 互斥体（最多 ~15s），
        // 再通过 lpVerb="open" 触发已注册的 "MiDisplayElevated" 提权计划任务拉起管理员实例，免去多余 UAC 弹窗。
        std::wstring const waitAndRunParams =
            L"/D /C \"for /L %i in (1,1,15) do @(tasklist /FI \"PID eq " + pidStr
            + L"\" /NH 2>nul | find \" " + pidStr
            + L" \" >nul && (ping -n 2 127.0.0.1 >nul) || (\"" + schtasksExe
            + L"\" /Run /TN \"MiDisplayElevated\" & exit /B 0))\"";

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"open";
        sei.lpFile = cmdExe.c_str();
        sei.lpParameters = waitAndRunParams.c_str();
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) == FALSE)
        {
            return false;
        }

        MiDisplay::AppLogger::Shared().Info(
            "[KVM] 已调度管理员计划任务接管实例，当前非提权进程准备优雅让位",
            MiDisplay::LogCategory::Input);

        PostGracefulTrayQuit();
        return true;
    }

    bool SetElevatedStartupTaskEnabled(bool enabled) noexcept
    {
        if (enabled)
        {
            wchar_t exePath[MAX_PATH]{};
            DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            if (len == 0 || len >= MAX_PATH) return false;
            std::string const exeUtf8 = Util::WideToUtf8(std::wstring(exePath, len));
            auto xmlUtf8 = BuildElevatedTaskXmlUtf8(exeUtf8);
            if (!xmlUtf8) return false;

            wchar_t tempDir[MAX_PATH]{};
            DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
            if (tempLen == 0 || tempLen > MAX_PATH - 14) return false;
            wchar_t tempXmlPath[MAX_PATH]{};
            if (GetTempFileNameW(tempDir, L"MDT", 0, tempXmlPath) == 0)
            {
                return false;
            }
            std::wstring const xmlPath(tempXmlPath);

            std::wstring const xmlWide = Util::Utf8ToWide(*xmlUtf8);
            if (!WriteUtf16LeFileWithBom(xmlPath, xmlWide))
            {
                DeleteFileW(xmlPath.c_str());
                return false;
            }

            auto argsUtf8 = BuildCreateElevatedTaskFromXmlArgsUtf8(Util::WideToUtf8(xmlPath));
            if (!argsUtf8)
            {
                DeleteFileW(xmlPath.c_str());
                return false;
            }
            std::wstring const argsW = Util::Utf8ToWide(*argsUtf8);
            bool const alreadyElevated = IsCurrentProcessElevated();
            if (alreadyElevated)
            {
                bool const ok = RunSchtasksHidden(argsW);
                DeleteFileW(xmlPath.c_str());
                if (ok)
                {
                    // 避免与 HKCU Run 项在登录时重复拉起两份实例
                    Startup::SetEnabled(false);
                }
                return ok;
            }

            // 已注册提权计划任务时，直接走 lpVerb="open" 触发 schtasks /Run 拉起提权实例，免去多余 UAC 弹窗
            if (IsElevatedStartupTaskInstalled())
            {
                DeleteFileW(xmlPath.c_str());
                Startup::SetEnabled(false);
                return RelaunchSelfElevatedIfTaskInstalled();
            }

            // 未提权态：合并为单次 UAC（同一提权 cmd.exe 先 /Create 再删除临时 XML，并等待本进程让位后 /Run），
            // 既避免双次 UAC 弹窗，又确保标准用户不会因无提权 /Run HighestAvailable 任务遇到 ACCESS_DENIED。
            if (xmlPath.find(L'%') == std::wstring::npos)
            {
                std::wstring const pidStr = std::to_wstring(GetCurrentProcessId());
                std::wstring const schtasksExe = GetSchtasksExePath();
                std::wstring const cmdExe = GetCmdExePath();
                std::wstring const createAndWaitRunParams =
                    L"/D /C \"\"" + schtasksExe + L"\" " + argsW
                    + L" && (del /F /Q \"" + xmlPath + L"\" >nul 2>nul"
                    + L" & for /L %i in (1,1,15) do @(tasklist /FI \"PID eq " + pidStr
                    + L"\" /NH 2>nul | find \" " + pidStr
                    + L" \" >nul && (ping -n 2 127.0.0.1 >nul) || (\"" + schtasksExe
                    + L"\" /Run /TN \"MiDisplayElevated\" & exit /B 0)))\"";

                SHELLEXECUTEINFOW sei{};
                sei.cbSize = sizeof(sei);
                sei.fMask = SEE_MASK_NOCLOSEPROCESS;
                sei.lpVerb = L"runas";
                sei.lpFile = cmdExe.c_str();
                sei.lpParameters = createAndWaitRunParams.c_str();
                sei.nShow = SW_HIDE;
                if (ShellExecuteExW(&sei) == FALSE)
                {
                    DeleteFileW(xmlPath.c_str());
                    return false;
                }

                bool createConfirmed = false;
                bool alreadyExitedOk = false;
                if (sei.hProcess != nullptr)
                {
                    uint64_t const pollStartMs = MonotonicNowMs();
                    for (;;)
                    {
                        DWORD const waitRes = WaitForSingleObject(sei.hProcess, 50);
                        if (waitRes == WAIT_OBJECT_0)
                        {
                            DWORD exitCode = 1;
                            GetExitCodeProcess(sei.hProcess, &exitCode);
                            alreadyExitedOk = (exitCode == 0);
                            createConfirmed = alreadyExitedOk;
                            break;
                        }
                        if (GetFileAttributesW(xmlPath.c_str()) == INVALID_FILE_ATTRIBUTES)
                        {
                            // && del 已执行，证明 schtasks /Create 已成功且提权助手已进入等待本进程让位循环
                            createConfirmed = true;
                            break;
                        }
                        uint64_t const elapsedMs = MonotonicNowMs() - pollStartMs;
                        if (elapsedMs >= 3000 && IsElevatedStartupTaskInstalled())
                        {
                            createConfirmed = true;
                            break;
                        }
                        if (elapsedMs >= 15000)
                        {
                            break;
                        }
                    }
                    CloseHandle(sei.hProcess);
                }

                DeleteFileW(xmlPath.c_str());
                if (!createConfirmed)
                {
                    return false;
                }

                Startup::SetEnabled(false);
                if (!alreadyExitedOk)
                {
                    MiDisplay::AppLogger::Shared().Info(
                        "[KVM] 已通过单次 UAC 注册并调度管理员计划任务接管实例，当前非提权进程准备优雅让位",
                        MiDisplay::LogCategory::Input);
                    PostGracefulTrayQuit();
                }
                return true;
            }

            // 路径含 % 字符的极少数环境兜底：保持两段式提权路径
            bool const ok = RunSchtasksElevated(argsW);
            DeleteFileW(xmlPath.c_str());
            if (ok)
            {
                Startup::SetEnabled(false);
                RelaunchSelfElevatedIfTaskInstalled();
            }
            return ok;
        }
        else
        {
            if (!IsElevatedStartupTaskInstalled())
            {
                return true;
            }
            std::wstring const args = Util::Utf8ToWide(BuildDeleteElevatedTaskArgsUtf8());
            DWORD exitCode = 0;
            if (IsCurrentProcessElevated())
            {
                RunSchtasksHidden(args, &exitCode);
            }
            else
            {
                RunSchtasksElevated(args, &exitCode);
            }
            // 若任务本来不存在也视作关闭成功
            return !IsElevatedStartupTaskInstalled();
        }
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
        std::optional<KvmRole> calibrationRoleOverride;
        std::string localHostId;
        SoftKvmStateMachine sm;
        int64_t lastOutboundCrossingEpochMs{ 0 };
        MouseDeltaCoalescer coalescer;
        AdaptivePollingRateController pollingController;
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

        // 异步 return Warp 消息栅栏：防三明治多屏在 SetCursorPos 完成前出现伪线段重跨（受 stateMutex 保护）
        struct PendingWarpItem
        {
            int x{ 0 };
            int y{ 0 };
            uint64_t seq{ 0 };
        };
        uint64_t pendingReturnWarpSeq{ 0 };
        uint64_t ackedReturnWarpSeq{ 0 };
        std::vector<PendingWarpItem> pendingWarpQueue;

        bool localCursorLocked{ false };
        POINT lockAnchorPt{ 0, 0 };
        uint64_t lastSentBatchMs{ 0 };
        uint32_t lastLoggedSessionId{ 0 };
        std::vector<KvmInputRecord> outboundQueue;
        std::vector<std::pair<PeerProtocol::PeerMessageType, std::string>> pendingControlJsonQueue;
        std::vector<std::pair<MiDisplay::LogLevel, std::string>> pendingLogQueue;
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

        // 方案 #1 蓝带热区几何（叶子锁 calibrationMutex：绝不在持此锁时获取 stateMutex / injectMutex）
        struct SeamDragSession
        {
            bool active{ false };
            uint32_t sessionId{ 0 };
            uint64_t calGen{ 0 };
            std::string seamId;
            Calibration::ScreenRectPx boundsPx{};
            PeerLayout::AdjacencyEdge edge{ PeerLayout::AdjacencyEdge::Right };
            PeerLayout::WorkspaceSeamAxis axis{ PeerLayout::WorkspaceSeamAxis::Vertical };
            double mmPerPixel{ 0.25 };
            double tangentSign{ 1.0 };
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
        HANDLE coalesceTimerHandle{ nullptr }; // 仅在 workerThread 创建、武装、等待与销毁的高精尾包定时器
        bool coalesceTimerArmed{ false };      // 仅在 workerThread 访问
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

        // 叶子锁 serviceStatusMutex：缓存最新服务状态，绝不在持锁期间调任何外部回调或取 stateMutex
        mutable std::mutex serviceStatusMutex;
        InputServiceStatus cachedServiceStatus{};

        // 叶子锁 relayedHookMutex：InputServiceClient IO 线程 -> workerThread 的有界钩子事件中继队列
        std::mutex relayedHookMutex;
        std::deque<MiDisplay::InputService::HookEvent> relayedHookQueue;
        bool relayedHookPostPending{ false };
        bool hasLastRelayedCursor{ false };
        int32_t lastRelayedCursorX{ 0 };
        int32_t lastRelayedCursorY{ 0 };

        // 叶子锁 policySendMutex：策略去重缓存，确保仅在策略变更或重连时向 Helper 下发 UpdateCapturePolicy
        std::mutex policySendMutex;
        bool hasLastSentPolicy{ false };
        MiDisplay::InputService::UpdateCapturePolicyPayload lastSentPolicy{};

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
            if (!config.enabled)
            {
                return false;
            }
            if (config.role == KvmRole::Controller)
            {
                return true;
            }
            // 被控端在 ControlledByPeer 期间启用轻量 3×Esc 监听，确保在 UAC / Winlogon 安全桌面也可按 3×Esc 紧急收回
            return config.role == KvmRole::Controlled && sm.State() == KvmState::ControlledByPeer;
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

        MiDisplay::InputService::UpdateCapturePolicyPayload BuildCapturePolicyLocked() const noexcept
        {
            using namespace MiDisplay::InputService;
            UpdateCapturePolicyPayload policy{};
            bool const wantRelay = ShouldUseServiceHookRelayLocked();
            policy.hookRelayEnabled = wantRelay;

            if (!wantRelay)
            {
                policy.mode = CaptureMode::Idle;
            }
            else if (sm.State() == KvmState::CrossedToPeer)
            {
                policy.mode = CaptureMode::CrossedToPeer;
            }
            else if (calibrationActiveFlag)
            {
                policy.mode = CaptureMode::CalibrationActive;
            }
            else if (config.role == KvmRole::Controlled && sm.State() == KvmState::ControlledByPeer)
            {
                policy.mode = CaptureMode::ControlledWatchEsc;
            }
            else if (sm.State() == KvmState::ArmedLocal)
            {
                policy.mode = CaptureMode::CrossingArmed;
            }
            else
            {
                policy.mode = CaptureMode::Idle;
            }

            if (wantRelay && !calibrationActiveFlag && config.enabled && config.role == KvmRole::Controller)
            {
                policy.toggleVk = config.toggleVk;
                policy.toggleModifiersMask = config.toggleModMask & kModMask;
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
            return policy;
        }

        // 严禁在持有 stateMutex 时调用！
        void SyncCapturePolicyToService(bool force = false)
        {
            MiDisplay::InputService::UpdateCapturePolicyPayload policy{};
            {
                std::lock_guard<std::mutex> lk(stateMutex);
                policy = BuildCapturePolicyLocked();
            }
            atomicServiceHookRelayActive.store(policy.hookRelayEnabled, std::memory_order_release);
            if (!atomicServiceConnected.load(std::memory_order_acquire))
            {
                return;
            }

            bool shouldSend = false;
            {
                std::lock_guard<std::mutex> plk(policySendMutex);
                if (force || !hasLastSentPolicy || !(lastSentPolicy == policy))
                {
                    lastSentPolicy = policy;
                    hasLastSentPolicy = true;
                    shouldSend = true;
                }
            }
            if (shouldSend)
            {
                (void)inputServiceClient.SendCapturePolicy(policy);
            }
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
        }

        // 由 InputServiceClient IO 线程调用（严禁获取 stateMutex，队列有界防积压）
        void EnqueueRelayedHookEvents(MiDisplay::InputService::HookEventBatchPayload const& batch)
        {
            if (batch.eventCount == 0u)
            {
                return;
            }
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
                            if (it->kind == MiDisplay::InputService::HookEventKind::MouseMoveAbs
                                || it->kind == MiDisplay::InputService::HookEventKind::MouseMoveRel)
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
                    relayedHookQueue.push_back(ev);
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
                    && !hasCrossingModeChange;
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

        static POINT ComputeSafeParkCornerForPoint(POINT cur) noexcept
        {
            POINT safePt = cur;
            HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
            {
                safePt.x = (std::max)(mi.rcWork.left + 1, mi.rcWork.right - 2);
                safePt.y = (std::min)(mi.rcWork.bottom - 2, mi.rcWork.top + 1);
            }
            return safePt;
        }

        void ParkCursorForReverseSourceDragLocked(POINT curPt) noexcept
        {
            POINT const safePt = ComputeSafeParkCornerForPoint(curPt);
            reverseSourceCursorParked = true;
            reverseSourceParkedPt = safePt;
            if (safePt.x != curPt.x || safePt.y != curPt.y)
            {
                SetCursorPos(safePt.x, safePt.y);
            }
            RECT clipRect{ safePt.x, safePt.y, safePt.x + 1, safePt.y + 1 };
            ClipCursor(&clipRect);
            g_cursorClippedByKvm.store(true, std::memory_order_release);
            PostSyncServicePolicy();
        }

        void UnparkCursorForReverseSourceDragLocked() noexcept
        {
            if (!reverseSourceCursorParked) return;
            reverseSourceCursorParked = false;
            if (!localCursorLocked)
            {
                g_cursorClippedByKvm.store(false, std::memory_order_release);
                ClipCursor(nullptr);
            }
            PostSyncServicePolicy();
            if (workerHwnd && config.role == KvmRole::Controlled)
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

            if (st == KvmState::ArmedLocal)
            {
                // 主控端正承载反向入站拖拽时，绝不触发本机源端探针
                if (reverseInboundCoordinator.HasPendingOrActive()) return;
                if (!mouseLeftPassedToLocalOs || !localDragThresholdMet || activeDragGestureId == 0) return;
                gestureId = activeDragGestureId;
                startPt = dragStartPt;
                isRemote = false;
            }
            else if (st == KvmState::ControlledByPeer && sm.CrossingArmedOnRemote())
            {
                // 正向入站拖拽激活期间不探测本机起拖
                if (remoteDragVisualActive) return;
                if (!remoteInjectedLeftDown || !remoteDragThresholdMet || remoteDragGestureId == 0) return;
                gestureId = remoteDragGestureId;
                startPt = remoteDragStartPt;
                isRemote = true;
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
        }

        void AbortReverseInboundDragLocked(bool deferNetworkSend)
        {
            if (!reverseInboundCoordinator.HasPendingOrActive()) return;
            bool const leftHeld = physicalLeftDownInRemote || mouseLeftPassedToLocalOs || IsPrimaryLogicalMouseButtonDown();
            auto d = reverseInboundCoordinator.OnSafetyAbort(leftHeld);
            ApplyReverseInboundDecisionLocked(d, std::nullopt, deferNetworkSend);
        }

        void PromoteCrossedDragIfReadyLocked(bool onHookThread)
        {
            if (sm.State() != KvmState::CrossedToPeer) return;
            if (!mouseLeftPassedToLocalOs || dragCoordinator.IsCrossedDragActive()) return;
            auto candOpt = dragCache.GetIfMatches(activeDragGestureId);
            if (!candOpt.has_value() || !candOpt->valid || candOpt->paths.empty()) return;

            if (onHookThread)
            {
                ApplyCursorLockOnWorkerThread(true, /*parkAtSafeCorner=*/true);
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
            bool const curCrossingActive = (config.role == KvmRole::Controller)
                ? sm.IsCrossingToggleActive()
                : sm.IsRemoteCrossingActive();
            bool const curLockedOnPeer = sm.IsCursorLockedOnPeer();
            bool const prevCrossingActive = atomicCrossingActive.exchange(curCrossingActive, std::memory_order_acq_rel);
            bool const prevLockedOnPeer = atomicCursorLockedOnPeer.exchange(curLockedOnPeer, std::memory_order_acq_rel);
            if (prevCrossingActive != curCrossingActive || prevLockedOnPeer != curLockedOnPeer)
            {
                pendingCrossingModeNotify = true;
                pendingCrossingActiveVal = curCrossingActive;
                pendingCursorLockedVal = curLockedOnPeer;
                ScheduleAsyncFlushLocked(false);
                PostSyncServicePolicy();
            }
            if (st == KvmState::ControlledByPeer)
            {
                atomicControlledSid.store(sm.ActiveSessionId(), std::memory_order_release);
                atomicArmedOnRemote.store(sm.CrossingArmedOnRemote(), std::memory_order_release);
            }
            else
            {
                atomicControlledSid.store(0, std::memory_order_release);
                atomicArmedOnRemote.store(false, std::memory_order_release);
            }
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
                std::lock_guard<std::mutex> lk(injectMutex);
                for (auto const& op : ops)
                {
                    pendingRemoteInjectQueue.Enqueue(op);
                }
            }
            injectCv.notify_one();
        }

        void PurgeStaleInjectOps(uint32_t activeControlledSessionId)
        {
            std::lock_guard<std::mutex> lk(injectMutex);
            pendingRemoteInjectQueue.PurgeStaleSessionOps(activeControlledSessionId);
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
                        if (auto delta = coalescer.Flush(MonotonicNowUs()))
                        {
                            outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                        }
                        outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(hid, false, false));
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
                if (cur == KvmState::ControlledByPeer && prevSid != curSid && curSid != 0)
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

            if (prev == KvmState::ControlledByPeer && cur != KvmState::ControlledByPeer)
            {
                if (!reverseSourceCoordinator.IsActive())
                {
                    ResetRemoteDragTrackingLocked(/*invalidateCache=*/true);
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
            else if (cur == KvmState::ControlledByPeer && prev != KvmState::ControlledByPeer)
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
            if (config.role == KvmRole::Controlled
                && ((prev == KvmState::ControlledByPeer) != (cur == KvmState::ControlledByPeer))
                && workerHwnd)
            {
                // 被控端零钩子策略：仅 ControlledByPeer 期间按需挂载极轻量 WH_KEYBOARD_LL 兜底 3×Esc，退出后立即卸载
                PostMessageW(workerHwnd, kMsgRefreshHooks, 0, 0);
            }
            if (cur != KvmState::ControlledByPeer)
            {
                watchdogSecureDesktopDetector.Reset();
                // 退出受控态瞬间立即清理所有尚未注入的旧会话排队位移/按键，仅保留 sessionId == 0 的粘键释放
                PurgeStaleInjectOps(0);
            }
            else
            {
                PurgeStaleInjectOps(curSid);
            }
            if (prev == KvmState::ArmedLocal && cur != KvmState::ArmedLocal)
            {
                ackedReturnWarpSeq = pendingReturnWarpSeq;
                if (cur != KvmState::CrossedToPeer && reverseInboundCoordinator.IsActive())
                {
                    AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                }
            }
            if (cur == KvmState::CrossedToPeer)
            {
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
                if (!reverseInboundCoordinator.IsActive())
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

        void ExecuteEffectsLocked(StateMachineEffects const& fx, bool deferNetworkSend = false)
        {
            SyncStateAtomicsLocked();

            if (fx.runLocalKeyUpSweep)
            {
                RunLocalKeyUpSweepLocked();
            }
            if (fx.setLocalCursorLocked.has_value())
            {
                pendingLockState.store(*fx.setLocalCursorLocked, std::memory_order_release);
                if (workerHwnd)
                {
                    PostMessageW(workerHwnd, kMsgApplyCursorLock, *fx.setLocalCursorLocked ? 1 : 0, 0);
                }
            }
            if (fx.warpLocalCursor.has_value())
            {
                pendingWarpPt.x = static_cast<LONG>(std::lround(fx.warpLocalCursor->first));
                pendingWarpPt.y = static_cast<LONG>(std::lround(fx.warpLocalCursor->second));
                if (sm.State() == KvmState::ControlledByPeer)
                {
                    // 与后续 0x32 相对位移进入同一条 FIFO 队列，保证落点 Warp 严格先于首帧 MouseMoveRelative 执行
                    PendingInjectOp warpOp{};
                    warpOp.kind = PendingInjectKind::WarpAbsolute;
                    warpOp.sessionId = sm.ActiveSessionId();
                    warpOp.x = static_cast<int32_t>(pendingWarpPt.x);
                    warpOp.y = static_cast<int32_t>(pendingWarpPt.y);
                    warpOp.enqueueUs = MonotonicNowUs();
                    EnqueueRemoteInject(warpOp);
                }
                else if (workerHwnd)
                {
                    int const tx = static_cast<int>(pendingWarpPt.x);
                    int const ty = static_cast<int>(pendingWarpPt.y);
                    uint64_t warpSeq = 0;
                    if (sm.State() == KvmState::ArmedLocal)
                    {
                        warpSeq = ++pendingReturnWarpSeq;
                    }
                    else
                    {
                        ackedReturnWarpSeq = pendingReturnWarpSeq;
                    }
                    pendingWarpQueue.push_back(PendingWarpItem{ tx, ty, warpSeq });
                    if (PostMessageW(workerHwnd, kMsgWarpCursor,
                            static_cast<WPARAM>(tx),
                            static_cast<LPARAM>(ty)) == FALSE)
                    {
                        pendingWarpQueue.pop_back();
                        if (warpSeq != 0)
                        {
                            ackedReturnWarpSeq = warpSeq;
                        }
                    }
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
                    int64_t const wallNow = WallClockNowMs();
                    int64_t const nextEpoch = (wallNow > lastOutboundCrossingEpochMs)
                        ? wallNow
                        : (lastOutboundCrossingEpochMs + 1);
                    lastOutboundCrossingEpochMs = nextEpoch;
                    msg.epochMs = nextEpoch;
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
            if (fx.sendRoleSync)
            {
                emitJson(PeerProtocol::PeerMessageType::KvmControlSync, SerializeKvmControlSync(*fx.sendRoleSync));
            }
            if (fx.crossingActiveChanged.has_value() && !(*fx.crossingActiveChanged))
            {
                PostEdgeGlowToHookThread(EdgeGlowVisual{}, /*immediateHide=*/true);
            }
            if (fx.notifyCrossing.has_value() && fx.notifyCrossing->kind != CrossingNotificationKind::None)
            {
                auto toast = FormatCrossingToast(*fx.notifyCrossing, peerDisplayName);
                PostCrossingToastToHookThread(std::move(toast));
            }
        }

        void NotifyStateChangedIfNeeded(KvmState prev, KvmState cur)
        {
            if (prev != cur && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(cur);
            }
        }

        void RunLocalKeyUpSweepLocked(bool preserveLeftButton = false)
        {
            auto drained = sweepTracker.DrainAll();
            wheelAcc.Reset();
            discreteWheelAcc.Reset();
            if (preserveLeftButton)
            {
                std::erase(drained.mouseButtons, MouseButtonCode::Left);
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
        }

        // injectThread 主循环：独立线程、无钩子、无消息泵；通过 injectMutex + injectCv 专职消费 RemoteInjectQueue。
        void InjectLoop()
        {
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

            bool const isControlledNow = (atomicState.load(std::memory_order_acquire) == static_cast<int>(KvmState::ControlledByPeer));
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
            // 超时或断连立即无损回落本机 TimedSendInput + GetCursorPos，绝不丢死或锁死。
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
                        SetCursorPos(fb.x, fb.y);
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
                            mouseBatch[mouseBatchCount++] = in;
                            batchedMoveDx += fb.x;
                            batchedMoveDy += fb.y;
                        }
                        break;
                    case PendingInjectKind::MouseButton:
                        flushMouseBatch();
                        (void)InjectMouseButton(static_cast<MouseButtonCode>(fb.code), fb.down, stats);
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

            auto flushServiceOrLocal = [&](
                bool requestCursorSample,
                POINT* outCursor,
                bool* outCursorOk,
                uint32_t* outSendFailDelta = nullptr) {
                if (outSendFailDelta) *outSendFailDelta = 0u;
                if (useService)
                {
                    if (svcBatch.opCount > 0u || requestCursorSample)
                    {
                        svcBatch.sessionId = activeControlledSid;
                        svcBatch.requestCursorSample = requestCursorSample;
                        MiDisplay::InputService::InjectAckPayload ack{};
                        if (inputServiceClient.SubmitInjectBatch(svcBatch, ack, 100u))
                        {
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
                        // 仅在管道已断开时本地重放；若管道仍在线但单批超过 100ms（如 Winlogon 桌面切换瞬时抖动），
                        // 避免服务端稍后落盘 + 本地二次重放造成双击/双打
                        useService = false;
                        bool const pipeStillConnected = inputServiceClient.IsConnected();
                        if (!pipeStillConnected)
                        {
                            uint64_t const prevFails = stats.sendFailCount;
                            replayFallbackOpsLocal();
                            if (outSendFailDelta && stats.sendFailCount >= prevFails)
                            {
                                *outSendFailDelta = static_cast<uint32_t>(stats.sendFailCount - prevFails);
                            }
                        }
                        else
                        {
                            svcBatch.opCount = 0u;
                            svcFallbackOps.clear();
                        }
                        if (requestCursorSample && outCursor != nullptr && outCursorOk != nullptr)
                        {
                            *outCursorOk = (GetCursorPos(outCursor) != FALSE);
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

            for (auto const& op : ops)
            {
                if (op.sessionId != 0)
                {
                    if (atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::ControlledByPeer)
                        || op.sessionId != activeControlledSid)
                    {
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
                        SetCursorPos(op.x, op.y);
                    }
                    injectHasEstCursor = true;
                    injectEstCursorX = static_cast<double>(op.x);
                    injectEstCursorY = static_cast<double>(op.y);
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
                        SetCursorPos(railPt.x, railPt.y);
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
                                if (sm.State() == KvmState::ControlledByPeer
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

                                    if ((op.checkReturnSeam || armedOnRemote) && sm.CrossingArmedOnRemote())
                                    {
                                        if (remoteInjectedLeftDown && remoteDragThresholdMet)
                                        {
                                            MaybeSubmitDragProbeLocked(cur, /*triggerEdge=*/false);
                                        }
                                        KvmState prev = sm.State();
                                        bool const isRemoteDragging = remoteInjectedLeftDown && remoteDragThresholdMet;
                                        auto retFx = sm.OnLocalCursorAt(
                                            static_cast<double>(cur.x),
                                            static_cast<double>(cur.y),
                                            op.x,
                                            op.y,
                                            WallClockNowMs(),
                                            MonotonicNowMs(),
                                            isRemoteDragging);

                                        bool const reverseDragCrossOut = retFx.sendCrossLeave.has_value()
                                            && remoteInjectedLeftDown
                                            && dragCache.HasValidCandidate(remoteDragGestureId);
                                        if (reverseDragCrossOut)
                                        {
                                            if (auto candOpt = dragCache.GetIfMatches(remoteDragGestureId);
                                                candOpt.has_value() && candOpt->valid && !candOpt->paths.empty())
                                            {
                                                // 1) 跳过 Left 的 key-up sweep（其他键/右键仍正常释放），保持 Explorer DoDragDrop 挂起
                                                retFx.runLocalKeyUpSweep = false;
                                                RunLocalKeyUpSweepLocked(/*preserveLeftButton=*/true);

                                                // 2) 将光标停泊并 ClipCursor 至安全工作区右上角 (rcWork.right - 2, rcWork.top + 1)
                                                ParkCursorForReverseSourceDragLocked(cur);

                                                // 3) 签发 30s 一次性 dragToken（DispatchOutboundPayloadsUnlocked 保证先于 0x2B 注册）
                                                uint64_t const nowMs = MonotonicNowMs();
                                                uint32_t const leavingSid = retFx.sendCrossLeave->sessionId;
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

                                                // 4) 严格先入队 0x2B(enter)，再由 ExecuteEffectsLocked 入队 0x31(KvmCrossLeave)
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

                                        // 网络发送一律 deferNetworkSend：由 hookThread 的 kMsgFlushOutbound 在无锁状态下发出，injectThread 不碰网络
                                        ExecuteEffectsLocked(retFx, /*deferNetworkSend=*/true);
                                        OnSessionTransitionLocked(prev, sm.State());
                                        if (prev != sm.State())
                                        {
                                            stateChanged = true;
                                            nextState = sm.State();
                                            activeControlledSid = (nextState == KvmState::ControlledByPeer) ? sm.ActiveSessionId() : 0;
                                            armedOnRemote = sm.CrossingArmedOnRemote();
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
                                    remoteSeamDrag.boundsPx = hit->boundsPx;
                                    remoteSeamDrag.edge = hit->edge;
                                    remoteSeamDrag.axis = hit->axis;
                                    remoteSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    remoteSeamDrag.tangentSign = hit->tangentSign;
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, cur.x, cur.y);
                                    remoteSeamDrag.anchorPt = startRail;
                                    remoteSeamDrag.currentRailPt = startRail;
                                    remoteSeamDrag.accumTangentPx = 0.0;
                                    SetCursorPos(startRail.x, startRail.y);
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
                            POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                remoteSeamDrag.boundsPx,
                                remoteSeamDrag.edge,
                                remoteSeamDrag.currentRailPt.x,
                                remoteSeamDrag.currentRailPt.y,
                                /*insetPx=*/6);
                            remoteSeamDrag = {};
                            SetCursorPos(releasePt.x, releasePt.y);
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
                        sentBtn = InjectMouseButton(btn, op.down, stats);
                        if (op.sessionId != 0 && btn == MouseButtonCode::Left && (op.down || calActive))
                        {
                            btnCurOk = (GetCursorPos(&btnCur) != FALSE);
                        }
                    }

                    if (!calActive && op.sessionId != 0 && btn == MouseButtonCode::Left)
                    {
                        if (op.down)
                        {
                            if (btnCurOk)
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                if (sm.State() == KvmState::ControlledByPeer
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
                    if (sm.State() == KvmState::ControlledByPeer
                        && sm.ActiveSessionId() == activeControlledSid)
                    {
                        KvmState const prev = sm.State();
                        AbortSuspendedReverseSourceDragLocked("secure_desktop_uac", /*deferNetworkSend=*/true);
                        auto escFx = sm.OnControlledDesktopInaccessible(
                            static_cast<uint64_t>(WallClockNowMs()),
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

            bool wantKeepalive = forceKeepalive || pendingForceKeepalive;
            pendingForceKeepalive = false;

            if (sm.State() != KvmState::CrossedToPeer)
            {
                coalescer.Reset();
                outboundQueue.clear();
                return out;
            }
            if (auto delta = coalescer.Flush(MonotonicNowUs()))
            {
                outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
            }
            if (outboundQueue.empty() && !wantKeepalive)
            {
                return out;
            }

            uint16_t flags = 0;
            if (outboundQueue.empty() && wantKeepalive) flags |= kBatchFlagKeepalive;
            if (config.swapCmdCtrl && ShouldSwapModifiersWithPeerLocked()) flags |= kBatchFlagSwapCmdCtrl;
            if (sm.CrossingArmedOnRemote()) flags |= kBatchFlagCrossingArmedOnRemote;

            size_t offset = 0;
            do
            {
                size_t chunk = (std::min)(outboundQueue.size() - offset, static_cast<size_t>(kMaxBatchEvents));
                KvmInputBatch batch{};
                batch.sessionId = sm.ActiveSessionId();
                batch.batchFlags = flags;
                if (chunk > 0)
                {
                    batch.events.assign(
                        outboundQueue.begin() + static_cast<ptrdiff_t>(offset),
                        outboundQueue.begin() + static_cast<ptrdiff_t>(offset + chunk));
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

        void ApplyCursorLockOnWorkerThread(bool lock, bool parkAtSafeCorner = false) noexcept
        {
            if (lock)
            {
                // 若 MouseHookProc 已即时加锁且无需重停泊安全角，绝不覆盖 lockAnchorPt 或移动光标
                if (localCursorLocked && !parkAtSafeCorner)
                {
                    RECT clipRect{ lockAnchorPt.x, lockAnchorPt.y, lockAnchorPt.x + 1, lockAnchorPt.y + 1 };
                    ClipCursor(&clipRect);
                    g_cursorClippedByKvm.store(true, std::memory_order_release);
                    return;
                }

                POINT cur{};
                GetCursorPos(&cur);
                POINT exitAnchorPt = cur;
                HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
                {
                    if (parkAtSafeCorner)
                    {
                        // 跨设备文件拖拽期间：锁定停泊至不触发边缘文件夹/任务栏悬停的安全角（rcWork 排除任意边任务栏）
                        LONG safeX = (std::max)(mi.rcWork.left + 1, mi.rcWork.right - 2);
                        LONG safeY = (std::min)(mi.rcWork.bottom - 2, mi.rcWork.top + 1);
                        exitAnchorPt.x = safeX;
                        exitAnchorPt.y = safeY;
                        if (exitAnchorPt.x != cur.x || exitAnchorPt.y != cur.y)
                        {
                            SetCursorPos(exitAnchorPt.x, exitAnchorPt.y);
                        }
                    }
                    else
                    {
                        // 严格停靠在跨出前的精确最后停留像素（绝不跳到屏幕中心！），
                        // 仅当光标越出当前显示器矩形时才夹紧 1px 回到显示器内。
                        LONG minX = mi.rcMonitor.left;
                        LONG maxX = (std::max)(mi.rcMonitor.left, mi.rcMonitor.right - 1);
                        LONG minY = mi.rcMonitor.top;
                        LONG maxY = (std::max)(mi.rcMonitor.top, mi.rcMonitor.bottom - 1);
                        exitAnchorPt.x = std::clamp(cur.x, minX, maxX);
                        exitAnchorPt.y = std::clamp(cur.y, minY, maxY);
                        if (exitAnchorPt.x != cur.x || exitAnchorPt.y != cur.y)
                        {
                            SetCursorPos(exitAnchorPt.x, exitAnchorPt.y);
                        }
                    }
                }
                lockAnchorPt = exitAnchorPt;
                RECT clipRect{ lockAnchorPt.x, lockAnchorPt.y, lockAnchorPt.x + 1, lockAnchorPt.y + 1 };
                ClipCursor(&clipRect);
                g_cursorClippedByKvm.store(true, std::memory_order_release);
                localCursorLocked = true;
                PostSyncServicePolicy();
            }
            else
            {
                localCursorLocked = false;
                DisarmCoalesceTimerOnWorkerThread();
                if (!reverseSourceCursorParked)
                {
                    g_cursorClippedByKvm.store(false, std::memory_order_release);
                    ClipCursor(nullptr);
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
                && !reverseInboundCoordinator.HasPendingOrActive()
                && !IsPrimaryLogicalMouseButtonDown())
            {
                physicalLeftDownInRemote = false;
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
                // CRITICAL: 绝不重拦截本进程通过 SendInput 注入的事件（防回环死锁）
                if (static_cast<uint64_t>(kb.dwExtraInfo) == kSelfInjectedExtraInfo)
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }
                // 受控会话期间所有 injected 事件（含第三方注入）零锁放行，避免与 DIT 形成 AB-BA 等待
                if ((kb.flags & LLKHF_INJECTED) != 0
                    && self->atomicState.load(std::memory_order_acquire) == static_cast<int>(KvmState::ControlledByPeer))
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }
                // 被控端极轻量键盘钩子：仅兜底 3×Esc 紧急收回与校准态/挂起配对 WM_KEYUP 的单按 ESC 截停，其余按键零锁立即放行
                bool const calEscBypass = (kb.vkCode == VK_ESCAPE)
                    && (self->atomicCalibrationActive.load(std::memory_order_acquire)
                        || self->atomicCalibrationEscPendingUp.load(std::memory_order_acquire));
                if (self->atomicRole.load(std::memory_order_acquire) == static_cast<int>(KvmRole::Controlled)
                    && kb.vkCode != VK_ESCAPE
                    && !calEscBypass)
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
                if (isDown || isUp)
                {
                    bool consume = false;
                    bool stateChanged = false;
                    KvmState nextState = KvmState::Locked;
                    uint64_t nowMs = MonotonicNowMs();
                    bool extended = (kb.flags & LLKHF_EXTENDED) != 0;
                    UINT vk = kb.vkCode;

                    {
                        std::lock_guard lock(self->stateMutex);
                        KvmState initialState = self->sm.State();

                        // 1. 更新物理修饰键状态（CrossedToPeer 期间低级钩子先于消费可见所有真实物理修饰键）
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

                        // 2a. 校准模式单按 ESC 前置拦截（优先于 CrossedToPeer 转发与 3×Esc）：
                        //     100% 吞掉按下、repeat 与退出后配对 WM_KEYUP，不转发远程 HID 0x29，不调用 OnEmergencyReclaim 保持会话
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

                        // 2b. 非校准态：检测 3× Esc (800ms) 紧急强制收回（忽略按住自动连发 repeat，在 CrossedToPeer / ControlledByPeer / ArmedLocal 下均生效）
                        bool handledByShortcut = false;
                        if (isDown && vk == VK_ESCAPE)
                        {
                            if (self->escDetector.RecordEscPress(nowMs, isEscRepeat))
                            {
                                KvmState prev = self->sm.State();
                                if (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer
                                    || (prev == KvmState::ArmedLocal && self->sm.IsCrossingToggleActive())
                                    || self->reverseSourceCoordinator.IsActive()
                                    || self->reverseInboundCoordinator.HasPendingOrActive())
                                {
                                    self->AbortSuspendedReverseSourceDragLocked("3x_esc", /*deferNetworkSend=*/true);
                                    self->AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                                    auto fx = self->sm.OnEmergencyReclaim(WallClockNowMs());
                                    self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                    self->OnSessionTransitionLocked(prev, self->sm.State());
                                    if (prev == KvmState::CrossedToPeer)
                                    {
                                        self->ApplyCursorLockOnWorkerThread(false);
                                    }
                                    handledByShortcut = true;
                                    consume = true;
                                }
                            }
                        }

                        // 2c. Toggle 快捷键全态边沿拦截 + 防远端卡键护栏（Locked / ArmedLocal / CrossedToPeer 全态生效）：
                        //     - 吞掉主键（如 VK_K）的 WM_KEYDOWN / WM_SYSKEYDOWN 及后续匹配的 WM_KEYUP / WM_SYSKEYUP（严禁透传被控端）；
                        //     - CrossedToPeer 命中时立即发 0x33 KvmKeyUpSweep 释放已转发修饰键并清除本地转发追踪。
                        if (!handledByShortcut && !calActiveNow && self->config.role == KvmRole::Controller)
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
                                        if (prev == KvmState::CrossedToPeer)
                                        {
                                            // 防远端卡键护栏：清空已转发修饰键追踪，sm.ToggleCrossingMode 将立刻附带 0x33 KvmKeyUpSweep
                                            self->MarkHeldTriggerKeysSuppressedLocked(/*emitSyntheticUp=*/false);
                                            self->vkForwardedToRemote.fill(false);
                                            self->vkForwardedHid.fill(0);
                                        }
                                        else if (prev == KvmState::ArmedLocal && self->sm.IsCrossingToggleActive()
                                            && self->reverseInboundCoordinator.IsActive())
                                        {
                                            auto d = self->reverseInboundCoordinator.OnTriggerReleased();
                                            self->ApplyReverseInboundDecisionLocked(d, std::nullopt, /*deferNetworkSend=*/true);
                                        }

                                        auto fx = self->sm.ToggleCrossingMode(WallClockNowMs());
                                        self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                        self->OnSessionTransitionLocked(prev, self->sm.State());
                                        if (self->sm.State() == KvmState::CrossedToPeer)
                                        {
                                            self->ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
                                        }
                                        else if (self->sm.State() != KvmState::ArmedLocal)
                                        {
                                            self->controllerLastGlowVisible = false;
                                            self->controllerLastGlowQuantAlpha = 0;
                                            self->controllerLastGlowSeamId.clear();
                                            self->controllerPrevGlowSeamId.clear();
                                            self->overlay.HideEdgeGlowImmediately();
                                        }
                                    }
                                }
                            }
                        }

                        if (!handledByShortcut)
                        {
                            // 3. 根据当前状态决定本地放行与远端转发
                            if (self->sm.State() == KvmState::CrossedToPeer)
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
                                else if (auto hid = Win32ToHid(static_cast<uint16_t>(kb.scanCode), extended, static_cast<uint16_t>(vk)))
                                {
                                    if (isDown)
                                    {
                                        bool isRepeat = (vk < 256) ? self->vkForwardedToRemote[vk] : false;
                                        if (vk < 256)
                                        {
                                            self->vkForwardedToRemote[vk] = true;
                                            self->vkForwardedHid[vk] = *hid;
                                        }
                                        if (auto delta = self->coalescer.Flush(MonotonicNowUs()))
                                        {
                                            self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                        }
                                        self->outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(*hid, true, isRepeat));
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
                                            if (auto delta = self->coalescer.Flush(MonotonicNowUs()))
                                            {
                                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                            }
                                            self->outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(*hid, false, false));
                                            self->ScheduleAsyncFlushLocked(false);
                                        }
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
                                        if (self->vkConsumedDownInRemote[vk])
                                        {
                                            // 消费配对孤儿 WM_KEYUP / WM_SYSKEYUP，防止孤儿 Alt Up 误激活本地窗口菜单栏
                                            self->vkConsumedDownInRemote[vk] = false;
                                            consume = true;
                                        }
                                        self->vkPassedToLocalOs[vk] = false;
                                        self->vkSuppressedAsTrigger[vk] = false;
                                    }
                                }
                                if (isDown && self->sm.State() == KvmState::ControlledByPeer)
                                {
                                    KvmState prev = self->sm.State();
                                    auto idleFx = self->sm.OnLocalPhysicalActivityWhileControlled(
                                        nowMs,
                                        self->sweepTracker.HasPressedInputs());
                                    self->ExecuteEffectsLocked(idleFx, /*deferNetworkSend=*/true);
                                    self->OnSessionTransitionLocked(prev, self->sm.State());
                                }
                            }
                        }

                        stateChanged = (initialState != self->sm.State());
                        nextState = self->sm.State();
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
            }
            return CallNextHookEx(nullptr, code, wParam, lParam);
        }

        static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam)
        {
            auto* self = s_threadSelf;
            if (code == HC_ACTION && self && lParam != 0)
            {
                auto const& ms = *reinterpret_cast<MSLLHOOKSTRUCT const*>(lParam);
                // CRITICAL: 忽略自注入事件
                if (static_cast<uint64_t>(ms.dwExtraInfo) == kSelfInjectedExtraInfo)
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }
                // 受控会话期间所有 injected 事件零锁放行
                if ((ms.flags & LLMHF_INJECTED) != 0
                    && self->atomicState.load(std::memory_order_acquire) == static_cast<int>(KvmState::ControlledByPeer))
                {
                    return CallNextHookEx(nullptr, code, wParam, lParam);
                }

                bool consume = false;
                bool stateChanged = false;
                KvmState nextState = KvmState::Locked;
                uint64_t nowMs = MonotonicNowMs();
                uint64_t nowUs = MonotonicNowUs();

                {
                    std::lock_guard lock(self->stateMutex);
                    KvmState initialState = self->sm.State();

                    // 0. 每次鼠标移动先对账物理按键状态（防止 UIPI / 系统热键漏掉 KEYUP）
                    if (wParam == WM_MOUSEMOVE && (self->sm.State() != KvmState::Locked || self->HeldInputsHasAny()))
                    {
                        self->ReconcilePhysicalHeldInputsLocked(nowMs, /*deferNetworkSend=*/true);
                    }

                    // 1. 追踪鼠标侧键配对抬起（Toggle 模式下侧键不再作为触发器，仅保护跨屏前后配对抬起）
                    bool xButtonPassedUpToLocal = false;
                    if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP)
                    {
                        WORD xbtn = HIWORD(ms.mouseData);
                        bool down = (wParam == WM_XBUTTONDOWN);
                        bool& passedFlag = (xbtn == XBUTTON2) ? self->mouseX2PassedToLocalOs : self->mouseX1PassedToLocalOs;
                        bool& consumedFlag = (xbtn == XBUTTON2) ? self->mouseX2ConsumedInRemote : self->mouseX1ConsumedInRemote;
                        if (self->sm.State() != KvmState::CrossedToPeer)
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
                            || curState == KvmState::ArmedLocal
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
                                SetCursorPos(railPt.x, railPt.y);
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
                                POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                    self->localSeamDrag.boundsPx,
                                    self->localSeamDrag.edge,
                                    self->localSeamDrag.currentRailPt.x,
                                    self->localSeamDrag.currentRailPt.y,
                                    /*insetPx=*/6);
                                self->localSeamDrag = {};
                                SetCursorPos(releasePt.x, releasePt.y);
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
                                // 落在发起端顶部「完成」轻浮层内：100% 放行点击
                                consume = false;
                            }
                            else
                            {
                                auto hit = self->HitTestBlueSeam(ms.pt.x, ms.pt.y, doneRect);
                                if (hit.has_value())
                                {
                                    // 在复合蓝带热区内按下左键：返回 1 吞掉 Down/Move/Up 并冻结跨屏，光标吸附至蓝边内侧 2px 滑轨
                                    self->localSeamDrag = {};
                                    self->localSeamDrag.active = true;
                                    self->localSeamDrag.seamId = hit->seamId;
                                    self->localSeamDrag.boundsPx = hit->boundsPx;
                                    self->localSeamDrag.edge = hit->edge;
                                    self->localSeamDrag.axis = hit->axis;
                                    self->localSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    self->localSeamDrag.tangentSign = hit->tangentSign;
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, ms.pt.x, ms.pt.y);
                                    self->localSeamDrag.anchorPt = startRail;
                                    self->localSeamDrag.currentRailPt = startRail;
                                    self->localSeamDrag.accumTangentPx = 0.0;
                                    SetCursorPos(startRail.x, startRail.y);
                                    self->QueueCalibrationCursor(startRail.x, startRail.y, true);
                                    self->QueueCalibrationDragUpdate(hit->seamId, 0.0);
                                    consume = true;
                                    calibrationHandled = true;
                                }
                            }
                        }
                    }

                    // 1c. 本地态（Locked / ArmedLocal / BlockedNoPeerDisplay）<5µs 纯内存拖拽手势跟踪
                    //     以及对称主控端反向入站拖拽 Path C 处理（WM_LBUTTONUP 吞掉并落点拉流）
                    if (!calibrationHandled
                        && (curState == KvmState::Locked
                            || curState == KvmState::ArmedLocal
                            || curState == KvmState::BlockedNoPeerDisplay))
                    {
                        if (self->reverseInboundCoordinator.IsActive())
                        {
                            if (wParam == WM_LBUTTONUP)
                            {
                                // 反向入站 Path C：保持跨屏快捷键松开物理左键 -> 吞掉 WM_LBUTTONUP、隐藏徽标、发 commit_source_cancel + 拉流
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
                            // WM_MOUSEMOVE 期间不触发本机 dragMonitor，交由下方第 2 节继续更新徽标位置与拖拽滞回
                        }
                        else if (wParam == WM_LBUTTONDOWN)
                        {
                            self->dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                            self->dragCache.Invalidate();
                            self->dragMonitor.CancelAndInvalidateGesture();
                            self->mouseLeftPassedToLocalOs = true;
                            self->dragStartPt = ms.pt;
                            self->dragStartMs = nowMs;
                            self->localDragThresholdMet = false;
                            self->activeDragGestureId = ++self->nextDragGestureId;
                        }
                        else if (wParam == WM_LBUTTONUP)
                        {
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
                            if (self->localDragThresholdMet && curState == KvmState::ArmedLocal)
                            {
                                self->MaybeSubmitDragProbeLocked(ms.pt, /*triggerEdge=*/false);
                            }
                        }
                    }

                    // 2. ArmedLocal 状态下：120/160Hz 移动光标光环，并检测是否推过或线段穿越重叠边缝
                    if (!calibrationHandled && !inDonePillRect
                        && (curState == KvmState::ArmedLocal || curState == KvmState::BlockedNoPeerDisplay))
                    {
                        if (wParam == WM_MOUSEMOVE)
                        {
                            if (curState == KvmState::ArmedLocal
                                && self->pendingReturnWarpSeq != self->ackedReturnWarpSeq)
                            {
                                // 异步 return Warp 尚未完成 SetCursorPos 与锚点同步，跳过本次 OnLocalCursorAt 防伪线段重跨
                            }
                            else
                            {
                                self->overlay.MoveHaloToCursor(ms.pt.x, ms.pt.y);
                                if (curState == KvmState::ArmedLocal)
                                {
                                    POINT curPt{};
                                    GetCursorPos(&curPt);
                                    int32_t dx = static_cast<int32_t>(ms.pt.x - curPt.x);
                                    int32_t dy = static_cast<int32_t>(ms.pt.y - curPt.y);
                                    bool const isReverseInboundActive = self->reverseInboundCoordinator.IsActive();
                                    bool const isLocalDragging = isReverseInboundActive
                                        || (self->mouseLeftPassedToLocalOs && self->localDragThresholdMet);
                                    auto fx = self->sm.OnLocalCursorAt(
                                        static_cast<double>(ms.pt.x),
                                        static_cast<double>(ms.pt.y),
                                        dx,
                                        dy,
                                        WallClockNowMs(),
                                        nowMs,
                                        isLocalDragging);

                                    bool resumedReverseInbound = false;
                                    if (fx.sendCrossEnter.has_value() && isReverseInboundActive)
                                    {
                                        // 反向入站 Path A：严格先入队 0x2B(resume_source)，随后 ExecuteEffectsLocked 入队 0x30(KvmCrossEnter)
                                        auto dec = self->reverseInboundCoordinator.OnRecrossToPeer(fx.sendCrossEnter->sessionId);
                                        self->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                                        self->physicalLeftDownInRemote = true;
                                        resumedReverseInbound = true;
                                    }

                                    self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                    self->OnSessionTransitionLocked(curState, self->sm.State());
                                    if (self->sm.State() == KvmState::CrossedToPeer)
                                    {
                                        self->controllerLastGlowVisible = false;
                                        self->controllerLastGlowQuantAlpha = 0;
                                        self->controllerLastGlowSeamId.clear();
                                        self->controllerPrevGlowSeamId.clear();
                                        self->overlay.HideEdgeGlowImmediately();

                                        bool const carryingFiles = !resumedReverseInbound
                                            && self->mouseLeftPassedToLocalOs
                                            && self->dragCache.HasValidCandidate(self->activeDragGestureId);
                                        if (carryingFiles)
                                        {
                                            // 跨设备文件拖拽：锁定停泊至安全角、保持 OLE 挂起、签发 m_dragFileToken + 0x2B(enter)
                                            self->PromoteCrossedDragIfReadyLocked(/*onHookThread=*/true);
                                        }
                                        else
                                        {
                                            // 立即就地锚定光标在最后停留像素，避免滑出且绝不跳中心
                                            self->ApplyCursorLockOnWorkerThread(true);
                                        }
                                        consume = true;
                                    }
                                    else if (self->sm.State() == KvmState::ArmedLocal && !calActive)
                                    {
                                        // 主控端窄带近边辉光判定（28→4 DIP smoothstep + 量化去重）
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
                                            self->overlay.UpdateEdgeGlow(gv, /*immediateHide=*/false);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // 3. CrossedToPeer 状态下：吞掉本地鼠标输入并经 2.5ms 合并异步发送至对端
                    else if (curState == KvmState::CrossedToPeer)
                    {
                        if (!self->localCursorLocked)
                        {
                            self->ApplyCursorLockOnWorkerThread(true, self->dragCoordinator.IsCrossedDragActive());
                        }
                        bool leftButtonPassedUpToLocal = false;
                        bool suppressRemoteLeftEvent = false;
                        if (wParam == WM_LBUTTONUP && self->dragCoordinator.IsCrossedDragActive())
                        {
                            // 路径 C：跨入对端后保持按住快捷键并松开左键 -> 吞掉 WM_LBUTTONUP，发 0x2C DragDropCommit + 安全取消源端
                            auto d = self->dragCoordinator.OnPhysicalLeftUpWhileCrossed();
                            self->ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                            self->ResetLocalDragTrackingLocked();
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONUP
                            && (self->dragCoordinator.ConsumePendingPhysicalLeftUp()
                                || self->reverseInboundCoordinator.ConsumePendingPhysicalLeftUp()))
                        {
                            // 路径 B / 安全中止后用户真正松开物理左键 -> 吞掉孤儿 WM_LBUTTONUP，不漏给本机也不转发对端
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONDOWN && self->dragCoordinator.IsCrossedDragActive())
                        {
                            // 拖拽期间绝不向目标端转发左键按下（防目标端误框选）
                            suppressRemoteLeftEvent = true;
                        }
                        else if (wParam == WM_LBUTTONUP && self->mouseLeftPassedToLocalOs)
                        {
                            // 非文件拖拽：跨屏前已放行给本地 OS 的左键按下，其配对松开必须还给本地 OS，防源端拖拽粘滞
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
                        switch (wParam)
                        {
                        case WM_MOUSEMOVE:
                        {
                            int32_t dx = static_cast<int32_t>(ms.pt.x - self->lockAnchorPt.x);
                            int32_t dy = static_cast<int32_t>(ms.pt.y - self->lockAnchorPt.y);
                            if (dx != 0 || dy != 0)
                            {
                                self->pollingController.RecordMouseActivity(static_cast<int64_t>(nowMs));
                                self->coalescer.AddDelta(dx, dy, nowUs);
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
                            if (auto delta = self->coalescer.Flush(nowUs))
                            {
                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                            }
                            self->outboundQueue.push_back(KvmInputRecord::MakeMouseButton(btn, down));
                            self->ScheduleAsyncFlushLocked(false);
                            break;
                        }
                        case WM_MOUSEWHEEL:
                        case WM_MOUSEHWHEEL:
                        {
                            int16_t raw = static_cast<int16_t>(HIWORD(ms.mouseData));
                            int32_t hUnits = (wParam == WM_MOUSEHWHEEL) ? static_cast<int32_t>(raw) : 0;
                            int32_t vUnits = (wParam == WM_MOUSEWHEEL) ? static_cast<int32_t>(raw) : 0;
                            if (auto delta = self->coalescer.Flush(nowUs))
                            {
                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                            }
                            if (!self->outboundQueue.empty()
                                && self->outboundQueue.back().eventKind == InputEventKind::MouseWheel)
                            {
                                self->outboundQueue.back().valX += hUnits;
                                self->outboundQueue.back().valY += vUnits;
                            }
                            else
                            {
                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseWheel(hUnits, vUnits, false));
                            }
                            self->ScheduleAsyncFlushLocked(false);
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    // 4. ControlledByPeer 状态下：若远端已闲置 >= 1.2s（仅空保活包），本机真实物理键鼠操作自动收回控制权
                    else if (curState == KvmState::ControlledByPeer)
                    {
                        bool triggerIdleCheck = false;
                        if (wParam == WM_LBUTTONDOWN
                            || wParam == WM_RBUTTONDOWN
                            || wParam == WM_MBUTTONDOWN
                            || wParam == WM_XBUTTONDOWN)
                        {
                            triggerIdleCheck = true;
                        }
                        else if (wParam == WM_MOUSEMOVE)
                        {
                            POINT curPt{};
                            if (GetCursorPos(&curPt) != FALSE)
                            {
                                double dx = static_cast<double>(ms.pt.x - curPt.x);
                                double dy = static_cast<double>(ms.pt.y - curPt.y);
                                self->controlledLocalMoveAccumPx += std::hypot(dx, dy);
                                if (self->controlledLocalMoveAccumPx >= 36.0)
                                {
                                    self->controlledLocalMoveAccumPx = 0.0;
                                    triggerIdleCheck = true;
                                }
                            }
                        }
                        if (triggerIdleCheck)
                        {
                            auto idleFx = self->sm.OnLocalPhysicalActivityWhileControlled(
                                nowMs,
                                self->sweepTracker.HasPressedInputs());
                            self->ExecuteEffectsLocked(idleFx, /*deferNetworkSend=*/true);
                            self->OnSessionTransitionLocked(curState, self->sm.State());
                        }
                    }

                    stateChanged = (initialState != self->sm.State());
                    nextState = self->sm.State();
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
        // （Toggle 快捷键 / 3xEsc 紧急解锁 / 键盘转发 / 鼠标跨屏锁定 / 窄带辉光 / 校准 / 跨设备文件拖拽）
        void ProcessRelayedHookEventsOnWorkerThread()
        {
            using namespace MiDisplay::InputService;
            std::vector<HookEvent> batch;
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
            bool policyMayHaveChanged = false;

            {
                std::lock_guard<std::mutex> lock(stateMutex);
                KvmState const initialState = sm.State();
                uint64_t const nowMs = MonotonicNowMs();
                uint64_t const nowUs = MonotonicNowUs();
                bool const calActive = atomicCalibrationActive.load(std::memory_order_acquire);

                for (auto const& ev : batch)
                {
                    switch (ev.kind)
                    {
                    case HookEventKind::ToggleHotkeyTriggered:
                    {
                        if (calActive || !config.enabled || config.role != KvmRole::Controller)
                        {
                            break;
                        }
                        KvmState const prev = sm.State();
                        if (prev == KvmState::CrossedToPeer)
                        {
                            MarkHeldTriggerKeysSuppressedLocked(/*emitSyntheticUp=*/false);
                            vkForwardedToRemote.fill(false);
                            vkForwardedHid.fill(0);
                        }
                        else if (prev == KvmState::ArmedLocal && sm.IsCrossingToggleActive()
                            && reverseInboundCoordinator.IsActive())
                        {
                            auto d = reverseInboundCoordinator.OnTriggerReleased();
                            ApplyReverseInboundDecisionLocked(d, std::nullopt, /*deferNetworkSend=*/true);
                        }
                        auto fx = sm.ToggleCrossingMode(WallClockNowMs());
                        ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                        OnSessionTransitionLocked(prev, sm.State());
                        if (sm.State() == KvmState::CrossedToPeer)
                        {
                            ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
                        }
                        else if (sm.State() != KvmState::ArmedLocal)
                        {
                            controllerLastGlowVisible = false;
                            controllerLastGlowQuantAlpha = 0;
                            controllerLastGlowSeamId.clear();
                            controllerPrevGlowSeamId.clear();
                            overlay.HideEdgeGlowImmediately();
                        }
                        policyMayHaveChanged = true;
                        break;
                    }
                    case HookEventKind::EmergencyEscTriggered:
                    {
                        KvmState const prev = sm.State();
                        if (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer
                            || (prev == KvmState::ArmedLocal && sm.IsCrossingToggleActive())
                            || reverseSourceCoordinator.IsActive()
                            || reverseInboundCoordinator.HasPendingOrActive())
                        {
                            AbortSuspendedReverseSourceDragLocked("3x_esc", /*deferNetworkSend=*/true);
                            AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                            auto fx = sm.OnEmergencyReclaim(WallClockNowMs());
                            ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            OnSessionTransitionLocked(prev, sm.State());
                            ApplyCursorLockOnWorkerThread(false);
                            policyMayHaveChanged = true;
                        }
                        break;
                    }
                    case HookEventKind::KeyDown:
                    case HookEventKind::KeyUp:
                    {
                        bool const isDown = (ev.kind == HookEventKind::KeyDown);
                        UINT const vk = static_cast<UINT>(ev.code);
                        uint16_t const scanCode = static_cast<uint16_t>(ev.dx & 0xFFFF);
                        bool const extended = (ev.flags & kHookKeyFlagExtended) != 0u;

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

                        if (sm.State() == KvmState::CrossedToPeer)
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
                            else if (auto hid = Win32ToHid(scanCode, extended, static_cast<uint16_t>(vk)))
                            {
                                if (isDown)
                                {
                                    bool const isRepeat = (vk < 256) ? vkForwardedToRemote[vk] : false;
                                    if (vk < 256)
                                    {
                                        vkForwardedToRemote[vk] = true;
                                        vkForwardedHid[vk] = *hid;
                                    }
                                    if (auto delta = coalescer.Flush(nowUs))
                                    {
                                        outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                    }
                                    outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(*hid, true, isRepeat));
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
                                        if (auto delta = coalescer.Flush(nowUs))
                                        {
                                            outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                        }
                                        outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(*hid, false, false));
                                        ScheduleAsyncFlushLocked(false);
                                    }
                                }
                            }
                        }
                        break;
                    }
                    case HookEventKind::MouseMoveAbs:
                    case HookEventKind::MouseMoveRel:
                    {
                        POINT const pt{ static_cast<LONG>(ev.x), static_cast<LONG>(ev.y) };
                        KvmState const curState = sm.State();
                        bool calibrationHandled = false;
                        bool inDonePillRect = false;

                        if (calActive
                            && (curState == KvmState::Locked
                                || curState == KvmState::ArmedLocal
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
                                SetCursorPos(railPt.x, railPt.y);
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
                                || curState == KvmState::ArmedLocal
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
                            if (localDragThresholdMet && curState == KvmState::ArmedLocal)
                            {
                                MaybeSubmitDragProbeLocked(pt, /*triggerEdge=*/false);
                            }
                        }

                        if (!calibrationHandled && !inDonePillRect
                            && (curState == KvmState::ArmedLocal || curState == KvmState::BlockedNoPeerDisplay))
                        {
                            if (curState == KvmState::ArmedLocal
                                && pendingReturnWarpSeq == ackedReturnWarpSeq)
                            {
                                overlay.MoveHaloToCursor(pt.x, pt.y);
                                int32_t dx = ev.dx;
                                int32_t dy = ev.dy;
                                if (dx == 0 && dy == 0 && hasLastRelayedCursor)
                                {
                                    dx = ev.x - lastRelayedCursorX;
                                    dy = ev.y - lastRelayedCursorY;
                                }
                                bool const isReverseInboundActive = reverseInboundCoordinator.IsActive();
                                bool const isLocalDragging = isReverseInboundActive
                                    || (mouseLeftPassedToLocalOs && localDragThresholdMet);
                                auto fx = sm.OnLocalCursorAt(
                                    static_cast<double>(pt.x),
                                    static_cast<double>(pt.y),
                                    dx,
                                    dy,
                                    WallClockNowMs(),
                                    nowMs,
                                    isLocalDragging);

                                bool resumedReverseInbound = false;
                                if (fx.sendCrossEnter.has_value() && isReverseInboundActive)
                                {
                                    auto dec = reverseInboundCoordinator.OnRecrossToPeer(fx.sendCrossEnter->sessionId);
                                    ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                                    physicalLeftDownInRemote = true;
                                    resumedReverseInbound = true;
                                }

                                ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                                OnSessionTransitionLocked(curState, sm.State());
                                if (sm.State() == KvmState::CrossedToPeer)
                                {
                                    controllerLastGlowVisible = false;
                                    controllerLastGlowQuantAlpha = 0;
                                    controllerLastGlowSeamId.clear();
                                    controllerPrevGlowSeamId.clear();
                                    overlay.HideEdgeGlowImmediately();

                                    bool const carryingFiles = !resumedReverseInbound
                                        && mouseLeftPassedToLocalOs
                                        && dragCache.HasValidCandidate(activeDragGestureId);
                                    if (carryingFiles)
                                    {
                                        PromoteCrossedDragIfReadyLocked(/*onHookThread=*/true);
                                    }
                                    else
                                    {
                                        // 锚定在跨出时的真实坐标点（无需 GetCursorPos，安全桌面同样精确）
                                        lockAnchorPt = pt;
                                        localCursorLocked = true;
                                        RECT clipRect{ lockAnchorPt.x, lockAnchorPt.y, lockAnchorPt.x + 1, lockAnchorPt.y + 1 };
                                        ClipCursor(&clipRect);
                                        g_cursorClippedByKvm.store(true, std::memory_order_release);
                                    }
                                    policyMayHaveChanged = true;
                                }
                                else if (sm.State() == KvmState::ArmedLocal && !calActive)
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
                                        overlay.UpdateEdgeGlow(gv, /*immediateHide=*/false);
                                    }
                                }
                            }
                        }
                        else if (curState == KvmState::CrossedToPeer)
                        {
                            if (!localCursorLocked)
                            {
                                ApplyCursorLockOnWorkerThread(true, dragCoordinator.IsCrossedDragActive());
                                policyMayHaveChanged = true;
                            }
                            int32_t dx = ev.dx;
                            int32_t dy = ev.dy;
                            if (ev.kind == HookEventKind::MouseMoveAbs && dx == 0 && dy == 0)
                            {
                                dx = static_cast<int32_t>(pt.x - lockAnchorPt.x);
                                dy = static_cast<int32_t>(pt.y - lockAnchorPt.y);
                            }
                            if (dx != 0 || dy != 0)
                            {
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

                        hasLastRelayedCursor = true;
                        lastRelayedCursorX = ev.x;
                        lastRelayedCursorY = ev.y;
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
                        POINT const pt{ static_cast<LONG>(ev.x), static_cast<LONG>(ev.y) };
                        KvmState const curState = sm.State();
                        bool calibrationHandled = false;

                        if (calActive && btn == MouseButtonCode::Left
                            && (curState == KvmState::Locked
                                || curState == KvmState::ArmedLocal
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
                                    POINT const releasePt = ComputeCalibrationSeamRailPoint(
                                        localSeamDrag.boundsPx,
                                        localSeamDrag.edge,
                                        localSeamDrag.currentRailPt.x,
                                        localSeamDrag.currentRailPt.y,
                                        /*insetPx=*/6);
                                    localSeamDrag = {};
                                    SetCursorPos(releasePt.x, releasePt.y);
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
                                    localSeamDrag.boundsPx = hit->boundsPx;
                                    localSeamDrag.edge = hit->edge;
                                    localSeamDrag.axis = hit->axis;
                                    localSeamDrag.mmPerPixel = hit->mmPerPixel;
                                    localSeamDrag.tangentSign = hit->tangentSign;
                                    POINT const startRail = ComputeCalibrationSeamRailPoint(hit->boundsPx, hit->edge, pt.x, pt.y);
                                    localSeamDrag.anchorPt = startRail;
                                    localSeamDrag.currentRailPt = startRail;
                                    localSeamDrag.accumTangentPx = 0.0;
                                    SetCursorPos(startRail.x, startRail.y);
                                    QueueCalibrationCursor(startRail.x, startRail.y, true);
                                    QueueCalibrationDragUpdate(hit->seamId, 0.0);
                                    calibrationHandled = true;
                                }
                            }
                        }

                        if (!calibrationHandled && btn == MouseButtonCode::Left
                            && (curState == KvmState::Locked
                                || curState == KvmState::ArmedLocal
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
                                }
                            }
                            else if (down)
                            {
                                dragCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                reverseInboundCoordinator.ClearPendingLeftUpOnNewLeftDown();
                                dragCache.Invalidate();
                                dragMonitor.CancelAndInvalidateGesture();
                                mouseLeftPassedToLocalOs = true;
                                dragStartPt = pt;
                                dragStartMs = nowMs;
                                localDragThresholdMet = false;
                                activeDragGestureId = ++nextDragGestureId;
                            }
                            else
                            {
                                (void)dragCoordinator.ConsumePendingPhysicalLeftUp();
                                (void)reverseInboundCoordinator.ConsumePendingPhysicalLeftUp();
                                ResetLocalDragTrackingLocked();
                            }
                        }
                        else if (curState == KvmState::CrossedToPeer)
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
                                if (auto delta = coalescer.Flush(nowUs))
                                {
                                    outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                }
                                outboundQueue.push_back(KvmInputRecord::MakeMouseButton(btn, down));
                                ScheduleAsyncFlushLocked(false);
                            }
                        }
                        break;
                    }
                    case HookEventKind::MouseWheel:
                    {
                        if (sm.State() == KvmState::CrossedToPeer)
                        {
                            int32_t const hUnits = ev.dx;
                            int32_t const vUnits = ev.dy;
                            if (hUnits != 0 || vUnits != 0)
                            {
                                if (auto delta = coalescer.Flush(nowUs))
                                {
                                    outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                }
                                if (!outboundQueue.empty()
                                    && outboundQueue.back().eventKind == InputEventKind::MouseWheel)
                                {
                                    outboundQueue.back().valX += hUnits;
                                    outboundQueue.back().valY += vUnits;
                                }
                                else
                                {
                                    outboundQueue.push_back(KvmInputRecord::MakeMouseWheel(hUnits, vUnits, false));
                                }
                                ScheduleAsyncFlushLocked(false);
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

            if (!out.Empty())
            {
                DisarmCoalesceTimerOnWorkerThread();
                DispatchOutboundPayloadsUnlocked(out);
            }
            if (stateChanged && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(nextState);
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
                    if (self->remoteDragVisualActive && self->sm.State() == KvmState::ControlledByPeer)
                    {
                        // 1) 正向 Mac->Win 入站拖拽浮标
                        showDrag = true;
                        dragIcon = self->remoteDragIconKind;
                        dragCount = self->remoteDragItemCount;
                    }
                    else if (self->sm.State() == KvmState::ControlledByPeer
                        && self->sm.CrossingArmedOnRemote()
                        && self->remoteInjectedLeftDown
                        && self->dragCache.HasValidCandidate(self->remoteDragGestureId))
                    {
                        // 2) 反向 Win(受控)->Mac 拖出文件徽标 + Glacier Teal 返回接缝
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
                std::lock_guard lock(self->stateMutex);
                bool wantLock = (wParam != 0)
                    && self->pendingLockState.load(std::memory_order_acquire)
                    && (self->sm.State() == KvmState::CrossedToPeer);
                bool parkSafe = (wParam == 2) || self->dragCoordinator.IsCrossedDragActive();
                self->ApplyCursorLockOnWorkerThread(wantLock, parkSafe);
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
                                self->PromoteCrossedDragIfReadyLocked(/*onHookThread=*/true);
                                out = self->CollectOutboundPayloadsLocked(false);
                            }
                        }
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
                            if (self->sm.State() == KvmState::ControlledByPeer && self->sm.CrossingArmedOnRemote())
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
                        item = self->pendingWarpQueue.back();
                        self->pendingWarpQueue.clear();
                        hasItem = true;
                    }
                    if (self->localCursorLocked && self->sm.State() != KvmState::CrossedToPeer)
                    {
                        self->ApplyCursorLockOnWorkerThread(false);
                    }
                }
                if (!hasItem)
                {
                    // 已被更晚的 Warp 合并消费，直接返回避免回跳到旧坐标
                    return 0;
                }
                // hookThread 零 SendInput：仅 SetCursorPos 立即落点，绝对坐标 SendInput 交给 injectThread（sessionId == 0 无条件执行）
                SetCursorPos(item.x, item.y);
                if (self->overlay.IsVisible())
                {
                    self->overlay.MoveHaloToCursor(item.x, item.y);
                }
                {
                    std::lock_guard lock(self->stateMutex);
                    if (item.seq > self->ackedReturnWarpSeq)
                    {
                        self->ackedReturnWarpSeq = item.seq;
                    }
                    if (self->sm.State() == KvmState::ArmedLocal)
                    {
                        self->sm.SyncCursorAnchor(static_cast<double>(item.x), static_cast<double>(item.y));
                    }
                }
                PendingInjectOp warpOp{};
                warpOp.kind = PendingInjectKind::WarpAbsolute;
                warpOp.sessionId = 0;
                warpOp.x = static_cast<int32_t>(item.x);
                warpOp.y = static_cast<int32_t>(item.y);
                self->EnqueueRemoteInject(warpOp);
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
                    self->hasLastRelayedCursor = false;

                    OutboundNetworkBatch out{};
                    bool stateChanged = false;
                    KvmState nextState = KvmState::Locked;
                    {
                        std::lock_guard<std::mutex> lock(self->stateMutex);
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
                    }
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
                if (wParam == kTimerWatchdog
                    && self->atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::ControlledByPeer))
                {
                    return 0;
                }
                OutboundNetworkBatch out{};
                bool stateChanged = false;
                KvmState nextState = KvmState::Locked;
                {
                    std::lock_guard lock(self->stateMutex);
                    if (wParam == kTimerFlushCoalescer)
                    {
                        if (self->sm.State() == KvmState::CrossedToPeer
                            && self->coalescer.ShouldFlush(MonotonicNowUs()))
                        {
                            out = self->CollectOutboundPayloadsLocked(false);
                        }
                    }
                    else if (wParam == kTimerKeepalive)
                    {
                        uint64_t nowMs = MonotonicNowMs();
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
                        KvmState prev = self->sm.State();
                        if (prev == KvmState::ControlledByPeer)
                        {
                            uint32_t expiredSid = self->sm.ActiveSessionId();
                            auto fx = self->sm.TickWatchdog(MonotonicNowMs());
                            self->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                            if (prev != self->sm.State())
                            {
                                self->QueueAsyncLogLocked(
                                    MiDisplay::LogLevel::Warn,
                                    "Soft KVM 受控态看门狗超时 (#" + std::to_string(expiredSid)
                                    + " > " + std::to_string(kWatchdogTimeoutMs) + "ms)，已释放粘键并回发 emergency_reclaim 解锁对端");
                            }
                            self->OnSessionTransitionLocked(prev, self->sm.State());
                            if (prev != self->sm.State())
                            {
                                stateChanged = true;
                                nextState = self->sm.State();
                            }
                            else if (self->sm.State() == KvmState::ControlledByPeer)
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
                                            MonotonicNowMs()))
                                    {
                                        KvmState const prevEsc = self->sm.State();
                                        self->AbortSuspendedReverseSourceDragLocked("secure_desktop_uac", /*deferNetworkSend=*/true);
                                        auto escFx = self->sm.OnControlledDesktopInaccessible(
                                            static_cast<uint64_t>(WallClockNowMs()),
                                            MonotonicNowMs(),
                                            "secure_desktop_uac");
                                        self->QueueAsyncLogLocked(
                                            MiDisplay::LogLevel::Warn,
                                            "[KVM] 看门狗检测到受控端 UAC/Winlogon 安全桌面不可达，自动弹回控制权至主控机");
                                        self->ExecuteEffectsLocked(escFx, /*deferNetworkSend=*/true);
                                        self->OnSessionTransitionLocked(prevEsc, self->sm.State());
                                        if (prevEsc != self->sm.State())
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
                                || self->pendingClearRemoteDragSession)
                            {
                                out = self->CollectOutboundPayloadsLocked(false);
                            }
                        }
                    }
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
                    bool const svcConnected = self->atomicServiceConnected.load(std::memory_order_acquire);
                    bool notifyCalAbort = false;
                    bool needServiceUnlock = false;
                    bool needServiceSweep = false;
                    KvmState prevState = KvmState::Locked;
                    KvmState nextState = KvmState::Locked;
                    OutboundNetworkBatch out{};
                    {
                        std::lock_guard lock(self->stateMutex);
                        prevState = self->sm.State();
                        auto const lockAction = MiDisplay::InputService::DesktopSwitchPolicy::EvaluateSessionLock(
                            prevState == KvmState::CrossedToPeer,
                            prevState == KvmState::ControlledByPeer,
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
                        else if (prevState == KvmState::ControlledByPeer)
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
                    if (needServiceUnlock)
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
                        self->SyncCapturePolicyToService(/*force=*/false);
                    }
                    if (needServiceSweep)
                    {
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
                else if (wParam == WTS_CONSOLE_DISCONNECT || wParam == WTS_REMOTE_DISCONNECT)
                {
                    bool notifyCalAbort = false;
                    KvmState prevState = KvmState::Locked;
                    KvmState nextState = KvmState::Locked;
                    OutboundNetworkBatch out{};
                    {
                        std::lock_guard lock(self->stateMutex);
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
                    if (self->atomicServiceConnected.load(std::memory_order_acquire))
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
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
                    if (self->atomicServiceConnected.load(std::memory_order_acquire))
                    {
                        (void)self->inputServiceClient.SendEmergencyUnlock(0);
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
            auto fx = sm.ReconcileActiveTopology(MonotonicNowMs(), WallClockNowMs());
            KvmState const next = sm.State();
            bool const hasEffects = (prev != next)
                || fx.sendCrossEnter.has_value()
                || fx.sendControlSync.has_value()
                || fx.sendCrossingModeSync.has_value()
                || fx.sendKeyUpSweep.has_value()
                || fx.updatePortalVisual.has_value()
                || fx.setLocalCursorLocked.has_value()
                || fx.crossingActiveChanged.has_value()
                || fx.notifyCrossing.has_value()
                || fx.runLocalKeyUpSweep;
            if (!hasEffects)
            {
                return;
            }
            if (prev == KvmState::CrossedToPeer && next != KvmState::CrossedToPeer)
            {
                AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "Soft KVM 对端无活跃可见屏，自动收回本机控制权");
            }
            else if (prev == KvmState::ControlledByPeer && next != KvmState::ControlledByPeer)
            {
                AbortSuspendedReverseSourceDragLocked("no_local_display", /*deferNetworkSend=*/true);
                QueueAsyncLogLocked(
                    MiDisplay::LogLevel::Info,
                    "Soft KVM 本机已无活跃可见屏，自动结束受控态并归还控制权");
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

        // 应用新配置（持有 stateMutex）。返回角色是否发生变化。
        // 角色切换时：若当前非 Locked，先安全执行 OnAbortOrDisconnect("role_changed") 清理粘键/解锁光标，再切换角色并重载钩子。
        bool ApplyConfigLocked(SoftKvmConfig const& next)
        {
            persistedConfig = next;
            NormalizeToggleHotkey(persistedConfig);
            persistedConfig.swapCmdCtrl = true;

            SoftKvmConfig eff = ComputeEffectiveConfigLocked();
            bool const roleChanged = (eff.role != config.role);
            if (roleChanged && (sm.State() != KvmState::Locked || sm.HasResidualCrossingSyncState()))
            {
                KvmState prev = sm.State();
                AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                AbortSuspendedReverseSourceDragLocked("role_changed", /*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                auto fx = sm.OnAbortOrDisconnect("role_changed");
                ExecuteEffectsLocked(fx);
                OnSessionTransitionLocked(prev, sm.State());
                NotifyStateChangedIfNeeded(prev, sm.State());
            }
            else if (roleChanged)
            {
                AbortSuspendedReverseSourceDragLocked("role_changed", /*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
            }

            config = eff;
            if (roleChanged)
            {
                ClearAllHeldAndDragInputsLocked();
            }
            atomicRole.store(static_cast<int>(config.role), std::memory_order_release);
            sm.Configure(config, localHostId);
            SyncStateAtomicsLocked();
            if (!config.enabled)
            {
                KvmState prev = sm.State();
                AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                AbortSuspendedReverseSourceDragLocked("disabled", /*deferNetworkSend=*/true);
                AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                auto fx = sm.OnAbortOrDisconnect("disabled");
                ExecuteEffectsLocked(fx);
                OnSessionTransitionLocked(prev, sm.State());
                NotifyStateChangedIfNeeded(prev, sm.State());
            }
            if (workerHwnd)
            {
                PostMessageW(workerHwnd, kMsgRefreshHooks, 0, 0);
            }
            return roleChanged;
        }

        // 角色驱动的最小钩子策略（仅在 hookThread 上调用）：
        //   系统输入服务钩子中继激活时：卸载本机重复的 WH_MOUSE_LL / WH_KEYBOARD_LL（改由 SYSTEM+UIAccess Helper 托管）
        //   Controlled：永不安装 WH_MOUSE_LL；WH_KEYBOARD_LL 仅在 ControlledByPeer 会话期间按需挂载（兜底 3×Esc），空闲态 0 钩子
        //   Controller：config.enabled 时挂载 WH_MOUSE_LL + WH_KEYBOARD_LL
        //   方案 #1 校准期：无论当前角色，临时挂载双钩子支持蓝带拖拽、自由跨屏与 3×Esc 安全逃生，退出立即恢复原策略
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
                    bool const isController = (config.role == KvmRole::Controller);
                    wantMouse = calActive || (enabled && isController);
                    wantKeyboard = calActive || escPending
                        || (enabled && (isController
                            || sm.State() == KvmState::ControlledByPeer
                            || reverseSourceCoordinator.IsActive()));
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
                    ApplyCursorLockOnWorkerThread(false);
                }
            }

            hooksInstalled.store(kbHook != nullptr || mouseHook != nullptr);
            if (!enabled && !calActive)
            {
                ApplyCursorLockOnWorkerThread(false);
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
            if (atomicState.load(std::memory_order_acquire) != static_cast<int>(KvmState::CrossedToPeer))
            {
                return;
            }
            OutboundNetworkBatch out{};
            {
                std::lock_guard lock(stateMutex);
                if (sm.State() == KvmState::CrossedToPeer && coalescer.HasPending())
                {
                    out = CollectOutboundPayloadsLocked(false);
                }
            }
            if (!out.Empty())
            {
                DispatchOutboundPayloadsUnlocked(out);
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

            // 1ms 高精尾包 WaitableTimer 替换 SetTimer(2ms)，消灭 15.625ms 系统时钟节拍尾包粘滞；
            // 仅在有未冲刷相对位移时单次武装（空闲 0Hz 唤醒），旧系统自动逐级回退普通 WaitableTimer -> SetTimer。
            constexpr DWORD kCreateWaitableTimerHighResolution = 0x00000002u;
            HANDLE hCoalesceTimer = CreateWaitableTimerExW(
                nullptr, nullptr, kCreateWaitableTimerHighResolution, TIMER_ALL_ACCESS);
            if (hCoalesceTimer == nullptr)
            {
                hCoalesceTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
            coalesceTimerHandle = hCoalesceTimer;
            coalesceTimerArmed = false;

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
            if (hCoalesceTimer != nullptr)
            {
                bool loopRunning = true;
                while (loopRunning)
                {
                    DWORD const waitRes = MsgWaitForMultipleObjectsEx(
                        1,
                        &hCoalesceTimer,
                        INFINITE,
                        QS_ALLINPUT,
                        MWMO_INPUTAVAILABLE);
                    if (waitRes == WAIT_FAILED)
                    {
                        break;
                    }
                    if (waitRes == WAIT_OBJECT_0)
                    {
                        FlushCoalescerOnTimerFire();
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
            ApplyCursorLockOnWorkerThread(false);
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
            m_impl->coalescer.SetWindowUs(m_impl->pollingController.ActiveWindowUs());
            m_impl->atomicCoalesceWindowUs.store(m_impl->pollingController.ActiveWindowUs(), std::memory_order_release);
            m_impl->atomicHasSlowSendStreak.store(false, std::memory_order_release);
            m_impl->calibrationActiveFlag = false;
            m_impl->calibrationRoleOverride.reset();
            m_impl->atomicCalibrationActive.store(false, std::memory_order_release);
            m_impl->localSeamDrag = {};
            m_impl->localHoveredSeamId.clear();
            m_impl->config = m_impl->ComputeEffectiveConfigLocked();
            m_impl->localHostId = std::move(localHostId);
            m_impl->callbacks = std::move(callbacks);
            m_impl->ClearAllHeldAndDragInputsLocked();
            m_impl->watchdogSecureDesktopDetector.Reset();
            m_impl->injectSecureDesktopDetector.Reset();
            m_impl->pendingReturnWarpSeq = 0;
            m_impl->ackedReturnWarpSeq = 0;
            m_impl->pendingWarpQueue.clear();
            m_impl->controlledLocalMoveAccumPx = 0.0;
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
                // 若当前已进入新的 ControlledByPeer 受控会话，跳过迟到的旧拖拽异步 LEFTUP 防止污染新会话
                if (impl->atomicState.load(std::memory_order_acquire) == static_cast<int>(KvmState::ControlledByPeer))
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
        {
            std::lock_guard<std::mutex> rlk(m_impl->relayedHookMutex);
            m_impl->relayedHookQueue.clear();
            m_impl->relayedHookPostPending = false;
        }
        m_impl->hasLastRelayedCursor = false;
        {
            std::lock_guard<std::mutex> plk(m_impl->policySendMutex);
            m_impl->hasLastSentPolicy = false;
        }
        try
        {
            // Thread 2：独立 injectThread（不装钩子、不跑消息泵）；Thread 3：纯净 hookThread
            m_impl->injectThread = std::thread([this] { m_impl->InjectLoop(); });
            m_impl->workerThread = std::thread([this] { m_impl->WorkerLoop(); });

            // 启动系统输入服务客户端（未安装服务时零轮询休眠，已安装时自动握手并无缝升级双向热路径）
            MiDisplay::InputService::InputServiceClientCallbacks svcCb{};
            svcCb.onHookEvents = [impl = m_impl.get()](MiDisplay::InputService::HookEventBatchPayload const& batch) {
                impl->EnqueueRelayedHookEvents(batch);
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
        return true;
    }

    void Engine::Stop()
    {
        if (!m_impl) return;
        Impl::OutboundNetworkBatch out{};
        {
            std::lock_guard lock(m_impl->stateMutex);
            KvmState prev = m_impl->sm.State();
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
            (void)m_impl->inputServiceClient.SendKeyUpSweep(0);
        }
        m_impl->inputServiceClient.Stop();
        m_impl->atomicServiceConnected.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopAttached.store(false, std::memory_order_release);
        m_impl->atomicServiceDesktopKind.store(0, std::memory_order_release);
        m_impl->atomicServiceHookRelayActive.store(false, std::memory_order_release);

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
        EmergencyUnlockCursorAtomic();
        {
            std::lock_guard lock(m_impl->stateMutex);
            m_impl->calibrationEscInterceptor.Reset();
            m_impl->atomicCalibrationEscPendingUp.store(false, std::memory_order_release);
        }
        m_impl->running.store(false);
    }

    void Engine::UpdateConfig(SoftKvmConfig const& config)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        m_impl->ApplyConfigLocked(config);
    }

    void Engine::SetLocalRole(KvmRole role, std::string controllerHostId, int64_t roleUpdatedAtMs)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        SoftKvmConfig next = m_impl->persistedConfig;
        next.role = role;
        next.controllerHostId = std::move(controllerHostId);
        next.roleUpdatedAtMs = roleUpdatedAtMs;
        m_impl->ApplyConfigLocked(next);
    }

    void Engine::SendRoleSyncToPeer()
    {
        if (!m_impl) return;
        std::function<bool(PeerProtocol::PeerMessageType, std::string_view)> sender;
        std::string json;
        {
            std::lock_guard lock(m_impl->stateMutex);
            sender = m_impl->callbacks.sendControlJson;
            json = SerializeKvmControlSync(m_impl->BuildPersistedRoleSyncMessageLocked());
        }
        if (sender)
        {
            sender(PeerProtocol::PeerMessageType::KvmControlSync, json);
        }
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
        {
            std::lock_guard lock(m_impl->stateMutex);
            auto const decision = m_impl->pollingController.Evaluate(input);
            uint64_t const winUs = m_impl->pollingController.ActiveWindowUs();
            m_impl->coalescer.SetWindowUs(winUs);
            m_impl->atomicCoalesceWindowUs.store(winUs, std::memory_order_release);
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
            if (prev == KvmState::ArmedLocal && m_impl->sm.IsCrossingToggleActive()
                && m_impl->reverseInboundCoordinator.IsActive())
            {
                auto d = m_impl->reverseInboundCoordinator.OnTriggerReleased();
                m_impl->ApplyReverseInboundDecisionLocked(d, std::nullopt, /*deferNetworkSend=*/false);
            }
            auto fx = m_impl->sm.ToggleCrossingMode(WallClockNowMs());
            m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/false);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            cur = m_impl->sm.State();
            out = m_impl->CollectOutboundPayloadsLocked(cur == KvmState::CrossedToPeer);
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
            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
            m_impl->AbortSuspendedReverseSourceDragLocked("tray_reclaim", /*deferNetworkSend=*/false);
            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
            auto fx = m_impl->sm.OnEmergencyReclaim(WallClockNowMs());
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

    bool Engine::IsCursorLockedOnPeer() const noexcept
    {
        if (!m_impl) return false;
        return m_impl->atomicCursorLockedOnPeer.load(std::memory_order_acquire);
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
                bool const hadReverse = m_impl->reverseSourceCoordinator.IsActive()
                    || m_impl->reverseInboundCoordinator.HasPendingOrActive();
                m_impl->AbortSuspendedReverseSourceDragLocked("disconnect", /*deferNetworkSend=*/false);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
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
                bool const hadReverse = m_impl->reverseSourceCoordinator.IsActive()
                    || m_impl->reverseInboundCoordinator.HasPendingOrActive();
                m_impl->AbortSuspendedReverseSourceDragLocked("disconnect", /*deferNetworkSend=*/false);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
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
        KvmState prev = KvmState::Locked;
        KvmState cur = KvmState::Locked;
        bool notifyRoleSynced = false;
        KvmRole syncedRole = KvmRole::Controlled;
        std::string syncedControllerHostId;
        int64_t syncedUpdatedAtMs = 0;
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
                    // 会话建立兜底填充对端身份/OS：统一依赖显式 SetKnownPeerInfo 与已知拓扑 OS，严禁根据 swapCmdCtrl 启发式猜测对端 OS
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

                    m_impl->PurgeStaleInjectOps(0);
                    auto fx = m_impl->sm.OnRemoteCrossEnter(*msg, nowMs);
                    bool const enteredControlled = (m_impl->sm.State() == KvmState::ControlledByPeer);

                    if (hadSuspendedReverse)
                    {
                        if (wasAwaitingResume && enteredControlled)
                        {
                            // Path A 无损恢复挂起的 DoDragDrop：先解除停泊、保留 Left 不扫起，重新纳管 sweepTracker 并恢复远端拖拽态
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
                            // OnRemoteCrossEnter 拒绝进入 ControlledByPeer：立即解除停泊并安全取消挂起拖拽，绝不遗留僵死 DoDragDrop
                            m_impl->AbortSuspendedReverseSourceDragLocked(
                                "resume_cross_enter_rejected",
                                /*deferNetworkSend=*/true,
                                /*injectLeftUpInSta=*/true);
                        }
                        else if (enteredControlled)
                        {
                            // 未经 resume_source 的意外 0x30 CrossEnter 且已接受新会话：
                            // 先解除停泊、在 WarpAbsolute 之前按 FIFO 同步排入 sessionId=0 的 LeftUp 干净结束旧拖拽，
                            // 同时禁止 STA 线程延迟再注入异步 LEFTUP 污染新会话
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

                    m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmCrossLeave:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmCrossLeave(json))
                {
                    auto fx = m_impl->sm.OnRemoteCrossLeave(*msg, nowMs);
                    if (prev == KvmState::CrossedToPeer
                        && m_impl->sm.State() != KvmState::CrossedToPeer
                        && m_impl->dragCoordinator.IsCrossedDragActive())
                    {
                        // 路径 A：拖错拉回源端（不松左键、按住快捷键经 0x31 CrossLeave 返回）
                        // 发 0x2B(cancel) 熄灭对端浮标并吊销 m_dragFileToken，保留 mouseLeftPassedToLocalOs 无缝续接源端 DoDragDrop！
                        auto d = m_impl->dragCoordinator.OnReturnedToSourceViaCrossLeave();
                        m_impl->ApplyDeferredDragDecisionLocked(d, /*deferNetworkSend=*/true);
                    }
                    else if (prev == KvmState::CrossedToPeer
                        && m_impl->sm.State() != KvmState::CrossedToPeer
                        && m_impl->reverseInboundCoordinator.IsPending())
                    {
                        // 对称主控端接收对端反向拖拽：严格要求已落入 ArmedLocal 且触发键与物理左键均按住；
                        // 若 OnRemoteCrossLeave 因中止锁存/拓扑丢失/禁用退回 Locked，则必须回退 AbortInFlight 防止隐形僵尸拖拽
                        bool const triggerHeld = (m_impl->sm.State() == KvmState::ArmedLocal)
                            && m_impl->sm.IsEffectiveCrossingOpen();
                        bool const physicalLeftDown = m_impl->physicalLeftDownInRemote
                            || m_impl->mouseLeftPassedToLocalOs
                            || IsPrimaryLogicalMouseButtonDown();
                        auto dec = m_impl->reverseInboundCoordinator.OnRemoteCrossLeave(triggerHeld, physicalLeftDown);
                        if (dec.kind == ReverseInboundDragActionKind::Activated)
                        {
                            m_impl->physicalLeftDownInRemote = false;
                        }
                        m_impl->ApplyReverseInboundDecisionLocked(dec, std::nullopt, /*deferNetworkSend=*/true);
                    }
                    m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmInputBatch:
            {
                auto batchOpt = DecodeKvmInputBatch(payload.data(), payload.size());
                if (!batchOpt) break;
                auto const& batch = *batchOpt;
                bool const wasControlled = (m_impl->sm.State() == KvmState::ControlledByPeer);
                bool const prevArmed = wasControlled && m_impl->sm.CrossingArmedOnRemote();
                auto fx = m_impl->sm.OnRemoteInputBatch(batch, nowMs);
                m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);

                if (m_impl->sm.State() != KvmState::ControlledByPeer)
                {
                    break;
                }
                m_impl->sweepTracker.TouchHeartbeat(nowMs);
                uint32_t activeSid = m_impl->sm.ActiveSessionId();
                bool armedRemote = m_impl->sm.CrossingArmedOnRemote();
                if (armedRemote && !prevArmed
                    && m_impl->remoteInjectedLeftDown
                    && m_impl->remoteDragThresholdMet)
                {
                    // 对端刚按下跨屏快捷键：立即触发/复用受控端反向拖拽探测与徽标刷新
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
                    wasControlled && (armedRemote != prevArmed),
                    armedRemote);

                uint64_t const batchNowUs = MonotonicNowUs();

                // CRITICAL: 仅在 stateMutex 内收集待入队事件，待 stateMutex 释放后再统一入队并单次 notify_one()，
                // 彻底消除 ctrlReadThread 持 stateMutex 期间唤醒高优 injectThread 造成的优先级反转锁护航。
                batchInjectOps.reserve(batch.events.size());
                for (auto const& rec : batch.events)
                {
                    switch (rec.eventKind)
                    {
                    case InputEventKind::MouseMoveRelative:
                    {
                        if (rec.valX != 0 || rec.valY != 0)
                        {
                            PendingInjectOp op{};
                            op.kind = PendingInjectKind::MouseMoveRelative;
                            op.checkReturnSeam = armedRemote;
                            op.sessionId = activeSid;
                            op.x = rec.valX;
                            op.y = rec.valY;
                            op.enqueueUs = batchNowUs;
                            batchInjectOps.push_back(op);
                        }
                        break;
                    }
                    case InputEventKind::MouseButton:
                    {
                        auto btn = static_cast<MouseButtonCode>(rec.code);
                        bool down = (rec.argU8 & 0x01u) != 0;
                        m_impl->sweepTracker.OnMouseButtonEvent(btn, down, nowMs);
                        PendingInjectOp op{};
                        op.kind = PendingInjectKind::MouseButton;
                        op.down = down;
                        op.code = static_cast<uint16_t>(btn);
                        op.sessionId = activeSid;
                        op.enqueueUs = batchNowUs;
                        batchInjectOps.push_back(op);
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
                            PendingInjectOp op{};
                            op.kind = PendingInjectKind::MouseWheel;
                            op.sessionId = activeSid;
                            op.x = emitted.horizontal;
                            op.y = emitted.vertical;
                            op.enqueueUs = batchNowUs;
                            batchInjectOps.push_back(op);
                        }
                        break;
                    }
                    case InputEventKind::KeyEvent:
                    {
                        bool down = (rec.argU8 & kKeyArgDownBit) != 0;
                        uint16_t mappedHid = ApplyPeerModifierMap(
                            rec.code,
                            "windows",
                            PeerProtocol::NormalizeOsTag(m_impl->peerOs));
                        m_impl->sweepTracker.OnKeyEvent(mappedHid, down, nowMs);
                        PendingInjectOp op{};
                        op.kind = PendingInjectKind::KeyHid;
                        op.down = down;
                        op.code = mappedHid;
                        op.sessionId = activeSid;
                        op.enqueueUs = batchNowUs;
                        batchInjectOps.push_back(op);
                        break;
                    }
                    }
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmKeyUpSweep:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmKeyUpSweep(json))
                {
                    auto fx = m_impl->sm.OnRemoteKeyUpSweep(*msg);
                    m_impl->ExecuteEffectsLocked(fx, /*deferNetworkSend=*/true);
                }
                break;
            }
            case PeerProtocol::PeerMessageType::KvmControlSync:
            {
                std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
                if (auto msg = ParseKvmControlSync(json))
                {
                    if (msg->action == kControlActionRoleSync)
                    {
                        // 0x34 role_sync：确定性 LWW 裁决（始终以持久化角色 persistedConfig 裁决，绝不被校准临时角色覆盖污染）
                        auto const& cfg = m_impl->persistedConfig;
                        auto res = ResolveKvmRoleSync(
                            m_impl->localHostId,
                            "windows",
                            cfg.role,
                            cfg.controllerHostId,
                            cfg.roleUpdatedAtMs,
                            m_impl->peerHostId,
                            m_impl->peerOs,
                            msg->controllerHostId,
                            msg->roleUpdatedAtMs);
                        bool const changed = (res.nextLocalRole != cfg.role)
                            || (res.nextControllerHostId != cfg.controllerHostId)
                            || (res.nextUpdatedAtMs != cfg.roleUpdatedAtMs);
                        if (changed)
                        {
                            SoftKvmConfig next = cfg;
                            next.role = res.nextLocalRole;
                            next.controllerHostId = res.nextControllerHostId;
                            next.roleUpdatedAtMs = res.nextUpdatedAtMs;
                            m_impl->ApplyConfigLocked(next);
                            notifyRoleSynced = true;
                            syncedRole = m_impl->persistedConfig.role;
                            syncedControllerHostId = m_impl->persistedConfig.controllerHostId;
                            syncedUpdatedAtMs = m_impl->persistedConfig.roleUpdatedAtMs;
                        }
                        if (res.shouldEchoRoleSync)
                        {
                            // 本机时间戳更新：回发持久化 role_sync 对齐对端（随本函数末尾统一在无锁状态下发出）
                            m_impl->pendingControlJsonQueue.emplace_back(
                                PeerProtocol::PeerMessageType::KvmControlSync,
                                SerializeKvmControlSync(m_impl->BuildPersistedRoleSyncMessageLocked()));
                        }
                    }
                    else if (msg->action == kControlActionCrossingModeSync
                        && msg->crossingActive.value_or(false)
                        && !m_impl->config.enabled)
                    {
                        // 本端（被控端）已禁用跨屏键鼠：立即回发 0x34 crossing_mode_reject 通知主控端弹出「对端已禁用跨屏键鼠」
                        auto rejectMsg = MakeCrossingModeRejectMessage(msg->sessionId, "peer_disabled", msg->epochMs);
                        m_impl->pendingControlJsonQueue.emplace_back(
                            PeerProtocol::PeerMessageType::KvmControlSync,
                            SerializeKvmControlSync(rejectMsg));
                    }
                    else
                    {
                        auto fx = m_impl->sm.OnRemoteControlSync(*msg, nowMs);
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
                || m_impl->pendingCrossingModeNotify)
            {
                out = m_impl->CollectOutboundPayloadsLocked(false);
            }
        }

        if (!batchInjectOps.empty())
        {
            m_impl->EnqueueRemoteInjectBatch(batchInjectOps);
        }

        if (!out.Empty())
        {
            m_impl->DispatchOutboundPayloadsUnlocked(out);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
        if (notifyRoleSynced && m_impl->callbacks.onRoleSynced)
        {
            m_impl->callbacks.onRoleSynced(syncedRole, syncedControllerHostId, syncedUpdatedAtMs);
        }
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
                if (m_impl->config.role == KvmRole::Controller)
                {
                    uint32_t const activeSid = m_impl->sm.ActiveSessionId();
                    if (m_impl->sm.State() == KvmState::CrossedToPeer
                        && IsValidReverseInboundDragEnterPayload(pkt, activeSid))
                    {
                        m_impl->reverseInboundCoordinator.OnRemoteEnterWhileCrossed(pkt, nowMs);
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Info,
                            "[DRAG-REV] ctrl_recv_enter_pending dragId=" + pkt.dragId
                            + " sid=#" + std::to_string(pkt.kvmSessionId)
                            + " count=" + std::to_string(pkt.itemCount)
                            + " icon=" + ClipboardSync::DragFileIconKindToString(pkt.iconKind));
                    }
                    else
                    {
                        m_impl->QueueAsyncLogLocked(
                            MiDisplay::LogLevel::Warn,
                            "[DRAG-REV] ctrl_drop_invalid_enter dragId=" + pkt.dragId
                            + " state=" + std::to_string(static_cast<int>(m_impl->sm.State()))
                            + " pktSid=#" + std::to_string(pkt.kvmSessionId)
                            + " activeSid=#" + std::to_string(activeSid)
                            + " tokenEmpty=" + (pkt.token.empty() ? "1" : "0")
                            + " items=" + std::to_string(pkt.items.size()));
                    }
                    // Controller 角色下所有入站 0x2B(enter)（含过期或非法载荷）一律消费，严禁透传到 ClipboardAndFileSync 污染 activeRemoteDrag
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
            m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/false);
            m_impl->AbortSuspendedReverseSourceDragLocked("system_suspend", /*deferNetworkSend=*/false);
            m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/false);
            m_impl->ClearAllHeldAndDragInputsLocked();
            m_impl->watchdogSecureDesktopDetector.Reset();
            auto fx = m_impl->sm.OnAbortOrDisconnect("system_suspend");
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(prev, m_impl->sm.State());
            out = m_impl->CollectOutboundPayloadsLocked(false);
            cur = m_impl->sm.State();
        }
        EmergencyUnlockCursorAtomic();
        if (m_impl->atomicServiceConnected.load(std::memory_order_acquire))
        {
            (void)m_impl->inputServiceClient.SendEmergencyUnlock(0);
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
                WallClockNowMs(),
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
        std::optional<KvmRole> runtimeRoleOverride,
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
        {
            std::lock_guard<std::mutex> lock(m_impl->stateMutex);
            prev = m_impl->sm.State();
            m_impl->localSeamDrag = {};
            m_impl->localHoveredSeamId.clear();

            bool const prevActive = m_impl->calibrationActiveFlag;
            m_impl->calibrationActiveFlag = active;
            m_impl->calibrationRoleOverride = active ? runtimeRoleOverride : std::nullopt;
            m_impl->atomicCalibrationActive.store(active, std::memory_order_release);

            SoftKvmConfig eff = m_impl->ComputeEffectiveConfigLocked();
            bool const roleChanged = (eff.role != m_impl->config.role);
            // 仅在角色真正切换、非正常提交退出（abort_safety / user_cancel / 断连 / 超时）或 Soft KVM 未开启时强制回收会话；
            // 启动校准(!roleChanged)及正常提交退出(preserveActiveSession && eff.enabled && !roleChanged)严格保持在途 ControlledByPeer/CrossedToPeer 会话。
            bool const shouldAbort = roleChanged
                || (!active && prevActive && (!preserveActiveSession || !eff.enabled));
            if (shouldAbort && (m_impl->sm.State() != KvmState::Locked
                || m_impl->reverseSourceCoordinator.IsActive()
                || m_impl->reverseInboundCoordinator.HasPendingOrActive()))
            {
                KvmState beforeAbort = m_impl->sm.State();
                m_impl->AbortActiveCrossedDragLocked(/*deferNetworkSend=*/true);
                m_impl->AbortSuspendedReverseSourceDragLocked(
                    active ? "calibration_role_switch" : "calibration_end",
                    /*deferNetworkSend=*/true);
                m_impl->AbortReverseInboundDragLocked(/*deferNetworkSend=*/true);
                m_impl->ClearAllHeldAndDragInputsLocked();
                m_impl->watchdogSecureDesktopDetector.Reset();
                auto abortFx = m_impl->sm.OnAbortOrDisconnect(active ? "calibration_role_switch" : "calibration_end");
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
            auto fx = m_impl->sm.SetCalibrationFreeCross(active, MonotonicNowMs());
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->OnSessionTransitionLocked(beforeFreeCross, m_impl->sm.State());
            if (m_impl->sm.State() == KvmState::CrossedToPeer
                && m_impl->sm.CrossingArmedOnRemote() != prevArmedRemote)
            {
                m_impl->ScheduleAsyncFlushLocked(/*forceKeepalive=*/true);
            }
            cur = m_impl->sm.State();

            if (m_impl->workerHwnd)
            {
                PostMessageW(m_impl->workerHwnd, kMsgRefreshHooks, 0, 0);
                PostMessageW(m_impl->workerHwnd, kMsgApplyVisual, 0, 0);
            }
        }
        m_impl->NotifyStateChangedIfNeeded(prev, cur);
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
    void Engine::SetLocalRole(KvmRole, std::string, int64_t) {}
    void Engine::SendRoleSyncToPeer() {}
    void Engine::SetKnownPeerInfo(std::string_view, std::string_view, std::string_view) {}
    void Engine::UpdateLinkPollingQuality(LinkPollingInput const&) {}
    void Engine::ToggleCrossingMode() {}
    void Engine::ReclaimCursorToController() {}
    bool Engine::IsCrossingActive() const noexcept { return false; }
    bool Engine::IsCursorLockedOnPeer() const noexcept { return false; }
    bool Engine::IsPointHittingCrossDeviceSeam(double, double) const noexcept { return false; }
    void Engine::UpdateTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::SharedPeerLayout const&) {}
    void Engine::UpdateUnifiedTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::UnifiedWorkspaceLayout const&) {}
    void Engine::HandleControlMessage(PeerProtocol::PeerMessageType, std::vector<uint8_t> const&) {}
    void Engine::HandleSystemSuspendOrLock() {}
    void Engine::NotifyLocalSwitchedDisplayToPeer(std::string_view, bool) {}
    void Engine::SetCalibrationFreeCrossActive(bool) {}
    void Engine::SetCalibrationSession(bool, std::optional<KvmRole>, Calibration::OverlayScene const&, PeerProtocol::UnifiedWorkspaceLayout const&, bool) {}
    void Engine::UpdateCalibrationGeometry(Calibration::OverlayScene const&, PeerProtocol::UnifiedWorkspaceLayout const&) {}
    bool Engine::HandleDragSessionSync(std::vector<uint8_t> const&) { return false; }
    void Engine::SetRemoteDragVisual(bool, ClipboardSync::DragFileIconKind, int) {}
    KvmState Engine::CurrentState() const noexcept { return m_impl ? m_impl->state : KvmState::Locked; }
    InputServiceStatus Engine::GetInputServiceStatus() const { return {}; }
    void Engine::RefreshInputServiceConnection() {}
} // namespace SoftKvm

#endif
