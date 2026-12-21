#include "pch.h"

#include "AppLogger.h"
#include "AppState.h"
#include "AudioOutputMonitor.h"
#include "Config.h"
#include "Crash.h"
#include "Device.h"
#include "GlobalHotkeys.h"
#include "Log.h"
#include "SoftKvmEngine.h"
#include "SystemDisplay.h"
#include "TrayIcon.h"
#include "TrayProtocol.h"
#ifdef MIDISPLAY_GPUI_G3
#include "../ui-gpui/windows/ipc_protocol.hpp"
#include "../ui-gpui/windows/bridge_displays.hpp"
#endif
#include "Util.h"
#include "VolumeKeyPolicy.h"
#include <commctrl.h>
#include <future>

namespace
{
    using namespace TrayProtocol;
    constexpr UINT RunCallbacks = WM_APP + 140;
    constexpr UINT PublishState = WM_APP + 141;
    constexpr UINT_PTR PollTimer = 1;
    constexpr UINT_PTR FirstRunTimer = 2;
    constexpr UINT_PTR PublishRetryTimer = 3;
    constexpr UINT_PTR UiExitTimer = 4;
    constexpr UINT_PTR DisplayChangeTimer = 6;
    constexpr UINT_PTR OffHostDisconnectTimer = 7;
    constexpr UINT_PTR TransferTickTimer = 8;
    constexpr ULONGLONG UiStartupTimeoutMs = 15000;

    // 零轮询智能音频路由音量键低级钩子：在 WH_KEYBOARD_LL 按键瞬间即时结合光标屏幕与默认音频输出路由决策，
    // 彻底取代 200ms CursorGateTimer 轮询定时器，杜绝跨屏切换瞬间吞键竞态。
    class AudioAwareVolumeKeys
    {
    public:
        using EvalFn = std::function<AppState::VolumeHookEvalResult(POINT)>;

        ~AudioAwareVolumeKeys() { Stop(); }

        bool Start(std::function<void(VolumeKeyAction)> onAction, EvalFn evaluateCapture)
        {
            if (Running()) return true;
            m_onAction = std::move(onAction);
            m_evaluateCapture = std::move(evaluateCapture);
            std::promise<bool> ready;
            auto result = ready.get_future();
            try
            {
                m_thread = std::thread([this, ready = std::move(ready)]() mutable {
                    m_threadId = GetCurrentThreadId();
                    MSG message{};
                    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
                    s_current = this;
                    auto hook = SetWindowsHookExW(WH_KEYBOARD_LL, &AudioAwareVolumeKeys::Hook, GetModuleHandleW(nullptr), 0);
                    ready.set_value(hook != nullptr);
                    if (hook)
                    {
                        while (GetMessageW(&message, nullptr, 0, 0) > 0)
                        {
                            TranslateMessage(&message);
                            DispatchMessageW(&message);
                        }
                        UnhookWindowsHookEx(hook);
                    }
                    s_current = nullptr;
                });
            }
            catch (...)
            {
                return false;
            }
            if (result.get()) return true;
            m_thread.join();
            m_threadId = 0;
            return false;
        }

        void Stop()
        {
            m_captureEnabled.store(false, std::memory_order_release);
            if (m_thread.joinable())
            {
                PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);
                m_thread.join();
            }
            m_threadId = 0;
            m_policy = {};
            m_onAction = {};
            m_evaluateCapture = {};
        }

        void SetCaptureEnabled(bool enabled) noexcept
        {
            m_captureEnabled.store(enabled, std::memory_order_release);
        }

        bool Running() const noexcept { return m_thread.joinable(); }

    private:
        static LRESULT CALLBACK Hook(int code, WPARAM message, LPARAM data)
        {
            auto self = s_current;
            if (code == HC_ACTION && self &&
                (message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP))
            {
                auto const& event = *reinterpret_cast<KBDLLHOOKSTRUCT const*>(data);
                std::optional<VolumeKey> key;
                if (event.vkCode == VK_VOLUME_UP) key = VolumeKey::Up;
                else if (event.vkCode == VK_VOLUME_DOWN) key = VolumeKey::Down;
                else if (event.vkCode == VK_VOLUME_MUTE) key = VolumeKey::Mute;
                if (key)
                {
                    bool modified = (event.flags & LLKHF_ALTDOWN) != 0;
                    for (int vk : { VK_MENU, VK_CONTROL, VK_SHIFT, VK_LWIN, VK_RWIN })
                    {
                        modified = modified || (GetAsyncKeyState(vk) & 0x8000) != 0;
                    }
                    bool const isDown = (message == WM_KEYDOWN || message == WM_SYSKEYDOWN);
                    bool const captureEnabled = self->m_captureEnabled.load(std::memory_order_acquire);

                    AppState::VolumeHookEvalResult eval{};
                    if (captureEnabled && self->m_evaluateCapture)
                    {
                        POINT pt{};
                        GetCursorPos(&pt);
                        try { eval = self->m_evaluateCapture(pt); }
                        catch (...) {}
                    }
                    AudioOutputEndpointInfo activeOut{};
                    activeOut.category = eval.activeAudioCategory;

                    auto decision = self->m_policy.DecideWithAudioRouting(
                        *key,
                        isDown,
                        modified,
                        captureEnabled,
                        eval.routingMode,
                        activeOut,
                        eval.cursorOnExternalMonitor,
                        eval.monitorSupportsVolume);
                    if (decision.action && self->m_onAction)
                    {
                        try { self->m_onAction(*decision.action); }
                        catch (...) {} // 异常不能越过系统钩子边界
                    }
                    if (decision.consume) return 1;
                }
            }
            return CallNextHookEx(nullptr, code, message, data);
        }

        static thread_local AudioAwareVolumeKeys* s_current;
        VolumeKeyPolicy m_policy;
        std::atomic<bool> m_captureEnabled{ false };
        std::function<void(VolumeKeyAction)> m_onAction;
        EvalFn m_evaluateCapture;
        std::thread m_thread;
        DWORD m_threadId{ 0 };
    };

    thread_local AudioAwareVolumeKeys* AudioAwareVolumeKeys::s_current = nullptr;

    // 崩溃紧急拓扑与 Gamma 恢复（仅托盘主进程注册：零堆内存分配、零互斥锁）
    void EmergencyRestoreDisplaysOnCrash() noexcept
    {
        SoftKvm::Engine::EmergencyUnlockCursorAtomic();
        SystemDisplay::GammaBlanker::EmergencyRestoreAllAtomic();
        if (SystemDisplay::CcdSoftDisconnectManager::HasDisconnectedDisplaysAtomic())
        {
            ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
        }
    }
    // UI 进程至少稳定运行这么久后意外退出，才会被后台自动重新预拉起（避免崩溃循环）
    constexpr ULONGLONG UiResidentMinUptimeMs = 5000;


    // Workers can finish during shutdown. The shared queue owns their callbacks
    // until the tray thread drains them or disconnects the window.
    struct CallbackQueue
    {
        std::mutex lock;
        HWND window{};
        std::vector<std::function<void()>> pending;

        void Post(std::function<void()> callback)
        {
            std::lock_guard guard(lock);
            if (!window) return;
            if (pending.empty() && !PostMessageW(window, RunCallbacks, 0, 0)) return;
            pending.push_back(std::move(callback));
        }

        void Drain()
        {
            std::vector<std::function<void()>> batch;
            {
                std::lock_guard guard(lock);
                pending.swap(batch);
            }
            for (auto& callback : batch) callback();
        }

        void Close()
        {
            std::lock_guard guard(lock);
            window = nullptr;
            pending.clear();
        }
    };

    class TrayHost
    {
    public:
        int Run()
        {
            // 右键直接唤出 WinUI Liquid Glass 自定义浮层（UI 常驻，0ms 瞬时弹出）
            tray.SetContextMenuHandler([this] { Show(View::ContextMenu); });
            if (!tray.Install([this] { Show(View::TogglePanel); }, [this](int command) {
                switch (command)
                {
                case 1: Show(View::Panel); break;
                case 2: state->Refresh(); break;
                case 3: Show(View::Settings); break;
                case 4: PostQuitMessage(0); break;
                case 5: state->ToggleKvmCrossing(); break;
                case 6: state->ToggleKvmCursorLock(); break;
                }
            })) return 1;
            if (!SetWindowSubclass(tray.Window(), WindowProc, 1, reinterpret_cast<DWORD_PTR>(this))) return 1;
            callbacks->window = tray.Window();
            state = std::make_shared<AppState>([queue = callbacks](auto callback) { queue->Post(std::move(callback)); });
            state->AddChangeHandler([this] { Changed(); });
            state->OnHudFeedback = [this] { Show(View::Hud); };
            state->OnScheduleOffHostTimer = [this](std::optional<uint32_t> delayMs) {
                if (!tray.Window()) return;
                if (delayMs.has_value())
                {
                    UINT elapse = std::max<UINT>(15u, static_cast<UINT>(std::min<uint32_t>(*delayMs, 60000u)));
                    SetTimer(tray.Window(), OffHostDisconnectTimer, elapse, nullptr);
                }
                else
                {
                    KillTimer(tray.Window(), OffHostDisconnectTimer);
                }
            };
            state->OnTransferTimerNeeded = [this](bool active) {
                if (!tray.Window()) return;
                if (active)
                {
                    if (!transferTimerActive)
                    {
                        SetTimer(tray.Window(), TransferTickTimer, 150, nullptr);
                        transferTimerActive = true;
                    }
                }
                else if (transferTimerActive)
                {
                    KillTimer(tray.Window(), TransferTickTimer);
                    transferTimerActive = false;
                }
            };
            state->StartPeerLink();
            state->StartAudioMixer();
            state->StartClipboardAndFileSync(tray.Window());
            state->StartSoftKvm();
            Config::DebugLoggingEnabled(); // 同步诊断日志开关到 AppLogger
            // 全新安装默认接管音量键；老用户显式关闭（写过 0）则尊重
            if (!Config::HasCaptureVolumeKeysPreference()) Config::SetCaptureVolumeKeys(true);
            if (Config::EffectiveCaptureVolumeKeys() && !SetCapture(true))
                Log::Line(L"Volume key listener could not start");
            StartHotkeys();
            Changed();
            SetTimer(tray.Window(), PollTimer, 10000, nullptr);
#ifndef MIDISPLAY_GPUI_G3
            if (!state->Configured()) SetTimer(tray.Window(), FirstRunTimer, 800, nullptr);
#endif
            state->Refresh();
            Log::Line(L"tray installed");
            // 常驻隐藏预启动 WinUI 进程：之后任何时候点击托盘都是 0ms 瞬时弹出
            if (!StartUi()) Log::Line(L"Resident WinUI process could not be pre-started");

            if (PreviewEnabled(L"MIDISPLAY_NO_AUTO_HIDE") || PreviewEnabled(L"MONITORSWITCH_NO_AUTO_HIDE")) Show(View::Panel);
#ifdef MIDISPLAY_GPUI_G3
            // The test build should show its first window even for an existing profile.
            if (child && pendingViews.empty()) Show(View::Settings);
#else
            if (PreviewEnabled(L"MIDISPLAY_PREVIEW_SETTINGS") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_SETTINGS")) Show(View::Settings);
#endif
            if (PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD") || PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD", L'2')
                || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD", L'2'))
                Show(View::PreviewHud);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Log::Line(L"tray exiting");

            // 1. 第一时间摘除窗口子类、移除托盘图标并终止 UI 子进程，确保用户点击退出后 0ms 视觉立即消失
            callbacks->Close();
            if (tray.Window())
            {
                RemoveWindowSubclass(tray.Window(), WindowProc, 1);
            }
            tray.Remove();
            if (child)
            {
                TerminateProcess(child.get(), 0);
                WaitForSingleObject(child.get(), 300);
                child.close();
            }

            // 2. 立即挂载 1.5s 退出看门狗：保障后续热键卸载、音频停流与析构阶段均受防僵尸兜底保护
            std::thread([] {
                Sleep(1500);
                TerminateProcess(GetCurrentProcess(), 0);
            }).detach();

            // 3. 卸载全局热键与低级键盘钩子，并执行退出恢复（优先还原光标与屏幕，再有界停音频）
            hotkeys.Stop();
            keys.Stop();
            if (state)
            {
                state->PrepareForShutdown();
            }
            state.reset();
            return 0;
        }

    private:
        static bool PreviewEnabled(wchar_t const* name, wchar_t expected = L'1')
        {
            wchar_t value[8]{};
            return GetEnvironmentVariableW(name, value, 8) == 1 && value[0] == expected;
        }

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data)
        {
            auto& host = *reinterpret_cast<TrayHost*>(data);
            if (msg == RunCallbacks) { host.callbacks->Drain(); return 0; }
            if (msg == WM_CLOSE || (msg == WM_ENDSESSION && w)) { PostQuitMessage(0); return 0; }
            if (msg == PublishState)
            {
                host.publishQueued = false;
                if (!host.endpoint) return 0;
                if (!host.SendSnapshot())
                {
#ifdef MIDISPLAY_GPUI_G3
                    if (!host.snapshotDelayed) Log::Line(L"G3 snapshot delivery delayed");
                    host.snapshotDelayed = true;
#endif
                    SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                    return 0;
                }
#ifdef MIDISPLAY_GPUI_G3
                if (host.snapshotDelayed) Log::Line(L"G3 snapshot delivery resumed");
                host.snapshotDelayed = false;
#endif
                size_t sent = 0;
                while (sent < host.pendingViews.size() && host.Deliver(host.pendingViews[sent])) ++sent;
                host.pendingViews.erase(host.pendingViews.begin(), host.pendingViews.begin() + sent);
                if (!host.pendingViews.empty()) SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                return 0;
            }
            if (msg == WM_TIMER && w == UiExitTimer)
            {
                host.CollectUi();
                return 0;
            }
            if (msg == WM_POWERBROADCAST && w == PBT_APMSUSPEND)
            {
                if (host.state)
                {
                    host.state->HandleSystemSuspend();
                }
                return TRUE;
            }
            if (msg == WM_POWERBROADCAST && (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND))
            {
                // 睡眠唤醒：立即打破 BLE 15s 指数退避并刷新显示器拓扑 / 状态（自动唤醒与用户唤醒通知可能先后到达，重复调用幂等）
                if (host.state)
                {
                    host.state->HandleSystemWake();
                    host.Changed();
                }
                return TRUE;
            }
            if (msg == WM_DISPLAYCHANGE)
            {
                // 显示配置重配置期间会连发多次：合并为一次延迟刷新，避免枚举到中间态
                SetTimer(hwnd, DisplayChangeTimer, 300, nullptr);
                return DefSubclassProc(hwnd, msg, w, l);
            }
            if (msg == WM_TIMER && w == DisplayChangeTimer)
            {
                KillTimer(hwnd, DisplayChangeTimer);
                host.state->RefreshPhysicalDisplays();
                host.Changed();
                return 0;
            }
            if (msg == WM_TIMER && w == OffHostDisconnectTimer)
            {
                KillTimer(hwnd, OffHostDisconnectTimer);
                if (host.state)
                {
                    host.state->TickOffHostDisconnect();
                }
                return 0;
            }
            if (msg == WM_TIMER && w == TransferTickTimer)
            {
                if (host.state)
                {
                    host.state->TickClipboardTransfer();
                }
                return 0;
            }
            if (msg == WM_CLIPBOARDUPDATE)
            {
                if (host.state)
                {
                    host.state->HandleClipboardUpdate();
                }
                return 0;
            }
            if (msg == WM_HOTKEY)
            {
                if (host.state && host.state->HandleClipboardHotkey(static_cast<int>(w)))
                {
                    return 0;
                }
            }
            if (msg == WM_TIMER && w == PollTimer)
            {
                host.CollectUi();
                if (host.child && !host.endpoint && !host.retiring &&
                    GetTickCount64() - host.uiStartedAt >= UiStartupTimeoutMs)
                {
                    Log::Line(L"WinUI process did not signal readiness");
                    host.pendingViews.clear();
                    host.StopUi(ERROR_TIMEOUT);
                }
                host.state->Refresh(true);
                return 0;
            }
            if (msg == WM_TIMER && w == FirstRunTimer)
            {
                KillTimer(hwnd, FirstRunTimer);
                if (!host.state->Configured()) host.Show(View::Settings);
                return 0;
            }
            if (msg == WM_TIMER && w == PublishRetryTimer)
            {
                KillTimer(hwnd, PublishRetryTimer);
                host.QueuePublish();
                return 0;
            }
            HWND sender = reinterpret_cast<HWND>(w);
            if (msg == Ready)
            {
                DWORD pid{};
                GetWindowThreadProcessId(sender, &pid);
                if (!host.child || host.retiring || pid != GetProcessId(host.child.get()) || host.endpoint) return 0;
                host.endpoint = sender;
                host.childReady = true;
#ifdef MIDISPLAY_GPUI_G3
                host.gpuiBridge.ResetSessionReplayWindow();
                Log::Line(L"G3 UI ready pid=" + std::to_wstring(pid));
#endif
                // Finish the synchronous handshake before sending any state or views.
                host.QueuePublish();
                return 1;
            }
            if (msg == Retire)
            {
                // UI 常驻隐藏：忽略回收请求，永不强杀 UI 子进程（仅托盘退出 / 子进程意外崩溃时才清理或按需重拉）
                return 0;
            }
            if (msg == WM_COPYDATA)
            {
                HWND senderHwnd = reinterpret_cast<HWND>(w);
                auto const* cds = reinterpret_cast<COPYDATASTRUCT const*>(l);
                if (!senderHwnd || senderHwnd != host.endpoint || !cds || !cds->lpData || !host.state)
                {
                    return FALSE;
                }
#ifdef MIDISPLAY_GPUI_G3
                if (cds->dwData == GpuiCommandJsonId)
                {
                    DWORD senderPid{};
                    GetWindowThreadProcessId(senderHwnd, &senderPid);
                    if (!host.child || senderPid == 0 || senderPid != GetProcessId(host.child.get()))
                    {
                        return FALSE;
                    }
                    if (cds->cbData == 0 || cds->cbData > kMaxGpuiCommandJsonBytes)
                    {
                        return FALSE;
                    }
                    if (host.gpuiBridge.Generation() == 0u)
                    {
                        auto initialSnap = host.state->Snapshot();
                        if (auto input = MiDisplay::GpuiIpc::BuildFromTraySnapshot(
                                initialSnap, static_cast<uint64_t>(GetCurrentProcessId())))
                        {
                            host.gpuiBridge.UpdateState(*input);
                        }
                    }
                    struct TrayAppStateBackend final : MiDisplay::GpuiIpc::IHostBackend
                    {
                        AppState& appState;
                        TrayHost& trayHost;
                        bool SelectDisplay(int monitorSlot) override
                        {
                            if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                            appState.SelectMonitor(monitorSlot);
                            return true;
                        }
                        bool SetBrightness(int monitorSlot, int value) override
                        {
                            if (monitorSlot < 0 || monitorSlot >= MaxMonitors || value < 0 || value > 100) return false;
                            appState.SelectMonitor(monitorSlot);
                            appState.SetBacklight(value);
                            return true;
                        }
                        bool SetBuiltinBrightness(int value) override
                        {
                            if (value < 0 || value > 100) return false;
                            appState.SetBuiltinBrightness(value);
                            return true;
                        }
                        bool SwitchInput(int monitorSlot, bool isSmart, uint32_t portCode) override
                        {
                            if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                            appState.SelectMonitor(monitorSlot);
                            trayHost.CommandFromUi(
                                isSmart ? Command::SwitchSource : Command::SwitchDdcInput,
                                static_cast<LPARAM>(portCode));
                            return true;
                        }
                        bool SetDisplayPower(int monitorSlot, bool powerOn) override
                        {
                            if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                            auto current = appState.Snapshot();
                            if (monitorSlot >= current.monitorCount) return false;
                            auto const& tab = current.monitors[monitorSlot];
                            bool const isOff = tab.isManualSoftDisconnected || tab.isAutoSoftDisconnected;
                            if (powerOn != isOff) return false;
                            appState.ToggleDisplaySoftDisconnect(monitorSlot);
                            return true;
                        }
                        bool RefreshDisplays() override
                        {
                            appState.Refresh();
                            return true;
                        }
                        bool WakeAllDisplays() override
                        {
                            auto snap = appState.Snapshot();
                            for (int j = snap.monitorCount - 1; j >= 0; --j)
                            {
                                auto current = appState.Snapshot();
                                if (j < current.monitorCount &&
                                    (current.monitors[j].isManualSoftDisconnected || current.monitors[j].isAutoSoftDisconnected) &&
                                    std::memcmp(snap.monitors[j].id, current.monitors[j].id, sizeof(snap.monitors[j].id)) == 0)
                                {
                                    appState.ToggleDisplaySoftDisconnect(j);
                                }
                            }
                            return true;
                        }
                    };
                    TrayAppStateBackend backend{ *host.state, host };
                    std::string_view raw(static_cast<const char*>(cds->lpData), cds->cbData);
                    auto res = host.gpuiBridge.HandleCommandJson(
                        raw, backend, static_cast<uint64_t>(GetCurrentProcessId()));
                    if (res.ack != 0u)
                    {
                        host.QueuePublish();
                    }
                    return TRUE;
                }
#endif
                if (cds->dwData == PeerConnectIpId && cds->cbData == sizeof(PeerConnectIpPayload))
                {
                    PeerConnectIpPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    payload.ip[std::size(payload.ip) - 1] = '\0';
                    std::string ip(payload.ip);
                    if (!ip.empty())
                    {
                        host.state->ConnectPeerByIp(ip);
                    }
                    return TRUE;
                }
                if (cds->dwData == PeerApplyLayoutId && cds->cbData == sizeof(PeerApplyLayoutPayload))
                {
                    PeerApplyLayoutPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    int count = std::clamp(payload.displayCount, 0, MaxUnifiedDisplays);
                    std::vector<PeerProtocol::UnifiedDisplayPlacement> displays;
                    displays.reserve(static_cast<size_t>(count));
                    for (int i = 0; i < count; ++i)
                    {
                        auto& src = payload.displays[i];
                        src.hostId[std::size(src.hostId) - 1] = '\0';
                        src.hostOs[std::size(src.hostOs) - 1] = '\0';
                        src.hostName[std::size(src.hostName) - 1] = L'\0';
                        src.displayKey[std::size(src.displayKey) - 1] = '\0';
                        src.pnpId[std::size(src.pnpId) - 1] = '\0';
                        src.title[std::size(src.title) - 1] = L'\0';
                        PeerProtocol::UnifiedDisplayPlacement d{};
                        d.hostId = src.hostId;
                        d.hostOs = PeerProtocol::NormalizeOsTag(src.hostOs);
                        d.hostName = Util::WideToUtf8(src.hostName);
                        d.displayKey = src.displayKey;
                        d.pnpId = src.pnpId;
                        d.serialNumber = src.serialNumber;
                        d.name = Util::WideToUtf8(src.title);
                        d.isBuiltin = src.isBuiltin;
                        d.isPrimary = src.isPrimary;
                        d.rotationDegrees = src.rotationDegrees;
                        d.widthMm = src.widthMm;
                        d.heightMm = src.heightMm;
                        d.logicalW = src.logicalW;
                        d.logicalH = src.logicalH;
                        d.xMm = src.xMm;
                        d.yMm = src.yMm;
                        if (!d.hostId.empty() && !d.displayKey.empty())
                        {
                            displays.push_back(std::move(d));
                        }
                    }
                    if (!displays.empty())
                    {
                        host.state->ApplyCanvasUnifiedLayout(displays, payload.applyToSystem);
                    }
                    return TRUE;
                }
                if (cds->dwData == AudioMixerCommandId && cds->cbData == sizeof(AudioMixerCommandPayload))
                {
                    AudioMixerCommandPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    payload.targetId[std::size(payload.targetId) - 1] = '\0';
                    payload.secondaryId[std::size(payload.secondaryId) - 1] = '\0';
                    host.state->HandleAudioMixerCommand(payload);
                    return TRUE;
                }
                return FALSE;
            }
            if (msg >= UINT(Command::Refresh) && msg <= UINT(Command::Exit))
            {
                bool authorized = (sender && sender == host.endpoint);
                if (!authorized && Command(msg) == Command::Exit && sender && host.child)
                {
                    DWORD senderPid{};
                    GetWindowThreadProcessId(sender, &senderPid);
                    authorized = (senderPid != 0 && senderPid == GetProcessId(host.child.get()));
                }
                return authorized ? host.CommandFromUi(Command(msg), l) : 0;
            }
            return DefSubclassProc(hwnd, msg, w, l);
        }

        LRESULT CommandFromUi(Command command, LPARAM lParam)
        {
            int const value = static_cast<int>(lParam);
            switch (command)
            {
            case Command::Refresh: state->Refresh(); break;
            case Command::SwitchSource:
                for (auto const& source : kSourceItems)
                    if (source.id == value) state->SwitchSource(value);
                break;
            case Command::BeginVolumeDrag: state->BeginVolumeDrag(); break;
            case Command::SetVolume: state->SetVolume(value); break;
            case Command::BeginBacklightDrag: state->BeginBacklightDrag(); break;
            case Command::SetBacklight: state->SetBacklight(value); break;
            case Command::ToggleMute: state->ToggleMute(); break;
            case Command::SelectMonitor: state->SelectMonitor(value); break;
            case Command::DeviceChanged: state->DeviceChanged(); break;
            case Command::SetCapture: return SetCapture(value != 0);
            case Command::SetPictureMode: state->SetPictureMode(value); break;
            case Command::SetLocalDimming: state->SetLocalDimming(value); break;
            case Command::SetSyncInputSwitch: state->SetSyncInputSwitch(value != 0); break;
            case Command::RepairBleAuth: state->RepairBleAuthViaAdb(); break;
            case Command::SwapDisplayBindings: state->SwapDisplayBindings(); break;
            case Command::IdentifyMonitor: state->IdentifyMonitor(value); break;
            case Command::SetShowPictureControls: state->SetShowPictureControls(value != 0); break;
            case Command::SetShowDisplayCard: state->SetShowDisplayCard(value != 0); break;
            case Command::SetHotkeysSuspended:
                // 设置页录制快捷键期间暂停全局拦截，录制结束后恢复
                if (value != 0) hotkeys.Suspend();
                else LogHotkeyStatus(hotkeys.Resume());
                break;
            case Command::ReloadHotkeys:
                state->ReloadHotkeyConfig();
                LogHotkeyStatus(hotkeys.ApplyConfig(StripInputSwitchHotkeys(state->HotkeyConfig())));
                keys.SetCaptureEnabled(capture);
                break;
            case Command::SetDebugLogging: Config::SetDebugLoggingEnabled(value != 0); break;
            case Command::ReloadOffHostAutoDisconnect: state->ReloadOffHostAutoDisconnectSetting(); break;
            case Command::SwitchDdcInput:
            {
                DdcProtocol::DdcInputPortSpec spec{};
                spec.vcpOpcode = DecodeDdcInputCommandOpcode(value);
                spec.value = DecodeDdcInputCommandCode(value);
                if (spec.IsValid()) state->SwitchDdcInput(spec);
                break;
            }
            case Command::ReprobeDdc: state->ReprobeDdc(value); break;
            case Command::ReloadExternalDisplayPrefs:
                state->ReloadExternalDisplayPrefs();
                keys.SetCaptureEnabled(capture);
                break;
            case Command::PeerScanNow: state->ScanPeersNow(); break;
            case Command::PeerConnectDiscovered: state->ConnectPeerByDiscoveredIndex(value); break;
            case Command::PeerRespondTrust: state->RespondPendingPeerTrust(value != 0); break;
            case Command::PeerUnpair: state->UnpairPeer(); break;
            case Command::PeerSyncLayout: state->ReloadAndSyncPeerLayout(); break;
            case Command::PeerDdcRelayBack: state->RelayDdcBackToLocal(value); break;
            case Command::SetClipboardSyncEnabled: state->SetClipboardSyncEnabled(value != 0); break;
            case Command::ReloadClipboardSyncPrefs: state->ReloadClipboardSyncPrefs(); break;
            case Command::PasteRemoteFilesToDefault: state->PasteRemoteFilesToDefault(); break;
            case Command::DismissRemoteFileIndex: state->DismissRemoteFileIndex(); break;
            case Command::PauseFileTransfer: state->PauseFileTransfer(static_cast<uint32_t>(lParam)); break;
            case Command::ResumeFileTransfer: state->ResumeFileTransfer(static_cast<uint32_t>(lParam)); break;
            case Command::CancelFileTransfer: state->CancelFileTransfer(static_cast<uint32_t>(lParam)); break;
            case Command::DismissTransferCapsule: state->DismissTransferCapsule(static_cast<uint32_t>(lParam)); break;
            case Command::ReloadSoftKvmConfig: state->ReloadSoftKvmConfig(); break;
            case Command::SetElevatedStartupTask: state->SetElevatedStartupTaskEnabled(value != 0); break;
            case Command::SetScreenCalibration: state->SetScreenCalibration(value != 0); break;
            case Command::BeginContrastDrag: state->BeginContrastDrag(); break;
            case Command::SetContrast: state->SetContrast(value); break;
            case Command::SetBuiltinBrightness: state->SetBuiltinBrightness(value); break;
            case Command::SetForceAlphaOverlay: state->SetForceAlphaOverlay(value != 0); break;
            case Command::ToggleDisplaySoftDisconnect: state->ToggleDisplaySoftDisconnect(value); break;
            case Command::SwitchAllDisplaysInput: state->SwitchAllDisplaysInput(value); break;
            case Command::SetAudioRoutingMode:
                state->SetAudioRoutingMode(value == 1
                    ? AudioVolumeRoutingMode::AlwaysControlCursorMonitor
                    : AudioVolumeRoutingMode::FollowActiveOutputDevice);
                break;
            case Command::SetLocalSeamWarpEnabled: state->SetLocalSeamWarpEnabled(value != 0); break;
            case Command::PeerSwitchTrustedSlot: state->SwitchToTrustedPeerSlot(value); break;
            case Command::PeerRemoveTrustedSlot: state->RemoveTrustedPeerSlot(value); break;
            case Command::CopyDiagnosticReport:
                if (value == 1) state->ExportDiagnosticReportToFile();
                else state->CopyDiagnosticReportToClipboard();
                break;
            case Command::ReloadManualDisplaySizes: state->ReloadManualDisplaySizes(); break;
            case Command::ToggleKvmCrossing: state->ToggleKvmCrossing(); break;
            case Command::ReclaimKvmCursor: state->ReclaimKvmCursor(); break;
            case Command::SetInputServiceEnabled: state->SetInputServiceEnabled(value != 0); break;
            case Command::UpdateInputService: state->UpdateInputService(); break;
            case Command::AllowFirewallRules: state->AllowFirewallRules(); break;
            case Command::ToggleSoftKvmCursorLock: state->ToggleKvmCursorLock(); break;
            case Command::SetShowAudioMixer: state->SetShowAudioMixerInPanel(value != 0); break;
            case Command::SetAutoSpeakerAec: state->SetAutoSpeakerAec(value != 0); break;
            case Command::ToggleAllAudioHosts: state->ToggleAllAudioHosts(); break;
            case Command::SetAudioExpandedColumn: state->SetAudioExpandedColumn(value); break;
            case Command::SetAudioRouterViewMode: state->SetAudioRouterViewMode(value); break;
            case Command::SetAudioMicExpanded: state->SetAudioMicExpanded(value != 0); break;
            case Command::RescanVirtualMic: state->RescanVirtualMic(); break;
            case Command::SetAudioRouterExpanded: state->SetAudioRouterExpanded(value != 0); break;
            case Command::Exit: PostQuitMessage(0); break;
            }
            return 1;
        }

        bool SetCapture(bool enabled)
        {
            if (enabled && !keys.Start(
                [this, queue = callbacks](VolumeKeyAction action) {
                    queue->Post([this, action] { if (capture) state->HandleVolumeKey(action); });
                },
                [st = state](POINT pt) {
                    return st ? st->EvaluateVolumeCaptureAtPoint(pt) : AppState::VolumeHookEvalResult{};
                }))
            {
                return false;
            }
            capture = enabled;
            keys.SetCaptureEnabled(enabled);
            if (!enabled)
            {
                keys.Stop();
                state->ResetVolumeAcceleration();
            }
            return true;
        }

        static Hotkeys::HotkeyConfig StripInputSwitchHotkeys(Hotkeys::HotkeyConfig cfg)
        {
            for (auto action : Hotkeys::kAllHotkeyActions)
            {
                if (Hotkeys::IsInputSwitchAction(action))
                {
                    cfg.ClearBinding(action);
                }
            }
            return cfg;
        }

        void StartHotkeys()
        {
            GlobalHotkeyCallbacks callbacksTable;
            // 全局切源快捷键已取消：不再注册输入源切换热键，仅保留亮度与软件熄屏热键
            callbacksTable.onBrightnessUpDown = [this](bool isRepeat) { state->HandleBrightnessKeyDown(1, isRepeat); };
            callbacksTable.onBrightnessUpUp = [this] { state->HandleBrightnessKeyUp(1); };
            callbacksTable.onBrightnessDownDown = [this](bool isRepeat) { state->HandleBrightnessKeyDown(-1, isRepeat); };
            callbacksTable.onBrightnessDownUp = [this] { state->HandleBrightnessKeyUp(-1); };
            callbacksTable.onBrightnessHoldPoll = [this](uint64_t elapsedMs) { state->HandleBrightnessHoldPoll(elapsedMs); };
            if (!hotkeys.Start(std::move(callbacksTable)))
            {
                Log::Line(L"Global hotkeys could not start");
                return;
            }
            LogHotkeyStatus(hotkeys.ApplyConfig(StripInputSwitchHotkeys(state->HotkeyConfig())));
        }

        void LogHotkeyStatus(std::array<bool, Hotkeys::kHotkeyActionCount> const& registered)
        {
            auto const& config = hotkeys.Config();
            for (auto action : Hotkeys::kAllHotkeyActions)
            {
                if (config.Binding(action) && !registered[Hotkeys::HotkeyActionIndex(action)])
                {
                    Log::Line(L"Global hotkey registration failed: " +
                        std::wstring(Hotkeys::HotkeyActionDisplayNameW(action)));
                }
            }
        }

        void Changed()
        {
            keys.SetCaptureEnabled(capture);
            TrayVisualState visual = TrayVisualState::NotConfigured;
            if (state->AdbMissing())
            {
                visual = TrayVisualState::AdbMissing;
            }
            else if (state->Configured())
            {
                visual = state->Online() ? TrayVisualState::Online : TrayVisualState::Offline;
            }
            tray.SetTransferProgressPercent(state->ActiveTransferProgressPercent());
            tray.SetKvmMenuState(
                state->KvmCanToggle(),
                state->KvmCrossingActive(),
                state->KvmCursorLockedOnPeer(),
                state->KvmPeerDisplayName());
            tray.SetVisualState(visual, state->TrayTooltip(), state->SelectedIsPortrait());
            QueuePublish();
        }

        void QueuePublish()
        {
            if (endpoint && !publishQueued) publishQueued = PostMessageW(tray.Window(), PublishState, 0, 0) != FALSE;
        }

        bool SendSnapshot()
        {
            auto snapshot = state->Snapshot();
            if (snapshot.hasPendingTrust && !lastSnapshotPendingTrust && child)
            {
                AllowSetForegroundWindow(GetProcessId(child.get()));
            }
            lastSnapshotPendingTrust = snapshot.hasPendingTrust;
#ifdef MIDISPLAY_GPUI_G3
            auto input = MiDisplay::GpuiIpc::BuildFromTraySnapshot(
                snapshot, static_cast<uint64_t>(GetCurrentProcessId()));
            if (!input)
            {
                Log::Line(L"G3 JSON snapshot build failed: invalid TrayProtocol::Snapshot bounds");
                return false;
            }
            gpuiBridge.UpdateState(*input);
            auto json = gpuiBridge.BuildSnapshotJson();
            if (!json)
            {
                Log::Line(L"G3 JSON snapshot exceeded 128 KiB limit; refusing to send truncated frame");
                return false;
            }
            COPYDATASTRUCT data{
                GpuiSnapshotJsonId,
                static_cast<DWORD>(json->size()),
                json->data()
            };
            DWORD_PTR result{};
            bool const delivered = SendMessageTimeoutW(
                endpoint,
                WM_COPYDATA,
                reinterpret_cast<WPARAM>(tray.Window()),
                reinterpret_cast<LPARAM>(&data),
                SMTO_ABORTIFHUNG,
                150,
                &result) != FALSE && result != 0;
            if (delivered)
            {
                gpuiBridge.ClearPendingAck();
            }
            return delivered;
#else
            COPYDATASTRUCT data{ SnapshotId, sizeof(snapshot), &snapshot };
            // The receiving procedure only copies this POD, then posts its XAML
            // update. A stuck renderer must not hold the keyboard or device queue.
            DWORD_PTR result{};
            return SendMessageTimeoutW(endpoint, WM_COPYDATA, reinterpret_cast<WPARAM>(tray.Window()),
                reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 150, &result) && result;
#endif
        }

        bool StopUi(DWORD exitCode)
        {
            // Retire only after all UI is hidden and the tray has received prior
            // device commands. Reclaim this disposable process without relying
            // on asynchronous XAML, Desktop Acrylic, or TextBox teardown.
            if (!TerminateProcess(child.get(), exitCode) && WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0)
                return false;
            retiring = true;
            endpoint = nullptr;
            KillTimer(tray.Window(), PublishRetryTimer);
            SetTimer(tray.Window(), UiExitTimer, 50, nullptr);
            return true;
        }

        void CollectUi()
        {
            if (!child || WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0) return;
#ifdef MIDISPLAY_GPUI_G3
            DWORD status{};
            if (GetExitCodeProcess(child.get(), &status))
                Log::Line(L"G3 UI exit pid=" + std::to_wstring(GetProcessId(child.get())) +
                    L" status=" + std::to_wstring(status) + L" ready=" + std::to_wstring(int(childReady)));
#endif
            bool wasReady = childReady;
            bool livedLongEnough = GetTickCount64() - uiStartedAt >= UiResidentMinUptimeMs;
            child.close();
            childReady = false;
            endpoint = nullptr;
            KillTimer(tray.Window(), PublishRetryTimer);
            KillTimer(tray.Window(), UiExitTimer);
            state->CancelDrags();
            if (!retiring) pendingViews.clear(); // Do not replay requests after a crash.
            retiring = false;
            // 有待展示视图时立即重拉；否则仅当曾正常就绪且稳定运行过才后台重新预拉起，保持常驻 0ms 秒开
            if ((!pendingViews.empty() || (wasReady && livedLongEnough)) && !StartUi()) pendingViews.clear();
        }

        bool Deliver(View view)
        {
            if (view != View::Hud && view != View::PreviewHud) AllowSetForegroundWindow(GetProcessId(child.get()));
            if (!PostMessageW(endpoint, Present, static_cast<WPARAM>(view), serial + 1)) return false;
            ++serial;
            return true;
        }

        bool StartUi()
        {
            wchar_t path[32768]{};
            auto length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
            if (!length || length >= std::size(path)) return false;
#ifdef MIDISPLAY_GPUI_G3
            std::wstring childPath(path, length);
            childPath.resize(childPath.find_last_of(L"\\/") + 1);
            childPath += L"MiDisplay-G3.exe";
            if (wcscpy_s(path, std::size(path), childPath.c_str()) != 0) return false;
            std::wstring args = L"\"" + childPath + L"\" --g3 " + std::to_wstring(GetCurrentProcessId())
                + L" " + std::to_wstring(reinterpret_cast<uintptr_t>(tray.Window()));
#else
            std::wstring args = L"\"" + std::wstring(path, length) + L"\" --ui " + std::to_wstring(GetCurrentProcessId());
#endif
            STARTUPINFOW startup{ sizeof(startup) };
            PROCESS_INFORMATION info{};
#ifdef MIDISPLAY_GPUI_G3
            constexpr DWORD creationFlags = CREATE_NO_WINDOW;
#else
            constexpr DWORD creationFlags = 0;
#endif
            if (!CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, creationFlags, nullptr, nullptr, &startup, &info))
            {
                Log::Line(L"Unable to start WinUI process: " + std::to_wstring(GetLastError()));
                return false;
            }
            CloseHandle(info.hThread);
            child.attach(info.hProcess);
#ifdef MIDISPLAY_GPUI_G3
            Log::Line(L"G3 UI started pid=" + std::to_wstring(info.dwProcessId));
#endif
            uiStartedAt = GetTickCount64();
            childReady = false;
            return true;
        }

        void Show(View view)
        {
            CollectUi();
            if (!child && !StartUi()) return;
            // If the previous renderer is still exiting, CollectUi will start
            // its replacement only once the process handle is signaled.
            if (view != View::Hud || pendingViews.empty() || pendingViews.back() != view)
                pendingViews.push_back(view);
            QueuePublish();
        }

        TrayIcon tray;
        std::shared_ptr<CallbackQueue> callbacks = std::make_shared<CallbackQueue>();
        std::shared_ptr<AppState> state;
        AudioAwareVolumeKeys keys;
        GlobalHotkeys hotkeys;
        bool capture{};
        bool transferTimerActive{};
        bool childReady{};
#ifdef MIDISPLAY_GPUI_G3
        bool snapshotDelayed{};
        MiDisplay::GpuiIpc::DisplayBridge gpuiBridge;
#endif
        winrt::handle child;
        HWND endpoint{};
        UINT_PTR serial{};
        ULONGLONG uiStartedAt{};
        bool publishQueued{};
        bool retiring{};
        bool lastSnapshotPendingTrust{};
        std::vector<View> pendingViews;
    };
}

int RunTray()
{
    HANDLE instance = CreateMutexW(nullptr, FALSE, L"Local\\MiDisplay.Tray.SingleInstance");
    if (!instance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        HWND window{};
        for (int i = 0; !window && i < 50; ++i)
        {
            window = FindWindowW(kTrayWindowClass, nullptr);
            if (!window) Sleep(20);
        }
        if (window)
        {
            DWORD pid{};
            GetWindowThreadProcessId(window, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(window, kTrayShowPanelMessage, 0, 0);
        }
        CloseHandle(instance);
        return window ? 0 : 1;
    }
    MiDisplay::AppLogger::Shared().Info(
        MiDisplay::AppLogger::BuildStartupFingerprintHeader(),
        MiDisplay::LogCategory::App);
    Crash::SetEmergencyCleanup(&EmergencyRestoreDisplaysOnCrash);
    int result = TrayHost().Run();
    CloseHandle(instance);
    return result;
}

bool SendAudioMixerCommand(HWND trayHwnd, TrayProtocol::AudioMixerCommandPayload const& payload)
{
    HWND targetTray = trayHwnd;
    if (!targetTray || !IsWindow(targetTray))
    {
        targetTray = FindWindowW(kTrayWindowClass, nullptr);
    }
    if (!targetTray) return false;

    HWND endpoint = nullptr;
    DWORD const selfPid = GetCurrentProcessId();
    HWND iter = nullptr;
    while ((iter = FindWindowExW(HWND_MESSAGE, iter, L"MiDisplayUiMessages", nullptr)) != nullptr)
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(iter, &pid);
        if (pid == selfPid)
        {
            endpoint = iter;
            break;
        }
    }
    if (!endpoint) return false;

    COPYDATASTRUCT cds{};
    cds.dwData = TrayProtocol::AudioMixerCommandId;
    cds.cbData = static_cast<DWORD>(sizeof(payload));
    cds.lpData = const_cast<TrayProtocol::AudioMixerCommandPayload*>(&payload);
    DWORD_PTR result{};
    return SendMessageTimeoutW(
        targetTray,
        WM_COPYDATA,
        reinterpret_cast<WPARAM>(endpoint),
        reinterpret_cast<LPARAM>(&cds),
        SMTO_ABORTIFHUNG,
        1000,
        &result) != FALSE && result != 0;
}
