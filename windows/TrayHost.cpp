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
#include "UITransition.h"
#include "UIThemeTransaction.h"
#include "Util.h"
#include "VolumeKeyPolicy.h"
#include <commctrl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>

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
    constexpr UINT_PTR ThemeTransactionTimer = 9;
    constexpr ULONGLONG UiStartupTimeoutMs = 15000;

    // Pure Win32 registry helpers for authoritative TrayHost theme persistence (zero WinRT / zero XAML).
    struct RegistryStringRead
    {
        bool exists{ false };
        bool validString{ false };
        std::wstring value{};
    };

    RegistryStringRead ReadHostThemeRegString(wchar_t const* valueName)
    {
        DWORD cbBytes = 0;
        LSTATUS const probe = RegGetValueW(
            HKEY_CURRENT_USER,
            UIThemeTransaction::kThemeRecordRegPath,
            valueName,
            RRF_RT_REG_SZ,
            nullptr,
            nullptr,
            &cbBytes);
        if (probe == ERROR_FILE_NOT_FOUND)
        {
            return RegistryStringRead{ false, false, {} };
        }
        if (probe != ERROR_SUCCESS)
        {
            return RegistryStringRead{ true, false, {} };
        }
        // Protect against oversized values while classifying them as Corrupted (never Missing).
        DWORD const maxBytes = static_cast<DWORD>((UIThemeTransaction::kMaxRecordUtf16Units + 2u) * sizeof(wchar_t));
        if (cbBytes > maxBytes)
        {
            return RegistryStringRead{ true, false, {} };
        }
        std::wstring buffer(cbBytes / sizeof(wchar_t), L'\0');
        if (cbBytes > 0)
        {
            LSTATUS const rc = RegGetValueW(
                HKEY_CURRENT_USER,
                UIThemeTransaction::kThemeRecordRegPath,
                valueName,
                RRF_RT_REG_SZ,
                nullptr,
                buffer.data(),
                &cbBytes);
            if (rc != ERROR_SUCCESS)
            {
                return RegistryStringRead{ true, false, {} };
            }
            while (!buffer.empty() && buffer.back() == L'\0')
            {
                buffer.pop_back();
            }
        }
        return RegistryStringRead{ true, true, std::move(buffer) };
    }

    UIThemeTransaction::RecordDecodeResult DecodeHostThemeRecordFromRegistry()
    {
        auto const reg = ReadHostThemeRegString(UIThemeTransaction::kThemeRecordRegValueName);
        if (!reg.exists)
        {
            return UIThemeTransaction::RecordDecodeResult{
                UIThemeTransaction::RecordDecodeStatus::Missing, std::nullopt, 0, {}, {}
            };
        }
        if (!reg.validString)
        {
            return UIThemeTransaction::RecordDecodeResult{
                UIThemeTransaction::RecordDecodeStatus::Corrupted, std::nullopt, 0, "$", "invalid_reg_value"
            };
        }
        return UIThemeTransaction::ThemeRecordCodec::DecodeRecordWide(reg.value);
    }

    std::optional<UIThemeTransaction::PendingVerifyMarker> ReadHostPendingVerifyFromRegistry()
    {
        auto const reg = ReadHostThemeRegString(UIThemeTransaction::kPendingVerifyRegValueName);
        if (!reg.exists || !reg.validString)
        {
            return std::nullopt;
        }
        return UIThemeTransaction::PendingVerifyCodec::DecodePendingVerifyWide(reg.value);
    }

    bool WriteHostThemeRegStringVerified(wchar_t const* valueName, std::string_view utf8Json)
    {
        auto const wide = UIThemeTransaction::Utf8ToWide(utf8Json);
        if (!wide.has_value())
        {
            return false;
        }
        DWORD const cbData = static_cast<DWORD>((wide->size() + 1u) * sizeof(wchar_t));
        LSTATUS const wr = RegSetKeyValueW(
            HKEY_CURRENT_USER,
            UIThemeTransaction::kThemeRecordRegPath,
            valueName,
            REG_SZ,
            wide->c_str(),
            cbData);
        if (wr != ERROR_SUCCESS)
        {
            return false;
        }
        auto const verify = ReadHostThemeRegString(valueName);
        return verify.exists && verify.validString && verify.value == *wide;
    }

    void DeleteHostThemeRegValue(wchar_t const* valueName) noexcept
    {
        (void)RegDeleteKeyValueW(
            HKEY_CURRENT_USER,
            UIThemeTransaction::kThemeRecordRegPath,
            valueName);
    }

    bool PersistHostThemeRecordAtomic(UIThemeTransaction::ThemeRecordData const& record)
    {
        // Strictly refuse to overwrite future recordVersion (> 1) or corrupted external records.
        auto const existing = DecodeHostThemeRecordFromRegistry();
        if (!UIThemeTransaction::ThemeRecordCodec::CanOverwriteExisting(existing.status))
        {
            return false;
        }
        auto const encoded = UIThemeTransaction::ThemeRecordCodec::EncodeRecord(record);
        if (!encoded.has_value())
        {
            return false;
        }
        if (!WriteHostThemeRegStringVerified(UIThemeTransaction::kThemeRecordRegValueName, *encoded))
        {
            return false;
        }
        auto const readback = DecodeHostThemeRecordFromRegistry();
        return readback.status == UIThemeTransaction::RecordDecodeStatus::Valid
            && readback.record.has_value()
            && *readback.record == record;
    }

    UITheme::Environment DetectHostThemeEnvironment() noexcept
    {
        UITheme::Environment env{};
        env.systemMode = UITheme::ResolvedMode::Light;
        {
            DWORD appsUseLight = 1;
            DWORD size = sizeof(appsUseLight);
            if (RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &appsUseLight,
                    &size) == ERROR_SUCCESS)
            {
                env.systemMode = (appsUseLight == 0)
                    ? UITheme::ResolvedMode::Dark
                    : UITheme::ResolvedMode::Light;
            }
        }
        {
            HIGHCONTRASTW hc{};
            hc.cbSize = sizeof(hc);
            if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE)
            {
                env.highContrast = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
            }
        }
        {
            DWORD enableTransparency = 1;
            DWORD size = sizeof(enableTransparency);
            if (RegGetValueW(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"EnableTransparency",
                    RRF_RT_REG_DWORD,
                    nullptr,
                    &enableTransparency,
                    &size) == ERROR_SUCCESS)
            {
                env.reduceTransparency = (enableTransparency == 0);
            }
        }
        {
            BOOL clientAnim = TRUE;
            if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAnim, 0) != FALSE)
            {
                env.reduceMotion = (clientAnim == FALSE);
            }
        }
        {
            BOOL composition = TRUE;
            if (SUCCEEDED(DwmIsCompositionEnabled(&composition)))
            {
                env.supportsGlass = (composition != FALSE);
            }
        }
        env.fontScale = 1.0;
        return env;
    }

    UIThemeTransaction::HostThemeCoordinator::Catalog LoadHostThemeCatalog()
    {
        auto catalog = UIThemeTransaction::HostThemeCoordinator::DefaultCatalog();
        std::wstring const themesDir = Util::JoinPath(Util::ExeDirectory(), L"themes");
        std::error_code ec;
        std::filesystem::path const root(themesDir);
        if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec))
        {
            return catalog;
        }
        for (auto const& entry : std::filesystem::directory_iterator(root, ec))
        {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            std::filesystem::path const manifestPath = entry.path() / L"theme.json";
            if (!std::filesystem::is_regular_file(manifestPath, ec)) continue;

            auto const fileSize = std::filesystem::file_size(manifestPath, ec);
            if (ec || fileSize == 0 || fileSize > UITheme::StrictJsonParser::kMaxBytes)
            {
                continue;
            }
            std::ifstream stream(manifestPath, std::ios::binary);
            if (!stream.is_open()) continue;
            std::ostringstream oss;
            oss << stream.rdbuf();
            std::string const jsonText = oss.str();

            UITheme::ValidateOptions opts{};
            opts.allowBuiltinId = true;
            auto const validated = UITheme::ValidateThemeJson(jsonText, opts);
            if (!validated.ok || !validated.definition.has_value())
            {
                continue;
            }
            if (validated.definition->id != "liquid-glass")
            {
                catalog[validated.definition->id] = *validated.definition;
            }
        }
        return catalog;
    }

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
            InitializeHostTheme();
            Config::DebugLoggingEnabled(); // 同步诊断日志开关到 AppLogger
            // 全新安装默认接管音量键；老用户显式关闭（写过 0）则尊重
            if (!Config::HasCaptureVolumeKeysPreference()) Config::SetCaptureVolumeKeys(true);
            if (Config::EffectiveCaptureVolumeKeys() && !SetCapture(true))
                Log::Line(L"Volume key listener could not start");
            StartHotkeys();
            Changed();
            SetTimer(tray.Window(), PollTimer, 10000, nullptr);
            if (!state->Configured()) SetTimer(tray.Window(), FirstRunTimer, 800, nullptr);
            state->Refresh();
            Log::Line(L"tray installed");
            // 常驻隐藏预启动 WinUI 进程：之后任何时候点击托盘都是 0ms 瞬时弹出
            if (!StartUi()) Log::Line(L"Resident WinUI process could not be pre-started");

            if (PreviewEnabled(L"MIDISPLAY_NO_AUTO_HIDE") || PreviewEnabled(L"MONITORSWITCH_NO_AUTO_HIDE")) Show(View::Panel);
            if (PreviewEnabled(L"MIDISPLAY_PREVIEW_SETTINGS") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_SETTINGS")) Show(View::Settings);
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
                if (!host.pendingThemeSyncDirectives.empty())
                {
                    bool allSent = true;
                    for (auto const& d : host.pendingThemeSyncDirectives)
                    {
                        if (d.kind == UIThemeTransaction::DirectiveKind::SendSyncToUi)
                        {
                            if (!host.SendThemePhaseToUi(d, ThemePhaseSync))
                            {
                                allSent = false;
                                break;
                            }
                        }
                    }
                    if (!allSent)
                    {
                        SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                        return 0;
                    }
                    host.pendingThemeSyncDirectives.clear();
                }
                if (!host.SendSnapshot())
                {
                    SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                    return 0;
                }
                size_t sent = 0;
                while (sent < host.pendingViews.size() && host.Deliver(host.pendingViews[sent])) ++sent;
                host.pendingViews.erase(host.pendingViews.begin(), host.pendingViews.begin() + sent);
                if (!host.pendingViews.empty()) SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                return 0;
            }
            if (msg == WM_SETTINGCHANGE)
            {
                if (host.uiPolicy.enabled)
                {
                    auto envDirs = host.m_themeHost.UpdateEnvironment(DetectHostThemeEnvironment());
                    host.ExecuteThemeHostDirectives(envDirs);
                }
                return DefSubclassProc(hwnd, msg, w, l);
            }
            if (msg == WM_TIMER && w == ThemeTransactionTimer)
            {
                if (host.uiPolicy.enabled)
                {
                    auto tickDirs = host.m_themeHost.OnTimerTick(GetTickCount64());
                    host.ExecuteThemeHostDirectives(tickDirs);
                }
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
                // Old clients still get exactly 1. No second round trip or snapshot ABI change.
                auto const reply = UITransition::Negotiate(host.uiPolicy, l);
                if (host.uiPolicy.enabled)
                {
                    auto const decoded = UITransition::Decode(reply);
                    host.m_themeHost.SetLiveSwitchingAllowed(decoded.enabled);
                    if (decoded.enabled)
                    {
                        auto envDirs = host.m_themeHost.UpdateEnvironment(DetectHostThemeEnvironment());
                        host.ExecuteThemeHostDirectives(envDirs);
                        auto connDirs = host.m_themeHost.OnUiConnected(++host.m_themeSessionId);
                        host.pendingThemeSyncDirectives.clear();
                        std::vector<UIThemeTransaction::HostDirective> immediateDirs;
                        for (auto& d : connDirs)
                        {
                            if (d.kind == UIThemeTransaction::DirectiveKind::SendSyncToUi)
                            {
                                host.pendingThemeSyncDirectives.push_back(std::move(d));
                            }
                            else
                            {
                                immediateDirs.push_back(std::move(d));
                            }
                        }
                        host.ExecuteThemeHostDirectives(immediateDirs);
                    }
                }
                host.QueuePublish();
                return reply;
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
                if (cds->dwData == PeerConnectIpId && cds->cbData == sizeof(PeerConnectIpPayload))
                {
                    PeerConnectIpPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    payload.ip[std::size(payload.ip) - 1] = '\0';
                    std::string ip(payload.ip);
                    if (!ip.empty())
                    {
                        uint16_t const port = payload.ctrlPort > 0u
                            ? payload.ctrlPort
                            : PeerProtocol::kTcpControlPort;
                        host.state->ConnectPeerByIp(ip, port);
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
                if (cds->dwData == SetBrightnessByTargetId && cds->cbData == sizeof(SetBrightnessByTargetPayload))
                {
                    SetBrightnessByTargetPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    payload.targetId[std::size(payload.targetId) - 1] = L'\0';
                    return host.state->SetBrightnessByTargetId(payload.targetId, payload.value, payload.isPreview) ? 1 : 0;
                }
                if (cds->dwData == SwitchDdcInputByTargetId && cds->cbData == sizeof(SwitchDdcInputByTargetPayload))
                {
                    SwitchDdcInputByTargetPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    payload.targetId[std::size(payload.targetId) - 1] = L'\0';
                    return host.state->SwitchDdcInputByTargetId(
                        payload.targetId, payload.vcpOpcode, payload.code, payload.requestId, payload.isTrial != 0) ? 1 : 0;
                }
                if (cds->dwData == SetOverlayThemeTokensId && cds->cbData == sizeof(OverlayThemeTokensPayload))
                {
                    OverlayThemeTokensPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    host.state->SetOverlayThemeTokens(
                        payload.active, payload.accentArgb, payload.surfaceArgb, payload.inkArgb, payload.lineArgb);
                    SoftKvm::PortalThemeTokens portalTokens{};
                    portalTokens.surfaceArgb = payload.surfaceArgb;
                    portalTokens.inkArgb = payload.inkArgb;
                    portalTokens.jadeArgb = payload.accentArgb;
                    portalTokens.hairlineArgb = payload.lineArgb;
                    portalTokens.active = payload.active;
                    SoftKvm::CursorPortalOverlay::SetGlobalThemeTokens(portalTokens);
                    return TRUE;
                }
                if (cds->dwData == ThemeRequestId && cds->cbData == sizeof(ThemeRequestPayload))
                {
                    ThemeRequestPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    if (payload.protocolVersion != ThemeProtocolVersion || !host.uiPolicy.enabled)
                    {
                        return FALSE;
                    }
                    host.callbacks->Post([&host, payload] {
                        host.HandleThemeRequestFromUi(payload);
                    });
                    return TRUE;
                }
                if (cds->dwData == ThemeAckId && cds->cbData == sizeof(ThemeAckPayload))
                {
                    ThemeAckPayload payload{};
                    std::memcpy(&payload, cds->lpData, sizeof(payload));
                    if (payload.protocolVersion != ThemeProtocolVersion || !host.uiPolicy.enabled)
                    {
                        return FALSE;
                    }
                    host.callbacks->Post([&host, payload] {
                        host.HandleThemeAckFromUi(payload);
                    });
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
            if (uiPolicy.enabled && state)
            {
                bool const calActive = state->IsScreenCalibrationActive();
                if (calActive != m_lastHostCalibrationActive)
                {
                    m_lastHostCalibrationActive = calActive;
                    auto calDirs = m_themeHost.SetHostCalibrationActive(calActive, GetTickCount64());
                    ExecuteThemeHostDirectives(calDirs);
                }
            }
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
            COPYDATASTRUCT data{ SnapshotId, sizeof(snapshot), &snapshot };
            // The receiving procedure only copies this POD, then posts its XAML
            // update. A stuck renderer must not hold the keyboard or device queue.
            DWORD_PTR result{};
            return SendMessageTimeoutW(endpoint, WM_COPYDATA, reinterpret_cast<WPARAM>(tray.Window()),
                reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 150, &result) && result;
        }

        void InitializeHostTheme()
        {
            m_themeHost.SetLiveSwitchingAllowed(uiPolicy.enabled);
            if (!uiPolicy.enabled)
            {
                return;
            }
            auto const existing = DecodeHostThemeRecordFromRegistry();
            auto const pendingVerify = ReadHostPendingVerifyFromRegistry();
            auto const initRes = m_themeHost.Initialize(
                LoadHostThemeCatalog(),
                DetectHostThemeEnvironment(),
                existing.status,
                existing.record,
                pendingVerify);
            ExecuteThemeHostDirectives(initRes.directives);
        }

        void SyncThemeTransactionTimer()
        {
            if (!tray.Window()) return;
            bool const needTimer = uiPolicy.enabled
                && (m_themeHost.Phase() != UIThemeTransaction::TransactionPhase::Idle);
            if (needTimer && !m_themeTimerActive)
            {
                SetTimer(tray.Window(), ThemeTransactionTimer, 500, nullptr);
                m_themeTimerActive = true;
            }
            else if (!needTimer && m_themeTimerActive)
            {
                KillTimer(tray.Window(), ThemeTransactionTimer);
                m_themeTimerActive = false;
            }
        }

        void ApplyHostOverlayColors(UIThemeTransaction::OverlayColors const& colors)
        {
            if (!uiPolicy.enabled || !state) return;
            bool const active = colors.valid && !m_themeHost.CurrentEnvironment().highContrast;
            uint32_t const accentArgb = colors.accent | 0xFF000000u;
            uint32_t const surfaceArgb = colors.surface | 0xFF000000u;
            uint32_t const inkArgb = colors.ink | 0xFF000000u;
            uint32_t const lineArgb = colors.border | 0xFF000000u;
            state->SetOverlayThemeTokens(active, accentArgb, surfaceArgb, inkArgb, lineArgb);
            SoftKvm::PortalThemeTokens portalTokens{};
            portalTokens.surfaceArgb = surfaceArgb;
            portalTokens.inkArgb = inkArgb;
            portalTokens.jadeArgb = accentArgb;
            portalTokens.hairlineArgb = lineArgb;
            portalTokens.active = active;
            SoftKvm::CursorPortalOverlay::SetGlobalThemeTokens(portalTokens);
        }

        bool SendThemePhaseToUi(UIThemeTransaction::HostDirective const& d, uint8_t phaseCode)
        {
            if (!endpoint || !IsWindow(endpoint)) return false;

            OverlayThemeTokensPayload ov{};
            ov.active = d.overlayColors.valid && !m_themeHost.CurrentEnvironment().highContrast;
            ov.accentArgb = d.overlayColors.accent | 0xFF000000u;
            ov.surfaceArgb = d.overlayColors.surface | 0xFF000000u;
            ov.inkArgb = d.overlayColors.ink | 0xFF000000u;
            ov.lineArgb = d.overlayColors.border | 0xFF000000u;

            uint32_t flags = 0u;
            if (d.persisted) flags |= ThemePhaseFlagPersisted;
            if (d.liveSwitchingAllowed) flags |= ThemePhaseFlagLiveSwitchingAllowed;
            if (d.isRestoreFallback) flags |= ThemePhaseFlagIsRestoreFallback;
            if (d.waitingHostSafePoint) flags |= ThemePhaseFlagWaitingHostSafePoint;

            std::string messageUtf8 = d.errorMessage;
            if (phaseCode == ThemePhaseSync && messageUtf8.empty() && m_themeHost.StartupFallbackNotice().has_value())
            {
                messageUtf8 = *m_themeHost.StartupFallbackNotice();
            }

            ThemePhasePayload payload = MakeThemePhasePayload(
                d.sessionId,
                d.sequence,
                phaseCode,
                d.selection.themeId,
                d.selection.version,
                EncodeThemeAppearanceCode(d.selection.appearance),
                flags,
                ov,
                messageUtf8,
                0u);

            COPYDATASTRUCT data{ ThemePhaseId, sizeof(payload), &payload };
            DWORD_PTR result{};
            return SendMessageTimeoutW(
                endpoint,
                WM_COPYDATA,
                reinterpret_cast<WPARAM>(tray.Window()),
                reinterpret_cast<LPARAM>(&data),
                SMTO_ABORTIFHUNG,
                150,
                &result) != FALSE && result != 0;
        }

        void ExecuteThemeHostDirectives(std::vector<UIThemeTransaction::HostDirective> const& directives)
        {
            for (auto const& d : directives)
            {
                switch (d.kind)
                {
                case UIThemeTransaction::DirectiveKind::None:
                    break;
                case UIThemeTransaction::DirectiveKind::SendSyncToUi:
                    (void)SendThemePhaseToUi(d, ThemePhaseSync);
                    break;
                case UIThemeTransaction::DirectiveKind::SendPrepareToUi:
                    (void)SendThemePhaseToUi(d, ThemePhasePrepare);
                    break;
                case UIThemeTransaction::DirectiveKind::SendCommitToUi:
                    (void)SendThemePhaseToUi(d, ThemePhaseCommit);
                    break;
                case UIThemeTransaction::DirectiveKind::SendRollbackToUi:
                    (void)SendThemePhaseToUi(d, ThemePhaseRollback);
                    break;
                case UIThemeTransaction::DirectiveKind::SendConfirmedToUi:
                    (void)SendThemePhaseToUi(d, ThemePhaseConfirmed);
                    break;
                case UIThemeTransaction::DirectiveKind::PersistRecord:
                    if (d.recordToPersist.has_value())
                    {
                        (void)PersistHostThemeRecordAtomic(*d.recordToPersist);
                    }
                    break;
                case UIThemeTransaction::DirectiveKind::WritePendingVerify:
                    if (d.pendingVerify.has_value())
                    {
                        if (auto const enc = UIThemeTransaction::PendingVerifyCodec::EncodePendingVerify(*d.pendingVerify))
                        {
                            (void)WriteHostThemeRegStringVerified(UIThemeTransaction::kPendingVerifyRegValueName, *enc);
                        }
                    }
                    break;
                case UIThemeTransaction::DirectiveKind::ClearPendingVerify:
                    DeleteHostThemeRegValue(UIThemeTransaction::kPendingVerifyRegValueName);
                    break;
                case UIThemeTransaction::DirectiveKind::ApplyHostOverlays:
                    ApplyHostOverlayColors(d.overlayColors);
                    break;
                }
            }
            SyncThemeTransactionTimer();
        }

        void HandleThemeRequestFromUi(ThemeRequestPayload const& payload)
        {
            if (!uiPolicy.enabled || !endpoint || !m_themeHost.IsUiConnected()) return;
            if (payload.action != TrayProtocol::ThemeActionRequestSync &&
                (payload.sessionId == 0 || payload.sessionId != m_themeHost.AppSessionId()))
            {
                return;
            }
            uint64_t const nowMs = GetTickCount64();
            switch (payload.action)
            {
            case ThemeActionApply:
            {
                std::string themeId = ReadUtf8Fixed(payload.themeId);
                std::string appearance(DecodeThemeAppearanceCode(payload.appearance));
                auto dirs = m_themeHost.SubmitRequest(std::move(themeId), std::move(appearance), false, nowMs);
                ExecuteThemeHostDirectives(dirs);
                break;
            }
            case ThemeActionRestoreDefault:
            {
                auto dirs = m_themeHost.SubmitRequest("liquid-glass", "system", true, nowMs);
                ExecuteThemeHostDirectives(dirs);
                break;
            }
            case ThemeActionCancelPending:
            {
                auto dirs = m_themeHost.OnCancelPending(payload.sessionId);
                ExecuteThemeHostDirectives(dirs);
                break;
            }
            case ThemeActionRequestSync:
            {
                UIThemeTransaction::HostDirective syncDir{};
                syncDir.kind = UIThemeTransaction::DirectiveKind::SendSyncToUi;
                syncDir.sessionId = m_themeHost.AppSessionId();
                syncDir.sequence = m_themeHost.CurrentSequence();
                syncDir.selection = m_themeHost.Active();
                syncDir.overlayColors = m_themeHost.CurrentOverlayColors();
                syncDir.persisted = true;
                syncDir.liveSwitchingAllowed = m_themeHost.IsLiveSwitchingAllowed();
                syncDir.isRestoreFallback = m_themeHost.ActiveSnapshot().isMinimalFallback;
                syncDir.waitingHostSafePoint = m_themeHost.IsHostCalibrationActive();
                (void)SendThemePhaseToUi(syncDir, ThemePhaseSync);
                break;
            }
            default:
                break;
            }
        }

        void HandleThemeAckFromUi(ThemeAckPayload const& payload)
        {
            if (!uiPolicy.enabled) return;
            uint64_t const nowMs = GetTickCount64();
            bool const ok = (payload.flags & ThemeAckFlagOk) != 0u;
            bool const waitingSafePoint = (payload.flags & ThemeAckFlagWaitingSafePoint) != 0u;
            if (payload.ackPhase == ThemeAckPhasePrepare)
            {
                auto dirs = m_themeHost.OnUiPrepareAck(
                    payload.sessionId,
                    payload.sequence,
                    ok,
                    waitingSafePoint,
                    ReadUtf8Fixed(payload.errorCategory),
                    nowMs);
                ExecuteThemeHostDirectives(dirs);
            }
            else if (payload.ackPhase == ThemeAckPhaseCommit)
            {
                auto dirs = m_themeHost.OnUiCommitAck(
                    payload.sessionId,
                    payload.sequence,
                    ok,
                    nowMs,
                    &PersistHostThemeRecordAtomic);
                ExecuteThemeHostDirectives(dirs);
            }
        }

        void NotifyThemeHostUiDisconnected()
        {
            pendingThemeSyncDirectives.clear();
            if (uiPolicy.enabled && m_themeHost.IsUiConnected())
            {
                auto dirs = m_themeHost.OnUiDisconnected();
                ExecuteThemeHostDirectives(dirs);
            }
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
            NotifyThemeHostUiDisconnected();
            KillTimer(tray.Window(), PublishRetryTimer);
            SetTimer(tray.Window(), UiExitTimer, 50, nullptr);
            return true;
        }

        void CollectUi()
        {
            if (!child || WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0) return;
            bool wasReady = childReady;
            bool livedLongEnough = GetTickCount64() - uiStartedAt >= UiResidentMinUptimeMs;
            child.close();
            childReady = false;
            endpoint = nullptr;
            NotifyThemeHostUiDisconnected();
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
            std::wstring args = L"\"" + std::wstring(path, length) + L"\" --ui " + std::to_wstring(GetCurrentProcessId());
            STARTUPINFOW startup{ sizeof(startup) };
            PROCESS_INFORMATION info{};
            if (!CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info))
            {
                Log::Line(L"Unable to start WinUI process: " + std::to_wstring(GetLastError()));
                return false;
            }
            CloseHandle(info.hThread);
            child.attach(info.hProcess);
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

        UITransition::Policy const uiPolicy = UITransition::StartupPolicy();
        UIThemeTransaction::HostThemeCoordinator m_themeHost{};
        uint64_t m_themeSessionId{ 0 };
        bool m_themeTimerActive{ false };
        bool m_lastHostCalibrationActive{ false };
        std::vector<UIThemeTransaction::HostDirective> pendingThemeSyncDirectives;
        TrayIcon tray;
        std::shared_ptr<CallbackQueue> callbacks = std::make_shared<CallbackQueue>();
        std::shared_ptr<AppState> state;
        AudioAwareVolumeKeys keys;
        GlobalHotkeys hotkeys;
        bool capture{};
        bool transferTimerActive{};
        bool childReady{};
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
