#include "SoftKvmEngine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include "Startup.h"
#include "Util.h"
#include <windows.h>
#include <wtsapi32.h>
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

        constexpr UINT_PTR kTimerFlushCoalescer = 1;
        constexpr UINT_PTR kTimerKeepalive = 2;
        constexpr UINT_PTR kTimerWatchdog = 3;

        std::atomic<bool> g_cursorClippedByKvm{ false };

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

        bool RunSchtasksHidden(std::wstring const& args, DWORD* outExitCode = nullptr) noexcept
        {
            wchar_t sysDir[MAX_PATH]{};
            UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
            std::wstring exe = (n > 0 && n < MAX_PATH)
                ? (std::wstring(sysDir, n) + L"\\schtasks.exe")
                : L"schtasks.exe";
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

        void InjectKeyHid(uint16_t hidUsage, bool down) noexcept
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
            SendInput(1, &in, sizeof(INPUT));
        }

        void InjectMouseButton(MouseButtonCode button, bool down) noexcept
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
                return;
            }
            SendInput(1, &in, sizeof(INPUT));
        }

        void InjectMouseMoveRelative(int32_t dx, int32_t dy) noexcept
        {
            if (dx == 0 && dy == 0) return;
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = dx;
            in.mi.dy = dy;
            in.mi.dwFlags = MOUSEEVENTF_MOVE;
            in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            SendInput(1, &in, sizeof(INPUT));
        }

        void InjectMouseWarpAbsolute(double x, double y) noexcept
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
            SendInput(1, &in, sizeof(INPUT));
        }

        void InjectMouseWheel(int32_t hDelta, int32_t vDelta) noexcept
        {
            if (vDelta != 0)
            {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                in.mi.mouseData = static_cast<DWORD>(vDelta);
                in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                SendInput(1, &in, sizeof(INPUT));
            }
            if (hDelta != 0)
            {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                in.mi.mouseData = static_cast<DWORD>(hDelta);
                in.mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
                SendInput(1, &in, sizeof(INPUT));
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

    bool SetElevatedStartupTaskEnabled(bool enabled) noexcept
    {
        if (enabled)
        {
            wchar_t exePath[MAX_PATH]{};
            DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            if (len == 0 || len >= MAX_PATH) return false;
            std::string exeUtf8 = Util::WideToUtf8(std::wstring(exePath, len));
            auto argsUtf8 = BuildCreateElevatedTaskArgsUtf8(exeUtf8);
            if (!argsUtf8) return false;
            bool ok = RunSchtasksHidden(Util::Utf8ToWide(*argsUtf8));
            if (ok)
            {
                // 避免与 HKCU Run 项在登录时重复拉起两份实例
                Startup::SetEnabled(false);
            }
            return ok;
        }
        else
        {
            std::wstring args = Util::Utf8ToWide(BuildDeleteElevatedTaskArgsUtf8());
            DWORD exitCode = 0;
            RunSchtasksHidden(args, &exitCode);
            // 若任务本来不存在也视作关闭成功
            return !IsElevatedStartupTaskInstalled();
        }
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
        SoftKvmConfig config{};
        std::string localHostId;
        SoftKvmStateMachine sm;
        MouseDeltaCoalescer coalescer;
        WheelAccumulator wheelAcc{ 1, 1.0 }; // Windows 支持高精亚格 WHEEL_DELTA 平滑滚动
        EmergencyEscDetector escDetector;
        KeyUpSweepTracker sweepTracker;
        EngineCallbacks callbacks{};

        // 钩子线程直接维护的物理按键状态
        HeldTriggerInputs heldInputs{};
        bool localCursorLocked{ false };
        POINT lockAnchorPt{ 0, 0 };
        uint64_t lastSentBatchMs{ 0 };
        std::vector<KvmInputRecord> outboundQueue;

        // 跨线程同步给 Overlay 的最新视觉状态
        PortalVisualState pendingVisual{};
        POINT pendingWarpPt{ 0, 0 };
        std::atomic<bool> pendingLockState{ false };
        std::atomic<int> atomicState{ static_cast<int>(KvmState::Locked) };
        std::atomic<bool> running{ false };
        std::atomic<bool> hooksInstalled{ false };

        std::thread workerThread;
        DWORD workerThreadId{ 0 };
        HWND workerHwnd{ nullptr };
        HHOOK kbHook{ nullptr };
        HHOOK mouseHook{ nullptr };
        CursorPortalOverlay overlay;

        void ExecuteEffectsLocked(StateMachineEffects const& fx)
        {
            atomicState.store(static_cast<int>(sm.State()), std::memory_order_release);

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
                if (workerHwnd)
                {
                    PostMessageW(workerHwnd, kMsgWarpCursor,
                        static_cast<WPARAM>(pendingWarpPt.x),
                        static_cast<LPARAM>(pendingWarpPt.y));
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
            if (fx.sendCrossEnter && callbacks.sendControlJson)
            {
                std::string json = SerializeKvmCrossEnter(*fx.sendCrossEnter);
                callbacks.sendControlJson(PeerProtocol::PeerMessageType::KvmCrossEnter, json);
                lastSentBatchMs = MonotonicNowMs();
            }
            if (fx.sendCrossLeave && callbacks.sendControlJson)
            {
                std::string json = SerializeKvmCrossLeave(*fx.sendCrossLeave);
                callbacks.sendControlJson(PeerProtocol::PeerMessageType::KvmCrossLeave, json);
            }
            if (fx.sendKeyUpSweep && callbacks.sendControlJson)
            {
                std::string json = SerializeKvmKeyUpSweep(*fx.sendKeyUpSweep);
                callbacks.sendControlJson(PeerProtocol::PeerMessageType::KvmKeyUpSweep, json);
            }
            if (fx.sendControlSync && callbacks.sendControlJson)
            {
                std::string json = SerializeKvmControlSync(*fx.sendControlSync);
                callbacks.sendControlJson(PeerProtocol::PeerMessageType::KvmControlSync, json);
            }
        }

        void NotifyStateChangedIfNeeded(KvmState prev, KvmState cur)
        {
            if (prev != cur && callbacks.onStateChanged)
            {
                callbacks.onStateChanged(cur);
            }
        }

        void RunLocalKeyUpSweepLocked()
        {
            auto drained = sweepTracker.DrainAll();
            wheelAcc.Reset();
            for (auto btn : drained.mouseButtons)
            {
                InjectMouseButton(btn, false);
            }
            for (uint16_t hid : drained.hidKeys)
            {
                InjectKeyHid(hid, false);
            }
        }

        void SendOutboundBatchLocked(bool forceKeepalive)
        {
            if (sm.State() != KvmState::CrossedToPeer)
            {
                coalescer.Reset();
                outboundQueue.clear();
                return;
            }
            if (auto delta = coalescer.Flush())
            {
                outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
            }
            if (outboundQueue.empty() && !forceKeepalive)
            {
                return;
            }

            uint16_t flags = 0;
            if (outboundQueue.empty() && forceKeepalive) flags |= kBatchFlagKeepalive;
            if (config.swapCmdCtrl) flags |= kBatchFlagSwapCmdCtrl;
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
                    if (callbacks.sendControlBinary)
                    {
                        callbacks.sendControlBinary(
                            PeerProtocol::PeerMessageType::KvmInputBatch,
                            bytes->data(),
                            bytes->size());
                    }
                }
                offset += chunk;
            } while (offset < outboundQueue.size());

            outboundQueue.clear();
            lastSentBatchMs = MonotonicNowMs();
        }

        void ApplyCursorLockOnWorkerThread(bool lock) noexcept
        {
            if (lock)
            {
                // 停靠到当前屏幕中心，配合 WH_MOUSE_LL return 1 拦截与 2×2 ClipCursor 兜底，
                // 保证高频相对鼠标移动永不撞墙，且崩溃时 EmergencyUnlockCursorAtomic 必释放。
                POINT cur{};
                GetCursorPos(&cur);
                HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (mon && GetMonitorInfoW(mon, &mi) != FALSE)
                {
                    lockAnchorPt.x = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;
                    lockAnchorPt.y = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
                }
                else
                {
                    lockAnchorPt = cur;
                }
                SetCursorPos(lockAnchorPt.x, lockAnchorPt.y);
                RECT clipRect{ lockAnchorPt.x, lockAnchorPt.y, lockAnchorPt.x + 1, lockAnchorPt.y + 1 };
                ClipCursor(&clipRect);
                g_cursorClippedByKvm.store(true, std::memory_order_release);
                localCursorLocked = true;
            }
            else
            {
                localCursorLocked = false;
                g_cursorClippedByKvm.store(false, std::memory_order_release);
                ClipCursor(nullptr);
            }
        }

        void UpdateTriggerStateLocked(uint64_t nowMs)
        {
            bool held = IsTriggerHeld(config, heldInputs);
            KvmState prev = sm.State();
            bool prevArmedRemote = sm.CrossingArmedOnRemote();
            auto fx = sm.OnLocalTriggerHeldChanged(held, nowMs);
            ExecuteEffectsLocked(fx);
            if (sm.State() == KvmState::CrossedToPeer && sm.CrossingArmedOnRemote() != prevArmedRemote)
            {
                // 立即向受控端推送 crossingArmedOnRemote 标志变化（0ms 点亮/熄灭对端光环与 2pt 边缝）
                SendOutboundBatchLocked(true);
            }
            NotifyStateChangedIfNeeded(prev, sm.State());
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

                bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
                if (isDown || isUp)
                {
                    bool consume = false;
                    uint64_t nowMs = MonotonicNowMs();
                    bool extended = (kb.flags & LLKHF_EXTENDED) != 0;

                    {
                        std::lock_guard lock(self->stateMutex);
                        // 1. 更新触发热键物理状态
                        switch (kb.vkCode)
                        {
                        case VK_LCONTROL: self->heldInputs.leftCtrl = isDown; break;
                        case VK_RCONTROL: self->heldInputs.rightCtrl = isDown; break;
                        case VK_LMENU:    self->heldInputs.leftAlt = isDown; break;
                        case VK_RMENU:    self->heldInputs.rightAlt = isDown; break;
                        case VK_LSHIFT:   self->heldInputs.leftShift = isDown; break;
                        case VK_RSHIFT:   self->heldInputs.rightShift = isDown; break;
                        case VK_LWIN:     self->heldInputs.leftWin = isDown; break;
                        case VK_RWIN:     self->heldInputs.rightWin = isDown; break;
                        default:
                            if (self->config.triggerPreset == TriggerPreset::Custom
                                && self->config.customVk != 0
                                && kb.vkCode == self->config.customVk)
                            {
                                self->heldInputs.extraHeldVk = isDown ? kb.vkCode : 0;
                            }
                            break;
                        }

                        // 2. 检测 3× Esc (800ms) 紧急强制收回（在 CrossedToPeer / ControlledByPeer 下均生效）
                        if (isDown && kb.vkCode == VK_ESCAPE)
                        {
                            if (self->escDetector.RecordEscPress(nowMs, false))
                            {
                                KvmState prev = self->sm.State();
                                if (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer)
                                {
                                    auto fx = self->sm.OnEmergencyReclaim();
                                    self->ExecuteEffectsLocked(fx);
                                    self->NotifyStateChangedIfNeeded(prev, self->sm.State());
                                    return 1;
                                }
                            }
                        }

                        // 3. 更新 Hold-to-Cross 触发态
                        self->UpdateTriggerStateLocked(nowMs);

                        // 4. 若当前处于 CrossedToPeer，拦截所有键盘事件并转发至对端
                        if (self->sm.State() == KvmState::CrossedToPeer)
                        {
                            consume = true;
                            if (auto hid = Win32ToHid(static_cast<uint16_t>(kb.scanCode), extended, static_cast<uint16_t>(kb.vkCode)))
                            {
                                // 键盘事件到来前先冲刷未发出的鼠标增量，保证时序一致
                                if (auto delta = self->coalescer.Flush())
                                {
                                    self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                                }
                                self->outboundQueue.push_back(KvmInputRecord::MakeKeyEvent(*hid, isDown, false));
                                self->SendOutboundBatchLocked(false);
                            }
                        }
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

                bool consume = false;
                uint64_t nowMs = MonotonicNowMs();
                uint64_t nowUs = MonotonicNowUs();

                {
                    std::lock_guard lock(self->stateMutex);

                    // 1. 追踪鼠标侧键触发器
                    if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP)
                    {
                        WORD xbtn = HIWORD(ms.mouseData);
                        bool down = (wParam == WM_XBUTTONDOWN);
                        if (xbtn == XBUTTON1) self->heldInputs.mouseX1 = down;
                        if (xbtn == XBUTTON2) self->heldInputs.mouseX2 = down;
                        self->UpdateTriggerStateLocked(nowMs);
                    }

                    KvmState curState = self->sm.State();

                    // 2. ArmedLocal 状态下：120/160Hz 移动光标光环，并检测是否推过重叠边缝
                    if (curState == KvmState::ArmedLocal || curState == KvmState::BlockedNoPeerDisplay)
                    {
                        if (wParam == WM_MOUSEMOVE)
                        {
                            self->overlay.MoveHaloToCursor(ms.pt.x, ms.pt.y);
                            if (curState == KvmState::ArmedLocal)
                            {
                                POINT curPt{};
                                GetCursorPos(&curPt);
                                int32_t dx = static_cast<int32_t>(ms.pt.x - curPt.x);
                                int32_t dy = static_cast<int32_t>(ms.pt.y - curPt.y);
                                auto fx = self->sm.OnLocalCursorAt(
                                    static_cast<double>(ms.pt.x),
                                    static_cast<double>(ms.pt.y),
                                    dx,
                                    dy,
                                    WallClockNowMs());
                                self->ExecuteEffectsLocked(fx);
                                self->NotifyStateChangedIfNeeded(curState, self->sm.State());
                                if (self->sm.State() == KvmState::CrossedToPeer)
                                {
                                    // 立即就地加锁光标避免滑出
                                    self->ApplyCursorLockOnWorkerThread(true);
                                    consume = true;
                                }
                            }
                        }
                    }
                    // 3. CrossedToPeer 状态下：吞掉所有本地鼠标输入并经 2.5ms 合并发送至对端
                    else if (curState == KvmState::CrossedToPeer)
                    {
                        consume = true;
                        switch (wParam)
                        {
                        case WM_MOUSEMOVE:
                        {
                            int32_t dx = static_cast<int32_t>(ms.pt.x - self->lockAnchorPt.x);
                            int32_t dy = static_cast<int32_t>(ms.pt.y - self->lockAnchorPt.y);
                            if (dx != 0 || dy != 0)
                            {
                                self->coalescer.AddDelta(dx, dy, nowUs);
                                if (self->coalescer.ShouldFlush(nowUs))
                                {
                                    self->SendOutboundBatchLocked(false);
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
                            if (auto delta = self->coalescer.Flush())
                            {
                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                            }
                            self->outboundQueue.push_back(KvmInputRecord::MakeMouseButton(btn, down));
                            self->SendOutboundBatchLocked(false);
                            break;
                        }
                        case WM_MOUSEWHEEL:
                        case WM_MOUSEHWHEEL:
                        {
                            int16_t raw = static_cast<int16_t>(HIWORD(ms.mouseData));
                            int32_t hUnits = (wParam == WM_MOUSEHWHEEL) ? static_cast<int32_t>(raw) : 0;
                            int32_t vUnits = (wParam == WM_MOUSEWHEEL) ? static_cast<int32_t>(raw) : 0;
                            if (auto delta = self->coalescer.Flush())
                            {
                                self->outboundQueue.push_back(KvmInputRecord::MakeMouseMove(delta->first, delta->second));
                            }
                            self->outboundQueue.push_back(KvmInputRecord::MakeMouseWheel(hUnits, vUnits, false));
                            self->SendOutboundBatchLocked(false);
                            break;
                        }
                        default:
                            break;
                        }
                    }
                }

                if (consume)
                {
                    return 1;
                }
            }
            return CallNextHookEx(nullptr, code, wParam, lParam);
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
                PortalVisualState vis{};
                {
                    std::lock_guard lock(self->stateMutex);
                    vis = self->pendingVisual;
                }
                POINT cur{};
                GetCursorPos(&cur);
                self->overlay.UpdateVisual(vis, cur.x, cur.y);
                return 0;
            }
            case kMsgApplyCursorLock:
            {
                self->ApplyCursorLockOnWorkerThread(wParam != 0);
                return 0;
            }
            case kMsgWarpCursor:
            {
                int tx = static_cast<int>(static_cast<intptr_t>(wParam));
                int ty = static_cast<int>(static_cast<intptr_t>(lParam));
                InjectMouseWarpAbsolute(static_cast<double>(tx), static_cast<double>(ty));
                SetCursorPos(tx, ty);
                if (self->overlay.IsVisible())
                {
                    self->overlay.MoveHaloToCursor(tx, ty);
                }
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
            case WM_TIMER:
            {
                std::lock_guard lock(self->stateMutex);
                if (wParam == kTimerFlushCoalescer)
                {
                    if (self->sm.State() == KvmState::CrossedToPeer
                        && self->coalescer.ShouldFlush(MonotonicNowUs()))
                    {
                        self->SendOutboundBatchLocked(false);
                    }
                }
                else if (wParam == kTimerKeepalive)
                {
                    if (self->sm.State() == KvmState::CrossedToPeer)
                    {
                        uint64_t nowMs = MonotonicNowMs();
                        if (nowMs >= self->lastSentBatchMs && (nowMs - self->lastSentBatchMs) >= kKeepaliveIntervalMs)
                        {
                            self->SendOutboundBatchLocked(true);
                        }
                    }
                }
                else if (wParam == kTimerWatchdog)
                {
                    KvmState prev = self->sm.State();
                    if (prev == KvmState::ControlledByPeer)
                    {
                        auto fx = self->sm.TickWatchdog(MonotonicNowMs());
                        self->ExecuteEffectsLocked(fx);
                        self->NotifyStateChangedIfNeeded(prev, self->sm.State());
                    }
                }
                return 0;
            }
            case WM_WTSSESSION_CHANGE:
            {
                if (wParam == WTS_SESSION_LOCK || wParam == WTS_CONSOLE_DISCONNECT || wParam == WTS_REMOTE_DISCONNECT)
                {
                    std::lock_guard lock(self->stateMutex);
                    KvmState prev = self->sm.State();
                    auto fx = self->sm.OnAbortOrDisconnect("session_lock");
                    self->ExecuteEffectsLocked(fx);
                    self->ApplyCursorLockOnWorkerThread(false);
                    self->NotifyStateChangedIfNeeded(prev, self->sm.State());
                }
                return 0;
            }
            case WM_POWERBROADCAST:
            {
                if (wParam == PBT_APMSUSPEND)
                {
                    std::lock_guard lock(self->stateMutex);
                    KvmState prev = self->sm.State();
                    auto fx = self->sm.OnAbortOrDisconnect("power_suspend");
                    self->ExecuteEffectsLocked(fx);
                    self->ApplyCursorLockOnWorkerThread(false);
                    self->NotifyStateChangedIfNeeded(prev, self->sm.State());
                }
                return TRUE;
            }
            default:
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }

        void SyncHookInstallation()
        {
            bool wantHooks = false;
            {
                std::lock_guard lock(stateMutex);
                wantHooks = config.enabled;
            }
            if (wantHooks && !hooksInstalled.load())
            {
                HINSTANCE inst = GetModuleHandleW(nullptr);
                kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &Impl::KeyboardHookProc, inst, 0);
                mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &Impl::MouseHookProc, inst, 0);
                hooksInstalled.store(kbHook != nullptr || mouseHook != nullptr);
            }
            else if (!wantHooks && hooksInstalled.load())
            {
                if (kbHook) { UnhookWindowsHookEx(kbHook); kbHook = nullptr; }
                if (mouseHook) { UnhookWindowsHookEx(mouseHook); mouseHook = nullptr; }
                hooksInstalled.store(false);
                ApplyCursorLockOnWorkerThread(false);
                overlay.HideImmediately();
            }
        }

        void WorkerLoop()
        {
            workerThreadId = GetCurrentThreadId();
            s_threadSelf = this;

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

            bool wtsRegistered = false;
            if (workerHwnd)
            {
                wtsRegistered = (WTSRegisterSessionNotification(workerHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE);
                SetTimer(workerHwnd, kTimerFlushCoalescer, 2, nullptr);
                SetTimer(workerHwnd, kTimerKeepalive, 50, nullptr);
                SetTimer(workerHwnd, kTimerWatchdog, 100, nullptr);
            }

            SyncHookInstallation();

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            if (kbHook) { UnhookWindowsHookEx(kbHook); kbHook = nullptr; }
            if (mouseHook) { UnhookWindowsHookEx(mouseHook); mouseHook = nullptr; }
            hooksInstalled.store(false);
            ApplyCursorLockOnWorkerThread(false);
            overlay.HideImmediately();

            if (workerHwnd)
            {
                if (wtsRegistered) WTSUnRegisterSessionNotification(workerHwnd);
                DestroyWindow(workerHwnd);
                workerHwnd = nullptr;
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
            m_impl->config = config;
            m_impl->localHostId = std::move(localHostId);
            m_impl->callbacks = std::move(callbacks);
            m_impl->sm.Configure(config, m_impl->localHostId);
        }
        m_impl->running.store(true);
        try
        {
            m_impl->workerThread = std::thread([this] { m_impl->WorkerLoop(); });
        }
        catch (...)
        {
            m_impl->running.store(false);
            return false;
        }
        return true;
    }

    void Engine::Stop()
    {
        if (!m_impl) return;
        {
            std::lock_guard lock(m_impl->stateMutex);
            auto fx = m_impl->sm.OnAbortOrDisconnect("shutdown");
            m_impl->ExecuteEffectsLocked(fx);
        }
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
        m_impl->running.store(false);
    }

    void Engine::UpdateConfig(SoftKvmConfig const& config)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        m_impl->config = config;
        m_impl->sm.Configure(config, m_impl->localHostId);
        if (!config.enabled)
        {
            KvmState prev = m_impl->sm.State();
            auto fx = m_impl->sm.OnAbortOrDisconnect("disabled");
            m_impl->ExecuteEffectsLocked(fx);
            m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
        }
        if (m_impl->workerHwnd)
        {
            PostMessageW(m_impl->workerHwnd, kMsgRefreshHooks, 0, 0);
        }
    }

    void Engine::UpdateTopologyContext(
        bool peerConnected,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        PeerProtocol::SharedPeerLayout const& sharedLayout)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        KvmState prev = m_impl->sm.State();
        if (!localTopology.hostId.empty())
        {
            m_impl->localHostId = localTopology.hostId;
            m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
        }
        m_impl->sm.UpdateContext(peerConnected, localTopology, peerTopology, sharedLayout);
        if (!peerConnected && (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer || prev == KvmState::ArmedLocal))
        {
            auto fx = m_impl->sm.OnAbortOrDisconnect("disconnect");
            m_impl->ExecuteEffectsLocked(fx);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
    }

    void Engine::UpdateUnifiedTopologyContext(
        bool peerConnected,
        PeerProtocol::PeerHostTopology const& localTopology,
        std::optional<PeerProtocol::PeerHostTopology> const& peerTopology,
        PeerProtocol::UnifiedWorkspaceLayout const& unifiedLayout)
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        KvmState prev = m_impl->sm.State();
        if (!localTopology.hostId.empty())
        {
            m_impl->localHostId = localTopology.hostId;
            m_impl->sm.Configure(m_impl->config, m_impl->localHostId);
        }
        m_impl->sm.UpdateUnifiedContext(peerConnected, localTopology, peerTopology, unifiedLayout);
        if (!peerConnected && (prev == KvmState::CrossedToPeer || prev == KvmState::ControlledByPeer || prev == KvmState::ArmedLocal))
        {
            auto fx = m_impl->sm.OnAbortOrDisconnect("disconnect");
            m_impl->ExecuteEffectsLocked(fx);
        }
        m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
    }

    void Engine::HandleControlMessage(
        PeerProtocol::PeerMessageType msgType,
        std::vector<uint8_t> const& payload)
    {
        if (!m_impl) return;
        uint64_t nowMs = MonotonicNowMs();

        std::lock_guard lock(m_impl->stateMutex);
        KvmState prev = m_impl->sm.State();

        switch (msgType)
        {
        case PeerProtocol::PeerMessageType::KvmCrossEnter:
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            if (auto msg = ParseKvmCrossEnter(json))
            {
                auto fx = m_impl->sm.OnRemoteCrossEnter(*msg, nowMs);
                m_impl->ExecuteEffectsLocked(fx);
            }
            break;
        }
        case PeerProtocol::PeerMessageType::KvmCrossLeave:
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            if (auto msg = ParseKvmCrossLeave(json))
            {
                auto fx = m_impl->sm.OnRemoteCrossLeave(*msg);
                m_impl->ExecuteEffectsLocked(fx);
            }
            break;
        }
        case PeerProtocol::PeerMessageType::KvmInputBatch:
        {
            auto batchOpt = DecodeKvmInputBatch(payload.data(), payload.size());
            if (!batchOpt) break;
            auto const& batch = *batchOpt;
            auto fx = m_impl->sm.OnRemoteInputBatch(batch, nowMs);
            m_impl->ExecuteEffectsLocked(fx);

            if (m_impl->sm.State() != KvmState::ControlledByPeer)
            {
                break;
            }
            m_impl->sweepTracker.TouchHeartbeat(nowMs);

            for (auto const& rec : batch.events)
            {
                switch (rec.eventKind)
                {
                case InputEventKind::MouseMoveRelative:
                {
                    InjectMouseMoveRelative(rec.valX, rec.valY);
                    POINT cur{};
                    if (GetCursorPos(&cur) != FALSE)
                    {
                        if (m_impl->sm.CrossingArmedOnRemote())
                        {
                            if (m_impl->workerHwnd)
                            {
                                PostMessageW(m_impl->workerHwnd, kMsgMoveHalo,
                                    static_cast<WPARAM>(cur.x),
                                    static_cast<LPARAM>(cur.y));
                            }
                            auto retFx = m_impl->sm.OnLocalCursorAt(
                                static_cast<double>(cur.x),
                                static_cast<double>(cur.y),
                                rec.valX,
                                rec.valY,
                                WallClockNowMs());
                            m_impl->ExecuteEffectsLocked(retFx);
                        }
                    }
                    break;
                }
                case InputEventKind::MouseButton:
                {
                    auto btn = static_cast<MouseButtonCode>(rec.code);
                    bool down = (rec.argU8 & 0x01u) != 0;
                    m_impl->sweepTracker.OnMouseButtonEvent(btn, down, nowMs);
                    InjectMouseButton(btn, down);
                    break;
                }
                case InputEventKind::MouseWheel:
                {
                    auto emitted = m_impl->wheelAcc.Accumulate(rec.valX, rec.valY, nowMs);
                    InjectMouseWheel(emitted.horizontal, emitted.vertical);
                    break;
                }
                case InputEventKind::KeyEvent:
                {
                    bool down = (rec.argU8 & kKeyArgDownBit) != 0;
                    uint16_t mappedHid = ApplySwapCmdCtrl(rec.code, batch.SwapCmdCtrl());
                    m_impl->sweepTracker.OnKeyEvent(mappedHid, down, nowMs);
                    InjectKeyHid(mappedHid, down);
                    break;
                }
                }
                if (m_impl->sm.State() != KvmState::ControlledByPeer)
                {
                    break;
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
                m_impl->ExecuteEffectsLocked(fx);
            }
            break;
        }
        case PeerProtocol::PeerMessageType::KvmControlSync:
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            if (auto msg = ParseKvmControlSync(json))
            {
                auto fx = m_impl->sm.OnRemoteControlSync(*msg, nowMs);
                m_impl->ExecuteEffectsLocked(fx);
            }
            break;
        }
        default:
            break;
        }

        m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
    }

    void Engine::HandleSystemSuspendOrLock()
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        KvmState prev = m_impl->sm.State();
        auto fx = m_impl->sm.OnAbortOrDisconnect("system_suspend");
        m_impl->ExecuteEffectsLocked(fx);
        EmergencyUnlockCursorAtomic();
        m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
    }

    void Engine::NotifyLocalSwitchedDisplayToPeer()
    {
        if (!m_impl) return;
        std::lock_guard lock(m_impl->stateMutex);
        KvmState prev = m_impl->sm.State();
        auto fx = m_impl->sm.OnLocalSwitchedDisplayToPeer(WallClockNowMs());
        m_impl->ExecuteEffectsLocked(fx);
        m_impl->NotifyStateChangedIfNeeded(prev, m_impl->sm.State());
    }

    KvmState Engine::CurrentState() const noexcept
    {
        if (!m_impl) return KvmState::Locked;
        return static_cast<KvmState>(m_impl->atomicState.load(std::memory_order_acquire));
    }
} // namespace SoftKvm

#else

namespace SoftKvm
{
    bool IsCurrentProcessElevated() noexcept { return false; }
    bool IsElevatedStartupTaskInstalled() noexcept { return false; }
    bool SetElevatedStartupTaskEnabled(bool) noexcept { return false; }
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
    void Engine::UpdateTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::SharedPeerLayout const&) {}
    void Engine::UpdateUnifiedTopologyContext(bool, PeerProtocol::PeerHostTopology const&, std::optional<PeerProtocol::PeerHostTopology> const&, PeerProtocol::UnifiedWorkspaceLayout const&) {}
    void Engine::HandleControlMessage(PeerProtocol::PeerMessageType, std::vector<uint8_t> const&) {}
    void Engine::HandleSystemSuspendOrLock() {}
    void Engine::NotifyLocalSwitchedDisplayToPeer() {}
    KvmState Engine::CurrentState() const noexcept { return m_impl ? m_impl->state : KvmState::Locked; }
} // namespace SoftKvm

#endif
