#include "pch.h"

#include "Adb.h"
#include "AppLogger.h"
#include "AppState.h"
#include "AudioMixerProtocol.h"
#include "AudioOutputMonitor.h"
#include "BleClient.h"
#include "BleProtocol.h"
#include "ClipboardAndFileSync.h"
#include "Config.h"
#include "ControlRpcDispatcher.h"
#include "Crash.h"
#include "DdcProtocol.h"
#include "Device.h"
#include "GlobalHotkeys.h"
#include "LanScanner.h"
#include "LaunchOptions.h"
#include "LegacyRegistryExporter.h"
#include "Log.h"
#include "RustAudioSyncBridge.h"
#include "RustControlBridge.h"
#include "ScreenIpBinding.h"
#include "SoftKvmEngine.h"
#include "SoftKvmProtocol.h"
#include "Startup.h"
#include "SystemDisplay.h"
#include "TransferAndClipboardHistory.h"
#include "TransferCapsuleHud.h"
#include "TrayIcon.h"
#include "TrayProtocol.h"
#include "Updater.h"
#include "Util.h"
#include "Version.h"
#include "VolumeHud.h"
#include "VolumeKeyPolicy.h"
#include "midisplay_core.h"

#include <commctrl.h>
#include <psapi.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    using namespace TrayProtocol;

    constexpr UINT RunCallbacks = WM_APP + 140;
    constexpr UINT PublishState = WM_APP + 141;
    constexpr UINT_PTR PollTimer = 1;
    constexpr UINT_PTR FirstRunTimer = 2;
    constexpr UINT_PTR UiDirectiveRetryTimer = 3;
    constexpr UINT_PTR UiExitTimer = 4;
    constexpr UINT_PTR DisplayChangeTimer = 6;
    constexpr UINT_PTR OffHostDisconnectTimer = 7;
    constexpr UINT_PTR TransferTickTimer = 8;
    constexpr UINT_PTR AudioCalibrateTimer = 9;
    constexpr UINT_PTR HudAutoHideTimer = 10;
    constexpr UINT_PTR NoticeAutoHideTimer = 11;
    constexpr UINT_PTR AudioMicLevelTimer = 12;
    constexpr UINT_PTR MouseSpeedTimer = 13;
    constexpr ULONGLONG UiDirectiveRetryTimeoutMs = 5000;

    template <size_t N>
    std::string BoundedAsciiString(char const (&buf)[N])
    {
        size_t len = 0u;
        while (len < N && buf[len] != '\0') ++len;
        return std::string(buf, len);
    }

    enum class UpdatePhase : uint8_t
    {
        Idle = 0,
        Checking = 1,
        UpToDate = 2,
        Available = 3,
        Downloading = 4,
        Installing = 5,
        Failed = 6,
    };

    struct UpdateStateInput
    {
        UpdatePhase phase{ UpdatePhase::Idle };
        std::string version;
        double progress{ 0.0 };
        std::string errorMessage;
    };

    constexpr bool IsUpdateBusy(UpdatePhase phase) noexcept
    {
        return phase == UpdatePhase::Checking
            || phase == UpdatePhase::Downloading
            || phase == UpdatePhase::Installing;
    }

    struct PendingUiDirective
    {
        std::string action;
        std::string paramsJson;
        ULONGLONG enqueuedAtMs{ 0u };
    };

    uint64_t QueryProcessPrivateWorkingSetBytes() noexcept
    {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        {
            return static_cast<uint64_t>(pmc.WorkingSetSize);
        }
        return 0u;
    }

    LRESULT CALLBACK HeadlessHostWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_CLOSE || (msg == WM_ENDSESSION && wParam))
        {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    std::string TrimUtf8(std::string_view sv)
    {
        size_t begin = 0;
        size_t end = sv.size();
        while (begin < end && (sv[begin] == ' ' || sv[begin] == '\t' || sv[begin] == '\r' || sv[begin] == '\n')) ++begin;
        while (end > begin && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) --end;
        return std::string(sv.substr(begin, end - begin));
    }

    uint32_t Win32ModsToSoftKvmMods(uint32_t win32Mods) noexcept
    {
        uint32_t out = 0u;
        if (win32Mods & Hotkeys::kModControl) out |= SoftKvm::kTriggerModCtrl;
        if (win32Mods & Hotkeys::kModAlt) out |= SoftKvm::kTriggerModAlt;
        if (win32Mods & Hotkeys::kModShift) out |= SoftKvm::kTriggerModShift;
        if (win32Mods & Hotkeys::kModWin) out |= SoftKvm::kTriggerModWin;
        return out;
    }

    uint32_t SoftKvmModsToWin32Mods(uint32_t kvmMods) noexcept
    {
        uint32_t out = 0u;
        if (kvmMods & SoftKvm::kTriggerModCtrl) out |= Hotkeys::kModControl;
        if (kvmMods & SoftKvm::kTriggerModAlt) out |= Hotkeys::kModAlt;
        if (kvmMods & SoftKvm::kTriggerModShift) out |= Hotkeys::kModShift;
        if (kvmMods & SoftKvm::kTriggerModWin) out |= Hotkeys::kModWin;
        return out;
    }

    std::string FormatControlTargetCanonical(Hotkeys::ControlTargetConfig const& target)
    {
        switch (target.mode)
        {
        case Hotkeys::ControlTargetMode::CursorScreen: return "cursor";
        case Hotkeys::ControlTargetMode::SelectedMonitor: return "selected";
        case Hotkeys::ControlTargetMode::AllOnline: return "all";
        case Hotkeys::ControlTargetMode::FixedMonitor:
            return target.fixedMonitorId.empty() ? "selected" : ("monitor:" + target.fixedMonitorId);
        }
        return "cursor";
    }

    bool ParseControlTargetCanonical(std::string_view raw, Hotkeys::ControlTargetConfig& out)
    {
        if (raw == "cursor")
        {
            out.mode = Hotkeys::ControlTargetMode::CursorScreen;
            out.fixedMonitorId.clear();
            return true;
        }
        if (raw == "selected")
        {
            out.mode = Hotkeys::ControlTargetMode::SelectedMonitor;
            out.fixedMonitorId.clear();
            return true;
        }
        if (raw == "all")
        {
            out.mode = Hotkeys::ControlTargetMode::AllOnline;
            out.fixedMonitorId.clear();
            return true;
        }
        if (raw.rfind("monitor:", 0) == 0 && raw.size() > 8u)
        {
            out.mode = Hotkeys::ControlTargetMode::FixedMonitor;
            out.fixedMonitorId = std::string(raw.substr(8u));
            return true;
        }
        return false;
    }

    std::string_view StripCanonicalEntityPrefix(std::string_view raw, std::string_view prefix) noexcept
    {
        if (raw.size() > prefix.size() && raw.compare(0, prefix.size(), prefix) == 0)
        {
            return raw.substr(prefix.size());
        }
        return raw;
    }

    void CopyAsciiSafe(char* dst, size_t cap, std::string_view src) noexcept
    {
        if (!dst || cap == 0) return;
        size_t const n = (std::min)(cap - 1u, src.size());
        if (n > 0) std::memcpy(dst, src.data(), n);
        dst[n] = '\0';
    }

    bool IsOsReservedBrightnessHotkey(uint32_t win32Mods, uint32_t vk) noexcept
    {
        if (win32Mods == Hotkeys::kModControl)
        {
            return vk == 'C' || vk == 'V' || vk == 'X' || vk == 'A' || vk == 'Z';
        }
        if (win32Mods == Hotkeys::kModAlt)
        {
            return vk == VK_F4;
        }
        return false;
    }

    std::string MapAudioOutputKind(int kind)
    {
        switch (static_cast<AudioMixer::AudioEndpointKind>(kind))
        {
        case AudioMixer::AudioEndpointKind::Headphones: return "headphones";
        case AudioMixer::AudioEndpointKind::DisplaySpeaker: return "displaySpeaker";
        case AudioMixer::AudioEndpointKind::BuiltInSpeaker: return "builtInSpeaker";
        default: return "speaker";
        }
    }

    std::vector<ScreenIpBinding::BindableProfile> ToBindableProfiles(std::vector<Config::MonitorProfile> const& src)
    {
        std::vector<ScreenIpBinding::BindableProfile> out;
        out.reserve(src.size());
        for (auto const& p : src)
        {
            ScreenIpBinding::BindableProfile b{};
            b.id = p.id;
            b.name = p.name;
            b.linkedDisplayKey = p.linkedDisplayKey;
            b.adbEnabled = p.adbEnabled;
            b.adbAddress = Util::WideToUtf8(p.adbAddress);
            b.bleEnabled = p.bleEnabled;
            b.bleDeviceId = p.bleDeviceId;
            b.bleToken = p.bleToken;
            b.bleAddress = p.bleAddress;
            out.push_back(std::move(b));
        }
        return out;
    }

    std::vector<Config::MonitorProfile> FromBindableProfiles(
        std::vector<ScreenIpBinding::BindableProfile> const& src,
        std::vector<Config::MonitorProfile> const& previous)
    {
        std::unordered_map<std::string, Config::MonitorProfile const*> prevById;
        for (auto const& p : previous) prevById.emplace(p.id, &p);

        std::vector<Config::MonitorProfile> out;
        out.reserve(src.size());
        for (auto const& b : src)
        {
            Config::MonitorProfile p{};
            if (auto it = prevById.find(b.id); it != prevById.end())
            {
                p = *it->second;
            }
            p.id = b.id;
            p.name = b.name;
            p.linkedDisplayKey = b.linkedDisplayKey;
            p.adbEnabled = b.adbEnabled;
            p.adbAddress = Util::Utf8ToWide(b.adbAddress);
            p.bleEnabled = b.bleEnabled;
            p.bleDeviceId = b.bleDeviceId;
            p.bleToken = b.bleToken;
            p.bleAddress = b.bleAddress;
            out.push_back(std::move(p));
        }
        return out;
    }

    bool ProbeBluetoothRadioReady() noexcept
    {
        try
        {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        }
        catch (...) {}
        try
        {
            auto radios = winrt::Windows::Devices::Radios::Radio::GetRadiosAsync().get();
            for (auto const& r : radios)
            {
                if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth)
                {
                    return r.State() == winrt::Windows::Devices::Radios::RadioState::On;
                }
            }
        }
        catch (...) {}
        return false;
    }

    // 零轮询智能音频路由音量键低级钩子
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
                    if (eval.deferToSoftKvm)
                    {
                        if (!isDown)
                        {
                            auto cleanup = self->m_policy.Decide(*key, false, modified, false);
                            if (cleanup.consume) return 1;
                        }
                        return CallNextHookEx(nullptr, code, message, data);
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
                        catch (...) {}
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

    void EmergencyRestoreDisplaysOnCrash() noexcept
    {
        SoftKvm::Engine::EmergencyUnlockCursorAtomic();
        SystemDisplay::GammaBlanker::EmergencyRestoreAllAtomic();
        if (SystemDisplay::CcdSoftDisconnectManager::HasDisconnectedDisplaysAtomic())
        {
            ::SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT);
        }
    }

    struct CallbackQueue
    {
        std::mutex lock;
        HWND window{};
        std::vector<std::function<void()>> pending;

        bool Post(std::function<void()> callback)
        {
            std::lock_guard guard(lock);
            if (!window) return false;
            if (pending.empty() && !PostMessageW(window, RunCallbacks, 0, 0)) return false;
            pending.push_back(std::move(callback));
            return true;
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

    class TrayHost : public std::enable_shared_from_this<TrayHost>
    {
    public:
        explicit TrayHost(MiDisplay::EngineLaunchOptions options = {})
            : options_(std::move(options))
            , daemonMode_(options_.daemonMode)
            , startedAtMs_(GetTickCount64())
        {
        }

        HWND HostWindow() const noexcept
        {
            return daemonMode_ ? headlessWindow_ : tray.Window();
        }

        int Run()
        {
            auto weakSelf = weak_from_this();
            std::wstring const hostTitle = MiDisplay::LaunchOptions::BuildHostWindowTitleW(options_);

            // Initialize 3-tier config.toml / state.json BEFORE deciding tray vs headless mode so
            // `--login` honors `daemon.startup_mode` ("headless" vs "engine_and_tray") per Spec §5.3.
            InitializeControlHostAndMigrate();
            if (!Config::IsIsolatedConfigDir())
            {
                (void)Startup::MigrateLegacyRunEntryIfNeeded();
            }

            if (daemonMode_)
            {
                // Headless --daemon mode: create minimal hidden Win32 message window only.
                // Zero TrayIcon, zero Shell_NotifyIconW, zero GDI+, zero MiDisplayUI.exe, zero d3d11.dll.
                if (!InstallHeadlessWindow(hostTitle)) return 1;
            }
            else
            {
                // Lightweight native Win32 tray icon (zero d3d11.dll); clicks launch/wake MiDisplayUI.exe --ipc on demand.
                if (!tray.Install([weakSelf] {
                    if (auto self = weakSelf.lock()) self->RequestUiDirective("ui.toggle", R"({"surface":"panel"})", true);
                }, [weakSelf](int command) {
                    auto self = weakSelf.lock();
                    if (!self) return;
                    switch (command)
                    {
                    case 1: self->RequestUiDirective("ui.open", R"({"surface":"panel"})", true); break;
                    case 2: if (self->state) self->state->Refresh(); break;
                    case 3: self->RequestUiDirective("ui.open", R"({"surface":"center"})", true); break;
                    case 4: PostQuitMessage(0); break;
                    case 5: if (self->state) self->state->ToggleKvmCrossing(); break;
                    case 6: if (self->state) self->state->ToggleKvmCursorLock(); break;
                    case 7: if (self->state) self->state->FinishScreenCalibration(); break;
                    }
                })) return 1;
                if (options_.HasIsolatedConfigDir() && tray.Window())
                {
                    SetWindowTextW(tray.Window(), hostTitle.c_str());
                }
            }

            HWND const hostHwnd = HostWindow();
            if (!hostHwnd) return 1;
            if (!SetWindowSubclass(hostHwnd, WindowProc, 1, reinterpret_cast<DWORD_PTR>(this))) return 1;
            wtsRegistered_ = WTSRegisterSessionNotification(hostHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;

            callbacks->window = hostHwnd;

            state = std::make_shared<AppState>([queue = callbacks](auto callback) { (void)queue->Post(std::move(callback)); });
            state->AddChangeHandler([weakSelf] {
                if (auto self = weakSelf.lock()) self->Changed();
            });
            state->OnHudFeedback = [weakSelf] {
                if (auto self = weakSelf.lock()) self->HandleHudFeedback();
            };
            state->OnDisplayIdentify = [weakSelf](std::vector<DisplayIdentify::Target> const& targets) {
                if (auto self = weakSelf.lock()) return self->ShowDisplayLabels(targets);
                return false;
            };
            state->OnUserNotice = [weakSelf](uint32_t kind, std::wstring const& titleW, std::wstring const& detailW, uint32_t page) {
                if (auto self = weakSelf.lock()) self->HandleUserNotice(kind, titleW, detailW, page);
            };
            state->OnScheduleOffHostTimer = [weakSelf](std::optional<uint32_t> delayMs) {
                auto self = weakSelf.lock();
                HWND const wnd = self ? self->HostWindow() : nullptr;
                if (!self || !wnd) return;
                if (delayMs.has_value())
                {
                    UINT elapse = std::max<UINT>(15u, static_cast<UINT>(std::min<uint32_t>(*delayMs, 60000u)));
                    SetTimer(wnd, OffHostDisconnectTimer, elapse, nullptr);
                }
                else
                {
                    KillTimer(wnd, OffHostDisconnectTimer);
                }
            };
            state->OnMouseSpeedChanged = [weakSelf] {
                if (auto self = weakSelf.lock()) self->QueuePublish();
            };
            state->OnMouseSpeedTimerNeeded = [weakSelf](bool active) {
                auto self = weakSelf.lock();
                HWND const wnd = self ? self->HostWindow() : nullptr;
                if (!self || !wnd) return false;
                if (active) return SetTimer(wnd, MouseSpeedTimer, 40, nullptr) != 0;
                KillTimer(wnd, MouseSpeedTimer);
                return true;
            };
            state->OnTransferTimerNeeded = [weakSelf](bool active) {
                auto self = weakSelf.lock();
                HWND const wnd = self ? self->HostWindow() : nullptr;
                if (!self || !wnd) return;
                if (active)
                {
                    if (!self->transferTimerActive)
                    {
                        SetTimer(wnd, TransferTickTimer, 150, nullptr);
                        self->transferTimerActive = true;
                    }
                }
                else if (self->transferTimerActive)
                {
                    KillTimer(wnd, TransferTickTimer);
                    self->transferTimerActive = false;
                }
            };
            state->SetClipboardHistoryChangedCallback([weakSelf] {
                if (auto self = weakSelf.lock()) self->QueuePublish();
            });

            if (options_.noLanBind)
            {
                Log::Line(L"LAN bind disabled (--no-lan-bind): skipping PeerLink and AudioMixer UDP/TCP listeners");
            }
            else
            {
                state->StartPeerLink();
                state->StartAudioMixer();
            }
            state->StartClipboardAndFileSync(hostHwnd);
            state->StartSoftKvm();
            Config::DebugLoggingEnabled();

            if (!Config::IsIsolatedConfigDir() && !Config::HasCaptureVolumeKeysPreference())
            {
                Config::SetCaptureVolumeKeys(true);
            }
            if (!daemonMode_ && Config::EffectiveCaptureVolumeKeys() && !SetCapture(true))
                Log::Line(L"Volume key listener could not start");
            else if (daemonMode_ && Config::EffectiveCaptureVolumeKeys())
                (void)SetCapture(true);
            state->SetCaptureVolumeKeys(capture);

            if (!brightnessKeysConfiguredInToml_)
            {
                auto const& hk = state->HotkeyConfig();
                brightnessKeysEnabled_ =
                    hk.Binding(Hotkeys::HotkeyAction::BrightnessUp).has_value()
                    || hk.Binding(Hotkeys::HotkeyAction::BrightnessDown).has_value();
            }
            StartHotkeys();
            RefreshBluetoothRadioAsync();
            RefreshCachedPhysicalDisplays();
            InitializeControlRpcDispatcher();
            StartControlHostIpc();
            Changed();

            // §6.3 post-update restoration: consume `pre_update_ui_connected` from state.json once.
            bool restoreUiAfterUpdate = false;
            if (controlHost_)
            {
                if (auto stateJson = controlHost_->StateGetJson())
                {
                    if (auto parsed = PeerProtocol::Json::Parse(*stateJson); parsed && parsed->IsObject())
                    {
                        if (auto const* preUi = parsed->Get("pre_update_ui_connected"); preUi && preUi->IsBool())
                        {
                            restoreUiAfterUpdate = preUi->AsBool();
                            (void)controlHost_->StateMergeJson(R"({"pre_update_ui_connected":null})");
                        }
                    }
                }
            }

            SetTimer(hostHwnd, PollTimer, 10000, nullptr);
            if (!daemonMode_ && !restoreUiAfterUpdate && !state->Configured()) SetTimer(hostHwnd, FirstRunTimer, 800, nullptr);
            state->Refresh();
            Log::Line(daemonMode_ ? L"headless daemon installed" : L"tray installed");

            if (restoreUiAfterUpdate)
            {
                // Pre-update session had MiDisplayUI.exe connected -> restore it cleanly after upgrade.
                RequestUiDirective("ui.open", R"({"surface":"center"})", true);
            }

            if (!daemonMode_)
            {
                // Phase 2/3: ZERO forced hidden pre-start of MiDisplayUI.exe!
                // MiDisplayUI.exe --ipc launches strictly on demand (tray click, preview env var, pre-update restore, or ui.* --launch-ui).
                if (PreviewEnabled(L"MIDISPLAY_NO_AUTO_HIDE") || PreviewEnabled(L"MONITORSWITCH_NO_AUTO_HIDE"))
                    RequestUiDirective("ui.open", R"({"surface":"panel"})", true);
                if (PreviewEnabled(L"MIDISPLAY_PREVIEW_SETTINGS") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_SETTINGS"))
                    RequestUiDirective("ui.open", R"({"surface":"center"})", true);
                if (PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD") || PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD", L'2')
                    || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD", L'2'))
                    RequestUiDirective("ui.preview_hud", "{}", true);
            }

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Log::Line(daemonMode_ ? L"headless daemon exiting" : L"tray exiting");

            shuttingDown_.store(true, std::memory_order_release);
            // Politely ask any connected MiDisplayUI.exe --ipc client to exit before stopping IPC.
            if (controlHost_ && IsUiConnected())
            {
                (void)controlHost_->SendUiDirective("ui.quit", "{}");
            }
            // Close callback queue BEFORE stopping/destroying controlHost_ so any in-flight
            // OnControlRpcDispatchStatic worker waiting on PendingRpcCall is immediately unblocked.
            callbacks->Close();
            if (controlHost_)
            {
                (void)controlHost_->StopIpc();
                (void)controlHost_->ConfigFlush();
            }
            Config::AttachControlHost(nullptr);
            controlHost_.reset();
            controlRpc_.reset();
            controlRpcHost_.reset();

            if (updateCancelFlag_) updateCancelFlag_->store(true);
            StopBleDiscovery();
            if (HWND const wnd = HostWindow())
            {
                KillTimer(wnd, AudioCalibrateTimer);
                KillTimer(wnd, AudioMicLevelTimer);
                audioMicLevelTimerActive_ = false;
                KillTimer(wnd, HudAutoHideTimer);
                KillTimer(wnd, NoticeAutoHideTimer);
                KillTimer(wnd, UiDirectiveRetryTimer);
                KillTimer(wnd, UiExitTimer);
            }
            if (transferCapsule_)
            {
                transferCapsule_->HideImmediately();
                transferCapsule_.reset();
            }
            if (nativeHud_)
            {
                nativeHud_->HideImmediately();
                nativeHud_.reset();
            }
            identifyHud_.reset();

            if (HWND const wnd = HostWindow())
            {
                if (wtsRegistered_)
                {
                    WTSUnRegisterSessionNotification(wnd);
                    wtsRegistered_ = false;
                }
                RemoveWindowSubclass(wnd, WindowProc, 1);
            }
            if (daemonMode_)
            {
                DestroyHeadlessWindow();
            }
            else
            {
                tray.Remove();
            }
            if (child)
            {
                if (WaitForSingleObject(child.get(), 300) == WAIT_TIMEOUT)
                {
                    TerminateProcess(child.get(), 0);
                    WaitForSingleObject(child.get(), 200);
                }
                child.close();
            }

            // 1. 优先恢复全部软断开显示器、Gamma/Alpha 遮罩与光标解锁（0~10ms 内完成）
            if (state && restoreDisplaysOnShutdown_)
            {
                state->PrepareForShutdown();
            }

            // 2. 随后启动 1500ms 兜底看门狗，并在强制终止前再次执行原子应急恢复
            std::thread([] {
                Sleep(1500);
                EmergencyRestoreDisplaysOnCrash();
                TerminateProcess(GetCurrentProcess(), 0);
            }).detach();

            // 3. 最后释放全局热键、音量钩子与 AppState
            hotkeys.Stop();
            keys.Stop();
            state.reset();
            return 0;
        }

    private:
        bool InstallHeadlessWindow(std::wstring const& title)
        {
            static bool headlessClassRegistered = false;
            if (!headlessClassRegistered)
            {
                WNDCLASSEXW wc{};
                wc.cbSize = sizeof(wc);
                wc.lpfnWndProc = &HeadlessHostWindowProc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = kTrayWindowClass;
                if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
                {
                    return false;
                }
                headlessClassRegistered = true;
            }
            headlessWindow_ = CreateWindowExW(
                WS_EX_TOOLWINDOW,
                kTrayWindowClass,
                title.c_str(),
                0, 0, 0, 0, 0,
                nullptr,
                nullptr,
                GetModuleHandleW(nullptr),
                nullptr);
            return headlessWindow_ != nullptr;
        }

        void DestroyHeadlessWindow()
        {
            if (headlessWindow_ != nullptr)
            {
                DestroyWindow(headlessWindow_);
                headlessWindow_ = nullptr;
            }
        }

        // Phase 1 Windows host adapter for ControlRpcDispatcher (wired to md_control_* in Step B).
        class WindowsControlEngineHost final : public MiDisplay::ControlRpc::IControlEngineHost
        {
        public:
            explicit WindowsControlEngineHost(TrayHost& host) : m_host(host) {}

            MiDisplay::ControlRpc::DaemonStatusInfo GetDaemonStatus() const override
            {
                MiDisplay::ControlRpc::DaemonStatusInfo info{};
                info.pid = static_cast<uint32_t>(GetCurrentProcessId());
                info.version = MIDISPLAY_VERSION_STR;
                info.commit = MiDisplay::AppLogger::BuildGitCommit();
                info.hostId = m_host.state ? m_host.state->LocalPeerHostId() : Config::HostId();
                info.uptimeSeconds = static_cast<double>(GetTickCount64() - m_host.startedAtMs_) / 1000.0;
                info.daemonMode = m_host.daemonMode_;
                info.noLanBind = m_host.options_.noLanBind;
                info.uiConnected = m_host.IsUiConnected();
                info.configPath = Util::WideToUtf8(Config::ConfigTomlPath());
                info.statePath = Util::WideToUtf8(Config::StateJsonPath());
                if (m_host.controlHost_)
                {
                    if (auto paths = m_host.controlHost_->GetPaths())
                    {
                        if (!paths->configFile.empty()) info.configPath = paths->configFile;
                        if (!paths->stateFile.empty()) info.statePath = paths->stateFile;
                        info.ipcPath = paths->controlEndpoint;
                        info.agentIpcPath = paths->agentEndpoint;
                    }
                }
                info.memoryRssBytes = QueryProcessPrivateWorkingSetBytes();
                if (m_host.state)
                {
                    auto const diag = m_host.state->GetEngineDiagnostics();
                    info.coreAbiVersion = diag.coreAbiVersion;
                    info.audioRustV3 = diag.audioRustV3;
                    info.kvmRustV3 = diag.kvmRustV3;
                    info.transferRustV3 = diag.transferRustV3;
                }
                return info;
            }

            MiDisplay::ControlRpc::PermissionsInfo GetPermissions(bool refresh) override
            {
                if (refresh && m_host.state)
                {
                    m_host.RefreshBluetoothRadioAsync();
                    m_host.state->RefreshSystemPermissionsAsync();
                }
                MiDisplay::ControlRpc::PermissionsInfo p{};
                p.bluetoothReady = m_host.bluetoothRadioReady_;
                p.launchAtLogin = Startup::IsEnabled().value_or(false);
                if (m_host.state)
                {
                    auto const snap = m_host.state->Snapshot();
                    p.firewallAllowed = snap.kvmFirewallAllowed;
                    if (snap.kvmInputServiceUpdateState >= 2) p.inputServiceState = "update_available";
                    else if (snap.kvmInputServiceInstalled) p.inputServiceState = "installed";
                    else p.inputServiceState = "not_installed";
                }
                return p;
            }

            MiDisplay::ControlRpc::ActionOutcome OpenPermissionSettings(std::string_view kind) override
            {
                using namespace MiDisplay::ControlRpc;
                if (m_host.daemonMode_ && !m_host.IsUiConnected())
                {
                    return ActionOutcome::Fail(RpcError::Make(
                        kErrGuiNotConnected, "GUI_NOT_CONNECTED",
                        "Cannot open interactive OS settings dialog in headless --daemon mode"));
                }
                if (kind == "bluetooth")
                {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
                    return ActionOutcome::Ok();
                }
                if (kind == "login_approval")
                {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:startupapps", nullptr, nullptr, SW_SHOWNORMAL);
                    return ActionOutcome::Ok();
                }
                if (kind == "network" && m_host.state)
                {
                    m_host.state->AllowFirewallRules();
                    return ActionOutcome::Ok();
                }
                if (kind == "input_service" && m_host.state)
                {
                    if (m_host.state->Snapshot().kvmInputServiceUpdateState >= 2) m_host.state->UpdateInputService();
                    else m_host.state->SetInputServiceEnabled(true);
                    return ActionOutcome::Ok();
                }
                return ActionOutcome::Fail(RpcError::Make(
                    kErrSessionOrPlatform, "UNSUPPORTED_PLATFORM",
                    "Unsupported permission kind on Windows: " + std::string(kind)));
            }

            MiDisplay::ControlRpc::ActionOutcome RequestShutdown(bool /*graceful*/, bool restoreDisplays) override
            {
                m_host.restoreDisplaysOnShutdown_ = restoreDisplays;
                if (HWND const wnd = m_host.HostWindow())
                {
                    PostMessageW(wnd, WM_CLOSE, 0, 0);
                }
                else
                {
                    PostQuitMessage(0);
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RequestRestart(bool /*graceful*/, bool restoreDisplays) override
            {
                m_host.restoreDisplaysOnShutdown_ = restoreDisplays;
                if (HWND const wnd = m_host.HostWindow())
                {
                    PostMessageW(wnd, WM_CLOSE, 0, 0);
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            PeerProtocol::Json::Value GetConfigRedacted(std::optional<std::string_view> key) const override
            {
                if (m_host.controlHost_)
                {
                    if (auto raw = m_host.controlHost_->ConfigGetJson(key))
                    {
                        if (auto parsed = PeerProtocol::Json::Parse(*raw))
                        {
                            return *parsed;
                        }
                    }
                }
                using PeerProtocol::Json::Object;
                using PeerProtocol::Json::Value;

                Object daemonSec;
                daemonSec["launch_at_login"] = Value(Startup::IsEnabled().value_or(false));
                daemonSec["startup_mode"] = Value(m_host.daemonMode_ ? "headless" : "engine_and_tray");
                daemonSec["debug_logging"] = Value(MiDisplay::AppLogger::Shared().IsDebugEnabled());

                Object uiSec;
                uiSec["theme"] = Value(m_host.uiTheme_);
                uiSec["appearance"] = Value(m_host.uiAppearance_);
                uiSec["emboss_depth"] = Value(static_cast<int64_t>(m_host.uiEmbossDepth_));
                uiSec["show_hud"] = Value(m_host.hudEnabled_);
                uiSec["show_monitor_volume_osd"] = Value(Config::ShowMonitorVolumeOsd().value_or(false));
                uiSec["notify_files"] = Value(m_host.filesNoticeEnabled_);
                uiSec["notify_devices"] = Value(m_host.devicesNoticeEnabled_);
                Object panelSec;
                panelSec["show_display_card"] = Value(m_host.showDisplayCard_);
                panelSec["show_picture_controls"] = Value(m_host.showPictureControls_);
                panelSec["show_display_power"] = Value(m_host.showDisplayPower_);
                panelSec["show_topology_rebuild"] = Value(m_host.showTopologyRebuild_);
                panelSec["show_audio_mixer"] = Value(m_host.showAudioMixer_);
                uiSec["panel"] = Value(std::move(panelSec));

                Object dispSec;
                dispSec["selected_id"] = Value(Config::SelectedMonitorId().value_or(""));
                dispSec["sync_input_switch"] = Value(Config::SyncInputSwitch());
                dispSec["off_host_auto_disconnect"] = Value(Config::OffHostAutoDisconnectEnabled());

                Object layoutSec;
                layoutSec["local_seam_warp"] = Value(Config::LocalSeamWarpEnabled());

                Object clipSec;
                clipSec["enabled"] = Value(Config::ClipboardSyncEnabled());
                clipSec["default_paste_directory"] = Value(Util::WideToUtf8(Config::DefaultPasteDirectory()));

                Object audioSec;
                audioSec["capture_volume_keys"] = Value(Config::EffectiveCaptureVolumeKeys());
                audioSec["volume_routing_mode"] = Value(
                    Config::GetAudioVolumeRoutingMode() == AudioVolumeRoutingMode::AlwaysControlCursorMonitor
                        ? "always_cursor_monitor" : "follow_active_output");
                audioSec["auto_speaker_aec"] = Value(Config::AutoSpeakerAecEnabled());
                audioSec["router_view_mode"] = Value(
                    Config::LegacyExportDetail::RouterViewModeToName(static_cast<uint32_t>(Config::GetAudioRouterViewMode())));
                audioSec["router_expanded"] = Value(Config::GetAudioRouterExpanded());
                audioSec["mic_expanded"] = Value(Config::GetAudioMicExpanded());
                audioSec["expanded_column"] = Value(
                    Config::LegacyExportDetail::ExpandedColumnToName(Config::GetAudioExpandedColumn()));
                audioSec["focused_output_id"] = Value(Config::GetAudioFocusedOutputId());

                Object hkSec;
                hkSec["capture_brightness_keys"] = Value(m_host.brightnessKeysEnabled_);

                Object ovSec;
                ovSec["audio_opus_fallback"] = Value(true);
                ovSec["kvm_v3"] = Value(m_host.state ? m_host.state->KvmEngineV3Enabled() : true);
                ovSec["transfer_v3"] = Value(true);

                Object root;
                root["schema_version"] = Value(1);
                root["daemon"] = Value(std::move(daemonSec));
                root["ui"] = Value(std::move(uiSec));
                root["displays"] = Value(std::move(dispSec));
                root["layout"] = Value(std::move(layoutSec));
                root["clipboard"] = Value(std::move(clipSec));
                root["audio"] = Value(std::move(audioSec));
                root["hotkeys"] = Value(std::move(hkSec));
                root["engine_overrides"] = Value(std::move(ovSec));

                Value full(std::move(root));
                if (!key.has_value() || key->empty()) return full;

                Value const* cur = &full;
                size_t pos = 0;
                while (pos < key->size() && cur != nullptr)
                {
                    size_t const dot = key->find('.', pos);
                    std::string part(dot == std::string_view::npos ? key->substr(pos) : key->substr(pos, dot - pos));
                    cur = cur->Get(part);
                    if (dot == std::string_view::npos) break;
                    pos = dot + 1u;
                }
                return cur ? *cur : Value(nullptr);
            }

            MiDisplay::ControlRpc::ActionOutcome SetConfigEntries(
                std::map<std::string, PeerProtocol::Json::Value> const& entries,
                bool dryRun) override
            {
                if (m_host.controlHost_)
                {
                    PeerProtocol::Json::Object obj;
                    for (auto const& [k, v] : entries) obj[k] = v;
                    std::string const jsonBody = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(obj)));
                    MdStatus st = MD_OK;
                    if (!m_host.controlHost_->ConfigSetJson(jsonBody, dryRun, &st))
                    {
                        return MiDisplay::ControlRpc::ActionOutcome::Fail(
                            MiDisplay::ControlRpc::RpcError::Make(
                                MiDisplay::ControlRpc::kErrInvalidParams,
                                "INVALID_CONFIG",
                                "md_control_config_set_json rejected update"));
                    }
                    if (!dryRun) (void)m_host.controlHost_->ConfigFlush();
                }
                if (dryRun) return MiDisplay::ControlRpc::ActionOutcome::Ok();
                for (auto const& [k, v] : entries)
                {
                    if (k == "daemon.launch_at_login" && !Config::IsIsolatedConfigDir())
                        Startup::SetEnabled(v.AsBool());
                    else if (k == "daemon.debug_logging")
                        Config::SetDebugLoggingEnabled(v.AsBool());
                    else if (k == "ui.theme")
                        m_host.uiTheme_ = v.AsString("glass");
                    else if (k == "ui.appearance")
                        m_host.uiAppearance_ = v.AsString("system");
                    else if (k == "ui.emboss_depth")
                        m_host.uiEmbossDepth_ = static_cast<uint8_t>(std::clamp<int64_t>(v.AsInt64(50), 0, 100));
                    else if (k == "ui.show_hud")
                        m_host.hudEnabled_ = v.AsBool(true);
                    else if (k == "ui.show_monitor_volume_osd")
                        Config::SetShowMonitorVolumeOsd(v.AsBool());
                    else if (k == "ui.notify_files")
                        m_host.filesNoticeEnabled_ = v.AsBool(true);
                    else if (k == "ui.notify_devices")
                        m_host.devicesNoticeEnabled_ = v.AsBool(true);
                    else if (k == "ui.panel.show_display_card")
                    {
                        m_host.showDisplayCard_ = v.AsBool(true);
                        if (m_host.state) m_host.state->SetShowDisplayCard(m_host.showDisplayCard_);
                    }
                    else if (k == "ui.panel.show_picture_controls")
                    {
                        m_host.showPictureControls_ = v.AsBool(true);
                        if (m_host.state) m_host.state->SetShowPictureControls(m_host.showPictureControls_);
                    }
                    else if (k == "ui.panel.show_display_power")
                        m_host.showDisplayPower_ = v.AsBool(true);
                    else if (k == "ui.panel.show_topology_rebuild")
                        m_host.showTopologyRebuild_ = v.AsBool(true);
                    else if (k == "ui.panel.show_audio_mixer")
                    {
                        m_host.showAudioMixer_ = v.AsBool(true);
                        if (m_host.state) m_host.state->SetShowAudioMixerInPanel(m_host.showAudioMixer_);
                    }
                    else if (k == "displays.sync_input_switch" && m_host.state)
                        m_host.state->SetSyncInputSwitch(v.AsBool(false));
                    else if (k == "displays.off_host_auto_disconnect")
                    {
                        Config::SetOffHostAutoDisconnectEnabled(v.AsBool(true));
                        if (m_host.state) m_host.state->ReloadOffHostAutoDisconnectSetting();
                    }
                    else if (k == "layout.local_seam_warp" && m_host.state)
                        m_host.state->SetLocalSeamWarpEnabled(v.AsBool(true));
                    else if (k == "clipboard.enabled" && m_host.state)
                        m_host.state->SetClipboardSyncEnabled(v.AsBool(true));
                    else if (k == "clipboard.default_paste_directory")
                    {
                        Config::SetDefaultPasteDirectory(Util::Utf8ToWide(v.AsString()));
                        if (m_host.state) m_host.state->ReloadClipboardSyncPrefs();
                    }
                    else if (k == "audio.capture_volume_keys")
                    {
                        Config::SetCaptureVolumeKeys(v.AsBool(true));
                        m_host.SetCapture(v.AsBool(true));
                    }
                    else if (k == "audio.auto_speaker_aec" && m_host.state)
                        m_host.state->SetAutoSpeakerAec(v.AsBool(true));
                    else if (k == "hotkeys.capture_brightness_keys")
                    {
                        m_host.brightnessKeysEnabled_ = v.AsBool(true);
                        m_host.brightnessKeysConfiguredInToml_ = true;
                        m_host.ApplyActiveHotkeys();
                    }
                    else if (k == "engine_overrides.kvm_v3" && m_host.state)
                        m_host.state->SetKvmEngineV3Enabled(v.AsBool(true));
                }
                m_host.QueuePublish();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome UnsetConfigKeys(std::vector<std::string> const& keys) override
            {
                if (m_host.controlHost_)
                {
                    PeerProtocol::Json::Array arr;
                    for (auto const& k : keys) arr.push_back(PeerProtocol::Json::Value(k));
                    std::string const jsonBody = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(arr)));
                    MdStatus st = MD_OK;
                    if (!m_host.controlHost_->ConfigUnsetJson(jsonBody, &st))
                    {
                        return MiDisplay::ControlRpc::ActionOutcome::Fail(
                            MiDisplay::ControlRpc::RpcError::Make(
                                MiDisplay::ControlRpc::kErrInvalidParams,
                                "INVALID_CONFIG",
                                "md_control_config_unset_json failed"));
                    }
                    (void)m_host.controlHost_->ConfigFlush();
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ValidateConfig(std::optional<std::string_view> tomlText) const override
            {
                if (tomlText.has_value())
                {
                    MdStatus st = MD_OK;
                    if (auto raw = MiDisplay::RustControlHost::ConfigValidateToml(*tomlText, &st))
                    {
                        if (auto parsed = PeerProtocol::Json::Parse(*raw); parsed && parsed->IsObject())
                        {
                            return MiDisplay::ControlRpc::ActionOutcome::Ok(*parsed->AsObject());
                        }
                    }
                    // Fail closed if explicit TOML input could not be validated or parsed
                    PeerProtocol::Json::Object failRes;
                    failRes["valid"] = PeerProtocol::Json::Value(false);
                    PeerProtocol::Json::Array errs;
                    errs.push_back(PeerProtocol::Json::Value("TOML validation failed"));
                    failRes["errors"] = PeerProtocol::Json::Value(std::move(errs));
                    return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(failRes));
                }
                PeerProtocol::Json::Object res;
                res["valid"] = PeerProtocol::Json::Value(true);
                res["errors"] = PeerProtocol::Json::Value(PeerProtocol::Json::Array{});
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome ReloadConfig() override
            {
                if (m_host.controlHost_)
                {
                    MdStatus st = MD_OK;
                    if (!m_host.controlHost_->ConfigReload(&st))
                    {
                        return MiDisplay::ControlRpc::ActionOutcome::Fail(
                            MiDisplay::ControlRpc::RpcError::Make(
                                MiDisplay::ControlRpc::kErrInvalidParams,
                                "INVALID_CONFIG",
                                "config.toml reload failed validation"));
                    }
                }
                if (m_host.state) m_host.state->DeviceChanged();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ExportConfig(std::string_view format) const override
            {
                PeerProtocol::Json::Object res;
                res["format"] = PeerProtocol::Json::Value(std::string(format));
                res["content"] = PeerProtocol::Json::Value(
                    PeerProtocol::Json::Stringify(GetConfigRedacted(std::nullopt)));
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome ImportConfig(
                std::string_view, std::string_view, bool, bool) override
            {
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ConfigMigrationInfo MigrateLegacyConfig(bool checkOnly, bool force) override
            {
                Config::Win32ReadOnlyLegacyRegistrySource source;
                auto const snap = Config::ReadLegacyRegistrySnapshot(source);
                MiDisplay::ControlRpc::ConfigMigrationInfo info{};
                info.hasLegacyData = snap.hasLegacyData;
                info.exportedKeyCount = snap.presentKeyCount;
                info.legacyPreserved = true;
                info.alreadyMigrated = Util::FileExists(Config::ConfigTomlPath());

                std::string reportJson;
                if (m_host.controlHost_
                    && Config::MigrateLegacyRegistryViaControlHost(checkOnly, force, &reportJson))
                {
                    if (auto parsed = PeerProtocol::Json::Parse(reportJson); parsed && parsed->IsObject())
                    {
                        if (auto const* v = parsed->Get("already_migrated"); v && v->IsBool())
                            info.alreadyMigrated = v->AsBool();
                        if (auto const* v = parsed->Get("migrated"); v && v->IsBool())
                            info.performedNow = v->AsBool();
                        if (auto const* v = parsed->Get("keys_mapped"); v && v->IsInt())
                            info.exportedKeyCount = static_cast<size_t>(v->AsInt64(0));
                    }
                    if (!checkOnly && info.performedNow)
                    {
                        m_host.SyncUiStateFromControlHost();
                    }
                }
                return info;
            }

            MiDisplay::ControlRpc::PreferencesInfo GetPreferencesInfo() const override
            {
                MiDisplay::ControlRpc::PreferencesInfo pref{};
                pref.launchAtLogin = Startup::IsEnabled().value_or(false);
                pref.startupMode = m_host.daemonMode_ ? "headless" : "engine_and_tray";
                pref.showDockIcon = false;
                pref.theme = m_host.uiTheme_;
                pref.appearance = m_host.uiAppearance_;
                pref.embossDepth = m_host.uiEmbossDepth_;
                pref.showHud = m_host.hudEnabled_;
                pref.showMonitorVolumeOsd = Config::ShowMonitorVolumeOsd().value_or(false);
                pref.notifyFiles = m_host.filesNoticeEnabled_;
                pref.notifyDevices = m_host.devicesNoticeEnabled_;
                pref.debugLogging = MiDisplay::AppLogger::Shared().IsDebugEnabled();
                pref.captureBrightnessKeys = m_host.brightnessKeysEnabled_;
                auto const hk = m_host.state ? m_host.state->HotkeyConfig() : Config::LoadHotkeys();
                if (auto up = hk.Binding(Hotkeys::HotkeyAction::BrightnessUp))
                {
                    pref.brightnessUpKey = MiDisplay::ControlRpc::FormatCanonicalHotkeyCombo(up->modifiers, up->vk);
                }
                if (auto dn = hk.Binding(Hotkeys::HotkeyAction::BrightnessDown))
                {
                    pref.brightnessDownKey = MiDisplay::ControlRpc::FormatCanonicalHotkeyCombo(dn->modifiers, dn->vk);
                }
                pref.selectedBrightnessTargetId = FormatControlTargetCanonical(hk.brightnessTarget);
                pref.brightnessTargets.push_back({ "cursor", "跟随鼠标所在屏幕" });
                pref.brightnessTargets.push_back({ "selected", "当前选中屏幕" });
                pref.brightnessTargets.push_back({ "all", "全部在线屏幕" });
                pref.panelShowDisplayCard = m_host.showDisplayCard_;
                pref.panelShowPictureControls = m_host.showPictureControls_;
                pref.panelShowDisplayPower = m_host.showDisplayPower_;
                pref.panelShowTopologyRebuild = m_host.showTopologyRebuild_;
                pref.panelShowAudioMixer = m_host.showAudioMixer_;
                pref.syncInputSwitch = Config::SyncInputSwitch();
                pref.hudLevel = m_host.hudLevel_;
                pref.banner = m_host.banner_;
                return pref;
            }

            std::vector<MiDisplay::ControlRpc::DisplayDescriptor> ListDisplays() const override
            {
                std::vector<MiDisplay::ControlRpc::DisplayDescriptor> out;
                if (!m_host.state) return out;
                auto const snap = m_host.state->Snapshot();
                auto const details = m_host.state->GetAllMonitorDetails();
                auto const aliases = Config::LoadDisplayAliases();
                auto const profiles = Config::LoadMonitors();

                POINT cursorPt{};
                bool const hasCursor = !m_host.sessionLocked_ && (GetCursorPos(&cursorPt) != FALSE);

                auto const manualInches = Config::LoadManualDiagonalInchesMap();
                auto const extPrefs = Config::LoadExternalDisplayPrefs();
                auto const portHostOverrides = Config::LoadPortHostOverrides();

                std::unordered_map<std::string, Config::MonitorProfile const*> profById;
                for (auto const& p : profiles) profById.emplace(p.id, &p);

                std::unordered_map<std::wstring, DdcProtocol::ExternalDisplayPref const*> extPrefByKey;
                for (auto const& ep : extPrefs)
                {
                    if (!ep.displayKey.empty()) extPrefByKey.emplace(Util::Utf8ToWide(ep.displayKey), &ep);
                }

                std::unordered_map<int, AppState::MonitorDetailItem const*> detailBySlot;
                for (auto const& d : details)
                {
                    if (d.slotIndex >= 0) detailBySlot.emplace(d.slotIndex, &d);
                }

                auto resolveChannelName = [&](TrayProtocol::MonitorTabItem const& m, bool isSelected) -> std::string {
                    if (isSelected && snap.activeChannel != TrayProtocol::TransportChannel::None)
                    {
                        switch (snap.activeChannel)
                        {
                        case TrayProtocol::TransportChannel::Bluetooth: return "bluetooth";
                        case TrayProtocol::TransportChannel::Adb: return "adb";
                        case TrayProtocol::TransportChannel::Ddc: return "ddc";
                        case TrayProtocol::TransportChannel::SoftwareGamma: return "gamma";
                        case TrayProtocol::TransportChannel::BuiltinWmi: return "builtin_wmi";
                        case TrayProtocol::TransportChannel::AlphaOverlay: return "alpha";
                        default: break;
                        }
                    }
                    if (m.bleOnline) return "bluetooth";
                    if (m.adbOnline) return "adb";
                    switch (m.controlTier)
                    {
                    case TrayProtocol::DisplayControlTier::Tier0BuiltinWmi: return "builtin_wmi";
                    case TrayProtocol::DisplayControlTier::Tier2Ddc: return "ddc";
                    case TrayProtocol::DisplayControlTier::Tier3SoftwareGamma: return "gamma";
                    case TrayProtocol::DisplayControlTier::Tier4AlphaOverlay: return "alpha";
                    default: return m.online ? "smart" : "none";
                    }
                };

                std::unordered_set<std::string> emittedKeys;
                std::unordered_set<std::string> emittedProfileIds;
                int const monCount = (std::min)(snap.monitorCount, TrayProtocol::MaxMonitors);
                for (int i = 0; i < monCount; ++i)
                {
                    auto const& m = snap.monitors[i];
                    MiDisplay::ControlRpc::DisplayDescriptor dd{};
                    std::wstring const stableKeyW(m.stableKey);
                    std::string const stableKey = Util::WideToUtf8(stableKeyW);
                    std::string const monId(m.id);
                    bool const isSelected = (i == snap.selectedMonitor);
                    dd.rawStableKey = stableKey;
                    if (!stableKey.empty()) emittedKeys.insert(stableKey);
                    if (!monId.empty()) emittedProfileIds.insert(monId);
                    dd.id = !stableKey.empty() ? ("disp:" + stableKey) : ("smart:" + monId);
                    if (m.backend == TrayProtocol::DisplayBackend::Smart && !monId.empty())
                    {
                        dd.smartId = "smart:" + monId;
                        dd.isSmart = true;
                        if (auto it = profById.find(monId); it != profById.end())
                        {
                            dd.hasBleToken = !it->second->bleToken.empty()
                                && it->second->bleToken != BleProtocol::kDefaultBleToken;
                            dd.adbAddress = Util::WideToUtf8(it->second->adbAddress);
                            dd.adbEnabled = it->second->adbEnabled;
                            dd.bleEnabled = it->second->bleEnabled;
                            dd.bleDeviceId = it->second->bleDeviceId;
                        }
                    }
                    dd.isDdc = (m.backend == TrayProtocol::DisplayBackend::Ddc);
                    dd.builtin = m.isBuiltin;
                    dd.name = Util::WideToUtf8(m.name);
                    if (auto it = aliases.find(stableKey); it != aliases.end()) dd.alias = it->second;
                    dd.online = m.online;
                    dd.poweredOn = !(m.isManualSoftDisconnected || m.isAutoSoftDisconnected);
                    dd.isSelected = isSelected;
                    dd.channel = resolveChannelName(m, isSelected);
                    dd.supportsVolume = m.supportsDdcVolume || dd.isSmart;
                    dd.supportsInput = m.supportsDdcInput || dd.isSmart;
                    dd.supportsContrast = m.supportsDdcContrast;
                    dd.canSoftDisconnect = !m.isBuiltin;
                    dd.forceAlphaOverlay = m.forceAlphaOverlay;
                    if (auto epIt = extPrefByKey.find(stableKeyW); epIt != extPrefByKey.end())
                    {
                        dd.forceSoftwareGamma = epIt->second->forceSoftwareGamma;
                    }
                    if (auto inIt = manualInches.find(stableKeyW); inIt != manualInches.end())
                    {
                        dd.manualDiagonalInches = inIt->second;
                    }
                    int const rawLight = (m.liveLight >= 0) ? m.liveLight : (isSelected ? snap.backlight : 0);
                    dd.brightness = std::clamp(rawLight, 0, 100);
                    if (isSelected)
                    {
                        dd.volume = std::clamp(snap.volume, 0, 100);
                        dd.muted = snap.muted;
                    }
                    int const rawInput = (m.liveInput >= 0) ? m.liveInput : (isSelected ? snap.source : -1);
                    if (rawInput >= 0) dd.activeSource = rawInput;
                    dd.slotIndex = i;

                    if (auto dit = detailBySlot.find(i); dit != detailBySlot.end())
                    {
                        auto const& det = *dit->second;
                        dd.contrast = det.contrast;
                        dd.pictureMode = det.pictureMode;
                        dd.localDimming = det.localDimming;
                        dd.isHdr = det.isHdrActive;
                        dd.ddcBlindWrite = det.ddcBlindWrite;
                        dd.ddcProbing = det.ddcProbing;
                        dd.supportsContrast = dd.supportsContrast || det.supportsContrast;
                        dd.statusSummary = Util::WideToUtf8(det.statusSummary);
                        dd.canRepairBleViaAdb = det.canRepairBleViaAdb;
                        dd.bleRepairing = det.bleRepairing;
                        dd.canRelayPullBack = det.canRelayPullBackToLocal;
                        dd.anchoredLocalInputCode = det.anchoredLocalInputCode;

                        if (dd.isSmart)
                        {
                            constexpr uint32_t kCodes[4] = { 29u, 23u, 24u, 30u };
                            constexpr char const* kNames[4] = { "DP", "HDMI 1", "HDMI 2", "USB-C" };
                            for (int j = 0; j < 4; ++j)
                            {
                                if ((m.supportedInputsMask & (1u << j)) == 0u) continue;
                                MiDisplay::ControlRpc::PortDescriptor pd{};
                                pd.opcode = 0x60u;
                                pd.code = kCodes[j];
                                pd.label = kNames[j];
                                int const os = det.portHostOs[static_cast<size_t>(j)];
                                pd.host = (os == 1) ? "mac" : (os == 2) ? "win" : "auto";
                                pd.active = (dd.activeSource.has_value() && static_cast<uint32_t>(*dd.activeSource) == kCodes[j]);
                                pd.detected = true;
                                dd.ports.push_back(std::move(pd));
                            }
                        }
                        else if (det.supportsDdcInput)
                        {
                            for (auto const& di : det.ddcInputs)
                            {
                                MiDisplay::ControlRpc::PortDescriptor pd{};
                                pd.opcode = di.vcpOpcode;
                                pd.code = di.code;
                                pd.label = Util::WideToUtf8(di.label);
                                pd.host = di.isLocalAnchored ? "win" : (di.isPeerAnchored ? "mac" : "auto");
                                pd.active = (det.activeDdcInputEncoded == ((static_cast<uint32_t>(di.vcpOpcode) << 16) | di.code));
                                pd.detected = !di.isCustom;
                                dd.ports.push_back(std::move(pd));
                            }
                        }
                    }

                    if (!stableKey.empty())
                    {
                        if (auto ovIt = portHostOverrides.find(stableKey); ovIt != portHostOverrides.end())
                        {
                            for (auto& pd : dd.ports)
                            {
                                uint32_t const encoded = dd.isSmart ? pd.code : ((pd.opcode << 16) | pd.code);
                                auto pIt = ovIt->second.find(encoded);
                                if (pIt == ovIt->second.end()) pIt = ovIt->second.find(pd.code);
                                if (pIt != ovIt->second.end())
                                {
                                    pd.host = (pIt->second == 1) ? "mac" : (pIt->second == 0) ? "win" : "auto";
                                }
                            }
                        }
                    }

                    for (auto const& sysD : m_host.cachedDisplays_)
                    {
                        if (!stableKey.empty() && Util::WideToUtf8(sysD.stableKey) == stableKey)
                        {
                            dd.builtin = sysD.isBuiltin;
                            dd.isMain = sysD.isPrimary;
                            dd.systemName = Util::WideToUtf8(sysD.friendlyName);
                            dd.widthPx = sysD.bounds.Width();
                            dd.heightPx = sysD.bounds.Height();
                            dd.rotationDegrees = sysD.rotationDegrees;
                            dd.refreshHz = sysD.refreshRateHz;
                            auto const [ommW, ommH] = sysD.EffectiveOrientedSizeMm();
                            dd.mmW = static_cast<int>(std::llround(ommW > 0.0 ? ommW : sysD.widthMm));
                            dd.mmH = static_cast<int>(std::llround(ommH > 0.0 ? ommH : sysD.heightMm));
                            dd.adbScanning = m_host.lanScanning_;
                            dd.bleSearching = m_host.bleDiscovering_;
                            if (dd.isSmart) dd.smartFeedback = m_host.toolFeedback_;
                            else if (dd.isDdc) dd.ddcFeedback = m_host.toolFeedback_;
                            if (hasCursor)
                            {
                                RECT rc{ sysD.bounds.left, sysD.bounds.top, sysD.bounds.right, sysD.bounds.bottom };
                                dd.isCursorScreen = (PtInRect(&rc, cursorPt) != FALSE);
                            }
                            if (!sysD.gdiDeviceName.empty())
                            {
                                for (auto const& mo : m_host.CachedDisplayModes(sysD.gdiDeviceName))
                                {
                                    if (dd.modes.size() >= 24u) break;
                                    MiDisplay::ControlRpc::DisplayModeDescriptor md{};
                                    md.modeId = mo.id;
                                    md.width = static_cast<int>(mo.pxW);
                                    md.height = static_cast<int>(mo.pxH);
                                    md.hz = mo.rates.empty() ? sysD.refreshRateHz : static_cast<int>(mo.rates.front());
                                    md.hidpi = mo.hidpi;
                                    md.current = mo.active;
                                    dd.modes.push_back(std::move(md));
                                }
                            }
                            break;
                        }
                    }
                    out.push_back(std::move(dd));
                }

                // Include any active OS display (e.g. builtin laptop panel) not represented in snap.monitors
                for (auto const& sysD : m_host.cachedDisplays_)
                {
                    std::string const stableKey = Util::WideToUtf8(sysD.stableKey);
                    if (stableKey.empty() || emittedKeys.contains(stableKey)) continue;
                    MiDisplay::ControlRpc::DisplayDescriptor dd{};
                    dd.id = "disp:" + stableKey;
                    dd.rawStableKey = stableKey;
                    dd.builtin = sysD.isBuiltin;
                    dd.systemName = Util::WideToUtf8(sysD.friendlyName);
                    dd.name = dd.systemName.empty() ? Util::WideToUtf8(sysD.gdiDeviceName) : dd.systemName;
                    if (auto it = aliases.find(sysD.isBuiltin ? std::string("builtin") : stableKey); it != aliases.end())
                    {
                        dd.alias = it->second;
                        dd.name = it->second;
                    }
                    dd.online = true;
                    dd.poweredOn = true;
                    dd.channel = sysD.isBuiltin ? "builtin_wmi" : "gamma";
                    if (sysD.isBuiltin && snap.hasBuiltinDisplay)
                    {
                        dd.brightness = std::clamp(snap.builtinBrightness, 0, 100);
                    }
                    dd.widthPx = sysD.bounds.Width();
                    dd.heightPx = sysD.bounds.Height();
                    dd.rotationDegrees = sysD.rotationDegrees;
                    dd.refreshHz = sysD.refreshRateHz;
                    if (auto inIt = manualInches.find(sysD.stableKey); inIt != manualInches.end())
                    {
                        dd.manualDiagonalInches = inIt->second;
                    }
                    if (hasCursor)
                    {
                        RECT rc{ sysD.bounds.left, sysD.bounds.top, sysD.bounds.right, sysD.bounds.bottom };
                        dd.isCursorScreen = (PtInRect(&rc, cursorPt) != FALSE);
                    }
                    out.push_back(std::move(dd));
                }

                // Include persisted offline smart monitor profiles not attached to any active slot
                for (auto const& prof : profiles)
                {
                    if (prof.id.empty() || emittedProfileIds.contains(prof.id)) continue;
                    MiDisplay::ControlRpc::DisplayDescriptor dd{};
                    dd.id = "smart:" + prof.id;
                    dd.smartId = "smart:" + prof.id;
                    dd.rawStableKey = Util::WideToUtf8(prof.linkedDisplayKey);
                    dd.name = Util::WideToUtf8(prof.DisplayName());
                    dd.isSmart = true;
                    dd.isOfflineProfile = true;
                    dd.online = false;
                    dd.poweredOn = false;
                    dd.channel = "none";
                    dd.statusSummary = "未连接视频线";
                    dd.adbAddress = Util::WideToUtf8(prof.adbAddress);
                    dd.adbEnabled = prof.adbEnabled;
                    dd.bleEnabled = prof.bleEnabled;
                    dd.bleDeviceId = prof.bleDeviceId;
                    dd.hasBleToken = !prof.bleToken.empty() && prof.bleToken != BleProtocol::kDefaultBleToken;
                    out.push_back(std::move(dd));
                }
                return out;
            }

            std::string SelectedDisplayId() const override
            {
                auto const list = ListDisplays();
                for (auto const& d : list)
                {
                    if (d.isSelected) return d.id;
                }
                return Config::SelectedMonitorId().value_or("");
            }

            bool IsSessionLocked() const override { return m_host.sessionLocked_; }
            bool IsPeerControlConnected() const override
            {
                return m_host.state ? m_host.state->IsPeerControlConnected() : false;
            }

            MiDisplay::ControlRpc::ActionOutcome RefreshDisplays(std::optional<std::string_view>) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.RefreshCachedPhysicalDisplays();
                m_host.state->Refresh();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SelectDisplay(MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                if (!m_host.state || target.slotIndex < 0)
                {
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(
                        MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrTargetResolution, "NOT_FOUND", "Display slot unavailable"));
                }
                m_host.state->SelectMonitor(target.slotIndex);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayBrightness(MiDisplay::ControlRpc::DisplayDescriptor const& target, int value) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (target.builtin)
                {
                    m_host.state->SetBuiltinBrightness(value);
                    return MiDisplay::ControlRpc::ActionOutcome::Ok();
                }
                if (target.slotIndex >= 0 && m_host.state->SetBrightnessForSlot(target.slotIndex, value))
                {
                    return MiDisplay::ControlRpc::ActionOutcome::Ok();
                }
                return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Brightness write failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayPower(MiDisplay::ControlRpc::DisplayDescriptor const& target, bool on) override
            {
                if (!m_host.state || target.rawStableKey.empty())
                {
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(
                        MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Display key unavailable"));
                }
                auto const res = m_host.state->SetDisplaySoftDisconnectedByKey(Util::Utf8ToWide(target.rawStableKey), !on);
                if (res == AppState::SoftDisconnectResult::Ok) return MiDisplay::ControlRpc::ActionOutcome::Ok();
                if (res == AppState::SoftDisconnectResult::Protected)
                {
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(
                        MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrConflict, "CONFLICT", "Protected last active display"));
                }
                return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Power transition failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome WakeAllDisplays() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto const snap = m_host.state->Snapshot();
                for (int i = 0; i < snap.physicalDisplayCount && i < TrayProtocol::MaxMonitors; ++i)
                {
                    if (snap.physicalDisplays[i].isSoftDisconnected && snap.physicalDisplays[i].stableKey[0] != L'\0')
                    {
                        m_host.state->SetDisplaySoftDisconnectedByKey(snap.physicalDisplays[i].stableKey, false);
                    }
                }
                if (m_host.state->CanRebuildDisplayTopology()) m_host.state->RebuildDisplayTopology();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayInput(
                MiDisplay::ControlRpc::DisplayDescriptor const& target, uint32_t opcode, uint32_t inputCode, bool syncAll) override
            {
                if (!m_host.state || target.slotIndex < 0)
                {
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(
                        MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Target does not support input switching"));
                }
                m_host.state->SelectMonitor(target.slotIndex);
                if (syncAll)
                {
                    m_host.state->SwitchAllDisplaysInput(TrayProtocol::EncodeDdcInputCommandParam(static_cast<uint8_t>(opcode), static_cast<uint16_t>(inputCode)));
                }
                else if (target.isSmart)
                {
                    m_host.state->SwitchSource(static_cast<int>(inputCode));
                }
                else
                {
                    DdcProtocol::DdcInputPortSpec spec{};
                    spec.vcpOpcode = static_cast<uint8_t>(opcode);
                    spec.value = static_cast<uint16_t>(inputCode);
                    m_host.state->SwitchDdcInput(spec);
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayPictureMode(MiDisplay::ControlRpc::DisplayDescriptor const& target, int modeIndex) override
            {
                if (!m_host.state || target.slotIndex < 0)
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Unavailable"));
                m_host.state->SelectMonitor(target.slotIndex);
                m_host.state->SetPictureMode(modeIndex);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayLocalDimming(MiDisplay::ControlRpc::DisplayDescriptor const& target, int level) override
            {
                if (!m_host.state || target.slotIndex < 0)
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Unavailable"));
                m_host.state->SelectMonitor(target.slotIndex);
                m_host.state->SetLocalDimming(level);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayContrast(MiDisplay::ControlRpc::DisplayDescriptor const& target, int value) override
            {
                if (!m_host.state || target.slotIndex < 0)
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "Unavailable"));
                m_host.state->SelectMonitor(target.slotIndex);
                m_host.state->SetContrast(value);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayRotation(MiDisplay::ControlRpc::DisplayDescriptor const& target, int degrees) override
            {
                if (!m_host.state || target.builtin || target.rawStableKey.empty())
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInvalidParams, "INVALID_PARAMS", "Rotation unsupported for target"));
                bool const ok = m_host.state->ApplyInspectorDisplayRotation(Util::Utf8ToWide(target.rawStableKey), degrees);
                m_host.RefreshCachedPhysicalDisplays();
                return ok ? MiDisplay::ControlRpc::ActionOutcome::Ok()
                          : MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "ApplyInspectorDisplayRotation failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayMode(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::optional<uint32_t> modeId, std::optional<int>, std::optional<int>, std::optional<bool>) override
            {
                if (!m_host.state || target.rawStableKey.empty() || !modeId.has_value())
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInvalidParams, "INVALID_PARAMS", "mode_id and active display key required"));
                bool const ok = m_host.state->ApplyInspectorDisplayMode(Util::Utf8ToWide(target.rawStableKey), *modeId);
                m_host.RefreshCachedPhysicalDisplays();
                return ok ? MiDisplay::ControlRpc::ActionOutcome::Ok()
                          : MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "ApplyInspectorDisplayMode failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayRefreshRate(MiDisplay::ControlRpc::DisplayDescriptor const& target, int hz) override
            {
                if (!m_host.state || target.rawStableKey.empty())
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInvalidParams, "INVALID_PARAMS", "Active display key required"));
                bool const ok = m_host.state->ApplyInspectorDisplayRefreshRate(Util::Utf8ToWide(target.rawStableKey), hz);
                m_host.RefreshCachedPhysicalDisplays();
                return ok ? MiDisplay::ControlRpc::ActionOutcome::Ok()
                          : MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "ApplyInspectorDisplayRefreshRate failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome IdentifyDisplays(
                std::vector<MiDisplay::ControlRpc::DisplayDescriptor> const& targets,
                std::vector<std::tuple<std::string, uint32_t, std::string>> const&) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (targets.size() == 1u && targets.front().slotIndex >= 0)
                {
                    m_host.state->IdentifyMonitor(targets.front().slotIndex);
                }
                else
                {
                    m_host.state->IdentifyMonitor(-1);
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RenameDisplay(MiDisplay::ControlRpc::DisplayDescriptor const& target, std::string_view name) override
            {
                auto aliases = Config::LoadDisplayAliases();
                std::string const key = target.builtin ? std::string("builtin")
                    : (!target.rawStableKey.empty() ? target.rawStableKey : target.id);
                aliases[key] = std::string(name);
                if (!Config::SaveDisplayAliases(aliases))
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "Failed to persist display alias"));
                m_host.QueuePublish();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayPortHost(
                MiDisplay::ControlRpc::DisplayDescriptor const& target, uint32_t portCode, std::string_view host) override
            {
                std::string const key = !target.rawStableKey.empty() ? target.rawStableKey : target.id;
                auto overrides = Config::LoadPortHostOverrides();
                if (host == "auto")
                {
                    if (auto it = overrides.find(key); it != overrides.end())
                    {
                        it->second.erase(portCode);
                        if (it->second.empty())
                        {
                            overrides.erase(it);
                        }
                    }
                }
                else
                {
                    overrides[key][portCode] = (host == "mac") ? 1 : 0;
                }
                Config::SavePortHostOverrides(overrides);
                m_host.QueuePublish();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SwapDisplayBindings(
                MiDisplay::ControlRpc::DisplayDescriptor const&, MiDisplay::ControlRpc::DisplayDescriptor const&) override
            {
                if (!m_host.state || !m_host.state->CanSwapDisplayBindings())
                    return MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrConflict, "CONFLICT", "Cannot swap display bindings"));
                m_host.state->SwapDisplayBindings();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RebuildDisplayTopology(
                std::optional<MiDisplay::ControlRpc::DisplayDescriptor> const&, bool) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->RebuildDisplayTopology();
                return ok ? MiDisplay::ControlRpc::ActionOutcome::Ok()
                          : MiDisplay::ControlRpc::ActionOutcome::Fail(MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrHardwareFailed, "HARDWARE_FAILED", "RebuildDisplayTopology failed"));
            }

            // --- Phase 2: Extended display.* DDC / ADB / BLE / handoff tools ---
            MiDisplay::ControlRpc::DisplayHandoffStateInfo GetDisplayHandoffState() const override
            {
                MiDisplay::ControlRpc::DisplayHandoffStateInfo info{};
                if (!m_host.state) return info;
                auto const hw = m_host.state->GetHardwareInputs();
                info.busy = hw.busy;
                info.status = hw.status;
                info.cancelId = hw.cancelId;
                info.panels.reserve(hw.panels.size());
                for (auto const& p : hw.panels)
                {
                    MiDisplay::ControlRpc::DisplayHandoffPanelInfo pi{};
                    pi.key = p.key;
                    pi.name = p.name;
                    pi.displayKey = p.displayKey;
                    pi.source = p.source;
                    pi.localSource = p.localSource;
                    pi.online = p.online;
                    pi.inputs = p.inputs;
                    info.panels.push_back(std::move(pi));
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome CancelDisplayHandoff(std::optional<uint32_t> cancelId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                uint32_t const id = cancelId.value_or(m_host.state->GetHardwareInputs().cancelId);
                if (id == 0u) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No active hardware input handoff to cancel"));
                bool const ok = m_host.state->CancelHardwareInput(id);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Unable to cancel handoff"));
            }

            MiDisplay::ControlRpc::ActionOutcome ProbeDisplayDdc(MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->ReprobeDdc(target.slotIndex >= 0 ? target.slotIndex : -1);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayBackend(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::string_view backend) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                if (backend != "auto" && backend != "gamma" && backend != "alpha")
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "backend must be 'auto', 'gamma', or 'alpha'"));
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                auto pref = Config::LoadExternalDisplayPref(keyW);
                pref.displayKey = target.rawStableKey;
                pref.forceSoftwareGamma = (backend == "gamma");
                Config::UpsertExternalDisplayPref(pref);
                Config::SetForceAlphaOverlay(keyW, backend == "alpha");
                m_host.state->ReloadExternalDisplayPrefs();
                m_host.state->ReloadManualDisplaySizes();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetDisplayInches(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::optional<double> inches) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                double value = 0.0;
                if (inches.has_value())
                {
                    if (!std::isfinite(*inches) || *inches < 5.0 || *inches > 200.0)
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "inches must be in 5.0..200.0"));
                    value = *inches;
                }
                Config::SetManualDiagonalInches(Util::Utf8ToWide(target.rawStableKey), value);
                m_host.state->ReloadManualDisplaySizes();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome AddDisplayDdcPort(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                uint32_t opcode,
                uint32_t code,
                std::string_view label) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                if (!DdcProtocol::IsValidInputPortValue(static_cast<uint16_t>(code)))
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid DDC input port code"));
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                auto pref = Config::LoadExternalDisplayPref(keyW);
                pref.displayKey = target.rawStableKey;
                uint8_t const op8 = (opcode == 0u || opcode > 0xFFu) ? DdcProtocol::kVcpInputSource : static_cast<uint8_t>(opcode);
                uint16_t const code16 = static_cast<uint16_t>(code);
                std::string lbl = TrimUtf8(label);
                if (lbl.empty()) lbl = Util::WideToUtf8(DdcProtocol::StandardMccsInputLabel(code16));
                pref.customInputPorts.push_back(DdcProtocol::CustomInputPort{ code16, lbl, op8 });
                Config::UpsertExternalDisplayPref(pref);
                m_host.state->ReloadExternalDisplayPrefs();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome EditDisplayDdcPort(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                uint32_t opcode,
                uint32_t code,
                std::string_view label) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                std::string lbl = TrimUtf8(label);
                if (lbl.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Port label must not be empty"));
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                auto pref = Config::LoadExternalDisplayPref(keyW);
                pref.displayKey = target.rawStableKey;
                uint8_t const op8 = (opcode == 0u || opcode > 0xFFu) ? DdcProtocol::kVcpInputSource : static_cast<uint8_t>(opcode);
                uint16_t const code16 = static_cast<uint16_t>(code);
                bool updated = false;
                for (auto& cp : pref.customInputPorts)
                {
                    if (cp.code == code16 && cp.vcpOpcode == op8)
                    {
                        cp.labelUtf8 = lbl;
                        updated = true;
                        break;
                    }
                }
                if (!updated) pref.customInputPorts.push_back(DdcProtocol::CustomInputPort{ code16, lbl, op8 });
                Config::UpsertExternalDisplayPref(pref);
                m_host.state->ReloadExternalDisplayPrefs();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RemoveDisplayDdcPort(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                uint32_t opcode,
                uint32_t code) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                auto pref = Config::LoadExternalDisplayPref(keyW);
                pref.displayKey = target.rawStableKey;
                uint8_t const op8 = (opcode == 0u || opcode > 0xFFu) ? DdcProtocol::kVcpInputSource : static_cast<uint8_t>(opcode);
                uint16_t const code16 = static_cast<uint16_t>(code);
                pref.customInputPorts.erase(
                    std::remove_if(pref.customInputPorts.begin(), pref.customInputPorts.end(),
                        [&](DdcProtocol::CustomInputPort const& cp) {
                            return cp.code == code16 && cp.vcpOpcode == op8;
                        }),
                    pref.customInputPorts.end());
                Config::UpsertExternalDisplayPref(pref);
                m_host.state->ReloadExternalDisplayPrefs();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ResetDisplayDdcPorts(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                auto pref = Config::LoadExternalDisplayPref(keyW);
                pref.displayKey = target.rawStableKey;
                pref.customInputPorts.clear();
                Config::UpsertExternalDisplayPref(pref);
                m_host.state->ReloadExternalDisplayPrefs();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome LearnDisplayDdcPort(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                uint32_t opcode,
                uint32_t code) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.slotIndex < 0)
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Active display slot required"));
                DdcProtocol::DdcInputPortSpec spec{};
                spec.vcpOpcode = (opcode == 0u || opcode > 0xFFu) ? DdcProtocol::kVcpInputSource : static_cast<uint8_t>(opcode);
                spec.value = static_cast<uint16_t>(code);
                if (!spec.IsValid())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid DDC port specification"));
                m_host.state->SelectMonitor(target.slotIndex);
                m_host.state->SwitchDdcInput(spec);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SaveDisplayDdcPort(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                uint32_t opcode,
                uint32_t code,
                std::string_view label) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                DdcProtocol::DdcInputPortSpec spec{};
                spec.vcpOpcode = (opcode == 0u || opcode > 0xFFu) ? DdcProtocol::kVcpInputSource : static_cast<uint8_t>(opcode);
                spec.value = static_cast<uint16_t>(code);
                if (!spec.IsValid())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid DDC port specification"));
                std::string lbl = TrimUtf8(label);
                if (lbl.empty()) lbl = Util::WideToUtf8(DdcProtocol::StandardMccsInputLabel(spec));
                return EditDisplayDdcPort(target, spec.vcpOpcode, spec.value, lbl);
            }

            MiDisplay::ControlRpc::ActionOutcome PullDisplayDdc(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.slotIndex < 0)
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Active display slot required"));
                m_host.state->RelayDdcBackToLocal(target.slotIndex);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome StartSmartMonitorScan() override
            {
                m_host.StartLanScanAsync();
                PeerProtocol::Json::Object res;
                res["scanning"] = PeerProtocol::Json::Value(true);
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome SetSmartMonitorAdbAddress(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::string_view address) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto normalized = Config::Normalize(Util::Utf8ToWide(TrimUtf8(address)));
                if (!normalized) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid ADB address"));
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                for (auto& m : monitors)
                {
                    bool const matchId = !strippedSmart.empty() && m.id == strippedSmart;
                    bool const matchKey = !keyW.empty() && !m.linkedDisplayKey.empty()
                        && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW);
                    if (matchId || matchKey)
                    {
                        m_host.explicitlyUnboundIps_.erase(Util::WideToUtf8(*normalized));
                        m.adbAddress = *normalized;
                        m.adbEnabled = true;
                        Config::SaveMonitors(monitors);
                        m_host.state->DeviceChanged();
                        return ActionOutcome::Ok();
                    }
                }
                if (!keyW.empty())
                {
                    return BindSmartMonitorAdb(target, Util::WideToUtf8(*normalized));
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "No matching smart monitor profile"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetSmartMonitorAdbEnabled(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                bool enabled) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                for (auto& m : monitors)
                {
                    bool const matchId = !strippedSmart.empty() && m.id == strippedSmart;
                    bool const matchKey = !keyW.empty() && !m.linkedDisplayKey.empty()
                        && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW);
                    if (matchId || matchKey)
                    {
                        m.adbEnabled = enabled;
                        Config::SaveMonitors(monitors);
                        m_host.state->DeviceChanged();
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Smart monitor profile not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome TestSmartMonitorAdb(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                for (auto const& m : monitors)
                {
                    bool const matchId = !strippedSmart.empty() && m.id == strippedSmart;
                    bool const matchKey = !keyW.empty() && !m.linkedDisplayKey.empty()
                        && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW);
                    if (matchId || matchKey)
                    {
                        auto addr = m.NormalizedAdbAddress();
                        if (!addr) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "No ADB address configured"));
                        m_host.StartAdbProbeAsync(*addr);
                        PeerProtocol::Json::Object res;
                        res["probing"] = PeerProtocol::Json::Value(true);
                        res["address"] = PeerProtocol::Json::Value(Util::WideToUtf8(*addr));
                        return ActionOutcome::Ok(std::move(res));
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Smart monitor profile not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome BindSmartMonitorAdb(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::string_view address) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Physical display stable key required"));
                auto normalized = Config::Normalize(Util::Utf8ToWide(TrimUtf8(address)));
                if (!normalized) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid ADB address"));
                m_host.RefreshCachedPhysicalDisplays();
                std::string const normUtf8 = Util::WideToUtf8(*normalized);
                m_host.explicitlyUnboundIps_.erase(normUtf8);
                auto monitors = Config::LoadMonitors();
                auto rec = ScreenIpBinding::BindIpToScreen(
                    Util::Utf8ToWide(target.rawStableKey),
                    normUtf8,
                    m_host.cachedDisplays_,
                    ToBindableProfiles(monitors),
                    m_host.unassignedDiscoveredIps_,
                    &Config::GenerateId);
                m_host.unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                if (!rec.changed) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Binding unchanged or rejected"));
                Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                m_host.state->DeviceChanged();
                m_host.StartAdbProbeAsync(*normalized);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome MoveSmartMonitorAdb(
                MiDisplay::ControlRpc::DisplayDescriptor const& fromTarget,
                MiDisplay::ControlRpc::DisplayDescriptor const& toTarget) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || fromTarget.rawStableKey.empty() || toTarget.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Both source and destination display keys required"));
                m_host.RefreshCachedPhysicalDisplays();
                auto monitors = Config::LoadMonitors();
                auto rec = ScreenIpBinding::MoveOrSwapScreenBinding(
                    Util::Utf8ToWide(fromTarget.rawStableKey),
                    Util::Utf8ToWide(toTarget.rawStableKey),
                    m_host.cachedDisplays_,
                    ToBindableProfiles(monitors),
                    m_host.unassignedDiscoveredIps_);
                if (!rec.changed) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Unable to move screen binding"));
                Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                m_host.state->DeviceChanged();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome UnbindSmartMonitorAdb(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.rawStableKey.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Display stable key required"));
                m_host.RefreshCachedPhysicalDisplays();
                auto monitors = Config::LoadMonitors();
                auto res = ScreenIpBinding::UnbindScreenIp(
                    Util::Utf8ToWide(target.rawStableKey),
                    m_host.cachedDisplays_,
                    ToBindableProfiles(monitors),
                    m_host.unassignedDiscoveredIps_);
                if (!res.state.changed) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Display has no bound ADB IP"));
                if (res.unboundIp) m_host.explicitlyUnboundIps_.insert(*res.unboundIp);
                m_host.unassignedDiscoveredIps_ = std::move(res.state.unassignedIps);
                Config::SaveMonitors(FromBindableProfiles(res.state.profiles, monitors));
                m_host.state->DeviceChanged();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RestartAdbServer() override
            {
                m_host.StartAdbRestartAsync();
                PeerProtocol::Json::Object res;
                res["restarting"] = PeerProtocol::Json::Value(true);
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome StartBleDiscovery() override
            {
                m_host.StartBleDiscovery();
                PeerProtocol::Json::Object res;
                res["discovering"] = PeerProtocol::Json::Value(true);
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome StopBleDiscovery() override
            {
                m_host.StopBleDiscovery();
                PeerProtocol::Json::Object res;
                res["discovering"] = PeerProtocol::Json::Value(false);
                return MiDisplay::ControlRpc::ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome PairSmartMonitorBle(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                std::string_view deviceId,
                std::string_view peripheralId,
                std::string_view tokenSecret) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string token = TrimUtf8(tokenSecret);
                auto zeroToken = [&]() noexcept {
                    if (!token.empty()) SecureZeroMemory(token.data(), token.size());
                    token.clear();
                };
                if (token.empty() || !BleProtocol::IsValidToken(token))
                {
                    zeroToken();
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid or empty BLE token"));
                }
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                Config::MonitorProfile* prof = nullptr;
                for (auto& m : monitors)
                {
                    if ((!strippedSmart.empty() && m.id == strippedSmart)
                        || (!keyW.empty() && !m.linkedDisplayKey.empty()
                            && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW)))
                    {
                        prof = &m;
                        break;
                    }
                }
                if (!prof)
                {
                    if (keyW.empty())
                    {
                        zeroToken();
                        return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Target display cannot be paired"));
                    }
                    Config::MonitorProfile created{};
                    created.id = Config::GenerateId();
                    created.linkedDisplayKey = keyW;
                    created.name = target.name.empty() ? L"Redmi G Pro 27U" : Util::Utf8ToWide(target.name);
                    created.adbEnabled = false;
                    created.bleEnabled = true;
                    monitors.push_back(std::move(created));
                    prof = &monitors.back();
                }
                std::string const devTrim = TrimUtf8(deviceId);
                if (!devTrim.empty())
                {
                    if (auto normId = BleProtocol::NormalizeDeviceId(devTrim)) prof->bleDeviceId = *normId;
                    else prof->bleDeviceId = devTrim;
                }
                std::string const periphTrim = TrimUtf8(peripheralId);
                if (!periphTrim.empty()) prof->bleAddress = periphTrim;
                prof->bleToken = token;
                prof->bleEnabled = true;
                std::string const monId = prof->id;
                Config::SaveMonitors(monitors);
                if (m_host.controlHost_)
                {
                    (void)m_host.controlHost_->SetBleToken(monId, token);
                }
                for (auto& m : monitors)
                {
                    if (!m.bleToken.empty())
                    {
                        SecureZeroMemory(m.bleToken.data(), m.bleToken.size());
                        m.bleToken.clear();
                    }
                }
                zeroToken();
                m_host.StopBleDiscovery();
                m_host.state->DeviceChanged();
                PeerProtocol::Json::Object res;
                res["smart_id"] = PeerProtocol::Json::Value("smart:" + monId);
                res["has_ble_token"] = PeerProtocol::Json::Value(true); // NEVER echo raw BLE token (Spec §4.3)
                return ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome DeploySmartMonitorBle(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                for (auto const& m : monitors)
                {
                    if ((!strippedSmart.empty() && m.id == strippedSmart)
                        || (!keyW.empty() && !m.linkedDisplayKey.empty()
                            && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW)))
                    {
                        auto addr = m.NormalizedAdbAddress();
                        if (!addr) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "ADB address required for BLE deploy"));
                        m_host.StartBleDeployAsync(m.id, *addr, m.bleToken);
                        PeerProtocol::Json::Object res;
                        res["deploying"] = PeerProtocol::Json::Value(true);
                        return ActionOutcome::Ok(std::move(res));
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Smart monitor profile not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome RepairSmartMonitorBle(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state || target.slotIndex < 0)
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Active smart monitor slot required"));
                m_host.state->SelectMonitor(target.slotIndex);
                m_host.state->RepairBleAuthViaAdb();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetSmartMonitorBleEnabled(
                MiDisplay::ControlRpc::DisplayDescriptor const& target,
                bool enabled) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto monitors = Config::LoadMonitors();
                std::wstring const keyW = Util::Utf8ToWide(target.rawStableKey);
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                for (auto& m : monitors)
                {
                    if ((!strippedSmart.empty() && m.id == strippedSmart)
                        || (!keyW.empty() && !m.linkedDisplayKey.empty()
                            && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, keyW)))
                    {
                        m.bleEnabled = enabled;
                        Config::SaveMonitors(monitors);
                        m_host.state->DeviceChanged();
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Smart monitor profile not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome ForgetSmartMonitor(
                MiDisplay::ControlRpc::DisplayDescriptor const& target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const strippedSmart(StripCanonicalEntityPrefix(target.smartId, "smart:"));
                if (strippedSmart.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Target is not a smart monitor profile"));
                auto monitors = Config::LoadMonitors();
                size_t const before = monitors.size();
                monitors.erase(
                    std::remove_if(monitors.begin(), monitors.end(),
                        [&](Config::MonitorProfile const& m) { return m.id == strippedSmart; }),
                    monitors.end());
                if (monitors.size() == before)
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Smart monitor profile not found"));
                Config::SaveMonitors(monitors);
                if (m_host.controlHost_) (void)m_host.controlHost_->SetBleToken(strippedSmart, "");
                m_host.state->DeviceChanged();
                return ActionOutcome::Ok();
            }

            // --- Phase 2: ui.* domain (100% IPC directives via md_control_*, zero WM_COPYDATA) ---
            MiDisplay::ControlRpc::UiStatusInfo GetUiStatus() const override
            {
                if (m_host.controlHost_)
                {
                    if (auto st = m_host.controlHost_->GetUiStatus())
                    {
                        return *st;
                    }
                }
                return MiDisplay::ControlRpc::UiStatusInfo{};
            }

            MiDisplay::ControlRpc::ActionOutcome LaunchUi(std::optional<std::string_view> surface) override
            {
                using namespace MiDisplay::ControlRpc;
                // Spec §§1.3 & 5.3: explicit `--launch-ui` / `ui.launch` MUST launch MiDisplayUI.exe --ipc
                // on demand even when the engine was auto-started in headless `--daemon` mode.
                if (!m_host.LaunchUiOnDemand(surface))
                {
                    return ActionOutcome::Fail(RpcError::Make(
                        kErrGuiNotConnected, "GUI_NOT_CONNECTED",
                        "Failed to start MiDisplayUI.exe --ipc"));
                }
                PeerProtocol::Json::Object res;
                res["launched"] = PeerProtocol::Json::Value(true);
                if (surface && !surface->empty()) res["surface"] = PeerProtocol::Json::Value(std::string(*surface));
                return ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome OpenUiSurface(std::string_view surface, bool launchUi) override
            {
                std::string const surf = surface.empty() ? "panel" : std::string(surface);
                PeerProtocol::Json::Object p;
                p["surface"] = PeerProtocol::Json::Value(surf);
                return m_host.DispatchUiDirectiveFromRpc(
                    "ui.open", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))), launchUi);
            }

            MiDisplay::ControlRpc::ActionOutcome CloseUiSurface(std::optional<std::string_view> surface) override
            {
                PeerProtocol::Json::Object p;
                if (surface && !surface->empty()) p["surface"] = PeerProtocol::Json::Value(std::string(*surface));
                return m_host.DispatchUiDirectiveFromRpc(
                    "ui.close", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))), false);
            }

            MiDisplay::ControlRpc::ActionOutcome ToggleUiSurface(std::string_view surface, bool launchUi) override
            {
                std::string const surf = surface.empty() ? "panel" : std::string(surface);
                PeerProtocol::Json::Object p;
                p["surface"] = PeerProtocol::Json::Value(surf);
                return m_host.DispatchUiDirectiveFromRpc(
                    "ui.toggle", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))), launchUi);
            }

            MiDisplay::ControlRpc::ActionOutcome QuitUi() override
            {
                m_host.pendingUiDirectives_.clear();
                return m_host.DispatchUiDirectiveFromRpc("ui.quit", "{}", false);
            }

            MiDisplay::ControlRpc::ActionOutcome PreviewHud(bool launchUi) override
            {
                if (m_host.HostWindow()) KillTimer(m_host.HostWindow(), HudAutoHideTimer);
                MiDisplay::ControlRpc::HudLevelInfo hud{};
                hud.label = "亮度预览";
                hud.value = 72u;
                hud.isVolume = false;
                hud.muted = false;
                m_host.hudLevel_ = std::move(hud);
                if (m_host.HostWindow()) SetTimer(m_host.HostWindow(), HudAutoHideTimer, 1700, nullptr);
                m_host.EmitUiStateEvent("ui.hud_changed");
                return m_host.DispatchUiDirectiveFromRpc("ui.preview_hud", "{}", launchUi);
            }

            MiDisplay::ControlRpc::ActionOutcome TestNotice(
                bool launchUi,
                std::optional<std::string_view> title,
                std::optional<std::string_view> detail) override
            {
                if (m_host.HostWindow()) KillTimer(m_host.HostWindow(), NoticeAutoHideTimer);
                MiDisplay::ControlRpc::NoticeBannerInfo b{};
                b.kind = 1u;
                b.title = (title && !title->empty()) ? std::string(*title) : "测试通知";
                b.detail = (detail && !detail->empty()) ? std::string(*detail) : "MiDisplay IPC 通知通道正常";
                b.page = 0u;
                m_host.banner_ = b;
                if (m_host.HostWindow()) SetTimer(m_host.HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                m_host.EmitUiStateEvent("ui.banner_changed");
                PeerProtocol::Json::Object p;
                p["title"] = PeerProtocol::Json::Value(b.title);
                p["detail"] = PeerProtocol::Json::Value(b.detail);
                return m_host.DispatchUiDirectiveFromRpc(
                    "ui.test_notice", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))), launchUi);
            }

            // --- Phase 2: layout.* domain ---
            MiDisplay::ControlRpc::LayoutStateInfo GetLayoutState() const override
            {
                MiDisplay::ControlRpc::LayoutStateInfo info{};
                if (!m_host.state) return info;
                std::string const localHostId = m_host.state->LocalPeerHostId();
                if (auto unified = m_host.state->CurrentUnifiedLayout(); unified && !unified->displays.empty())
                {
                    info.updatedAtMs = unified->updatedAtMs;
                    for (auto const& d : unified->displays)
                    {
                        MiDisplay::ControlRpc::LayoutDisplayItem item{};
                        item.id = d.hostId + "|" + d.displayKey;
                        item.hostId = d.hostId;
                        item.hostOs = d.hostOs;
                        item.hostName = d.hostName;
                        item.displayKey = d.displayKey;
                        item.name = d.name.empty() ? d.displayKey : d.name;
                        item.xMm = d.xMm;
                        item.yMm = d.yMm;
                        item.widthMm = d.widthMm;
                        item.heightMm = d.heightMm;
                        item.logicalW = d.logicalW;
                        item.logicalH = d.logicalH;
                        item.rotationDegrees = d.rotationDegrees;
                        item.builtin = d.isBuiltin;
                        item.primary = d.isPrimary;
                        item.local = (!localHostId.empty() && d.hostId == localHostId);
                        info.displays.push_back(std::move(item));
                    }
                }
                info.localSeamWarpEnabled = m_host.state->IsLocalSeamWarpEnabled();
                info.localSeamWarpRecommended = m_host.state->IsLocalSeamWarpRecommended();
                info.calibrationActive = m_host.state->IsScreenCalibrationActive();
                info.calibrationIsInitiator = m_host.state->IsScreenCalibrationInitiator();
                info.canStartCalibration = m_host.state->CanStartScreenCalibration();
                info.canUndo = !m_host.layoutUndoStack_.empty();
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome ApplyLayoutMoves(
                std::vector<MiDisplay::ControlRpc::LayoutMoveSpec> const& moves,
                bool commit,
                bool applyToSystem) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto unifiedOpt = m_host.state->CurrentUnifiedLayout();
                if (!unifiedOpt || unifiedOpt->displays.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No unified layout available"));
                auto edited = unifiedOpt->displays;
                size_t matched = 0u;
                for (auto const& mv : moves)
                {
                    if (!std::isfinite(mv.xMm) || !std::isfinite(mv.yMm))
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Layout coordinates must be finite"));
                    std::string_view const stripped = StripCanonicalEntityPrefix(mv.id, "disp:");
                    for (auto& d : edited)
                    {
                        std::string const fullId = d.hostId + "|" + d.displayKey;
                        if (mv.id == fullId || mv.id == d.displayKey || stripped == d.displayKey)
                        {
                            d.xMm = mv.xMm;
                            d.yMm = mv.yMm;
                            ++matched;
                            break;
                        }
                    }
                }
                if (matched == 0u)
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "No layout displays matched move IDs"));
                if (m_host.layoutUndoStack_.size() >= TrayHost::kMaxLayoutUndoDepth)
                {
                    m_host.layoutUndoStack_.erase(m_host.layoutUndoStack_.begin());
                }
                m_host.layoutUndoStack_.push_back(unifiedOpt->displays);
                m_host.state->ApplyCanvasUnifiedLayout(edited, commit && applyToSystem);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome UndoLayout() override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (m_host.layoutUndoStack_.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No layout history available to undo"));
                auto prev = std::move(m_host.layoutUndoStack_.back());
                m_host.layoutUndoStack_.pop_back();
                m_host.state->ApplyCanvasUnifiedLayout(prev, /*applyToSystem=*/true);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetLocalSeamWarp(bool enabled) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->SetLocalSeamWarpEnabled(enabled);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome StartCalibration() override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (!m_host.state->CanStartScreenCalibration())
                    return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Screen calibration prerequisites not satisfied"));
                m_host.state->SetScreenCalibration(true);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome FinishCalibration() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->FinishScreenCalibration();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CancelCalibration() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->CancelScreenCalibration("user_cancel", true);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            // --- Phase 2: topology.* domain ---
            static std::string CanonicalTopoMonitorId(std::string_view rawMonitorKey)
            {
                if (rawMonitorKey.rfind("topo:", 0) == 0) return std::string(rawMonitorKey);
                return "topo:" + std::string(rawMonitorKey);
            }

            static std::string UnwrapTopoMonitorKey(std::string_view id)
            {
                return std::string(StripCanonicalEntityPrefix(id, "topo:"));
            }

            static std::string UnwrapTopoPortId(std::string_view portId)
            {
                if (portId.rfind("port:", 0) == 0)
                {
                    size_t const lastColon = portId.rfind(':');
                    if (lastColon != std::string_view::npos && lastColon + 1u < portId.size())
                    {
                        return std::string(portId.substr(lastColon + 1u));
                    }
                }
                return std::string(portId);
            }

            MiDisplay::ControlRpc::TopologyStateInfo GetTopologyState() const override
            {
                MiDisplay::ControlRpc::TopologyStateInfo info{};
                if (!m_host.state) return info;
                auto const resolved = m_host.state->BuildResolvedPhysicalTopology();
                std::string const localHostId = m_host.state->LocalPeerHostId();
                auto const lastMerged = m_host.state->LastMergedTopologyGroupId();
                info.suspectCount = resolved.suspectCount;
                for (auto const& h : resolved.hosts)
                {
                    MiDisplay::ControlRpc::TopologyHostItem hi{};
                    hi.id = "host:" + h.hostId;
                    hi.hostId = h.hostId;
                    hi.name = h.name;
                    hi.os = (h.id == 1u) ? "macos" : "windows";
                    hi.local = h.local;
                    hi.online = h.online;
                    info.hosts.push_back(std::move(hi));
                }
                for (auto const& m : resolved.monitors)
                {
                    MiDisplay::ControlRpc::TopologyMonitorItem mi{};
                    mi.id = CanonicalTopoMonitorId(m.stableKey);
                    mi.rawMonitorKey = m.stableKey;
                    if (m.merged && lastMerged.has_value() && m.groupId.has_value() && *m.groupId == *lastMerged)
                    {
                        info.undoMergeMonitorId = mi.id;
                    }
                    mi.name = m.name;
                    mi.pnp = m.pnp;
                    mi.week = static_cast<int>(m.week);
                    mi.year = static_cast<int>(m.year);
                    mi.mmW = static_cast<double>(m.mmW);
                    mi.mmH = static_cast<double>(m.mmH);
                    mi.pxW = static_cast<int>(m.pxW);
                    mi.pxH = static_cast<int>(m.pxH);
                    mi.hz = static_cast<int>(m.hz);
                    mi.portrait = m.portrait;
                    mi.builtin = m.builtin;
                    mi.merged = m.merged;
                    mi.needsActiveChoice = m.needsActiveChoice;
                    mi.suspectGroup = m.suspectGroup;
                    mi.suspectHint = m.suspectHint;
                    if (!m.localDisplayKey.empty()) mi.localDisplayId = "disp:" + m.localDisplayKey;
                    mi.off = m.off;
                    mi.offline = m.offline;
                    mi.activeOnLocal = m.activeOnLocal;
                    mi.connectedLocally = DisplayIdentify::Participates(m, localHostId);
                    mi.hardwareSwitchKind = std::string(PhysicalTopology::HardwareSwitchKindToString(m.hardwareSwitchKind));
                    mi.needsSmartPairing = m.needsSmartPairing;
                    if (m.remoteLight >= 0) mi.remoteLight = m.remoteLight;
                    for (auto const& p : m.ports)
                    {
                        MiDisplay::ControlRpc::TopologyPortItem pi{};
                        pi.id = "port:" + mi.id + ":" + p.portId;
                        pi.rawPortId = p.portId;
                        pi.label = p.label;
                        pi.kind = p.kind;
                        pi.host = (p.host == 1) ? "mac" : (p.host == 0) ? "win" : "none";
                        pi.confirmed = p.confirmed;
                        pi.active = p.active;
                        pi.detected = p.detected;
                        pi.canActivate = p.canActivate;
                        mi.ports.push_back(std::move(pi));
                    }
                    info.monitors.push_back(std::move(mi));
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome MergeTopologyMonitors(
                std::optional<uint32_t> suspectId,
                std::string_view monitorIdA,
                std::string_view monitorIdB) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->HandlePhysicalTopologyMerge(
                    suspectId.value_or(0u),
                    UnwrapTopoMonitorKey(monitorIdA),
                    UnwrapTopoMonitorKey(monitorIdB));
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Topology merge failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome SeparateTopologySuspect(uint32_t suspectId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->HandlePhysicalTopologySeparate(suspectId);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Suspect group not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome SplitTopologyMonitor(std::string_view monitorId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->HandlePhysicalTopologySplit(UnwrapTopoMonitorKey(monitorId));
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Merged monitor not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome WireTopologyPort(
                std::string_view monitorId,
                std::string_view portId,
                std::string_view host) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                uint32_t hostVal = PhysicalTopology::kUnwireHostValue;
                if (host == "win") hostVal = 0u;
                else if (host == "mac") hostVal = 1u;
                else if (host != "none" && !host.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "host must be 'win', 'mac', or 'none'"));
                bool const ok = m_host.state->HandlePhysicalTopologyWire(
                    UnwrapTopoMonitorKey(monitorId),
                    UnwrapTopoPortId(portId),
                    hostVal);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Topology port wire failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome ActivateTopologyPort(
                std::string_view monitorId,
                std::string_view portId,
                std::string_view mode) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                uint32_t const modeCode = (mode == "mark_only") ? 2u : 1u;
                bool switchUnavailable = false;
                auto const outcome = m_host.state->HandlePhysicalTopologyActivate(
                    UnwrapTopoMonitorKey(monitorId),
                    UnwrapTopoPortId(portId),
                    modeCode,
                    &switchUnavailable);
                if (outcome == AppState::PhysicalTopologyActivateOutcome::Applied)
                {
                    return ActionOutcome::Ok();
                }
                if (outcome == AppState::PhysicalTopologyActivateOutcome::Protected)
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Protected last active display"));
                }
                if (switchUnavailable || outcome == AppState::PhysicalTopologyActivateOutcome::SwitchUnavailable)
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Hardware input switch unavailable"));
                }
                return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Topology port activation denied"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetTopologyMonitorBrightness(
                std::string_view monitorId,
                int value) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->HandleTopologyLight(UnwrapTopoMonitorKey(monitorId), std::clamp(value, 0, 100));
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Topology brightness update failed"));
            }

            MiDisplay::ControlRpc::ActionOutcome AddTopologyPort(
                std::string_view monitorId,
                std::string_view kind) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                uint32_t kindCode = 0u;
                if (kind == "dp") kindCode = 1u;
                else if (kind == "hdmi") kindCode = 2u;
                else if (kind == "usbc") kindCode = 3u;
                else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "kind must be 'dp', 'hdmi', or 'usbc'"));
                bool const ok = m_host.state->HandlePhysicalTopologyPortAdd(UnwrapTopoMonitorKey(monitorId), kindCode);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Failed to add topology port"));
            }

            MiDisplay::ControlRpc::ActionOutcome LabelTopologyPort(
                std::string_view monitorId,
                std::string_view portId,
                std::string_view label) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const trimmed = TrimUtf8(label);
                if (trimmed.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Port label must not be empty"));
                bool const ok = m_host.state->HandlePhysicalTopologyPortLabel(
                    UnwrapTopoMonitorKey(monitorId), UnwrapTopoPortId(portId), trimmed);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Failed to label topology port"));
            }

            MiDisplay::ControlRpc::ActionOutcome RemoveTopologyPort(
                std::string_view monitorId,
                std::string_view portId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->HandlePhysicalTopologyPortRemove(
                    UnwrapTopoMonitorKey(monitorId), UnwrapTopoPortId(portId));
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Failed to remove topology port"));
            }

            // --- Phase 2: peer.* domain ---
            MiDisplay::ControlRpc::PeerStatusInfo GetPeerStatus() const override
            {
                MiDisplay::ControlRpc::PeerStatusInfo info{};
                if (!m_host.state) return info;
                auto const snap = m_host.state->Snapshot();
                info.localHostId = BoundedAsciiString(snap.peerLocalHostId);
                info.localHostName = Util::WideToUtf8(snap.peerLocalHostName);
                info.localIp = BoundedAsciiString(snap.peerLocalIp);
                switch (snap.peerStatus)
                {
                case PeerLinkStatus::Connected: info.status = "connected"; break;
                case PeerLinkStatus::Connecting: info.status = "connecting"; break;
                case PeerLinkStatus::Disconnected: info.status = "disconnected"; break;
                default: info.status = "unpaired"; break;
                }
                info.paired = snap.peerPaired;
                info.controlConnected = snap.peerControlConnected;
                info.bulkConnected = snap.peerBulkConnected;
                info.scanning = snap.peerIsScanning;
                info.linkLocal = snap.peerIsLinkLocal;
                info.wired = snap.peerIsWired;
                auto transportStr = [](PeerTransportKind k) -> std::string {
                    if (k == PeerTransportKind::Wired) return "ethernet";
                    if (k == PeerTransportKind::Wifi) return "wifi";
                    return "unknown";
                };
                info.localTransport = transportStr(snap.peerLocalTransport);
                info.remoteTransport = transportStr(snap.peerRemoteTransport);
                info.rttMs = snap.peerRttMs;
                info.peerHostId = BoundedAsciiString(snap.peerHostId);
                info.peerHostName = Util::WideToUtf8(snap.peerHostName);
                info.peerOs = BoundedAsciiString(snap.peerOs);
                info.peerActiveIp = BoundedAsciiString(snap.peerActiveIp);
                info.errorMessage = Util::WideToUtf8(snap.peerErrorMessage);

                if (snap.hasPendingTrust)
                {
                    MiDisplay::ControlRpc::PeerPendingTrustItem pt{};
                    pt.hostId = BoundedAsciiString(snap.pendingTrustHostId);
                    pt.id = "host:" + pt.hostId;
                    pt.name = Util::WideToUtf8(snap.pendingTrustHostName);
                    pt.os = BoundedAsciiString(snap.pendingTrustOs);
                    pt.ip = BoundedAsciiString(snap.pendingTrustIp);
                    info.pendingTrust = std::move(pt);
                }

                int const tpCount = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                for (int i = 0; i < tpCount; ++i)
                {
                    auto const& t = snap.trustedPeers[i];
                    MiDisplay::ControlRpc::PeerTrustedSlotItem ts{};
                    ts.hostId = BoundedAsciiString(t.hostId);
                    ts.id = "host:" + ts.hostId;
                    ts.name = Util::WideToUtf8(t.hostName);
                    ts.os = BoundedAsciiString(t.os);
                    ts.lastIp = BoundedAsciiString(t.lastIp);
                    ts.active = t.isActive;
                    ts.connected = t.isConnected;
                    info.trusted.push_back(std::move(ts));
                }

                int const discCount = (std::min)(snap.peerDiscoveredCount, MaxPeerDiscoveredHosts);
                for (int i = 0; i < discCount; ++i)
                {
                    auto const& d = snap.peerDiscovered[i];
                    MiDisplay::ControlRpc::PeerDiscoveredItem di{};
                    di.hostId = BoundedAsciiString(d.hostId);
                    di.id = "host:" + di.hostId;
                    di.name = Util::WideToUtf8(d.hostName);
                    di.os = BoundedAsciiString(d.os);
                    di.ip = BoundedAsciiString(d.ip);
                    di.ctrlPort = d.ctrlPort;
                    di.linkLocal = d.isLinkLocal;
                    di.wiredHint = d.isWiredHint;
                    di.rttMs = d.rttMs;
                    info.discovered.push_back(std::move(di));
                }

                if (snap.canRelayPullBackToLocal || snap.selectedHasPeerDdcMatch)
                {
                    MiDisplay::ControlRpc::PeerRelayDisplayItem rd{};
                    rd.displayKey = "selected";
                    rd.displayName = Util::WideToUtf8(snap.relayPullBackMonitorName);
                    if (rd.displayName.empty()) rd.displayName = Util::WideToUtf8(snap.selectedName);
                    rd.peerHostName = info.peerHostName;
                    rd.canPullBack = snap.canRelayPullBackToLocal;
                    rd.canPushToPeer = snap.selectedHasPeerDdcMatch
                        && snap.selectedPeerAnchoredInputCode != 0u
                        && !snap.selectedSoftDisconnected;
                    info.relayDisplays.push_back(std::move(rd));
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome ScanPeers() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->RefreshSystemPermissionsAsync();
                m_host.state->ScanPeersNow();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ConnectPeer(
                std::optional<std::string_view> hostId,
                std::optional<std::string_view> address) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (address.has_value() && !TrimUtf8(*address).empty())
                {
                    m_host.state->ConnectPeerByIp(TrimUtf8(*address));
                    return ActionOutcome::Ok();
                }
                if (hostId.has_value() && !hostId->empty())
                {
                    std::string const want(StripCanonicalEntityPrefix(*hostId, "host:"));
                    auto const snap = m_host.state->Snapshot();
                    int const n = (std::min)(snap.peerDiscoveredCount, MaxPeerDiscoveredHosts);
                    for (int i = 0; i < n; ++i)
                    {
                        if (BoundedAsciiString(snap.peerDiscovered[i].hostId) == want)
                        {
                            m_host.state->ConnectPeerByDiscoveredIndex(i);
                            return ActionOutcome::Ok();
                        }
                    }
                    int const tn = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                    for (int i = 0; i < tn; ++i)
                    {
                        if (BoundedAsciiString(snap.trustedPeers[i].hostId) == want)
                        {
                            m_host.state->SwitchToTrustedPeerSlot(i);
                            return ActionOutcome::Ok();
                        }
                    }
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Peer host not found: " + want));
                }
                return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "host_id or address required"));
            }

            MiDisplay::ControlRpc::ActionOutcome DisconnectPeer() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->UnpairPeer();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ReconnectPeer() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto const snap = m_host.state->Snapshot();
                std::string const ip = BoundedAsciiString(snap.peerActiveIp);
                if (!ip.empty()) m_host.state->ConnectPeerByIp(ip);
                else m_host.state->ScanPeersNow();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ResumeTrustedPeerSlot(std::string_view hostId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const want(StripCanonicalEntityPrefix(hostId, "host:"));
                auto const snap = m_host.state->Snapshot();
                int const n = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                for (int i = 0; i < n; ++i)
                {
                    if (BoundedAsciiString(snap.trustedPeers[i].hostId) == want)
                    {
                        m_host.state->SwitchToTrustedPeerSlot(i);
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Trusted peer slot not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome ApprovePendingPeer(std::optional<std::string_view> hostId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto const snap = m_host.state->Snapshot();
                if (!snap.hasPendingTrust) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No pending peer trust request"));
                if (hostId.has_value() && !hostId->empty()
                    && BoundedAsciiString(snap.pendingTrustHostId) != StripCanonicalEntityPrefix(*hostId, "host:"))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Pending trust host_id mismatch"));
                }
                m_host.state->RespondPendingPeerTrust(true);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RejectPendingPeer(std::optional<std::string_view> hostId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto const snap = m_host.state->Snapshot();
                if (!snap.hasPendingTrust) return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No pending peer trust request"));
                if (hostId.has_value() && !hostId->empty()
                    && BoundedAsciiString(snap.pendingTrustHostId) != StripCanonicalEntityPrefix(*hostId, "host:"))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Pending trust host_id mismatch"));
                }
                m_host.state->RespondPendingPeerTrust(false);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ForgetTrustedPeer(std::string_view hostId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const want(StripCanonicalEntityPrefix(hostId, "host:"));
                auto const snap = m_host.state->Snapshot();
                int const n = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                for (int i = 0; i < n; ++i)
                {
                    if (BoundedAsciiString(snap.trustedPeers[i].hostId) == want)
                    {
                        m_host.state->RemoveTrustedPeerSlot(i);
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Trusted peer slot not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome PeerDdcPull(std::optional<std::string_view> displayId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                int slot = -1;
                if (displayId.has_value() && !displayId->empty())
                {
                    auto res = ResolveDisplaySelector(ListDisplays(), *displayId, false, IsSessionLocked(), SelectedDisplayId());
                    if (!res.Ok()) return ActionOutcome::Fail(*res.error);
                    slot = res.targets.front().slotIndex;
                }
                m_host.state->RelayDdcBackToLocal(slot);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome PeerDdcPush(
                std::optional<std::string_view> displayId,
                std::optional<uint32_t> inputCode) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (displayId.has_value() && !displayId->empty())
                {
                    auto res = ResolveDisplaySelector(ListDisplays(), *displayId, false, IsSessionLocked(), SelectedDisplayId());
                    if (!res.Ok()) return ActionOutcome::Fail(*res.error);
                    if (res.targets.front().slotIndex >= 0) m_host.state->SelectMonitor(res.targets.front().slotIndex);
                }
                auto const snap = m_host.state->Snapshot();
                uint16_t const code = inputCode.has_value()
                    ? static_cast<uint16_t>(*inputCode)
                    : snap.selectedPeerAnchoredInputCode;
                if (code == 0u)
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "No peer-anchored DDC input available"));
                m_host.state->SwitchDdcInput(DdcProtocol::DdcInputPortSpec::Standard(code));
                return ActionOutcome::Ok();
            }

            // --- Phase 2: kvm.* domain ---
            MiDisplay::ControlRpc::KvmStatusInfo GetKvmStatus() const override
            {
                MiDisplay::ControlRpc::KvmStatusInfo info{};
                if (!m_host.state) return info;
                auto const snap = m_host.state->Snapshot();
                auto const cfg = Config::LoadSoftKvmConfig();
                info.enabled = snap.kvmEnabled;
                switch (snap.kvmState)
                {
                case 1: info.state = "locked"; break;
                case 2: info.state = "pooled_local"; break;
                case 3: info.state = "pooled_remote"; break;
                default: info.state = "disabled"; break;
                }
                info.crossingActive = snap.kvmCrossingActive;
                info.cursorLocked = snap.kvmCursorLockedOnPeer;
                info.isPooled = (snap.kvmState == 2 || snap.kvmState == 3);
                info.pollingHz = snap.kvmPollingRateHz;
                info.toggleHotkey = MiDisplay::ControlRpc::FormatCanonicalHotkeyCombo(
                    SoftKvmModsToWin32Mods(snap.kvmToggleModMask), snap.kvmToggleVk);
                info.switchFocusFollow = cfg.followFocusOnInputSwitch;
                info.activeFocusHostId = m_host.state->KvmActiveFocusHostId();
                info.lockedPeerName = Util::WideToUtf8(snap.kvmLockedPeerName);
                info.mouseSpeedPercent = m_host.state->CrossMouseSpeedPercent();
                info.sourceMouseSpeedPercent = m_host.state->SourceMouseSpeedPercent();
                info.inputServiceInstalled = snap.kvmInputServiceInstalled;
                info.inputServiceRunning = snap.kvmInputServiceRunning;
                info.inputServiceConnected = snap.kvmInputServiceConnected;
                info.inputServiceUpdateState = snap.kvmInputServiceUpdateState;
                info.uipiBlockedHint = snap.kvmUipiBlockedHint;
                info.inputServiceBusy = snap.kvmInputServiceBusy;
                info.firewallAllowed = snap.kvmFirewallAllowed;
                info.firewallBusy = snap.kvmFirewallBusy;
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome SetKvmCrossing(bool enabled) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (m_host.state->KvmCrossingActive() != enabled)
                {
                    m_host.state->ToggleKvmCrossing();
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetKvmLock(bool locked) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (m_host.state->KvmCursorLockedOnPeer() != locked)
                {
                    m_host.state->ToggleKvmCursorLock();
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ReclaimKvmCursor() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->ReclaimKvmCursor();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetKvmFocusFollow(bool enabled) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto cfg = Config::LoadSoftKvmConfig();
                cfg.followFocusOnInputSwitch = enabled;
                if (!Config::SaveSoftKvmConfig(cfg))
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to save SoftKvm config"));
                m_host.state->ReloadSoftKvmConfig();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetKvmMouseSpeed(
                std::optional<std::string_view>,
                uint32_t percent) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (percent < 25u || percent > 200u)
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "percent must be in 25..200"));
                bool const ok = m_host.state->SetCrossMouseSpeedPercent(percent);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "KVM mouse speed update unavailable"));
            }

            MiDisplay::ControlRpc::ActionOutcome FocusKvmHost(std::string_view hostId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const rawHost(StripCanonicalEntityPrefix(hostId, "host:"));
                if (rawHost.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "host_id required"));
                if (rawHost == m_host.state->LocalPeerHostId())
                {
                    m_host.state->ReclaimKvmCursor();
                    return ActionOutcome::Ok();
                }
                if (auto* bridge = m_host.state->SynergyBridge(); bridge && bridge->IsInitialized())
                {
                    std::string const canonUuid = MiDisplay::Synergy::CanonicalizeHostId(rawHost);
                    PeerProtocol::Json::Object payload;
                    payload["host_id"] = PeerProtocol::Json::Value(canonUuid);
                    std::string const payloadJson = PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(payload)));
                    MdStatus const st = bridge->DispatchIntent(
                        MD_INTENT_KVM_FOCUS_HOST,
                        static_cast<uint32_t>(MD_INTENT_ORIGIN_LOCAL_UI) | MD_INTENT_FLAG_CLI_ORIGIN,
                        payloadJson);
                    if (st == MD_OK) return ActionOutcome::Ok();
                    if (st == MD_ERR_PERMISSION_DENIED)
                        return ActionOutcome::Fail(RpcError::Make(kErrPermissionDenied, "PERMISSION_DENIED", "KVM focus switch denied"));
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE", "Unable to focus peer host"));
                }
                return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "PEER_UNAVAILABLE", "KVM Rust runtime unavailable"));
            }

            // --- Phase 2: clipboard.* domain ---
            MiDisplay::ControlRpc::ClipboardStatusInfo GetClipboardStatus() const override
            {
                MiDisplay::ControlRpc::ClipboardStatusInfo info{};
                info.defaultPasteDirectory = Util::WideToUtf8(Config::DefaultPasteDirectory());
                if (!m_host.state) return info;
                auto const snap = m_host.state->Snapshot();
                info.enabled = snap.clipboardSyncEnabled;
                info.remoteFileArmed = snap.remoteFileArmed;
                info.armedItemCount = snap.remoteFileItemCount;
                info.armedHasDirs = snap.remoteFileHasDirs;
                info.armedKnownBytes = snap.remoteFileKnownBytes;
                info.armedFirstName = Util::WideToUtf8(snap.remoteFileName);
                info.historyCount = m_host.state->GetClipboardHistorySummaries().size();
                return info;
            }

            std::vector<MiDisplay::EngineHistory::ClipboardEntry> GetClipboardHistory(size_t limit) const override
            {
                std::vector<MiDisplay::EngineHistory::ClipboardEntry> out;
                if (!m_host.state) return out;
                auto const snap = m_host.state->Snapshot();
                std::string const activePeerName = Util::WideToUtf8(snap.peerHostName);
                static std::string const localName = Config::LocalComputerNameUtf8();
                auto const summaries = m_host.state->GetClipboardHistorySummaries();
                size_t const cap = (std::min)(limit, (std::min)(summaries.size(), MiDisplay::EngineHistory::kMaxClipboardHistory));
                out.reserve(cap);
                for (size_t i = 0u; i < cap; ++i)
                {
                    auto const& h = summaries[i];
                    MiDisplay::EngineHistory::ClipboardEntry e{};
                    e.id = h.id;
                    e.canonicalId = MiDisplay::EngineHistory::FormatClipboardEntryId(h.id);
                    e.kind = h.kind.empty() ? (h.isImage ? "image" : "text") : h.kind;
                    e.isImage = h.isImage;
                    e.textPreview = h.textPreview;
                    e.peerName = h.local ? localName : (h.peerName.empty() ? activePeerName : h.peerName);
                    e.local = h.local;
                    e.armed = h.armed;
                    e.previewOnly = h.previewOnly;
                    e.receivedEpochSec = h.receivedEpochSec;
                    if (h.thumbnail.size() <= MiDisplay::EngineHistory::kMaxThumbnailBytes)
                    {
                        e.thumbnail = h.thumbnail;
                    }
                    out.push_back(std::move(e));
                }
                return out;
            }

            MiDisplay::ControlRpc::ActionOutcome SetClipboardEnabled(bool enabled) override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->SetClipboardSyncEnabled(enabled);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetClipboardPasteDir(std::string_view path) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const trimmed = TrimUtf8(path);
                if (trimmed.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Paste directory path required"));
                if (!Config::SetDefaultPasteDirectory(Util::Utf8ToWide(trimmed)))
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to save default paste directory"));
                m_host.state->ReloadClipboardSyncPrefs();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome PasteArmedRemoteFiles(std::optional<std::string_view> destDir) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (destDir.has_value())
                {
                    std::string const trimmed = TrimUtf8(*destDir);
                    if (!trimmed.empty())
                    {
                        // One-shot destination override: NEVER mutate persistent default paste directory!
                        m_host.state->PasteRemoteFilesToDirectory(Util::Utf8ToWide(trimmed));
                        return ActionOutcome::Ok();
                    }
                }
                m_host.state->PasteRemoteFilesToDefault();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome DiscardArmedRemoteFiles() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->DismissRemoteFileIndex();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CopyClipboardHistoryItem(uint32_t entryId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const ok = m_host.state->CopyClipboardHistoryEntry(entryId);
                return ok ? ActionOutcome::Ok() : ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Clipboard history entry not copyable or not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome ClearClipboardHistory() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->ClearClipboardHistory();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome OpenClipboardPasteDir(std::optional<std::string_view> path) override
            {
                using namespace MiDisplay::ControlRpc;
                if (m_host.daemonMode_ && !m_host.IsUiConnected())
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "Cannot open Explorer in headless --daemon mode"));
                std::wstring dirW = (path && !TrimUtf8(*path).empty())
                    ? Util::Utf8ToWide(TrimUtf8(*path))
                    : Config::DefaultPasteDirectory();
                if (dirW.empty()) dirW = ClipboardAndFileSync::DefaultPasteDirectoryPath();
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(dirW), ec);
                ClipboardAndFileSync::OpenFolderAndSelectPath(L"", dirW);
                PeerProtocol::Json::Object res;
                res["path"] = PeerProtocol::Json::Value(Util::WideToUtf8(dirW));
                return ActionOutcome::Ok(std::move(res));
            }

            // --- Phase 2: transfer.* domain ---
            std::vector<MiDisplay::EngineHistory::TransferEntry> ListTransfers(bool includeFinished) const override
            {
                if (m_host.state)
                {
                    m_host.ObserveEngineTransferHistory(m_host.state->Snapshot());
                }
                return m_host.engineHistory_.ListTransfers(includeFinished);
            }

            MiDisplay::ControlRpc::ActionOutcome PauseTransfer(std::string_view transferId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto slot = MiDisplay::EngineHistory::ParseTransferSlotId(transferId);
                if (!slot) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid transfer_id"));
                m_host.state->PauseFileTransfer(*slot);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ResumeTransfer(std::string_view transferId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto slot = MiDisplay::EngineHistory::ParseTransferSlotId(transferId);
                if (!slot) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid transfer_id"));
                m_host.state->ResumeFileTransfer(*slot);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CancelTransfer(std::string_view transferId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto slot = MiDisplay::EngineHistory::ParseTransferSlotId(transferId);
                if (!slot) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid transfer_id"));
                m_host.state->CancelFileTransfer(*slot);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome DismissTransfer(std::string_view transferId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto slot = MiDisplay::EngineHistory::ParseTransferSlotId(transferId);
                (void)m_host.engineHistory_.DismissTransfer(transferId);
                if (slot) m_host.state->DismissTransferCapsule(*slot);
                m_host.QueuePublish();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome RevealTransfer(std::string_view transferId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (m_host.daemonMode_ && !m_host.IsUiConnected())
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "Cannot open Explorer in headless --daemon mode"));
                auto paths = m_host.engineHistory_.FindRevealPaths(transferId);
                if (!paths) return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Transfer path unavailable"));
                ClipboardAndFileSync::OpenFolderAndSelectPath(Util::Utf8ToWide(paths->first), Util::Utf8ToWide(paths->second));
                return ActionOutcome::Ok();
            }

            // --- Phase 2: audio.* domain ---
            static AudioMixerCommandPayload MakeAudioPayload(
                AudioUiOp op, int val = 0, std::string_view t1 = {}, std::string_view t2 = {})
            {
                AudioMixerCommandPayload p{};
                p.op = op;
                p.value = val;
                CopyAsciiSafe(p.targetId, sizeof(p.targetId), t1);
                CopyAsciiSafe(p.secondaryId, sizeof(p.secondaryId), t2);
                return p;
            }

            MiDisplay::ControlRpc::AudioStatusInfo GetAudioStatus() const override
            {
                MiDisplay::ControlRpc::AudioStatusInfo info{};
                if (!m_host.state) return info;
                auto const snap = m_host.state->Snapshot();
                auto const offsets = Config::LoadAudioEndpointAcousticOffsets();
                info.showInPanel = snap.showAudioMixerInPanel;
                info.autoSpeakerAec = snap.autoSpeakerAecEnabled;
                info.aecCurrentlyActive = snap.aecCurrentlyActive;
                info.captureVolumeKeys = m_host.capture;
                info.volumeHookRunning = m_host.keys.Running();
                info.routingMode = (snap.audioRoutingMode == AudioRoutingMode::AlwaysControlCursorMonitor)
                    ? "always_cursor_monitor" : "follow_active_output";
                info.viewMode = Config::LegacyExportDetail::RouterViewModeToName(static_cast<uint32_t>(snap.audioViewMode));
                info.routerExpanded = snap.audioRouterExpanded;
                info.micExpanded = snap.audioMicExpanded;
                info.expandedColumn = Config::LegacyExportDetail::ExpandedColumnToName(snap.audioExpandedColumn);
                info.focusedOutputId = BoundedAsciiString(snap.audioFocusedOutputId);
                info.focusedMicId = BoundedAsciiString(snap.focusedMicGlobalId);
                info.activeMicLevelPermille = snap.audioActiveMicLevelPermille;
                info.virtualMicName = BoundedAsciiString(snap.localVirtualMicName);
                info.micHint = BoundedAsciiString(snap.audioMicHint);

                int const hCount = (std::min)(snap.audioHostCount, MaxAudioHosts);
                std::vector<std::string> slotHostIds(static_cast<size_t>(hCount));
                std::string localAudioHostId;
                for (int i = 0; i < hCount; ++i)
                {
                    auto const& hs = snap.audioHosts[i];
                    MiDisplay::ControlRpc::AudioHostItem hi{};
                    hi.hostId = BoundedAsciiString(hs.hostId);
                    hi.id = "host:" + hi.hostId;
                    slotHostIds[static_cast<size_t>(i)] = hi.hostId;
                    if (hs.isLocal && localAudioHostId.empty()) localAudioHostId = hi.hostId;
                    hi.name = BoundedAsciiString(hs.name);
                    hi.shortName = BoundedAsciiString(hs.shortName);
                    hi.osLabel = BoundedAsciiString(hs.osLabel);
                    hi.volume = std::clamp(hs.volume, 0, 100);
                    hi.muted = hs.muted;
                    hi.receivesActiveMic = hs.receivesActiveMic;
                    hi.hasVirtualMicSink = hs.hasVirtualMicSink;
                    hi.local = hs.isLocal;
                    hi.online = hs.online;
                    info.hosts.push_back(std::move(hi));
                }

                int const oCount = (std::min)(snap.audioOutputCount, MaxAudioOutputs);
                std::vector<AudioMixer::CollapsedMasterOutputCandidate> masterCands;
                for (int i = 0; i < oCount; ++i)
                {
                    auto const& os = snap.audioOutputs[i];
                    MiDisplay::ControlRpc::AudioOutputItem oi{};
                    oi.globalId = BoundedAsciiString(os.globalId);
                    oi.id = "audio:" + oi.globalId;
                    oi.hostId = BoundedAsciiString(os.hostId);
                    oi.name = BoundedAsciiString(os.name);
                    oi.hostShortName = BoundedAsciiString(os.hostShortName);
                    oi.kind = MapAudioOutputKind(os.kind);
                    oi.volume = std::clamp(os.volume, 0, 100);
                    oi.muted = os.muted;
                    oi.online = os.online;
                    oi.focused = (!info.focusedOutputId.empty() && oi.globalId == info.focusedOutputId);
                    oi.suspendedByDisconnect = os.suspendedByDisconnect;
                    oi.defaultSystemOutput = os.isDefaultSystemOutput;
                    oi.local = (!localAudioHostId.empty() && oi.hostId == localAudioHostId);
                    for (int h = 0; h < hCount; ++h)
                    {
                        if ((os.routedHostsMask & (1u << h)) != 0u && !slotHostIds[static_cast<size_t>(h)].empty())
                        {
                            oi.routedHostIds.push_back("host:" + slotHostIds[static_cast<size_t>(h)]);
                        }
                    }
                    if (auto oIt = offsets.find(oi.globalId); oIt != offsets.end())
                    {
                        oi.acousticOffsetMs = oIt->second;
                    }
                    AudioMixer::CollapsedMasterOutputCandidate cand{};
                    cand.globalId = oi.globalId;
                    cand.displayName = oi.name;
                    cand.volume = static_cast<uint32_t>(oi.volume);
                    cand.muted = oi.muted;
                    cand.isOnline = oi.online;
                    cand.isSuspendedByDisconnect = oi.suspendedByDisconnect;
                    cand.hasEffectiveRoutes = !oi.routedHostIds.empty();
                    cand.isFocused = oi.focused;
                    cand.isDefaultSystemOutput = oi.defaultSystemOutput;
                    cand.isLocal = oi.local;
                    masterCands.push_back(std::move(cand));
                    info.outputs.push_back(std::move(oi));
                }
                auto const master = AudioMixer::SummarizeCollapsedMasterOutputs(masterCands);
                info.masterTitle = master.title;
                info.masterVolume = master.volume;
                info.masterMuted = master.muted;

                int const mCount = (std::min)(snap.audioMicCount, MaxAudioMics);
                for (int i = 0; i < mCount; ++i)
                {
                    auto const& ms = snap.audioMics[i];
                    MiDisplay::ControlRpc::AudioMicItem mi{};
                    mi.globalId = BoundedAsciiString(ms.globalId);
                    mi.id = "audio:" + mi.globalId;
                    mi.hostId = BoundedAsciiString(ms.hostId);
                    mi.name = BoundedAsciiString(ms.name);
                    mi.hostShortName = BoundedAsciiString(ms.hostShortName);
                    mi.volume = std::clamp(ms.volume, 0, 100);
                    mi.muted = ms.muted;
                    mi.active = ms.isActive;
                    mi.online = ms.online;
                    mi.focused = (!info.focusedMicId.empty() && mi.globalId == info.focusedMicId);
                    if (ms.isActive) info.activeMicGlobalId = mi.globalId;
                    info.mics.push_back(std::move(mi));
                }

                auto const tele = m_host.state->GetAudioSyncTelemetry();
                info.sync.backend = tele.backend;
                info.sync.mode = tele.mode;
                info.sync.codec = tele.codec;
                info.sync.secure = tele.secure;
                info.sync.clockSynced = tele.clockSynced;
                info.sync.clockOffsetUs = tele.clockOffsetUs;
                info.sync.syncErrorUs = tele.syncErrorUs;
                info.sync.calibrationStatus = m_host.audioCalibrationStatus_;
                info.sync.hint = BoundedAsciiString(snap.audioSyncHint);
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome RescanAudioDevices() override
            {
                if (!m_host.state) return MiDisplay::ControlRpc::ActionOutcome::Fail(
                    MiDisplay::ControlRpc::RpcError::Make(MiDisplay::ControlRpc::kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                m_host.state->RescanVirtualMic();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CalibrateAudioEndpoint(std::optional<std::string_view> endpointId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const rawId = endpointId.has_value()
                    ? std::string(StripCanonicalEntityPrefix(*endpointId, "audio:"))
                    : std::string{};
                if (!m_host.state->StartAcousticChirpCalibration(rawId))
                {
                    m_host.audioCalibrationStatus_ = "failed";
                    return ActionOutcome::Fail(RpcError::Make(kErrHardwareFailed, "HARDWARE_FAILED", "Acoustic chirp calibration could not start"));
                }
                m_host.audioCalibrationStatus_ = "running";
                m_host.audioCalibrationStartedAt_ = GetTickCount64();
                if (m_host.HostWindow()) SetTimer(m_host.HostWindow(), AudioCalibrateTimer, 150, nullptr);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome DisconnectAudioOutput(std::string_view endpointId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const rawId(StripCanonicalEntityPrefix(endpointId, "audio:"));
                if (rawId.empty()) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "endpoint_id required"));
                m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::DisconnectAllOutputRoutes, 0, rawId));
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioRoute(
                std::string_view sourceId,
                std::string_view targetId,
                bool enabled) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const srcEntity(StripAudioEntityPrefix(sourceId));
                std::string const dstEntity(StripAudioEntityPrefix(targetId));
                std::string const srcHost(StripAudioHostIdPrefix(sourceId));
                std::string const dstHost(StripAudioHostIdPrefix(targetId));
                if (srcEntity.empty() || dstEntity.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "source_id and target_id required"));
                auto const status = GetAudioStatus();

                auto toggleMicReceiver = [&](std::string const& micGlobalId, std::string const& hostId) -> ActionOutcome {
                    for (auto const& h : status.hosts)
                    {
                        if (h.hostId == hostId)
                        {
                            if (h.receivesActiveMic != enabled)
                            {
                                m_host.state->HandleAudioMixerCommand(
                                    MakeAudioPayload(AudioUiOp::ToggleMicReceiver, 0, micGlobalId, h.hostId));
                            }
                            return ActionOutcome::Ok();
                        }
                    }
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Target audio host not found"));
                };

                // Case 1: canonical mic -> host routing
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == srcEntity)
                    {
                        return toggleMicReceiver(mic.globalId, dstHost);
                    }
                }
                // Case 2: reverse host -> mic routing (interop with callers ordering host first)
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == dstEntity)
                    {
                        return toggleMicReceiver(mic.globalId, srcHost);
                    }
                }
                // Case 3: canonical host -> output routing
                m_host.state->HandleAudioMixerCommand(
                    MakeAudioPayload(AudioUiOp::SetOutputHostRoute, enabled ? 1 : 0, dstEntity, srcHost));
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioVolume(std::string_view targetId, int volume) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                int const clamped = std::clamp(volume, 0, 100);
                if (IsAudioMasterTarget(targetId))
                {
                    m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SetMasterOutputVolume, clamped));
                    return ActionOutcome::Ok();
                }
                if (HasAudioHostPrefix(targetId))
                {
                    std::string const hostRaw(StripAudioHostIdPrefix(targetId));
                    m_host.state->HandleAudioMixerCommand(
                        MakeAudioPayload(AudioUiOp::SetHostVolume, std::clamp(clamped, 1, 100), hostRaw));
                    return ActionOutcome::Ok();
                }
                std::string const rawAudio(StripAudioEntityPrefix(targetId));
                auto const status = GetAudioStatus();
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == rawAudio)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SetMicVolume, clamped, rawAudio));
                        return ActionOutcome::Ok();
                    }
                }
                for (auto const& out : status.outputs)
                {
                    if (out.globalId == rawAudio)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SetOutputVolume, clamped, rawAudio));
                        return ActionOutcome::Ok();
                    }
                }
                std::string const hostRaw(StripAudioHostIdPrefix(targetId));
                for (auto const& h : status.hosts)
                {
                    if (h.hostId == hostRaw)
                    {
                        m_host.state->HandleAudioMixerCommand(
                            MakeAudioPayload(AudioUiOp::SetHostVolume, std::clamp(clamped, 1, 100), h.hostId));
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Audio target not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioMute(std::string_view targetId, bool muted) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto const status = GetAudioStatus();
                if (IsAudioMasterTarget(targetId))
                {
                    if (status.masterMuted != muted)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleMasterOutputMute));
                    }
                    return ActionOutcome::Ok();
                }
                if (HasAudioHostPrefix(targetId))
                {
                    std::string const hostRaw(StripAudioHostIdPrefix(targetId));
                    for (auto const& h : status.hosts)
                    {
                        if (h.hostId == hostRaw)
                        {
                            if (h.muted != muted)
                            {
                                m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleHostMute, 0, hostRaw));
                            }
                            return ActionOutcome::Ok();
                        }
                    }
                    return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Audio host not found"));
                }
                std::string const rawAudio(StripAudioEntityPrefix(targetId));
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == rawAudio)
                    {
                        if (mic.muted != muted)
                        {
                            m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleMicMute, 0, rawAudio));
                        }
                        return ActionOutcome::Ok();
                    }
                }
                for (auto const& out : status.outputs)
                {
                    if (out.globalId == rawAudio)
                    {
                        if (out.muted != muted)
                        {
                            m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleOutputMute, 0, rawAudio));
                        }
                        return ActionOutcome::Ok();
                    }
                }
                std::string const hostRaw(StripAudioHostIdPrefix(targetId));
                for (auto const& h : status.hosts)
                {
                    if (h.hostId == hostRaw)
                    {
                        if (h.muted != muted)
                        {
                            m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleHostMute, 0, h.hostId));
                        }
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Audio target not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioFocus(std::string_view targetId) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                std::string const rawAudio(StripCanonicalEntityPrefix(targetId, "audio:"));
                auto const status = GetAudioStatus();
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == rawAudio)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SelectActiveMic, 0, rawAudio));
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SelectFocusedMic, 0, rawAudio));
                        return ActionOutcome::Ok();
                    }
                }
                for (auto const& out : status.outputs)
                {
                    if (out.globalId == rawAudio)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SelectFocusedOutput, 0, rawAudio));
                        return ActionOutcome::Ok();
                    }
                }
                return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Audio endpoint not found"));
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioOptions(
                MiDisplay::ControlRpc::AudioOptionsUpdate const& opts) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (opts.aec.has_value()) m_host.state->SetAutoSpeakerAec(*opts.aec);
                if (opts.captureKeys.has_value())
                {
                    Config::SetCaptureVolumeKeys(*opts.captureKeys);
                    (void)m_host.SetCapture(*opts.captureKeys);
                }
                if (opts.routingMode.has_value())
                {
                    if (*opts.routingMode == "always_cursor_monitor")
                        m_host.state->SetAudioRoutingMode(AudioVolumeRoutingMode::AlwaysControlCursorMonitor);
                    else if (*opts.routingMode == "follow_active_output")
                        m_host.state->SetAudioRoutingMode(AudioVolumeRoutingMode::FollowActiveOutputDevice);
                    else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid audio routing_mode"));
                }
                if (opts.viewMode.has_value())
                {
                    if (*opts.viewMode == "tape") m_host.state->SetAudioRouterViewMode(0);
                    else if (*opts.viewMode == "matrix") m_host.state->SetAudioRouterViewMode(1);
                    else if (*opts.viewMode == "dial") m_host.state->SetAudioRouterViewMode(2);
                    else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid audio view_mode"));
                }
                if (opts.showInPanel.has_value()) m_host.state->SetShowAudioMixerInPanel(*opts.showInPanel);
                if (opts.routerExpanded.has_value()) m_host.state->SetAudioRouterExpanded(*opts.routerExpanded);
                if (opts.micExpanded.has_value()) m_host.state->SetAudioMicExpanded(*opts.micExpanded);
                if (opts.expandedColumn.has_value())
                {
                    if (opts.expandedColumn->empty()) m_host.state->SetAudioExpandedColumn(-1);
                    else if (*opts.expandedColumn == "mic") m_host.state->SetAudioExpandedColumn(0);
                    else if (*opts.expandedColumn == "hosts") m_host.state->SetAudioExpandedColumn(1);
                    else if (*opts.expandedColumn == "outputs") m_host.state->SetAudioExpandedColumn(2);
                    else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid expanded_column"));
                }
                if (opts.offsetMs.has_value())
                {
                    std::string const epId = opts.endpointId.has_value()
                        ? std::string(StripCanonicalEntityPrefix(*opts.endpointId, "audio:"))
                        : Config::GetAudioFocusedOutputId();
                    if (epId.empty())
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "endpoint_id required for offset_ms"));
                    if (!m_host.state->SetAudioEndpointAcousticOffsetMs(epId, *opts.offsetMs))
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid acoustic offset_ms"));
                }
                return ActionOutcome::Ok();
            }

            // --- Phase 2: hotkey.* domain ---
            MiDisplay::ControlRpc::HotkeyListInfo GetHotkeys() const override
            {
                MiDisplay::ControlRpc::HotkeyListInfo info{};
                info.captureBrightnessKeys = m_host.brightnessKeysEnabled_;
                auto const cfg = m_host.state ? m_host.state->HotkeyConfig() : Config::LoadHotkeys();
                auto const reg = m_host.hotkeys.RegistrationStatus();
                auto const kvmCfg = Config::LoadSoftKvmConfig();
                info.brightnessTarget = FormatControlTargetCanonical(cfg.brightnessTarget);
                info.inputSwitchTarget = FormatControlTargetCanonical(cfg.inputSwitchTarget);
                info.volumeTarget = FormatControlTargetCanonical(cfg.volumeTarget);

                info.slots.push_back(MiDisplay::ControlRpc::HotkeySlotInfo{
                    "kvm_toggle",
                    MiDisplay::ControlRpc::FormatCanonicalHotkeyCombo(
                        SoftKvmModsToWin32Mods(kvmCfg.toggleModMask), kvmCfg.toggleVk),
                    kvmCfg.enabled,
                    ""
                });

                struct SlotMapping
                {
                    char const* name;
                    Hotkeys::HotkeyAction action;
                    std::string target;
                };
                std::array<SlotMapping, 6> const mappings = {{
                    { "brightness_up", Hotkeys::HotkeyAction::BrightnessUp, info.brightnessTarget },
                    { "brightness_down", Hotkeys::HotkeyAction::BrightnessDown, info.brightnessTarget },
                    { "input_dp", Hotkeys::HotkeyAction::SwitchDp, info.inputSwitchTarget },
                    { "input_hdmi1", Hotkeys::HotkeyAction::SwitchHdmi1, info.inputSwitchTarget },
                    { "input_hdmi2", Hotkeys::HotkeyAction::SwitchHdmi2, info.inputSwitchTarget },
                    { "input_usbc", Hotkeys::HotkeyAction::SwitchUsbc, info.inputSwitchTarget },
                }};
                for (auto const& m : mappings)
                {
                    auto const b = cfg.Binding(m.action);
                    info.slots.push_back(MiDisplay::ControlRpc::HotkeySlotInfo{
                        m.name,
                        b ? MiDisplay::ControlRpc::FormatCanonicalHotkeyCombo(b->modifiers, b->vk) : std::string{},
                        m_host.hotkeys.IsRunning() && reg[Hotkeys::HotkeyActionIndex(m.action)],
                        m.target
                    });
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome SetHotkey(
                std::string_view slot,
                std::optional<std::string_view> combo,
                std::optional<std::string_view> target) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                if (slot == "kvm_toggle")
                {
                    if (!combo || combo->empty())
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "combo required for kvm_toggle"));
                    auto parsed = ParseCanonicalHotkeyCombo(*combo);
                    if (!parsed) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid hotkey combo"));
                    uint32_t const kvmMods = Win32ModsToSoftKvmMods(parsed->win32Modifiers);
                    if (!SoftKvm::ValidateToggleHotkey(kvmMods, static_cast<uint16_t>(parsed->vk)))
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Unsupported KVM toggle hotkey"));
                    auto kvmCfg = Config::LoadSoftKvmConfig();
                    kvmCfg.toggleModMask = kvmMods;
                    kvmCfg.toggleVk = static_cast<uint16_t>(parsed->vk);
                    if (!Config::SaveSoftKvmConfig(kvmCfg))
                        return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to save KVM hotkey"));
                    m_host.state->ReloadSoftKvmConfig();
                    return ActionOutcome::Ok();
                }

                std::optional<Hotkeys::HotkeyAction> action;
                if (slot == "brightness_up") action = Hotkeys::HotkeyAction::BrightnessUp;
                else if (slot == "brightness_down") action = Hotkeys::HotkeyAction::BrightnessDown;
                else if (slot == "input_dp") action = Hotkeys::HotkeyAction::SwitchDp;
                else if (slot == "input_hdmi1") action = Hotkeys::HotkeyAction::SwitchHdmi1;
                else if (slot == "input_hdmi2") action = Hotkeys::HotkeyAction::SwitchHdmi2;
                else if (slot == "input_usbc") action = Hotkeys::HotkeyAction::SwitchUsbc;
                else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Unknown hotkey slot: " + std::string(slot)));

                auto cfg = m_host.state->HotkeyConfig();
                if (combo && !combo->empty())
                {
                    auto parsed = ParseCanonicalHotkeyCombo(*combo);
                    if (!parsed) return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid hotkey combo"));
                    if (IsOsReservedBrightnessHotkey(parsed->win32Modifiers, parsed->vk))
                        return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "OS-reserved hotkey combination"));
                    auto binding = Hotkeys::HotkeyBinding::MakeValid(parsed->vk, parsed->win32Modifiers);
                    if (!binding || !cfg.SetBinding(*action, binding))
                        return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "Invalid or conflicting hotkey"));
                    if (Hotkeys::IsBrightnessAction(*action))
                    {
                        m_host.PersistBrightnessKeysEnabled(true);
                    }
                }
                if (target && !target->empty())
                {
                    Hotkeys::ControlTargetConfig tc{};
                    if (!ParseControlTargetCanonical(*target, tc))
                        return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Invalid hotkey target"));
                    if (Hotkeys::IsBrightnessAction(*action)) cfg.brightnessTarget = tc;
                    else cfg.inputSwitchTarget = tc;
                }
                if (!Config::SaveHotkeys(cfg))
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to save hotkeys"));
                m_host.state->ReloadHotkeyConfig();
                m_host.ApplyActiveHotkeys();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ClearHotkey(std::string_view slot) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                auto cfg = m_host.state->HotkeyConfig();
                if (slot == "brightness_up") cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessUp);
                else if (slot == "brightness_down") cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessDown);
                else if (slot == "input_dp") cfg.ClearBinding(Hotkeys::HotkeyAction::SwitchDp);
                else if (slot == "input_hdmi1") cfg.ClearBinding(Hotkeys::HotkeyAction::SwitchHdmi1);
                else if (slot == "input_hdmi2") cfg.ClearBinding(Hotkeys::HotkeyAction::SwitchHdmi2);
                else if (slot == "input_usbc") cfg.ClearBinding(Hotkeys::HotkeyAction::SwitchUsbc);
                else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Cannot clear unknown or required slot: " + std::string(slot)));
                if (!Config::SaveHotkeys(cfg))
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to save hotkeys"));
                m_host.state->ReloadHotkeyConfig();
                m_host.ApplyActiveHotkeys();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ResetHotkeys(std::optional<std::string_view> slot) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                bool const resetAll = !slot.has_value() || slot->empty();
                if (resetAll || *slot == "kvm_toggle")
                {
                    auto kvmCfg = Config::LoadSoftKvmConfig();
                    kvmCfg.toggleModMask = SoftKvm::kDefaultToggleModMask;
                    kvmCfg.toggleVk = SoftKvm::kDefaultToggleVk;
                    (void)Config::SaveSoftKvmConfig(kvmCfg);
                    m_host.state->ReloadSoftKvmConfig();
                    if (!resetAll) return ActionOutcome::Ok();
                }
                if (resetAll)
                {
                    Hotkeys::HotkeyConfig def{};
                    (void)Config::SaveHotkeys(def);
                    m_host.state->ReloadHotkeyConfig();
                    m_host.ApplyActiveHotkeys();
                    return ActionOutcome::Ok();
                }
                return ClearHotkey(*slot);
            }

            // --- Phase 2: diag.* domain ---
            MiDisplay::ControlRpc::DiagReportInfo BuildDiagReport(bool) const override
            {
                MiDisplay::ControlRpc::DiagReportInfo info{};
                info.logDirectory = Util::WideToUtf8(MiDisplay::AppLogger::Shared().LogDirectory().wstring());
                info.totalLogBytes = MiDisplay::AppLogger::Shared().TotalLogSizeBytes();
                info.debugLogging = MiDisplay::AppLogger::Shared().IsDebugEnabled();
                if (m_host.state)
                {
                    info.markdown = m_host.state->BuildDiagnosticReportMarkdown();
                    auto const d = m_host.state->GetEngineDiagnostics();
                    info.coreAbiVersion = d.coreAbiVersion;
                    info.audioRustV3 = d.audioRustV3;
                    info.kvmRustV3 = d.kvmRustV3;
                    info.transferRustV3 = d.transferRustV3;
                    info.transferProtocolV3 = d.transferProtocolV3;
                    info.kvmPollingHz = d.kvmPollingHz;
                    info.peerConnected = d.peerConnected;
                    info.peerRttUs = d.peerRttUs;
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome ExportDiagReport(
                std::optional<std::string_view> outputPath,
                bool includeDisplayCompat) override
            {
                using namespace MiDisplay::ControlRpc;
                auto const report = BuildDiagReport(includeDisplayCompat);
                std::filesystem::path dest;
                if (outputPath.has_value() && !TrimUtf8(*outputPath).empty())
                {
                    dest = std::filesystem::path(Util::Utf8ToWide(TrimUtf8(*outputPath)));
                }
                else
                {
                    dest = std::filesystem::path(ClipboardAndFileSync::DefaultPasteDirectoryPath())
                        / L"MiDisplay-Diagnostic.log";
                }
                std::error_code ec;
                if (dest.has_parent_path()) std::filesystem::create_directories(dest.parent_path(), ec);
                bool const ok = MiDisplay::AppLogger::Shared().ExportCombinedLog(dest, report.markdown);
                if (!ok) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to export diagnostic log"));
                PeerProtocol::Json::Object res;
                res["exported"] = PeerProtocol::Json::Value(true);
                res["output_path"] = PeerProtocol::Json::Value(Util::WideToUtf8(dest.wstring()));
                return ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome ClearDiagLogs() override
            {
                MiDisplay::AppLogger::Shared().ClearLogs();
                if (m_host.state) m_host.state->OnDiagnosticLogsCleared();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome OpenDiagLogs() override
            {
                using namespace MiDisplay::ControlRpc;
                if (m_host.daemonMode_ && !m_host.IsUiConnected())
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "Cannot open Explorer in headless --daemon mode"));
                auto const dir = MiDisplay::AppLogger::Shared().LogDirectory();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                PeerProtocol::Json::Object res;
                res["log_dir"] = PeerProtocol::Json::Value(Util::WideToUtf8(dir.wstring()));
                return ActionOutcome::Ok(std::move(res));
            }

            // --- Phase 2: update.* domain ---
            MiDisplay::ControlRpc::UpdateStatusInfo GetUpdateStatus() const override
            {
                MiDisplay::ControlRpc::UpdateStatusInfo info{};
                info.currentVersion = MIDISPLAY_VERSION_STR;
                info.availableVersion = m_host.updateState_.version;
                info.progress = m_host.updateState_.progress;
                info.errorMessage = m_host.updateState_.errorMessage;
                switch (m_host.updateState_.phase)
                {
                case UpdatePhase::Checking: info.phase = "checking"; break;
                case UpdatePhase::UpToDate: info.phase = "up_to_date"; break;
                case UpdatePhase::Available: info.phase = "available"; break;
                case UpdatePhase::Downloading: info.phase = "downloading"; break;
                case UpdatePhase::Installing: info.phase = "installing"; break;
                case UpdatePhase::Failed: info.phase = "failed"; break;
                default: info.phase = "idle"; break;
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome CheckForUpdates() override
            {
                m_host.StartUpdateCheck();
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome InstallUpdate(bool) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.latestRelease_.has_value())
                    return ActionOutcome::Fail(RpcError::Make(kErrConflict, "CONFLICT", "No available update; run update.check first"));
                m_host.StartUpdateDownloadAndInstall();
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CancelUpdate() override
            {
                if (m_host.updateCancelFlag_) m_host.updateCancelFlag_->store(true);
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            // --- Phase 2: agent.* domain (STRICT Spec §4.2 non-escalation!) ---
            MiDisplay::ControlRpc::AgentStatusInfo GetAgentStatus() const override
            {
                MiDisplay::ControlRpc::AgentStatusInfo info{};
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                MdCoreSnapshotPod pod{};
                if (bridge && bridge->ReadSnapshotPod(pod))
                {
                    info.runtimeAvailable = true;
                    auto const& ag = pod.active_agent_session;
                    switch (ag.auth_level)
                    {
                    case MD_AGENT_AUTH_OBSERVE_ONLY: info.authLevel = "observe"; break;
                    case MD_AGENT_AUTH_INTERACTIVE: info.authLevel = "interactive"; break;
                    default: info.authLevel = "off"; break;
                    }
                    switch (ag.state)
                    {
                    case MD_AGENT_OBSERVE_ONLY: info.sessionState = "observe_only"; break;
                    case MD_AGENT_ACTIVE: info.sessionState = "active"; break;
                    case MD_AGENT_PAUSED_BY_HUMAN: info.sessionState = "paused_by_human"; break;
                    case MD_AGENT_AWAITING_CONFIRM: info.sessionState = "awaiting_confirm"; break;
                    default: info.sessionState = "idle"; break;
                    }
                    info.actionCount = ag.action_count;
                    info.agentName = BoundedAsciiString(ag.agent_name);
                    info.targetHostId = BoundedAsciiString(ag.target_host_id);
                    info.targetDisplayKey = BoundedAsciiString(ag.target_display_key);
                }
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome SetAgentOff(std::optional<std::string_view>) override
            {
                using namespace MiDisplay::ControlRpc;
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                if (!bridge || !bridge->IsInitialized()) return ActionOutcome::Ok();
                MdStatus const st = bridge->DispatchIntent(
                    MD_INTENT_AGENT_SET_AUTH_LEVEL,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_SYSTEM) | MD_INTENT_FLAG_CLI_ORIGIN,
                    {},
                    static_cast<int64_t>(MD_AGENT_AUTH_OFF));
                return (st == MD_OK) ? ActionOutcome::Ok()
                    : ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to downgrade agent auth level to off"));
            }

            MiDisplay::ControlRpc::ActionOutcome PauseAgent(std::optional<std::string_view>) override
            {
                using namespace MiDisplay::ControlRpc;
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                if (!bridge || !bridge->IsInitialized()) return ActionOutcome::Ok();
                MdStatus const st = bridge->DispatchIntent(
                    MD_INTENT_AGENT_PAUSE_SESSION,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_SYSTEM) | MD_INTENT_FLAG_CLI_ORIGIN);
                return (st == MD_OK) ? ActionOutcome::Ok()
                    : ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to pause agent session"));
            }

            MiDisplay::ControlRpc::ActionOutcome RevokeAgent(std::optional<std::string_view>) override
            {
                using namespace MiDisplay::ControlRpc;
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                if (!bridge || !bridge->IsInitialized()) return ActionOutcome::Ok();
                MdStatus const st = bridge->DispatchIntent(
                    MD_INTENT_AGENT_REVOKE_SESSION,
                    static_cast<uint32_t>(MD_INTENT_ORIGIN_SYSTEM) | MD_INTENT_FLAG_CLI_ORIGIN);
                return (st == MD_OK) ? ActionOutcome::Ok()
                    : ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to revoke agent session"));
            }

            MiDisplay::ControlRpc::ActionOutcome RequestAgentElevation(
                std::string_view targetLevel,
                bool resumeOnly) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!resumeOnly && targetLevel != "observe" && targetLevel != "observe_only" && targetLevel != "interactive")
                {
                    return ActionOutcome::Fail(RpcError::Make(
                        kErrInvalidParams, "INVALID_PARAMS",
                        "target_level must be 'observe', 'observe_only', or 'interactive'"));
                }
                // STRICT Spec §4.2: NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED or directly elevate
                // from RPC/CLI (`--yes` CANNOT bypass out-of-band human confirmation).
                PeerProtocol::Json::Object details;
                details["action"] = PeerProtocol::Json::Value(resumeOnly ? "resume" : "elevation");
                if (!targetLevel.empty()) details["target_level"] = PeerProtocol::Json::Value(std::string(targetLevel));
                details["out_of_band_required"] = PeerProtocol::Json::Value(true);
                return ActionOutcome::Fail(RpcError::Make(
                    kErrPermissionDenied,
                    "HUMAN_CONFIRM_REQUIRED",
                    "Agent elevation/resume requires out-of-band physical human confirmation and cannot be granted via CLI/RPC",
                    std::move(details)));
            }

            MiDisplay::ControlRpc::ActionOutcome ExportAgentAudit(std::optional<std::string_view> outputPath) override
            {
                using namespace MiDisplay::ControlRpc;
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                if (!bridge || !bridge->IsInitialized())
                    return ActionOutcome::Fail(RpcError::Make(kErrEngineUnavailable, "IPC_UNAVAILABLE", "Rust agent runtime unavailable"));
                std::string jsonl;
                if (!bridge->ExportAuditJsonl(jsonl))
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to export agent audit JSONL"));
                PeerProtocol::Json::Object res;
                if (outputPath.has_value() && !TrimUtf8(*outputPath).empty())
                {
                    std::filesystem::path dest(Util::Utf8ToWide(TrimUtf8(*outputPath)));
                    std::error_code ec;
                    if (dest.has_parent_path()) std::filesystem::create_directories(dest.parent_path(), ec);
                    std::ofstream ofs(dest, std::ios::binary | std::ios::trunc);
                    if (!ofs) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Unable to write agent audit file"));
                    ofs.write(jsonl.data(), static_cast<std::streamsize>(jsonl.size()));
                    res["output_path"] = PeerProtocol::Json::Value(Util::WideToUtf8(dest.wstring()));
                }
                else
                {
                    res["jsonl"] = PeerProtocol::Json::Value(jsonl);
                }
                res["bytes"] = PeerProtocol::Json::Value(static_cast<int64_t>(jsonl.size()));
                return ActionOutcome::Ok(std::move(res));
            }

            MiDisplay::ControlRpc::ActionOutcome VerifyAgentAudit(
                std::optional<std::string_view> jsonlContent,
                std::optional<std::string_view> inputPath) override
            {
                using namespace MiDisplay::ControlRpc;
                auto* bridge = m_host.state ? m_host.state->SynergyBridge() : nullptr;
                if (!bridge || !bridge->IsInitialized())
                    return ActionOutcome::Fail(RpcError::Make(kErrEngineUnavailable, "IPC_UNAVAILABLE", "Rust agent runtime unavailable"));
                std::string jsonl;
                if (jsonlContent.has_value())
                {
                    jsonl.assign(jsonlContent->data(), jsonlContent->size());
                }
                else if (inputPath.has_value() && !TrimUtf8(*inputPath).empty())
                {
                    std::ifstream ifs(std::filesystem::path(Util::Utf8ToWide(TrimUtf8(*inputPath))), std::ios::binary);
                    if (!ifs) return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Unable to read audit JSONL file"));
                    std::ostringstream ss;
                    ss << ifs.rdbuf();
                    jsonl = ss.str();
                }
                else if (!bridge->ExportAuditJsonl(jsonl))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "Failed to read live agent audit JSONL"));
                }
                uint32_t validCount = 0u;
                bool const valid = bridge->VerifyAuditJsonl(jsonl, validCount);
                uint64_t tailSeq = 0u;
                std::string tailHash;
                size_t pos = jsonl.size();
                while (pos > 0u && (jsonl[pos - 1u] == '\n' || jsonl[pos - 1u] == '\r')) --pos;
                if (pos > 0u)
                {
                    size_t const lineStart = jsonl.rfind('\n', pos - 1u);
                    std::string_view const lastLine(
                        jsonl.data() + (lineStart == std::string::npos ? 0u : lineStart + 1u),
                        pos - (lineStart == std::string::npos ? 0u : lineStart + 1u));
                    if (auto parsed = PeerProtocol::Json::Parse(lastLine); parsed && parsed->IsObject())
                    {
                        if (auto const* seq = parsed->Get("seq"); seq && seq->IsInt())
                            tailSeq = static_cast<uint64_t>(seq->AsInt64(0));
                        if (auto const* h = parsed->Get("hash_hex"); h && h->IsString())
                            tailHash = h->AsString();
                        else if (auto const* h2 = parsed->Get("entry_hash"); h2 && h2->IsString())
                            tailHash = h2->AsString();
                    }
                }
                PeerProtocol::Json::Object res;
                res["valid"] = PeerProtocol::Json::Value(valid);
                res["entries"] = PeerProtocol::Json::Value(static_cast<int64_t>(validCount));
                res["tail_seq"] = PeerProtocol::Json::Value(static_cast<int64_t>(tailSeq));
                res["tail_hash"] = PeerProtocol::Json::Value(tailHash);
                return ActionOutcome::Ok(std::move(res));
            }

        private:
            TrayHost& m_host;
        };

        static int32_t OnControlRpcDispatchStatic(
            void* userData,
            uint8_t channel,
            uint8_t effectiveActor,
            uint32_t /*intentFlags*/,
            uint32_t peerPid,
            char const* methodUtf8,
            uint8_t const* paramsJsonPtr,
            size_t paramsJsonLen,
            MdByteSlice* outResponseJson)
        {
            auto* self = static_cast<TrayHost*>(userData);
            if (!self || !methodUtf8 || self->shuttingDown_.load(std::memory_order_acquire))
            {
                return MiDisplay::ControlRpc::kErrEngineUnavailable;
            }

            std::string method(methodUtf8);
            std::string paramsJson;
            if (paramsJsonPtr != nullptr && paramsJsonLen > 0u)
            {
                paramsJson.assign(reinterpret_cast<char const*>(paramsJsonPtr), paramsJsonLen);
            }

            struct PendingRpcCall
            {
                std::promise<int32_t> promise;
                std::atomic<bool> completed{ false };
                ~PendingRpcCall()
                {
                    if (!completed.exchange(true, std::memory_order_acq_rel))
                    {
                        promise.set_value(MiDisplay::ControlRpc::kErrEngineUnavailable);
                    }
                }
            };

            auto call = std::make_shared<PendingRpcCall>();
            auto fut = call->promise.get_future();
            auto weak = self->weak_from_this();

            bool const posted = self->callbacks->Post(
                [weak, call, channel, effectiveActor, peerPid,
                 method = std::move(method), paramsJson = std::move(paramsJson), outResponseJson]() {
                    int32_t rc = MiDisplay::ControlRpc::kErrEngineUnavailable;
                    if (auto locked = weak.lock(); locked && locked->controlRpc_
                        && !locked->shuttingDown_.load(std::memory_order_acquire))
                    {
                        rc = MiDisplay::DispatchMethodToMdByteSlice(
                            *locked->controlRpc_,
                            channel,
                            effectiveActor,
                            peerPid,
                            method,
                            paramsJson,
                            outResponseJson);
                    }
                    if (!call->completed.exchange(true, std::memory_order_acq_rel))
                    {
                        call->promise.set_value(rc);
                    }
                });
            if (!posted)
            {
                return MiDisplay::ControlRpc::kErrEngineUnavailable;
            }
            return fut.get();
        }

        static void OnControlConfigReloadStatic(
            void* userData,
            uint8_t ok,
            uint8_t const* payloadJsonPtr,
            size_t payloadJsonLen)
        {
            auto* self = static_cast<TrayHost*>(userData);
            if (!self || self->shuttingDown_.load(std::memory_order_acquire)) return;
            std::string payload;
            if (payloadJsonPtr != nullptr && payloadJsonLen > 0u)
            {
                payload.assign(reinterpret_cast<char const*>(payloadJsonPtr), payloadJsonLen);
            }
            auto weak = self->weak_from_this();
            (void)self->callbacks->Post([weak, ok, payload = std::move(payload)]() {
                if (auto locked = weak.lock(); locked && !locked->shuttingDown_.load(std::memory_order_acquire))
                {
                    locked->HandleControlConfigReload(ok != 0u, payload);
                }
            });
        }

        static void OnControlLogStatic(void*, uint8_t level, char const* domain, char const* msg)
        {
            std::string text = std::string("[") + (domain ? domain : "control") + "] " + (msg ? msg : "");
            if (level >= 3u) MiDisplay::AppLogger::Shared().Error(text, MiDisplay::LogCategory::App);
            else if (level == 2u) MiDisplay::AppLogger::Shared().Warn(text, MiDisplay::LogCategory::App);
            else if (level == 0u) MiDisplay::AppLogger::Shared().Debug(text, MiDisplay::LogCategory::App);
            else MiDisplay::AppLogger::Shared().Info(text, MiDisplay::LogCategory::App);
        }

        void PersistBrightnessKeysEnabled(bool enabled)
        {
            brightnessKeysEnabled_ = enabled;
            brightnessKeysConfiguredInToml_ = true;
            if (controlHost_)
            {
                std::string const json = enabled
                    ? R"({"hotkeys.capture_brightness_keys":true})"
                    : R"({"hotkeys.capture_brightness_keys":false})";
                (void)controlHost_->ConfigSetJson(json, false);
                (void)controlHost_->ConfigFlush();
            }
        }

        void SyncUiStateFromConfigValue(PeerProtocol::Json::Value const& cfgVal)
        {
            if (auto const* ui = cfgVal.Get("ui"); ui && ui->IsObject())
            {
                if (auto const* v = ui->Get("theme"); v && v->IsString() && !v->AsString().empty())
                    uiTheme_ = v->AsString();
                if (auto const* v = ui->Get("appearance"); v && v->IsString() && !v->AsString().empty())
                    uiAppearance_ = v->AsString();
                if (auto const* v = ui->Get("emboss_depth"); v && v->IsInt())
                    uiEmbossDepth_ = static_cast<uint8_t>(std::clamp<int64_t>(v->AsInt64(50), 0, 100));
                if (auto const* v = ui->Get("show_hud"); v && v->IsBool())
                    hudEnabled_ = v->AsBool();
                if (auto const* v = ui->Get("notify_files"); v && v->IsBool())
                    filesNoticeEnabled_ = v->AsBool();
                if (auto const* v = ui->Get("notify_devices"); v && v->IsBool())
                    devicesNoticeEnabled_ = v->AsBool();
                if (auto const* panel = ui->Get("panel"); panel && panel->IsObject())
                {
                    if (auto const* v = panel->Get("show_display_card"); v && v->IsBool())
                        showDisplayCard_ = v->AsBool();
                    if (auto const* v = panel->Get("show_picture_controls"); v && v->IsBool())
                        showPictureControls_ = v->AsBool();
                    if (auto const* v = panel->Get("show_display_power"); v && v->IsBool())
                        showDisplayPower_ = v->AsBool();
                    if (auto const* v = panel->Get("show_topology_rebuild"); v && v->IsBool())
                        showTopologyRebuild_ = v->AsBool();
                    if (auto const* v = panel->Get("show_audio_mixer"); v && v->IsBool())
                        showAudioMixer_ = v->AsBool();
                }
            }
            if (auto const* hk = cfgVal.Get("hotkeys"); hk && hk->IsObject())
            {
                if (auto const* v = hk->Get("capture_brightness_keys"); v && v->IsBool())
                {
                    brightnessKeysEnabled_ = v->AsBool();
                    brightnessKeysConfiguredInToml_ = true;
                }
            }
        }

        void SyncUiStateFromControlHost()
        {
            if (!controlHost_) return;
            if (auto raw = controlHost_->ConfigGetJson(std::nullopt))
            {
                if (auto parsed = PeerProtocol::Json::Parse(*raw))
                {
                    SyncUiStateFromConfigValue(*parsed);
                }
            }
        }

        void HandleControlConfigReload(bool ok, std::string const& payloadJson)
        {
            if (!ok)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "External config.toml reload rejected (file left untouched): " + payloadJson,
                    MiDisplay::LogCategory::App);
                return;
            }
            if (auto parsed = PeerProtocol::Json::Parse(payloadJson); parsed && parsed->IsObject())
            {
                if (auto const* cfg = parsed->Get("config"); cfg && cfg->IsObject())
                {
                    SyncUiStateFromConfigValue(*cfg);
                    if (auto const* d = cfg->Get("daemon"); d && d->IsObject())
                    {
                        if (auto const* dbg = d->Get("debug_logging"); dbg && dbg->IsBool())
                        {
                            MiDisplay::AppLogger::Shared().SetDebugEnabled(dbg->AsBool());
                        }
                    }
                }
            }
            if (state)
            {
                state->DeviceChanged();
                state->ReloadHotkeyConfig();
                state->ReloadOffHostAutoDisconnectSetting();
                state->ReloadClipboardSyncPrefs();
                state->ReloadSoftKvmConfig();
            }
            ApplyActiveHotkeys();
            QueuePublish();
        }

        void InitializeControlHostAndMigrate()
        {
            MiDisplay::RustControlHost::Options opt{};
            opt.configDirOverrideUtf8 = options_.configDirUtf8;
            opt.engineVersionUtf8 = MIDISPLAY_VERSION_STR;
            opt.headlessMode = daemonMode_;
            opt.enableFileWatcher = true;
            opt.userData = this;
            opt.onRpcDispatch = &TrayHost::OnControlRpcDispatchStatic;
            opt.onConfigReload = &TrayHost::OnControlConfigReloadStatic;
            opt.onLog = &TrayHost::OnControlLogStatic;

            MdStatus st = MD_OK;
            auto created = MiDisplay::RustControlHost::Create(opt, &st);
            if (!created)
            {
                Log::Line(L"md_control_create failed status=" + std::to_wstring(static_cast<int>(st)));
                return;
            }
            controlHost_ = std::make_unique<MiDisplay::RustControlHost>(std::move(*created));
            Config::AttachControlHost(controlHost_->Raw());

            // One-time idempotent §2.5 legacy Registry migration on non-isolated startup (strictly KEY_READ).
            if (!Config::IsIsolatedConfigDir() && Config::HasLegacyRegistryData())
            {
                std::string migReport;
                if (Config::MigrateLegacyRegistryViaControlHost(/*checkOnly=*/false, /*force=*/false, &migReport))
                {
                    MiDisplay::AppLogger::Shared().Info(
                        "Legacy Windows Registry migration check completed: " + migReport,
                        MiDisplay::LogCategory::App);
                }
            }
            // Ensure host_id is populated in state.json (either from migration or freshly generated)
            (void)Config::HostId();
            SyncUiStateFromControlHost();

            // Spec §5.3: when started via HKCU\...\Run\MiDisplay (`--login`), honor `daemon.startup_mode`.
            if (options_.loginLaunch && !daemonMode_)
            {
                bool wantHeadless = false;
                if (auto smRaw = controlHost_->ConfigGetJson("daemon.startup_mode"))
                {
                    if (auto smVal = PeerProtocol::Json::Parse(*smRaw); smVal && smVal->IsString())
                    {
                        wantHeadless = (smVal->AsString() == "headless");
                    }
                }
                if (wantHeadless)
                {
                    daemonMode_ = true;
                    opt.headlessMode = true;
                    Config::AttachControlHost(nullptr);
                    controlHost_.reset();
                    MdStatus reSt = MD_OK;
                    if (auto recreated = MiDisplay::RustControlHost::Create(opt, &reSt))
                    {
                        controlHost_ = std::make_unique<MiDisplay::RustControlHost>(std::move(*recreated));
                        Config::AttachControlHost(controlHost_->Raw());
                        SyncUiStateFromControlHost();
                    }
                    else
                    {
                        Log::Line(L"md_control_create (headless login) failed status=" + std::to_wstring(static_cast<int>(reSt)));
                    }
                }
            }
        }

        void InitializeControlRpcDispatcher()
        {
            controlRpcHost_ = std::make_unique<WindowsControlEngineHost>(*this);
            controlRpc_ = std::make_unique<MiDisplay::ControlRpc::ControlRpcDispatcher>(*controlRpcHost_);
            if (controlHost_)
            {
                controlRpc_->SetStructuredEventSink(
                    [this](std::string_view topic, std::string_view kind, bool structural, std::string const& payloadJson) {
                        if (controlHost_ && !shuttingDown_.load(std::memory_order_acquire))
                        {
                            (void)controlHost_->BroadcastEvent(topic, kind, structural, payloadJson);
                        }
                    });
            }
        }

        void StartControlHostIpc()
        {
            if (!controlHost_) return;
            MdStatus const st = controlHost_->StartIpc();
            if (st != MD_OK)
            {
                Log::Line(L"md_control_start_ipc failed status=" + std::to_wstring(static_cast<int>(st)));
            }
            else if (auto paths = controlHost_->GetPaths())
            {
                MiDisplay::AppLogger::Shared().Info(
                    "Control IPC started: control=" + paths->controlEndpoint + " agent=" + paths->agentEndpoint,
                    MiDisplay::LogCategory::App);
            }
        }
        static bool PreviewEnabled(wchar_t const* name, wchar_t expected = L'1')
        {
            wchar_t value[8]{};
            return GetEnvironmentVariableW(name, value, 8) == 1 && value[0] == expected;
        }

        void RefreshCachedPhysicalDisplays()
        {
            cachedDisplays_ = SystemDisplay::EnumerateActiveDisplays();
            // 显示模式 / 旋转可能已变：作废精选模式缓存，下次快照构建时按需重新枚举（快照路径保持 0 抖动）
            displayModeCacheByGdi_.clear();
        }

        // 精选桌面模式缓存（按 GDI 设备名），仅在 RefreshCachedPhysicalDisplays() / WM_DISPLAYCHANGE 时失效。
        std::vector<SystemDisplay::DisplayModeOption> const& CachedDisplayModes(std::wstring const& gdiDeviceName) const
        {
            auto it = displayModeCacheByGdi_.find(gdiDeviceName);
            if (it == displayModeCacheByGdi_.end())
            {
                it = displayModeCacheByGdi_.emplace(gdiDeviceName, SystemDisplay::EnumerateDisplayModes(gdiDeviceName)).first;
            }
            return it->second;
        }

        void RefreshBluetoothRadioAsync()
        {
            if (btProbeInFlight_.exchange(true)) return;
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak]() {
                bool const ready = ProbeBluetoothRadioReady();
                queue->Post([weak, ready]() {
                    auto self = weak.lock();
                    if (!self) return;
                    self->btProbeInFlight_.store(false);
                    if (self->bluetoothRadioReady_ != ready)
                    {
                        self->bluetoothRadioReady_ = ready;
                        self->QueuePublish();
                    }
                });
            }).detach();
        }

        void StopBleDiscovery()
        {
            if (bleDiscoveryManager_)
            {
                bleDiscoveryManager_->StopDiscovery();
                bleDiscoveryManager_.reset();
            }
            bleDiscovering_ = false;
        }

        void StartBleDiscovery()
        {
            if (!bleDiscoveryManager_)
            {
                auto weak = weak_from_this();
                bleDiscoveryManager_ = std::make_unique<BleManager>();
                bleDiscoveryManager_->OnDiscoveryUpdate =
                    [queue = callbacks, weak](std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
                        queue->Post([weak, devices]() {
                            auto self = weak.lock();
                            if (!self) return;
                            self->discoveredBleDevices_ = devices;
                            self->QueuePublish();
                        });
                    };
            }
            bleDiscovering_ = true;
            bleDiscoveryManager_->StartDiscovery();
            QueuePublish();
        }

        void UpdateTransferCapsule(TrayProtocol::Snapshot const& snap)
        {
            std::vector<TransferHud::CapsuleModel> items;
            int const count = (std::min)(snap.transferCount, TrayProtocol::MaxTransferSlots);
            items.reserve(static_cast<size_t>(count));

            for (int i = 0; i < count; ++i)
            {
                auto const& slot = snap.transfers[i];
                if (!slot.capsuleVisible) continue;
                if (slot.phase != 1 && slot.phase != 2 && slot.phase != 3 && slot.phase != 5) continue;

                TransferHud::CapsuleModel model{};
                model.visible = true;
                model.slotId = slot.slotId;
                model.direction = static_cast<TransferHud::Direction>(slot.direction);
                model.phase = static_cast<TransferHud::Phase>(slot.phase);
                model.manifestFinal = slot.manifestFinal;
                model.isDropFallback = slot.isDropFallback;
                model.fallbackDefaultNotice = slot.isDropFallback;
                model.filesDone = slot.filesDone;
                model.totalFiles = slot.totalFiles;
                model.bytesDone = slot.bytesDone;
                model.totalBytes = slot.totalBytes;
                model.percent = slot.percent;
                model.ewmaBytesPerSec = slot.bytesPerSec;
                model.etaSeconds = slot.etaSeconds;
                model.headline = slot.headline;
                model.errorMessage = slot.error;
                model.firstPath = slot.firstPath;
                model.destDir = slot.destDir;
                items.push_back(std::move(model));
            }

            if (items.empty()
                && snap.transferCapsuleVisible
                && (snap.transferPhase == 1 || snap.transferPhase == 2 || snap.transferPhase == 3 || snap.transferPhase == 5))
            {
                TransferHud::CapsuleModel model{};
                model.visible = true;
                model.slotId = 0;
                model.direction = static_cast<TransferHud::Direction>(snap.transferDirection);
                model.phase = static_cast<TransferHud::Phase>(snap.transferPhase);
                model.manifestFinal = snap.transferManifestFinal;
                model.filesDone = snap.transferFilesDone;
                model.totalFiles = snap.transferTotalFiles;
                model.bytesDone = snap.transferBytesDone;
                model.totalBytes = snap.transferTotalBytes;
                model.percent = snap.transferPercent;
                model.ewmaBytesPerSec = snap.transferBytesPerSec;
                model.etaSeconds = snap.transferEtaSeconds;
                model.headline = snap.transferHeadline;
                model.errorMessage = snap.transferError;
                model.firstPath = snap.transferFirstPath;
                model.destDir = snap.transferDestDir;
                items.push_back(std::move(model));
            }

            if (items.empty())
            {
                if (transferCapsule_)
                {
                    transferCapsule_->HideImmediately();
                    transferCapsule_.reset();
                }
                return;
            }

            if (!transferCapsule_)
            {
                auto weak = weak_from_this();
                transferCapsule_ = std::make_unique<TransferHud::TransferCapsuleHud>();
                transferCapsule_->OnPause = [weak](uint32_t slotId) {
                    if (auto self = weak.lock(); self && self->state) self->state->PauseFileTransfer(slotId);
                };
                transferCapsule_->OnResume = [weak](uint32_t slotId) {
                    if (auto self = weak.lock(); self && self->state) self->state->ResumeFileTransfer(slotId);
                };
                transferCapsule_->OnCancel = [weak](uint32_t slotId) {
                    if (auto self = weak.lock(); self && self->state) self->state->CancelFileTransfer(slotId);
                };
                transferCapsule_->OnDismiss = [weak](uint32_t slotId) {
                    if (auto self = weak.lock(); self && self->state) self->state->DismissTransferCapsule(slotId);
                };
                transferCapsule_->OnOpenFolder = [](uint32_t, std::wstring const& firstPath, std::wstring const& destDir) {
                    ClipboardAndFileSync::OpenFolderAndSelectPath(firstPath, destDir);
                };
                transferCapsule_->OnOpenMainWindow = [weak] {
                    if (auto self = weak.lock())
                        self->RequestUiDirective("ui.open", R"({"surface":"synergy"})", true);
                };
            }

            transferCapsule_->UpdateStack(items);
        }

        VolumeHud& BeginIdentifyBatch()
        {
            // VolumeHud owns a distinct layered window and timer for each
            // (bounds, number). Retire the previous batch without touching volume.
            if (!identifyHud_) identifyHud_ = std::make_unique<VolumeHud>();
            else identifyHud_->HideImmediately();
            return *identifyHud_;
        }

        bool ShowDisplayLabels(std::vector<DisplayIdentify::Target> const& targets)
        {
            auto const active = SystemDisplay::EnumerateActiveDisplays();
            VolumeHud* hud = nullptr;
            for (auto const& target : targets)
            {
                auto const key = Util::Utf8ToWide(target.displayKey);
                auto it = std::find_if(active.begin(), active.end(), [&](auto const& display) {
                    return !key.empty() && display.stableKey == key;
                });
                if (it == active.end() || it->bounds.Width() <= 0 || it->bounds.Height() <= 0) continue;
                RECT const bounds{ it->bounds.left, it->bounds.top, it->bounds.right, it->bounds.bottom };
                if (!hud) hud = &BeginIdentifyBatch();
                hud->ShowDisplayIdentify(static_cast<int>(target.number), Util::Utf8ToWide(target.name).c_str(),
                    it->Subtitle().c_str(), it->isBuiltin ? L"内置屏" : (it->isPrimary ? L"主屏幕" : L"外接屏"),
                    it->IsPortrait(), &bounds);
            }
            return hud != nullptr;
        }

        void EmitUiStateEvent(std::string_view kind, std::string_view payloadJson = "{}")
        {
            if (!controlHost_ || shuttingDown_.load(std::memory_order_acquire)) return;
            uint64_t seq = 0u;
            if (controlHost_->BroadcastEvent("ui", kind, false, payloadJson, &seq) == MD_OK && controlRpc_)
            {
                controlRpc_->SyncEventSeq(seq);
            }
        }

        void PresentTransientHud(
            std::string label,
            int pct,
            bool isVolume,
            bool muted,
            std::string detail,
            bool calibrationActive)
        {
            // Allow passive HUD delivery whenever desktop mode is active OR standalone MiDisplayUI.exe is connected
            // (e.g. when MiDisplayUI.exe auto-started midisplayd.exe --daemon). Never launch GPU UI on passive HUD ticks.
            if ((daemonMode_ && !IsUiConnected()) || !hudEnabled_ || sessionLocked_ || calibrationActive) return;
            MiDisplay::ControlRpc::HudLevelInfo hud{};
            hud.label = std::move(label);
            hud.value = static_cast<uint32_t>(std::clamp(pct, 0, 100));
            hud.isVolume = isVolume;
            hud.muted = muted;
            hud.detail = std::move(detail);
            hudLevel_ = hud;
            if (HostWindow()) SetTimer(HostWindow(), HudAutoHideTimer, 1700, nullptr);

            // Emit canonical `hud.level` event matching ui-gpui/src/ipc_adapter/{mod.rs,projector.rs}
            // (in-place patch with zero `generation` bump -> triggers HUD overlay on connected MiDisplayUI.exe).
            PeerProtocol::Json::Object p;
            p["label"] = PeerProtocol::Json::Value(hud.label);
            p["value"] = PeerProtocol::Json::Value(static_cast<int64_t>(hud.value));
            p["is_volume"] = PeerProtocol::Json::Value(hud.isVolume);
            p["muted"] = PeerProtocol::Json::Value(hud.muted);
            if (!hud.detail.empty()) p["detail"] = PeerProtocol::Json::Value(hud.detail);
            EmitUiStateEvent("hud.level", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))));
        }

        void PresentTransientBanner(
            uint32_t kind,
            std::string title,
            std::string detail,
            uint32_t page,
            bool calibrationActive)
        {
            // Allow passive notice delivery whenever desktop mode is active OR standalone MiDisplayUI.exe is connected.
            if ((daemonMode_ && !IsUiConnected()) || sessionLocked_ || title.empty()) return;
            if (kind == 0u && !filesNoticeEnabled_) return;
            if (kind != 0u && !devicesNoticeEnabled_) return;

            MiDisplay::ControlRpc::NoticeBannerInfo b{};
            b.kind = kind;
            b.title = std::move(title);
            b.detail = std::move(detail);
            b.page = page;
            if (calibrationActive)
            {
                deferredBanner_ = std::move(b);
                return;
            }
            banner_ = b;
            if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);

            // Emit canonical `ui.notice` event matching ui-gpui/src/ipc_adapter/{mod.rs,projector.rs}
            // (in-place patch with zero `generation` bump -> triggers Notice overlay on connected MiDisplayUI.exe).
            PeerProtocol::Json::Object p;
            p["kind"] = PeerProtocol::Json::Value(static_cast<int64_t>(b.kind));
            p["title"] = PeerProtocol::Json::Value(b.title);
            p["detail"] = PeerProtocol::Json::Value(b.detail);
            p["page"] = PeerProtocol::Json::Value(static_cast<int64_t>(b.page));
            EmitUiStateEvent("ui.notice", PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))));
        }

        void HandleHudFeedback()
        {
            if (!state) return;
            auto snap = state->Snapshot();
            RECT const* targetRect = snap.hudHasTargetRect ? &snap.hudTargetRect : nullptr;
            wchar_t const* headline = (snap.hudHeadline[0] != L'\0') ? snap.hudHeadline : snap.selectedName;

            switch (snap.hudMode)
            {
            case HudMode::DisplayIdentify:
                BeginIdentifyBatch().ShowDisplayIdentify(
                    snap.hudScreenIndex,
                    snap.hudHeadline,
                    snap.hudSubtitle,
                    snap.hudBadge,
                    snap.hudIsPortrait,
                    targetRect);
                break;

            case HudMode::DisplayIdentifyAll:
            {
                auto& hud = BeginIdentifyBatch();
                int const count = (std::min)(snap.physicalDisplayCount, TrayProtocol::MaxMonitors);
                int shownIndex = 0;
                for (int i = 0; i < count; ++i)
                {
                    auto const& slot = snap.physicalDisplays[i];
                    if (slot.isSoftDisconnected || slot.bounds.right <= slot.bounds.left
                        || slot.bounds.bottom <= slot.bounds.top) continue;
                    ++shownIndex;
                    wchar_t const* slotBadge = slot.isBuiltin
                        ? L"内置屏"
                        : (slot.boundMonitorName[0] != L'\0'
                            ? slot.boundMonitorName
                            : (slot.isPrimary ? L"主屏幕" : L"外接屏"));
                    hud.ShowDisplayIdentify(
                        shownIndex,
                        slot.title[0] != L'\0' ? slot.title : L"显示器",
                        slot.subtitle,
                        slotBadge,
                        slot.isPortrait,
                        &slot.bounds);
                }
                break;
            }

            case HudMode::HoldToScreenOff:
                if (snap.hudRemainingSec <= 0 || snap.isScreenOff)
                {
                    if (nativeHud_) nativeHud_->HideImmediately();
                }
                else
                {
                    if (!nativeHud_) nativeHud_ = std::make_unique<VolumeHud>();
                    nativeHud_->ShowHoldToScreenOff(
                        snap.hudRemainingSec,
                        static_cast<double>(snap.hudProgressPermille) / 1000.0,
                        headline,
                        targetRect);
                }
                break;

            case HudMode::Volume:
            case HudMode::Brightness:
            {
                bool const isVolume = (snap.hudMode == HudMode::Volume);
                int const pct = isVolume
                    ? (snap.hudMax > 0
                        ? std::clamp((snap.hudValue * 100 + snap.hudMax / 2) / snap.hudMax, 0, 100)
                        : std::clamp(snap.hudValue, 0, 100))
                    : std::clamp(snap.hudValue, 0, 100);
                std::string label = Util::WideToUtf8(headline ? std::wstring_view(headline) : std::wstring_view{});
                if (label.empty()) label = isVolume ? "音量" : "亮度";
                std::string detail = Util::WideToUtf8(snap.hudSubtitle);
                if (detail == "亮度" || detail == "音量") detail.clear();
                PresentTransientHud(
                    std::move(label),
                    pct,
                    isVolume,
                    isVolume && snap.hudMuted,
                    std::move(detail),
                    snap.screenCalibrationActive);
                break;
            }

            case HudMode::InputSwitch:
            {
                std::string title = Util::WideToUtf8(snap.hudHeadline);
                std::string detail = Util::WideToUtf8(snap.hudSubtitle);
                PresentTransientBanner(1u, std::move(title), std::move(detail), 1u, snap.screenCalibrationActive);
                break;
            }
            }
        }

        void HandleUserNotice(
            uint32_t kind,
            std::wstring const& titleW,
            std::wstring const& detailW,
            uint32_t page)
        {
            if (!state || (daemonMode_ && !IsUiConnected())) return;
            auto const snap = state->Snapshot();
            PresentTransientBanner(
                kind,
                Util::WideToUtf8(titleW),
                Util::WideToUtf8(detailW),
                page,
                snap.screenCalibrationActive);
        }

        void UpdateBannersFromSnapshot(TrayProtocol::Snapshot const& snap)
        {
            if (daemonMode_ && !IsUiConnected()) return;
            if (snap.peerControlConnected && !lastPeerControlConnected_)
            {
                std::string peerName = Util::WideToUtf8(snap.peerHostName);
                std::string title = peerName.empty() ? "协同设备已连接" : (peerName + " 已连接");
                PresentTransientBanner(
                    1u,
                    std::move(title),
                    "键鼠跨屏、剪贴板与文件传输已就绪",
                    3u,
                    snap.screenCalibrationActive);
            }
            lastPeerControlConnected_ = snap.peerControlConnected;

            int const trCount = (std::min)(snap.transferCount, TrayProtocol::MaxTransferSlots);
            for (int i = 0; i < trCount; ++i)
            {
                auto const& slot = snap.transfers[i];
                if (slot.phase == 2 && slot.slotId != 0u && notifiedCompletedTransfers_.insert(slot.slotId).second)
                {
                    if (notifiedCompletedTransfers_.size() > 64u)
                    {
                        notifiedCompletedTransfers_.clear();
                        notifiedCompletedTransfers_.insert(slot.slotId);
                    }
                    std::string title = Util::WideToUtf8(slot.headline);
                    if (title.empty()) title = "文件传输完成";
                    std::string detail = (slot.direction == 1) ? "文件发送完成" : "文件已送达接收目录";
                    PresentTransientBanner(
                        0u,
                        std::move(title),
                        std::move(detail),
                        6u,
                        snap.screenCalibrationActive);
                }
            }

            if (!snap.screenCalibrationActive && lastCalibrationActive_ && deferredBanner_.has_value())
            {
                auto b = std::move(*deferredBanner_);
                deferredBanner_.reset();
                PresentTransientBanner(b.kind, std::move(b.title), std::move(b.detail), b.page, false);
            }
            lastCalibrationActive_ = snap.screenCalibrationActive;
        }

        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data)
        {
            auto& host = *reinterpret_cast<TrayHost*>(data);
            if (msg == RunCallbacks) { host.callbacks->Drain(); return 0; }
            if (msg == WM_CLOSE || (msg == WM_ENDSESSION && w)) { PostQuitMessage(0); return 0; }
            if (msg == WM_WTSSESSION_CHANGE)
            {
                if (w == WTS_SESSION_LOCK) host.sessionLocked_ = true;
                else if (w == WTS_SESSION_UNLOCK) host.sessionLocked_ = false;
                return 0;
            }
            if (msg == PublishState)
            {
                host.publishQueued = false;
                bool const structural = host.pendingPublishStructural_;
                host.pendingPublishStructural_ = false;
                if (host.controlHost_ && !host.shuttingDown_.load(std::memory_order_acquire))
                {
                    if (structural && host.controlRpc_)
                    {
                        host.controlRpc_->IncrementStructuralRevision();
                    }
                    uint64_t seq = 0u;
                    char const* kind = structural ? "display.topology_changed" : "state.updated";
                    char const* payload = structural ? R"({"structural":true})" : R"({"structural":false})";
                    if (host.controlHost_->BroadcastEvent("display", kind, structural, payload, &seq) == MD_OK
                        && host.controlRpc_)
                    {
                        host.controlRpc_->SyncEventSeq(seq);
                    }
                }
                return 0;
            }
            if (msg == WM_TIMER && w == UiDirectiveRetryTimer)
            {
                host.FlushPendingUiDirectives();
                return 0;
            }
            if (msg == WM_TIMER && w == UiExitTimer)
            {
                host.CollectUi();
                return 0;
            }
            if (msg == WM_POWERBROADCAST && w == PBT_APMSUSPEND)
            {
                if (host.state) host.state->HandleSystemSuspend();
                return TRUE;
            }
            if (msg == WM_POWERBROADCAST && (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND))
            {
                if (host.state)
                {
                    host.state->HandleSystemWake();
                    host.RefreshCachedPhysicalDisplays();
                    host.Changed();
                    host.QueuePublish(true);
                }
                return TRUE;
            }
            if (msg == WM_DISPLAYCHANGE)
            {
                SetTimer(hwnd, DisplayChangeTimer, 300, nullptr);
                return DefSubclassProc(hwnd, msg, w, l);
            }
            if (msg == WM_TIMER && w == DisplayChangeTimer)
            {
                KillTimer(hwnd, DisplayChangeTimer);
                host.RefreshCachedPhysicalDisplays();
                host.state->RefreshPhysicalDisplays();
                host.Changed();
                host.QueuePublish(true);
                return 0;
            }
            if (msg == WM_TIMER && w == OffHostDisconnectTimer)
            {
                KillTimer(hwnd, OffHostDisconnectTimer);
                if (host.state) host.state->TickOffHostDisconnect();
                return 0;
            }
            if (msg == WM_TIMER && w == TransferTickTimer)
            {
                if (host.state) host.state->TickClipboardTransfer();
                return 0;
            }
            if (msg == WM_TIMER && w == AudioCalibrateTimer)
            {
                if (!host.state)
                {
                    KillTimer(hwnd, AudioCalibrateTimer);
                    return 0;
                }
                auto const poll = host.state->PollAcousticChirpCalibration();
                if (poll.state == 1)
                {
                    KillTimer(hwnd, AudioCalibrateTimer);
                    char buf[32]{};
                    double const delayMs = static_cast<double>(poll.delayUs) / 1000.0;
                    std::snprintf(buf, sizeof(buf), "ok:%+.1fms", delayMs);
                    host.audioCalibrationStatus_ = buf;
                    host.QueuePublish();
                }
                else if (poll.state < 0 || (GetTickCount64() - host.audioCalibrationStartedAt_) >= 4000u)
                {
                    KillTimer(hwnd, AudioCalibrateTimer);
                    host.audioCalibrationStatus_ = "failed";
                    host.QueuePublish();
                }
                return 0;
            }
            if (msg == WM_TIMER && w == AudioMicLevelTimer)
            {
                host.OnAudioMicLevelTimerTick();
                return 0;
            }
            if (msg == WM_TIMER && w == HudAutoHideTimer)
            {
                KillTimer(hwnd, HudAutoHideTimer);
                host.hudLevel_.reset();
                host.EmitUiStateEvent("ui.hud_changed");
                return 0;
            }
            if (msg == WM_TIMER && w == NoticeAutoHideTimer)
            {
                KillTimer(hwnd, NoticeAutoHideTimer);
                host.banner_.reset();
                host.EmitUiStateEvent("ui.banner_changed");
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
            if (msg == WM_TIMER && w == MouseSpeedTimer)
            {
                if (host.state) host.state->FlushMouseSpeedChanges();
                return 0;
            }
            if (msg == WM_SETTINGCHANGE && host.state && (w == SPI_SETMOUSESPEED || w == SPI_SETMOUSE || w == 0))
            {
                host.state->RefreshSystemMouseSpeed();
            }
            if (msg == WM_TIMER && w == PollTimer)
            {
                host.state->RefreshSystemMouseSpeed();
                host.CollectUi();
                host.state->Refresh(true);
                return 0;
            }
            if (msg == WM_TIMER && w == FirstRunTimer)
            {
                KillTimer(hwnd, FirstRunTimer);
                if (!host.daemonMode_ && !host.state->Configured())
                {
                    host.RequestUiDirective("ui.open", R"({"surface":"center"})", true);
                }
                return 0;
            }
            return DefSubclassProc(hwnd, msg, w, l);
        }

        void ObserveEngineTransferHistory(TrayProtocol::Snapshot const& snapshot)
        {
            auto const nowEpochSec = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            std::string const peerOwner = BoundedAsciiString(snapshot.peerHostId);
            std::string const activePeerName = Util::WideToUtf8(snapshot.peerHostName);

            std::vector<MiDisplay::EngineHistory::TransferObservation> obs;
            auto const rawSnaps = state ? state->GetTransferSnapshots() : std::vector<ClipboardSync::TransferSnapshot>{};
            if (!rawSnaps.empty())
            {
                obs.reserve(rawSnaps.size());
                for (auto const& s : rawSnaps)
                {
                    MiDisplay::EngineHistory::TransferObservation item{};
                    item.slotId = s.slotId;
                    item.rawTransferId = s.transferId;
                    item.isSending = (s.direction == ClipboardSync::TransferDirection::Sending);
                    switch (s.phase)
                    {
                    case ClipboardSync::TransferPhase::Running: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Active; break;
                    case ClipboardSync::TransferPhase::Completed: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Completed; break;
                    case ClipboardSync::TransferPhase::Failed: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Failed; break;
                    case ClipboardSync::TransferPhase::Cancelled: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Cancelled; break;
                    case ClipboardSync::TransferPhase::Paused: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Paused; break;
                    default: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Preparing; break;
                    }
                    item.percent = s.percent;
                    item.filesDone = s.filesDone;
                    item.totalFiles = s.totalFiles;
                    item.bytesDone = s.bytesDone;
                    item.totalBytes = s.totalBytes;
                    item.bytesPerSec = s.ewmaBytesPerSec;
                    item.etaSeconds = s.etaSeconds;
                    item.headline = s.headline;
                    item.failureReason = s.errorMessage;
                    item.fallbackToDefault = s.fallbackDefaultNotice;
                    item.firstPathUtf8 = s.firstFinalizedPathUtf8;
                    item.destDirUtf8 = s.destDirUtf8;
                    item.pathTruncated = false;
                    std::string const baseTitle = MiDisplay::EngineHistory::Detail::BasenameUtf8(s.headline);
                    item.kind = ClipboardAndFileSync::HistoryFileKind({ { baseTitle, false, 0 } }, s.totalFiles);
                    obs.push_back(std::move(item));
                }
            }
            else
            {
                int const trCount = (std::min)(snapshot.transferCount, MaxTransferSlots);
                obs.reserve(static_cast<size_t>((std::max)(trCount, 0)));
                for (int i = 0; i < trCount; ++i)
                {
                    auto const& s = snapshot.transfers[i];
                    MiDisplay::EngineHistory::TransferObservation item{};
                    item.slotId = (s.slotId != 0u) ? s.slotId : static_cast<uint32_t>(i + 1);
                    item.rawTransferId = std::to_string(item.slotId);
                    item.isSending = (s.direction == 1);
                    switch (s.phase)
                    {
                    case 1: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Active; break;
                    case 2: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Completed; break;
                    case 3: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Failed; break;
                    case 4: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Cancelled; break;
                    case 5: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Paused; break;
                    default: item.phase = MiDisplay::EngineHistory::TransferPhaseKind::Preparing; break;
                    }
                    item.percent = s.percent;
                    item.filesDone = s.filesDone;
                    item.totalFiles = s.totalFiles;
                    item.bytesDone = s.bytesDone;
                    item.totalBytes = s.totalBytes;
                    item.bytesPerSec = s.bytesPerSec;
                    item.etaSeconds = s.etaSeconds;
                    item.headline = Util::WideToUtf8(s.headline);
                    item.failureReason = Util::WideToUtf8(s.error);
                    item.fallbackToDefault = s.isDropFallback;
                    std::wstring const firstPathW(s.firstPath);
                    item.firstPathUtf8 = Util::WideToUtf8(firstPathW);
                    item.destDirUtf8 = Util::WideToUtf8(s.destDir);
                    item.pathTruncated = (firstPathW.size() >= std::size(s.firstPath) - 1u);
                    std::string const baseTitle = MiDisplay::EngineHistory::Detail::BasenameUtf8(item.headline);
                    item.kind = ClipboardAndFileSync::HistoryFileKind({ { baseTitle, false, 0 } }, s.totalFiles);
                    obs.push_back(std::move(item));
                }
            }

            auto const res = engineHistory_.ObserveTransfers(
                peerOwner,
                activePeerName,
                snapshot.clipboardSyncEnabled,
                obs,
                nowEpochSec);

            for (auto const& req : res.pendingThumbnails)
            {
                std::wstring pathW = Util::Utf8ToWide(req.firstPathUtf8);
                ClipboardAndFileSync::RequestFileThumbnail(
                    std::move(pathW),
                    [queue = callbacks, weak = weak_from_this(), req](std::string preview) {
                        queue->Post([weak, req, preview = std::move(preview)]() mutable {
                            auto self = weak.lock();
                            if (!self) return;
                            if (self->engineHistory_.SetTransferThumbnail(
                                    req.generation, req.slotId, req.stampEpochSec, req.firstPathUtf8, std::move(preview)))
                            {
                                self->QueuePublish();
                            }
                        });
                    });
            }
        }

        void StartLanScanAsync()
        {
            if (lanScanning_) return;
            lanScanning_ = true;
            toolFeedback_ = "正在扫描局域网显示器…";
            QueuePublish();
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak]() {
                auto foundW = LanScanner::ScanAdbMonitors();
                std::vector<std::string> foundUtf8;
                foundUtf8.reserve(foundW.size());
                for (auto const& w : foundW) foundUtf8.push_back(Util::WideToUtf8(w));
                queue->Post([weak, found = std::move(foundUtf8)]() {
                    auto self = weak.lock();
                    if (!self) return;
                    self->lanScanning_ = false;
                    self->RefreshCachedPhysicalDisplays();
                    auto prev = Config::LoadMonitors();
                    auto rec = ScreenIpBinding::ReconcileDiscoveredIps(
                        found,
                        self->cachedDisplays_,
                        ToBindableProfiles(prev),
                        self->unassignedDiscoveredIps_,
                        self->explicitlyUnboundIps_,
                        &Config::GenerateId);
                    self->unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                    if (rec.changed)
                    {
                        Config::SaveMonitors(FromBindableProfiles(rec.profiles, prev));
                        if (self->state) self->state->DeviceChanged();
                    }
                    self->toolFeedback_ = found.empty()
                        ? "未发现局域网 ADB 显示器"
                        : ("发现 " + std::to_string(found.size()) + " 台设备");
                    self->QueuePublish();
                });
            }).detach();
        }

        void StartAdbRestartAsync()
        {
            toolFeedback_ = "正在重启 ADB 服务…";
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak]() {
                Adb::RestartServer();
                queue->Post([weak]() {
                    auto self = weak.lock();
                    if (!self) return;
                    self->toolFeedback_ = "ADB 服务已重启";
                    if (self->state) self->state->Refresh();
                    self->QueuePublish();
                });
            }).detach();
        }

        void StartAdbProbeAsync(std::wstring addr)
        {
            toolFeedback_ = "正在测试 ADB 连接…";
            QueuePublish();
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak, a = std::move(addr)]() {
                auto res = Adb::Probe(a);
                queue->Post([weak, res]() {
                    auto self = weak.lock();
                    if (!self) return;
                    if (res.online)
                    {
                        self->toolFeedback_ = "ADB 连接正常"
                            + (res.latencyMs ? (" · " + std::to_string(*res.latencyMs) + " ms") : std::string{});
                    }
                    else
                    {
                        std::string err = Util::WideToUtf8(res.errorDetail);
                        self->toolFeedback_ = err.empty() ? "ADB 连接失败" : ("ADB 连接失败：" + err);
                    }
                    self->QueuePublish();
                });
            }).detach();
        }

        void StartBleDeployAsync(std::string monId, std::wstring addr, std::string existingToken)
        {
            if (bleProvisioningBusy_) return;
            bleProvisioningBusy_ = true;
            toolFeedback_ = "正在部署蓝牙服务…";
            QueuePublish();
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak, a = std::move(addr), monId = std::move(monId), existingToken = std::move(existingToken)]() {
                auto outcome = BleProvisioner::ProvisionViaAdb(a, existingToken,
                    [queue, weak](std::wstring const& msg) {
                        queue->Post([weak, m = Util::WideToUtf8(msg)]() {
                            auto self = weak.lock();
                            if (!self) return;
                            self->toolFeedback_ = m;
                            self->QueuePublish();
                        });
                    });
                queue->Post([weak, monId, outcome = std::move(outcome)]() {
                    auto self = weak.lock();
                    if (!self) return;
                    self->bleProvisioningBusy_ = false;
                    if (outcome.ok)
                    {
                        auto list = Config::LoadMonitors();
                        for (auto& m : list)
                        {
                            if (m.id == monId)
                            {
                                if (!outcome.token.empty()) m.bleToken = outcome.token;
                                if (!outcome.deviceId.empty()) m.bleDeviceId = outcome.deviceId;
                                m.bleEnabled = true;
                                break;
                            }
                        }
                        Config::SaveMonitors(list);
                        if (self->controlHost_ && !outcome.token.empty())
                        {
                            (void)self->controlHost_->SetBleToken(monId, outcome.token);
                        }
                        self->toolFeedback_ = "蓝牙服务部署完成";
                        if (self->state) self->state->DeviceChanged();
                    }
                    else
                    {
                        self->toolFeedback_ = Util::WideToUtf8(outcome.errorMessage);
                        if (self->toolFeedback_.empty()) self->toolFeedback_ = "蓝牙服务部署失败";
                    }
                    self->QueuePublish();
                });
            }).detach();
        }

        void StartUpdateCheck()
        {
            if (IsUpdateBusy(updateState_.phase)) return;
            updateState_ = UpdateStateInput{ UpdatePhase::Checking, {}, 0.0, {} };
            QueuePublish();
            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak]() {
                auto outcome = MiDisplay::Updater::CheckForUpdates(MIDISPLAY_VERSION_STR);
                queue->Post([weak, outcome = std::move(outcome)]() {
                    auto self = weak.lock();
                    if (!self) return;
                    if (!outcome.error.ok())
                    {
                        self->updateState_.phase = UpdatePhase::Failed;
                        self->updateState_.errorMessage = outcome.error.message.empty()
                            ? "检查更新失败"
                            : outcome.error.message;
                    }
                    else if (outcome.result.status == MiDisplay::Updater::UpdateStatus::Available)
                    {
                        self->latestRelease_ = outcome.result.release;
                        self->updateState_.phase = UpdatePhase::Available;
                        self->updateState_.version = outcome.result.release.version.ToString();
                        self->updateState_.progress = 0.0;
                        self->updateState_.errorMessage.clear();
                    }
                    else
                    {
                        self->latestRelease_.reset();
                        self->updateState_.phase = UpdatePhase::UpToDate;
                        self->updateState_.version = MIDISPLAY_VERSION_STR;
                        self->updateState_.errorMessage.clear();
                    }
                    self->QueuePublish();
                });
            }).detach();
        }

        void StartUpdateDownloadAndInstall()
        {
            if (!latestRelease_ || IsUpdateBusy(updateState_.phase)) return;
            auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
            updateCancelFlag_ = cancelFlag;
            auto release = *latestRelease_;
            updateState_.phase = UpdatePhase::Downloading;
            updateState_.version = release.version.ToString();
            updateState_.progress = 0.0;
            updateState_.errorMessage.clear();
            QueuePublish();

            auto weak = weak_from_this();
            std::thread([queue = callbacks, weak, release, cancelFlag]() {
                auto dl = MiDisplay::Updater::DownloadAndVerifyUpdate(
                    release,
                    *cancelFlag,
                    [queue, weak](std::uint64_t done, std::uint64_t total, int pct) {
                        double frac = (pct >= 0)
                            ? (static_cast<double>(pct) / 100.0)
                            : (total > 0 ? static_cast<double>(done) / static_cast<double>(total) : 0.0);
                        queue->Post([weak, frac]() {
                            auto self = weak.lock();
                            if (!self) return;
                            if (self->updateState_.phase == UpdatePhase::Downloading)
                            {
                                self->updateState_.progress = std::clamp(frac, 0.0, 1.0);
                                self->QueuePublish();
                            }
                        });
                    });
                queue->Post([weak, dl = std::move(dl)]() {
                    auto self = weak.lock();
                    if (!self) return;
                    if (!dl.ok())
                    {
                        if (dl.error.code == MiDisplay::Updater::UpdateErrorCode::Cancelled)
                        {
                            self->updateState_.phase = UpdatePhase::Available;
                            self->updateState_.progress = 0.0;
                        }
                        else
                        {
                            self->updateState_.phase = UpdatePhase::Failed;
                            self->updateState_.errorMessage = dl.error.message.empty()
                                ? "下载或校验失败"
                                : dl.error.message;
                        }
                        self->QueuePublish();
                        return;
                    }
                    self->updateState_.phase = UpdatePhase::Installing;
                    self->QueuePublish();

                    // §6.3 Headless Auto-Update: persist pre_update_ui_connected in state.json before launching
                    // Setup.exe, and pass /HEADLESSAFTERINSTALL when running pure headless (daemonMode_ && !uiConnected).
                    bool const uiConnectedNow = self->IsUiConnected();
                    bool const relaunchHeadless = self->daemonMode_ && !uiConnectedNow;
                    if (self->controlHost_)
                    {
                        std::string const patch = uiConnectedNow
                            ? R"({"pre_update_ui_connected":true})"
                            : R"({"pre_update_ui_connected":false})";
                        (void)self->controlHost_->StateMergeJson(patch);
                    }

                    auto err = MiDisplay::Updater::LaunchSilentUpgradeAndExit(
                        dl.installerPath,
                        [weak]() {
                            auto s = weak.lock();
                            if (!s) return;
                            // 1. Gracefully ask connected MiDisplayUI.exe to quit before upgrade replacement.
                            if (s->controlHost_ && s->IsUiConnected())
                            {
                                (void)s->controlHost_->SendUiDirective("ui.quit", "{}");
                            }
                            // 2. Restore soft-disabled displays, Gamma ramp, and backlight cleanly.
                            if (s->state)
                            {
                                s->state->PrepareForShutdown();
                            }
                            // 3. Exit message loop cleanly so TrayHost::Run() tears down IPC/tray/window
                            //    and RunTray() releases the single-instance mutex cleanly.
                            if (HWND const wnd = s->HostWindow())
                            {
                                PostMessageW(wnd, WM_CLOSE, 0, 0);
                            }
                            else
                            {
                                PostQuitMessage(0);
                            }
                        },
                        relaunchHeadless);
                    if (!err.ok())
                    {
                        if (self->controlHost_)
                        {
                            (void)self->controlHost_->StateMergeJson(R"({"pre_update_ui_connected":null})");
                        }
                        self->updateState_.phase = UpdatePhase::Failed;
                        self->updateState_.errorMessage = err.message.empty() ? "启动安装程序失败" : err.message;
                        self->QueuePublish();
                    }
                });
            }).detach();
        }

        bool SetCapture(bool enabled)
        {
            auto weak = weak_from_this();
            if (enabled && !keys.Start(
                [weak, queue = callbacks](VolumeKeyAction action) {
                    queue->Post([weak, action] {
                        auto self = weak.lock();
                        if (self && self->capture && self->state) self->state->HandleVolumeKey(action);
                    });
                },
                [st = state](POINT pt) {
                    return st ? st->EvaluateVolumeCaptureAtPoint(pt) : AppState::VolumeHookEvalResult{};
                }))
            {
                return false;
            }
            capture = enabled;
            keys.SetCaptureEnabled(enabled);
            if (state) state->SetCaptureVolumeKeys(enabled);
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

        void ApplyActiveHotkeys()
        {
            auto cfg = StripInputSwitchHotkeys(state->HotkeyConfig());
            auto const customUp = cfg.Binding(Hotkeys::HotkeyAction::BrightnessUp);
            auto const customDown = cfg.Binding(Hotkeys::HotkeyAction::BrightnessDown);

            if (!brightnessKeysEnabled_)
            {
                cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessUp);
                cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessDown);
            }
            else if (!customUp.has_value() && !customDown.has_value())
            {
                // 默认无冲突硬件亮度键：F14（减亮）/ F15（加亮），一旦用户录制自定义快捷键则以自定义为准
                cfg.SetBinding(Hotkeys::HotkeyAction::BrightnessDown, Hotkeys::HotkeyBinding(SoftKvm::kVkF14, 0u));
                cfg.SetBinding(Hotkeys::HotkeyAction::BrightnessUp, Hotkeys::HotkeyBinding(SoftKvm::kVkF15, 0u));
            }
            LogHotkeyStatus(hotkeys.ApplyConfig(cfg));

            SoftKvm::BrightnessHotkeyMatcher matcher{};
            matcher.enabled = brightnessKeysEnabled_;
            matcher.defaultF14F15 = true;
            if (customUp.has_value())
            {
                matcher.upVk = customUp->vk;
                matcher.upMods = Win32ModsToSoftKvmMods(customUp->modifiers);
            }
            if (customDown.has_value())
            {
                matcher.downVk = customDown->vk;
                matcher.downMods = Win32ModsToSoftKvmMods(customDown->modifiers);
            }
            state->SetSoftKvmBrightnessHotkeyMatcher(matcher);
        }

        void StartHotkeys()
        {
            auto weak = weak_from_this();
            GlobalHotkeyCallbacks callbacksTable;
            callbacksTable.onBrightnessUpDown = [weak](bool isRepeat) {
                if (auto self = weak.lock(); self && self->state) self->state->HandleBrightnessKeyDown(1, isRepeat);
            };
            callbacksTable.onBrightnessUpUp = [weak] {
                if (auto self = weak.lock(); self && self->state) self->state->HandleBrightnessKeyUp(1);
            };
            callbacksTable.onBrightnessDownDown = [weak](bool isRepeat) {
                if (auto self = weak.lock(); self && self->state) self->state->HandleBrightnessKeyDown(-1, isRepeat);
            };
            callbacksTable.onBrightnessDownUp = [weak] {
                if (auto self = weak.lock(); self && self->state) self->state->HandleBrightnessKeyUp(-1);
            };
            callbacksTable.onBrightnessHoldPoll = [weak](uint64_t elapsedMs) {
                if (auto self = weak.lock(); self && self->state) self->state->HandleBrightnessHoldPoll(elapsedMs);
            };
            if (!hotkeys.Start(std::move(callbacksTable)))
            {
                Log::Line(L"Global hotkeys could not start");
                return;
            }
            ApplyActiveHotkeys();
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
            if (state) state->SetCaptureVolumeKeys(capture);
            if (!daemonMode_)
            {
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
                tray.SetCalibrationActive(state->IsScreenCalibrationActive());
                tray.SetVisualState(visual, state->TrayTooltip(), state->SelectedIsPortrait());
            }

            auto snap = state->Snapshot();
            // Always update the engine-owned transfer archive + thumbnail requests (headless-safe).
            ObserveEngineTransferHistory(snap);
            if (!daemonMode_)
            {
                UpdateTransferCapsule(snap);
            }
            if (!daemonMode_ || IsUiConnected())
            {
                UpdateBannersFromSnapshot(snap);
                if (snap.hasPendingTrust && !lastSnapshotPendingTrust)
                {
                    RequestUiDirective("ui.open", R"({"surface":"synergy"})", !daemonMode_);
                }
            }
            lastSnapshotPendingTrust = snap.hasPendingTrust;
            SyncAudioMicLevelTimer();
            QueuePublish();
        }

        bool IsUiConnected() const
        {
            if (!controlHost_) return false;
            auto const st = controlHost_->GetUiStatus();
            return st.has_value() && st->connected;
        }

        bool IsAudioUiVisible() const
        {
            if (!controlHost_) return false;
            auto const st = controlHost_->GetUiStatus();
            return st.has_value() && st->connected && !st->openWindows.empty();
        }

        void SyncAudioMicLevelTimer()
        {
            HWND const hwnd = HostWindow();
            if (!hwnd || !state) return;

            bool const pollUi = state->ShouldPollLiveAudioMicLevel();
            bool const sendRemote = state->ShouldSendAudioMicLevelToPeer();
            bool const visibleNow = IsAudioUiVisible();
            if (visibleNow)
            {
                audioMicUiShowGraceUntil_ = 0u;
            }
            bool const inGrace = (audioMicUiShowGraceUntil_ != 0u && GetTickCount64() < audioMicUiShowGraceUntil_);
            if (!inGrace)
            {
                audioMicUiShowGraceUntil_ = 0u;
            }
            bool const needUiTicks = pollUi && (visibleNow || inGrace);
            bool const needTimer = needUiTicks || sendRemote;

            if (needTimer)
            {
                if (!audioMicLevelTimerActive_)
                {
                    SetTimer(hwnd, AudioMicLevelTimer, 40, nullptr);
                    audioMicLevelTimerActive_ = true;
                }
            }
            else
            {
                if (audioMicLevelTimerActive_)
                {
                    KillTimer(hwnd, AudioMicLevelTimer);
                    audioMicLevelTimerActive_ = false;
                }
                if (lastPublishedAudioMicLevel_ != 0u)
                {
                    lastPublishedAudioMicLevel_ = 0u;
                    QueuePublish();
                }
            }
        }

        void OnAudioMicLevelTimerTick()
        {
            HWND const hwnd = HostWindow();
            if (!state)
            {
                if (hwnd && audioMicLevelTimerActive_)
                {
                    KillTimer(hwnd, AudioMicLevelTimer);
                    audioMicLevelTimerActive_ = false;
                }
                return;
            }

            state->TickAudioMicLevelSync();

            bool const pollUi = state->ShouldPollLiveAudioMicLevel();
            bool const sendRemote = state->ShouldSendAudioMicLevelToPeer();
            bool const visibleNow = IsAudioUiVisible();
            if (visibleNow)
            {
                audioMicUiShowGraceUntil_ = 0u;
            }
            bool const inGrace = (audioMicUiShowGraceUntil_ != 0u && GetTickCount64() < audioMicUiShowGraceUntil_);
            if (!inGrace)
            {
                audioMicUiShowGraceUntil_ = 0u;
            }
            bool const needUiTicks = pollUi && (visibleNow || inGrace);

            if (!needUiTicks && !sendRemote)
            {
                if (hwnd && audioMicLevelTimerActive_)
                {
                    KillTimer(hwnd, AudioMicLevelTimer);
                    audioMicLevelTimerActive_ = false;
                }
                if (lastPublishedAudioMicLevel_ != 0u)
                {
                    lastPublishedAudioMicLevel_ = 0u;
                    QueuePublish();
                }
                return;
            }

            if (needUiTicks)
            {
                uint16_t const cur = state->GetLiveAudioMicLevelPermille();
                uint16_t const diff = (cur >= lastPublishedAudioMicLevel_)
                    ? static_cast<uint16_t>(cur - lastPublishedAudioMicLevel_)
                    : static_cast<uint16_t>(lastPublishedAudioMicLevel_ - cur);
                if (diff >= 8u || (cur == 0u && lastPublishedAudioMicLevel_ != 0u))
                {
                    lastPublishedAudioMicLevel_ = cur;
                    if (controlHost_ && !shuttingDown_.load(std::memory_order_acquire))
                    {
                        PeerProtocol::Json::Object p;
                        p["mic_level"] = PeerProtocol::Json::Value(static_cast<double>(cur) / 1000.0);
                        uint64_t seq = 0u;
                        if (controlHost_->BroadcastEvent(
                                "audio",
                                "audio.mic_level",
                                false,
                                PeerProtocol::Json::Stringify(PeerProtocol::Json::Value(std::move(p))),
                                &seq) == MD_OK && controlRpc_)
                        {
                            controlRpc_->SyncEventSeq(seq);
                        }
                    }
                }
            }
            else if (lastPublishedAudioMicLevel_ != 0u)
            {
                lastPublishedAudioMicLevel_ = 0u;
                QueuePublish();
            }
        }

        void QueuePublish(bool structural = false)
        {
            if (structural) pendingPublishStructural_ = true;
            if (!publishQueued && HostWindow())
                publishQueued = PostMessageW(HostWindow(), PublishState, 0, 0) != FALSE;
        }

        void CollectUi()
        {
            if (!child || WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0) return;
            DWORD status{};
            if (GetExitCodeProcess(child.get(), &status))
            {
                Log::Line(L"GPUI UI exit pid=" + std::to_wstring(GetProcessId(child.get())) +
                    L" status=" + std::to_wstring(status));
            }
            child.close();
            if (HWND const wnd = HostWindow())
            {
                KillTimer(wnd, UiExitTimer);
            }
            SyncAudioMicLevelTimer();
            if (state) state->CancelDrags();
            // Phase 2: Do NOT auto-respawn MiDisplayUI.exe after it exits; stay 0 GPU RAM until next demand.
        }

        bool LaunchUiOnDemand(std::optional<std::string_view> surface = std::nullopt)
        {
            CollectUi();
            if (child && WaitForSingleObject(child.get(), 0) == WAIT_TIMEOUT)
            {
                AllowSetForegroundWindow(GetProcessId(child.get()));
                return true;
            }
            wchar_t path[32768]{};
            auto length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
            if (!length || length >= std::size(path)) return false;
            std::wstring childPath(path, length);
            auto slash = childPath.find_last_of(L"\\/");
            if (slash == std::wstring::npos) return false;
            childPath.resize(slash + 1);
            childPath += L"MiDisplayUI.exe";
            if (wcscpy_s(path, std::size(path), childPath.c_str()) != 0) return false;

            // Phase 2: Pure JSON-RPC 2.0 `--ipc` launch matching ui-gpui/windows/host.cpp
            // (`--ipc [--config-dir <dir>] [--surface <panel|center|synergy|audio|preferences>]`).
            std::wstring args = L"\"" + childPath + L"\" --ipc";
            if (options_.HasIsolatedConfigDir())
            {
                args += L" --config-dir \"" + Util::Utf8ToWide(options_.configDirUtf8) + L"\"";
            }
            if (surface.has_value()
                && (*surface == "panel" || *surface == "center" || *surface == "synergy"
                    || *surface == "audio" || *surface == "preferences"))
            {
                args += L" --surface " + Util::Utf8ToWide(std::string(*surface));
            }

            STARTUPINFOW startup{ sizeof(startup) };
            PROCESS_INFORMATION info{};
            if (!CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info))
            {
                Log::Line(L"Unable to start MiDisplayUI.exe --ipc: " + std::to_wstring(GetLastError()));
                return false;
            }
            CloseHandle(info.hThread);
            child.attach(info.hProcess);
            AllowSetForegroundWindow(info.dwProcessId);
            Log::Line(L"MiDisplayUI.exe --ipc started pid=" + std::to_wstring(info.dwProcessId));
            return true;
        }

        void FlushPendingUiDirectives()
        {
            HWND const hwnd = HostWindow();
            if (!controlHost_ || pendingUiDirectives_.empty())
            {
                if (hwnd) KillTimer(hwnd, UiDirectiveRetryTimer);
                return;
            }
            ULONGLONG const now = GetTickCount64();
            pendingUiDirectives_.erase(
                std::remove_if(pendingUiDirectives_.begin(), pendingUiDirectives_.end(),
                    [&](PendingUiDirective const& d) {
                        return (now - d.enqueuedAtMs) > UiDirectiveRetryTimeoutMs;
                    }),
                pendingUiDirectives_.end());
            if (pendingUiDirectives_.empty())
            {
                if (hwnd) KillTimer(hwnd, UiDirectiveRetryTimer);
                return;
            }

            size_t deliveredCount = 0u;
            while (deliveredCount < pendingUiDirectives_.size())
            {
                auto const& d = pendingUiDirectives_[deliveredCount];
                MdStatus const st = controlHost_->SendUiDirective(d.action, d.paramsJson);
                if (st == MD_ERR_NOT_INITIALIZED)
                {
                    break;
                }
                ++deliveredCount;
            }
            if (deliveredCount > 0u)
            {
                pendingUiDirectives_.erase(
                    pendingUiDirectives_.begin(),
                    pendingUiDirectives_.begin() + static_cast<ptrdiff_t>(deliveredCount));
                SyncAudioMicLevelTimer();
            }
            if (pendingUiDirectives_.empty() && hwnd)
            {
                KillTimer(hwnd, UiDirectiveRetryTimer);
            }
        }

        void RequestUiDirective(std::string action, std::string paramsJson, bool launchIfDisconnected)
        {
            if (!controlHost_) return;
            if (auto st = controlHost_->GetUiStatus(); st && st->connected && st->pid != 0u)
            {
                AllowSetForegroundWindow(st->pid);
            }
            if (controlHost_->SendUiDirective(action, paramsJson) == MD_OK)
            {
                audioMicUiShowGraceUntil_ = GetTickCount64() + 600u;
                SyncAudioMicLevelTimer();
                return;
            }
            if (!launchIfDisconnected) return;
            std::optional<std::string> launchSurface;
            if (auto parsed = PeerProtocol::Json::Parse(paramsJson); parsed && parsed->IsObject())
            {
                if (auto const* s = parsed->Get("surface"); s && s->IsString() && !s->AsString().empty())
                {
                    launchSurface = s->AsString();
                }
            }
            if (!LaunchUiOnDemand(launchSurface ? std::optional<std::string_view>(*launchSurface) : std::nullopt)) return;
            pendingUiDirectives_.push_back(PendingUiDirective{
                std::move(action),
                std::move(paramsJson),
                GetTickCount64()
            });
            audioMicUiShowGraceUntil_ = GetTickCount64() + 1200u;
            SyncAudioMicLevelTimer();
            if (HWND const hwnd = HostWindow())
            {
                SetTimer(hwnd, UiDirectiveRetryTimer, 80, nullptr);
            }
        }

        MiDisplay::ControlRpc::ActionOutcome DispatchUiDirectiveFromRpc(
            std::string_view action,
            std::string const& paramsJson,
            bool launchUi)
        {
            using namespace MiDisplay::ControlRpc;
            if (!controlHost_)
            {
                return ActionOutcome::Fail(RpcError::Make(
                    kErrEngineUnavailable, "IPC_UNAVAILABLE", "Control host is not initialized"));
            }
            std::string resultJson;
            MdStatus const st = controlHost_->SendUiDirective(action, paramsJson, &resultJson);
            if (st == MD_OK)
            {
                PeerProtocol::Json::Object res;
                res["delivered"] = PeerProtocol::Json::Value(true);
                return ActionOutcome::Ok(std::move(res));
            }
            if (st == MD_ERR_NOT_INITIALIZED)
            {
                if (action == "ui.close" || action == "ui.quit")
                {
                    PeerProtocol::Json::Object res;
                    res["delivered"] = PeerProtocol::Json::Value(false);
                    res["already_closed"] = PeerProtocol::Json::Value(true);
                    return ActionOutcome::Ok(std::move(res));
                }
                std::optional<std::string> launchSurface;
                if (auto parsed = PeerProtocol::Json::Parse(paramsJson); parsed && parsed->IsObject())
                {
                    if (auto const* s = parsed->Get("surface"); s && s->IsString() && !s->AsString().empty())
                    {
                        launchSurface = s->AsString();
                    }
                }
                if (launchUi && LaunchUiOnDemand(launchSurface ? std::optional<std::string_view>(*launchSurface) : std::nullopt))
                {
                    pendingUiDirectives_.push_back(PendingUiDirective{
                        std::string(action),
                        paramsJson,
                        GetTickCount64()
                    });
                    if (HWND const hwnd = HostWindow())
                    {
                        SetTimer(hwnd, UiDirectiveRetryTimer, 80, nullptr);
                    }
                    PeerProtocol::Json::Object res;
                    res["launched_ui"] = PeerProtocol::Json::Value(true);
                    res["queued"] = PeerProtocol::Json::Value(true);
                    return ActionOutcome::Ok(std::move(res));
                }
                return ActionOutcome::Fail(RpcError::Make(
                    kErrGuiNotConnected, "GUI_NOT_CONNECTED",
                    "MiDisplayUI is not connected (start MiDisplayUI or pass launch_ui=true)"));
            }
            return ActionOutcome::Fail(RpcError::Make(
                kErrInvalidParams, "INVALID_PARAMS",
                "Failed to send UI directive: " + std::string(action)));
        }

        TrayIcon tray;
        std::shared_ptr<CallbackQueue> callbacks = std::make_shared<CallbackQueue>();
        std::shared_ptr<AppState> state;
        AudioAwareVolumeKeys keys;
        GlobalHotkeys hotkeys;

        // Lazy native passive click-through overlays (D2D/DWrite stay unloaded during idle!)
        std::unique_ptr<TransferHud::TransferCapsuleHud> transferCapsule_;
        std::unique_ptr<VolumeHud> nativeHud_;
        std::unique_ptr<VolumeHud> identifyHud_;

        // Transient host state for tools, banners, and updates (zero WM_COPYDATA / zero ui-gpui/ bridge!)
        std::vector<SystemDisplay::DisplayInfo> cachedDisplays_;
        mutable std::unordered_map<std::wstring, std::vector<SystemDisplay::DisplayModeOption>> displayModeCacheByGdi_;
        MiDisplay::EngineHistory::TransferAndClipboardHistoryStore engineHistory_;
        static constexpr size_t kMaxLayoutUndoDepth = 20u;
        std::vector<std::vector<PeerProtocol::UnifiedDisplayPlacement>> layoutUndoStack_;

        std::vector<std::string> unassignedDiscoveredIps_;
        std::unordered_set<std::string> explicitlyUnboundIps_;
        bool lanScanning_{ false };

        std::unique_ptr<BleManager> bleDiscoveryManager_;
        std::vector<BleProtocol::DiscoveredBleDevice> discoveredBleDevices_;
        bool bleDiscovering_{ false };
        bool bleProvisioningBusy_{ false };
        std::string toolFeedback_;

        std::string audioCalibrationStatus_{ "idle" };
        ULONGLONG audioCalibrationStartedAt_{ 0 };
        bool audioMicLevelTimerActive_{ false };
        uint16_t lastPublishedAudioMicLevel_{ 0u };
        ULONGLONG audioMicUiShowGraceUntil_{ 0u };

        // UI preferences cached purely from config.toml (zero Phase 1 Registry mirroring)
        std::string uiTheme_{ "glass" };
        std::string uiAppearance_{ "system" };
        uint8_t uiEmbossDepth_{ 50u };
        bool showDisplayCard_{ true };
        bool showPictureControls_{ true };
        bool showDisplayPower_{ true };
        bool showTopologyRebuild_{ true };
        bool showAudioMixer_{ true };
        bool brightnessKeysEnabled_{ false };
        bool brightnessKeysConfiguredInToml_{ false };
        bool hudEnabled_{ true };
        bool filesNoticeEnabled_{ true };
        bool devicesNoticeEnabled_{ true };
        std::optional<MiDisplay::ControlRpc::HudLevelInfo> hudLevel_;
        std::optional<MiDisplay::ControlRpc::NoticeBannerInfo> banner_;
        std::optional<MiDisplay::ControlRpc::NoticeBannerInfo> deferredBanner_;
        bool sessionLocked_{ false };
        bool wtsRegistered_{ false };
        std::atomic<bool> btProbeInFlight_{ false };
        bool bluetoothRadioReady_{ false };

        UpdateStateInput updateState_{};
        std::optional<MiDisplay::Updater::ReleaseAssetInfo> latestRelease_;
        std::shared_ptr<std::atomic<bool>> updateCancelFlag_ = std::make_shared<std::atomic<bool>>(false);

        bool lastPeerControlConnected_{ false };
        bool lastCalibrationActive_{ false };
        std::unordered_set<uint32_t> notifiedCompletedTransfers_;

        MiDisplay::EngineLaunchOptions options_{};
        bool daemonMode_{ false };
        bool restoreDisplaysOnShutdown_{ true };
        std::atomic<bool> shuttingDown_{ false };
        ULONGLONG startedAtMs_{ 0u };
        HWND headlessWindow_{ nullptr };
        std::unique_ptr<MiDisplay::RustControlHost> controlHost_;
        std::unique_ptr<WindowsControlEngineHost> controlRpcHost_;
        std::unique_ptr<MiDisplay::ControlRpc::ControlRpcDispatcher> controlRpc_;

        bool capture{};
        bool transferTimerActive{};
        winrt::handle child;
        bool publishQueued{};
        bool pendingPublishStructural_{ false };
        bool lastSnapshotPendingTrust{};
        std::vector<PendingUiDirective> pendingUiDirectives_;
    };
}

int RunTray(MiDisplay::EngineLaunchOptions const& options)
{
    if (options.invalidArgs)
    {
        MiDisplay::AppLogger::Shared().Error(
            "Invalid launch arguments: " + options.errorMessage,
            MiDisplay::LogCategory::App);
        return 2;
    }

    if (options.HasIsolatedConfigDir())
    {
        std::wstring const dirW = Util::Utf8ToWide(options.configDirUtf8);
        SetEnvironmentVariableW(L"MIDISPLAY_CONFIG_DIR", dirW.c_str());
        Config::SetConfigDirOverride(dirW);
    }

    std::wstring const mutexName = MiDisplay::LaunchOptions::BuildInstanceMutexNameW(options);
    std::wstring const hostWindowTitle = MiDisplay::LaunchOptions::BuildHostWindowTitleW(options);
    HANDLE instance = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!instance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        if (options.daemonMode)
        {
            // Headless --daemon launch is idempotent when an instance already owns this config-dir mutex.
            CloseHandle(instance);
            return 0;
        }
        HWND window{};
        for (int i = 0; !window && i < 50; ++i)
        {
            window = options.HasIsolatedConfigDir()
                ? FindWindowW(kTrayWindowClass, hostWindowTitle.c_str())
                : FindWindowW(kTrayWindowClass, nullptr);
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
    auto host = std::make_shared<TrayHost>(options);
    int result = host->Run();
    CloseHandle(instance);
    return result;
}
