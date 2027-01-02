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

#include "bridge_arrangement.hpp"
#include "bridge_audio.hpp"
#include "bridge_collaboration.hpp"
#include "bridge_displays.hpp"
#include "bridge_preferences.hpp"
#include "bridge_types.hpp"
#include "display_names.hpp"
#include "ipc_protocol.hpp"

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
    using namespace MiDisplay::GpuiIpc;

    constexpr UINT RunCallbacks = WM_APP + 140;
    constexpr UINT PublishState = WM_APP + 141;
    constexpr UINT_PTR PollTimer = 1;
    constexpr UINT_PTR FirstRunTimer = 2;
    constexpr UINT_PTR PublishRetryTimer = 3;
    constexpr UINT_PTR UiExitTimer = 4;
    constexpr UINT_PTR DisplayChangeTimer = 6;
    constexpr UINT_PTR OffHostDisconnectTimer = 7;
    constexpr UINT_PTR TransferTickTimer = 8;
    constexpr UINT_PTR AudioCalibrateTimer = 9;
    constexpr UINT_PTR HudAutoHideTimer = 10;
    constexpr UINT_PTR NoticeAutoHideTimer = 11;
    constexpr UINT_PTR AudioMicLevelTimer = 12;
    constexpr UINT_PTR MouseSpeedTimer = 13;
    constexpr ULONGLONG UiStartupTimeoutMs = 15000;
    constexpr ULONGLONG UiResidentMinUptimeMs = 5000;

    constexpr wchar_t kPrefsRegPath[] = L"Software\\Wuhan\\MiDisplay";
    constexpr wchar_t kPrefHudEnabledVal[] = L"GpuiHudEnabled";
    constexpr wchar_t kPrefFilesNoticeVal[] = L"GpuiFilesNoticeEnabled";
    constexpr wchar_t kPrefDevicesNoticeVal[] = L"GpuiDevicesNoticeEnabled";
    constexpr wchar_t kPrefBrightnessEnabledVal[] = L"GpuiBrightnessKeysEnabled";

    bool ReadRegBool(wchar_t const* valueName, bool defaultValue) noexcept
    {
        if (Config::IsIsolatedConfigDir())
        {
            return defaultValue;
        }
        DWORD val = 0;
        DWORD sz = sizeof(val);
        if (RegGetValueW(HKEY_CURRENT_USER, kPrefsRegPath, valueName, RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS)
        {
            return val != 0;
        }
        return defaultValue;
    }

    void WriteRegBool(wchar_t const* valueName, bool value) noexcept
    {
        if (Config::IsIsolatedConfigDir())
        {
            return;
        }
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kPrefsRegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        {
            return;
        }
        DWORD dw = value ? 1u : 0u;
        RegSetValueExW(key, valueName, 0, REG_DWORD, reinterpret_cast<BYTE const*>(&dw), sizeof(dw));
        RegCloseKey(key);
    }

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

    // Parse "<win32ModMask>:<vk>" emitted by native_dialogs_win32::ShowHotkeyCaptureDialog.
    bool ParseHotkeySpec(std::string_view spec, uint32_t& outWin32Mods, uint32_t& outVk) noexcept
    {
        auto colon = spec.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= spec.size())
        {
            return false;
        }
        auto parseUint = [](std::string_view s, uint32_t& out) noexcept -> bool {
            uint64_t val = 0;
            for (char ch : s)
            {
                if (ch < '0' || ch > '9') return false;
                val = val * 10u + static_cast<uint64_t>(ch - '0');
                if (val > 0xFFFFu) return false;
            }
            out = static_cast<uint32_t>(val);
            return true;
        };
        return parseUint(spec.substr(0, colon), outWin32Mods)
            && parseUint(spec.substr(colon + 1), outVk);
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

    std::string FormatLocalTimeHHMM(uint64_t epochSec)
    {
        if (epochSec == 0u) return {};
        std::time_t const t = static_cast<std::time_t>(epochSec);
        std::tm localTm{};
        if (localtime_s(&localTm, &t) != 0) return {};
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "%02d:%02d", localTm.tm_hour, localTm.tm_min);
        return std::string(buf);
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

    std::string FormatTransferSizeUtf8(uint64_t bytesDone, uint64_t totalBytes)
    {
        if (totalBytes > 0)
        {
            return Util::WideToUtf8(TransferHud::FormatByteSizeW(bytesDone)) + " / "
                + Util::WideToUtf8(TransferHud::FormatByteSizeW(totalBytes));
        }
        if (bytesDone > 0)
        {
            return Util::WideToUtf8(TransferHud::FormatByteSizeW(bytesDone));
        }
        return {};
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
            hudEnabled_ = ReadRegBool(kPrefHudEnabledVal, true);
            filesNoticeEnabled_ = ReadRegBool(kPrefFilesNoticeVal, true);
            devicesNoticeEnabled_ = ReadRegBool(kPrefDevicesNoticeVal, true);

            auto weakSelf = weak_from_this();
            std::wstring const hostTitle = MiDisplay::LaunchOptions::BuildHostWindowTitleW(options_);

            if (daemonMode_)
            {
                // Headless --daemon mode: create minimal hidden Win32 message window only.
                // Zero TrayIcon, zero Shell_NotifyIconW, zero GDI+, zero MiDisplayUI.exe, zero d3d11.dll.
                if (!InstallHeadlessWindow(hostTitle)) return 1;
            }
            else
            {
                // Native Win32 tray context menu (no WinUI context menu handler)
                if (!tray.Install([weakSelf] {
                    if (auto self = weakSelf.lock()) self->Show(View::TogglePanel);
                }, [weakSelf](int command) {
                    auto self = weakSelf.lock();
                    if (!self) return;
                    switch (command)
                    {
                    case 1: self->Show(View::Panel); break;
                    case 2: if (self->state) self->state->Refresh(); break;
                    case 3: self->Show(View::Settings); break;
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
            InitializeControlHostAndMigrate();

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

            {
                auto const& hk = state->HotkeyConfig();
                bool const hasAnyBrightnessBinding =
                    hk.Binding(Hotkeys::HotkeyAction::BrightnessUp).has_value()
                    || hk.Binding(Hotkeys::HotkeyAction::BrightnessDown).has_value();
                brightnessKeysEnabled_ = ReadRegBool(kPrefBrightnessEnabledVal, hasAnyBrightnessBinding);
            }
            StartHotkeys();
            RefreshBluetoothRadioAsync();
            RefreshCachedPhysicalDisplays();
            InitializeControlRpcDispatcher();
            StartControlHostIpc();
            Changed();

            SetTimer(hostHwnd, PollTimer, 10000, nullptr);
            if (!daemonMode_ && !state->Configured()) SetTimer(hostHwnd, FirstRunTimer, 800, nullptr);
            state->Refresh();
            Log::Line(daemonMode_ ? L"headless daemon installed" : L"tray installed");

            if (!daemonMode_)
            {
                // Pre-start resident GPUI frontend (`MiDisplayUI.exe`) hidden for 0ms instant open.
                if (!StartUi()) Log::Line(L"Resident GPUI process could not be pre-started");

                if (PreviewEnabled(L"MIDISPLAY_NO_AUTO_HIDE") || PreviewEnabled(L"MONITORSWITCH_NO_AUTO_HIDE"))
                    Show(View::Panel);
                if (PreviewEnabled(L"MIDISPLAY_PREVIEW_SETTINGS") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_SETTINGS"))
                    Show(View::Settings);
                if (PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD") || PreviewEnabled(L"MIDISPLAY_PREVIEW_HUD", L'2')
                    || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_HUD", L'2'))
                    Show(View::PreviewHud);
            }

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Log::Line(daemonMode_ ? L"headless daemon exiting" : L"tray exiting");

            shuttingDown_.store(true, std::memory_order_release);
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
                TerminateProcess(child.get(), 0);
                WaitForSingleObject(child.get(), 300);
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
                info.uiConnected = (m_host.child && m_host.endpoint != nullptr);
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
                if (m_host.daemonMode_)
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
                Config::GpuiPreferencesBits bits{};
                if (auto rawPrefs = Config::ReadRawGpuiPreferences())
                {
                    if (auto decoded = Config::DecodeGpuiPreferences(*rawPrefs))
                    {
                        bits = *decoded;
                    }
                }
                uiSec["theme"] = Value(bits.soft ? "soft" : "glass");
                uiSec["appearance"] = Value(bits.dark ? "dark" : "light");
                uiSec["emboss_depth"] = Value(static_cast<int64_t>(bits.embossDepth));
                uiSec["show_hud"] = Value(m_host.hudEnabled_);
                uiSec["show_monitor_volume_osd"] = Value(Config::ShowMonitorVolumeOsd().value_or(false));
                uiSec["notify_files"] = Value(m_host.filesNoticeEnabled_);
                uiSec["notify_devices"] = Value(m_host.devicesNoticeEnabled_);
                Object panelSec;
                panelSec["show_display_card"] = Value(Config::ShowDisplayCardInPanel());
                panelSec["show_picture_controls"] = Value(Config::ShowPictureControlsInPanel());
                panelSec["show_display_power"] = Value(bits.showDisplayPower);
                panelSec["show_topology_rebuild"] = Value(bits.showTopologyRebuild);
                panelSec["show_audio_mixer"] = Value(Config::ShowAudioMixerInPanel());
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
                    else if (k == "ui.show_hud")
                    {
                        m_host.hudEnabled_ = v.AsBool(true);
                        WriteRegBool(kPrefHudEnabledVal, m_host.hudEnabled_);
                    }
                    else if (k == "ui.show_monitor_volume_osd")
                        Config::SetShowMonitorVolumeOsd(v.AsBool());
                    else if (k == "ui.notify_files")
                    {
                        m_host.filesNoticeEnabled_ = v.AsBool(true);
                        WriteRegBool(kPrefFilesNoticeVal, m_host.filesNoticeEnabled_);
                    }
                    else if (k == "ui.notify_devices")
                    {
                        m_host.devicesNoticeEnabled_ = v.AsBool(true);
                        WriteRegBool(kPrefDevicesNoticeVal, m_host.devicesNoticeEnabled_);
                    }
                    else if (k == "ui.panel.show_display_card" && m_host.state)
                        m_host.state->SetShowDisplayCard(v.AsBool(true));
                    else if (k == "ui.panel.show_picture_controls" && m_host.state)
                        m_host.state->SetShowPictureControls(v.AsBool(true));
                    else if (k == "ui.panel.show_audio_mixer" && m_host.state)
                        m_host.state->SetShowAudioMixerInPanel(v.AsBool(true));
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
                        WriteRegBool(kPrefBrightnessEnabledVal, m_host.brightnessKeysEnabled_);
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
                        m_host.SyncMirroredUiStateFromControlHost();
                    }
                }
                return info;
            }

            Config::GpuiPreferencesBits ReadCurrentGpuiPreferences() const override
            {
                if (auto rawPrefs = Config::ReadRawGpuiPreferences())
                {
                    if (auto decoded = Config::DecodeGpuiPreferences(*rawPrefs))
                    {
                        return *decoded;
                    }
                }
                Config::GpuiPreferencesBits bits{};
                bits.showPictureControls = Config::ShowPictureControlsInPanel();
                bits.showAudioMixer = Config::ShowAudioMixerInPanel();
                return bits;
            }

            void MirrorGpuiPreferencesIfNeeded(Config::GpuiPreferencesBits const& bits) override
            {
                (void)Config::MirrorGpuiPreferences(bits);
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
                            dd.systemName = Util::WideToUtf8(sysD.friendlyName);
                            dd.widthPx = sysD.bounds.Width();
                            dd.heightPx = sysD.bounds.Height();
                            dd.rotationDegrees = sysD.rotationDegrees;
                            dd.refreshHz = sysD.refreshRateHz;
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

            // --- Phase 2: ui.* domain ---
            MiDisplay::ControlRpc::UiStatusInfo GetUiStatus() const override
            {
                MiDisplay::ControlRpc::UiStatusInfo info{};
                info.connected = (m_host.child && m_host.endpoint != nullptr);
                if (m_host.child) info.pid = static_cast<uint32_t>(GetProcessId(m_host.child.get()));
                return info;
            }

            MiDisplay::ControlRpc::ActionOutcome OpenUiSurface(std::string_view surface, bool launchUi) override
            {
                using namespace MiDisplay::ControlRpc;
                bool const connected = (m_host.child && m_host.endpoint != nullptr);
                if (!connected && (m_host.daemonMode_ || !launchUi))
                {
                    return ActionOutcome::Fail(RpcError::Make(
                        kErrGuiNotConnected, "GUI_NOT_CONNECTED",
                        "MiDisplayUI is not connected (pass launch_ui=true to start it)"));
                }
                View view = View::Panel;
                if (surface == "center" || surface == "preferences") view = View::Settings;
                else if (surface == "synergy") view = View::SettingsSynergy;
                else if (surface == "audio") view = View::SettingsAudio;
                else if (surface == "panel" || surface.empty()) view = View::Panel;
                else return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "Unknown UI surface"));
                m_host.Show(view);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome CloseUiSurface(std::optional<std::string_view>) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!(m_host.child && m_host.endpoint != nullptr))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "MiDisplayUI is not connected"));
                }
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome ToggleUiSurface(std::string_view surface, bool launchUi) override
            {
                using namespace MiDisplay::ControlRpc;
                bool const connected = (m_host.child && m_host.endpoint != nullptr);
                if (!connected && (m_host.daemonMode_ || !launchUi))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "MiDisplayUI is not connected"));
                }
                if (surface.empty() || surface == "panel")
                {
                    m_host.Show(View::TogglePanel);
                    return ActionOutcome::Ok();
                }
                return OpenUiSurface(surface, launchUi);
            }

            MiDisplay::ControlRpc::ActionOutcome QuitUi() override
            {
                if (m_host.child)
                {
                    m_host.pendingViews.clear();
                    (void)m_host.StopUi(0);
                }
                return MiDisplay::ControlRpc::ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome PreviewHud(bool launchUi) override
            {
                using namespace MiDisplay::ControlRpc;
                bool const connected = (m_host.child && m_host.endpoint != nullptr);
                if (!connected && (m_host.daemonMode_ || !launchUi))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "MiDisplayUI is not connected"));
                }
                if (m_host.HostWindow()) KillTimer(m_host.HostWindow(), HudAutoHideTimer);
                (void)m_host.prefsCtrl_.PresentLevel("亮度预览", 72, false, false, false, false, true);
                if (m_host.HostWindow()) SetTimer(m_host.HostWindow(), HudAutoHideTimer, 1700, nullptr);
                (void)m_host.SendSnapshot();
                m_host.Show(View::PreviewHud);
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome TestNotice(bool launchUi) override
            {
                using namespace MiDisplay::ControlRpc;
                bool const connected = (m_host.child && m_host.endpoint != nullptr);
                if (!connected && (m_host.daemonMode_ || !launchUi))
                {
                    return ActionOutcome::Fail(RpcError::Make(kErrGuiNotConnected, "GUI_NOT_CONNECTED", "MiDisplayUI is not connected"));
                }
                if (m_host.HostWindow()) KillTimer(m_host.HostWindow(), NoticeAutoHideTimer);
                m_host.prefsCtrl_.DismissBanner();
                (void)m_host.SendSnapshot();
                m_host.Show(View::Notice);
                return ActionOutcome::Ok();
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
                if (m_host.daemonMode_)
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
                std::string const srcHost(StripCanonicalEntityPrefix(sourceId, "host:"));
                std::string const dstOut(StripCanonicalEntityPrefix(targetId, "audio:"));
                if (srcHost.empty() || dstOut.empty())
                    return ActionOutcome::Fail(RpcError::Make(kErrInvalidParams, "INVALID_PARAMS", "source_id and target_id required"));
                auto const status = GetAudioStatus();
                // Support mic -> host routing when sourceId matches a known mic
                std::string const srcAudio(StripCanonicalEntityPrefix(sourceId, "audio:"));
                for (auto const& mic : status.mics)
                {
                    if (mic.globalId == srcAudio)
                    {
                        std::string const dstHost(StripCanonicalEntityPrefix(targetId, "host:"));
                        for (auto const& h : status.hosts)
                        {
                            if (h.hostId == dstHost)
                            {
                                if (h.receivesActiveMic != enabled)
                                {
                                    m_host.state->HandleAudioMixerCommand(
                                        MakeAudioPayload(AudioUiOp::ToggleMicReceiver, 0, mic.globalId, dstHost));
                                }
                                return ActionOutcome::Ok();
                            }
                        }
                        return ActionOutcome::Fail(RpcError::Make(kErrTargetResolution, "NOT_FOUND", "Target audio host not found"));
                    }
                }
                m_host.state->HandleAudioMixerCommand(
                    MakeAudioPayload(AudioUiOp::SetOutputHostRoute, enabled ? 1 : 0, dstOut, srcHost));
                return ActionOutcome::Ok();
            }

            MiDisplay::ControlRpc::ActionOutcome SetAudioVolume(std::string_view targetId, int volume) override
            {
                using namespace MiDisplay::ControlRpc;
                if (!m_host.state) return ActionOutcome::Fail(RpcError::Make(kErrInternalError, "INTERNAL_ERROR", "AppState not initialized"));
                int const clamped = std::clamp(volume, 0, 100);
                if (targetId == "master")
                {
                    m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::SetMasterOutputVolume, clamped));
                    return ActionOutcome::Ok();
                }
                if (targetId.rfind("host:", 0) == 0)
                {
                    std::string const hostRaw(StripCanonicalEntityPrefix(targetId, "host:"));
                    m_host.state->HandleAudioMixerCommand(
                        MakeAudioPayload(AudioUiOp::SetHostVolume, std::clamp(clamped, 1, 100), hostRaw));
                    return ActionOutcome::Ok();
                }
                std::string const rawAudio(StripCanonicalEntityPrefix(targetId, "audio:"));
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
                for (auto const& h : status.hosts)
                {
                    if (h.hostId == targetId)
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
                if (targetId == "master")
                {
                    if (status.masterMuted != muted)
                    {
                        m_host.state->HandleAudioMixerCommand(MakeAudioPayload(AudioUiOp::ToggleMasterOutputMute));
                    }
                    return ActionOutcome::Ok();
                }
                if (targetId.rfind("host:", 0) == 0)
                {
                    std::string const hostRaw(StripCanonicalEntityPrefix(targetId, "host:"));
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
                std::string const rawAudio(StripCanonicalEntityPrefix(targetId, "audio:"));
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
                        m_host.brightnessKeysEnabled_ = true;
                        WriteRegBool(kPrefBrightnessEnabledVal, true);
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
                if (m_host.daemonMode_)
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

        void SyncMirroredUiStateFromConfigValue(PeerProtocol::Json::Value const& cfgVal)
        {
            if (auto const* ui = cfgVal.Get("ui"); ui && ui->IsObject())
            {
                if (auto const* v = ui->Get("show_hud"); v && v->IsBool())
                {
                    hudEnabled_ = v->AsBool();
                    WriteRegBool(kPrefHudEnabledVal, hudEnabled_);
                }
                if (auto const* v = ui->Get("notify_files"); v && v->IsBool())
                {
                    filesNoticeEnabled_ = v->AsBool();
                    WriteRegBool(kPrefFilesNoticeVal, filesNoticeEnabled_);
                }
                if (auto const* v = ui->Get("notify_devices"); v && v->IsBool())
                {
                    devicesNoticeEnabled_ = v->AsBool();
                    WriteRegBool(kPrefDevicesNoticeVal, devicesNoticeEnabled_);
                }
                // Short-term Phase 1 mirror of GpuiPreferences preserving untouched bits (e.g. reducedMotion)
                Config::GpuiPreferencesBits baseBits{};
                if (auto raw = Config::ReadRawGpuiPreferences())
                {
                    if (auto decoded = Config::DecodeGpuiPreferences(*raw)) baseBits = *decoded;
                }
                auto const merged = MiDisplay::MergeGpuiPreferencesFromConfigJson(cfgVal, baseBits);
                (void)Config::MirrorGpuiPreferences(merged);
            }
            if (auto const* hk = cfgVal.Get("hotkeys"); hk && hk->IsObject())
            {
                if (auto const* v = hk->Get("capture_brightness_keys"); v && v->IsBool())
                {
                    brightnessKeysEnabled_ = v->AsBool();
                    WriteRegBool(kPrefBrightnessEnabledVal, brightnessKeysEnabled_);
                }
            }
        }

        void SyncMirroredUiStateFromControlHost()
        {
            if (!controlHost_) return;
            if (auto raw = controlHost_->ConfigGetJson(std::nullopt))
            {
                if (auto parsed = PeerProtocol::Json::Parse(*raw))
                {
                    SyncMirroredUiStateFromConfigValue(*parsed);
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
                    SyncMirroredUiStateFromConfigValue(*cfg);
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
            SyncMirroredUiStateFromControlHost();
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

        static double UptimeSec() noexcept
        {
            return static_cast<double>(GetTickCount64()) / 1000.0;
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
                    if (auto self = weak.lock()) self->Show(View::SettingsSynergy);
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

        std::string IdentifyWorkbench(std::vector<DisplayIdentify::Request> const& labels)
        {
            if (!state) return "denied";
            if (labels.empty()) // Legacy GPUI did not attach its numbering.
            {
                if (!state->Snapshot().physicalDisplayCount) return "denied";
                state->IdentifyMonitor(-1);
                return "ok";
            }
            std::vector<DisplayIdentify::Selection> selection;
            for (auto const& label : labels)
            {
                DisplayIdentify::Selection entry{ {}, {}, false, label.number, label.name };
                if (label.monitor)
                {
                    // A shared monitor can still be wired to this host even if
                    // its active local OS display disappeared with the source.
                    auto const it = topoMonitorKeyById_.find(label.monitor);
                    auto const bound = topoScreenByMonitorId_.find(label.monitor);
                    if (it == topoMonitorKeyById_.end() || bound == topoScreenByMonitorId_.end()
                        || bound->second != label.screen) return "stale";
                    entry.monitorKey = it->second;
                }
                else
                {
                    auto const* screen = gpuiBridge_.FindByKey(label.screen);
                    if (!screen || !MiDisplay::GpuiIpc::detail::IsPhysicalDisplay(screen->dto)) continue;
                    entry.builtin = screen->dto.builtin;
                    if (screen->dto.slotIndex >= 0)
                    {
                        for (auto const& detail : state->GetAllMonitorDetails())
                            if (detail.slotIndex == screen->dto.slotIndex)
                                entry.screenKey = Util::WideToUtf8(detail.stableKey);
                    }
                    else if (screen->dto.stableId.starts_with("phys:"))
                        entry.screenKey = screen->dto.stableId.substr(5);
                }
                selection.push_back(std::move(entry));
            }
            return state->IdentifyDisplays(selection);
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
                std::optional<std::array<int32_t, 4>> optTargetRect;
                if (snap.hudHasTargetRect
                    && snap.hudTargetRect.right > snap.hudTargetRect.left
                    && snap.hudTargetRect.bottom > snap.hudTargetRect.top)
                {
                    optTargetRect = std::array<int32_t, 4>{
                        static_cast<int32_t>(snap.hudTargetRect.left),
                        static_cast<int32_t>(snap.hudTargetRect.top),
                        static_cast<int32_t>(snap.hudTargetRect.right),
                        static_cast<int32_t>(snap.hudTargetRect.bottom)
                    };
                }
                if (daemonMode_) break;
                if (prefsCtrl_.PresentLevel(
                        label,
                        pct,
                        isVolume,
                        isVolume && snap.hudMuted,
                        snap.screenCalibrationActive,
                        sessionLocked_,
                        hudEnabled_,
                        detail,
                        optTargetRect))
                {
                    if (HostWindow()) SetTimer(HostWindow(), HudAutoHideTimer, 1700, nullptr);
                    (void)SendSnapshot();
                    Show(View::Hud);
                }
                break;
            }

            case HudMode::InputSwitch:
            {
                if (daemonMode_) break;
                std::string title = Util::WideToUtf8(snap.hudHeadline);
                std::string detail = Util::WideToUtf8(snap.hudSubtitle);
                if (!title.empty() && prefsCtrl_.NotifyBanner(
                        1u,
                        title,
                        detail,
                        1u,
                        0u,
                        UptimeSec(),
                        snap.screenCalibrationActive,
                        sessionLocked_,
                        filesNoticeEnabled_,
                        devicesNoticeEnabled_))
                {
                    if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                    (void)SendSnapshot();
                    Show(View::Notice);
                }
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
            if (!state || daemonMode_) return;
            auto const snap = state->Snapshot();
            std::string const title = Util::WideToUtf8(titleW);
            std::string const detail = Util::WideToUtf8(detailW);
            if (!title.empty() && prefsCtrl_.NotifyBanner(
                    kind,
                    title,
                    detail,
                    page,
                    0u,
                    UptimeSec(),
                    snap.screenCalibrationActive,
                    sessionLocked_,
                    filesNoticeEnabled_,
                    devicesNoticeEnabled_))
            {
                if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                (void)SendSnapshot();
                Show(View::Notice);
            }
        }

        void UpdateBannersFromSnapshot(TrayProtocol::Snapshot const& snap)
        {
            if (daemonMode_) return;
            if (snap.peerControlConnected && !lastPeerControlConnected_)
            {
                std::string peerName = Util::WideToUtf8(snap.peerHostName);
                std::string title = peerName.empty() ? "协同设备已连接" : (peerName + " 已连接");
                if (prefsCtrl_.NotifyBanner(
                        1u,
                        title,
                        "键鼠跨屏、剪贴板与文件传输已就绪",
                        3u,
                        0u,
                        UptimeSec(),
                        snap.screenCalibrationActive,
                        sessionLocked_,
                        filesNoticeEnabled_,
                        devicesNoticeEnabled_))
                {
                    if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                    (void)SendSnapshot();
                    Show(View::Notice);
                }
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
                    if (prefsCtrl_.NotifyBanner(
                            0u,
                            title,
                            detail,
                            6u,
                            0u,
                            UptimeSec(),
                            snap.screenCalibrationActive,
                            sessionLocked_,
                            filesNoticeEnabled_,
                            devicesNoticeEnabled_))
                    {
                        if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                        (void)SendSnapshot();
                        Show(View::Notice);
                    }
                }
            }

            if (!snap.screenCalibrationActive && lastCalibrationActive_)
            {
                if (prefsCtrl_.FlushDeferredBanner(UptimeSec(), sessionLocked_))
                {
                    if (HostWindow()) SetTimer(HostWindow(), NoticeAutoHideTimer, 5000, nullptr);
                    (void)SendSnapshot();
                    Show(View::Notice);
                }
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
                if (!host.endpoint) return 0;
                if (!host.SendSnapshot())
                {
                    if (!host.snapshotDelayed) Log::Line(L"GPUI snapshot delivery delayed");
                    host.snapshotDelayed = true;
                    SetTimer(hwnd, PublishRetryTimer, 500, nullptr);
                    return 0;
                }
                if (host.snapshotDelayed) Log::Line(L"GPUI snapshot delivery resumed");
                host.snapshotDelayed = false;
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
                host.prefsCtrl_.DismissLevel();
                host.QueuePublish();
                return 0;
            }
            if (msg == WM_TIMER && w == NoticeAutoHideTimer)
            {
                KillTimer(hwnd, NoticeAutoHideTimer);
                host.prefsCtrl_.DismissBanner();
                host.QueuePublish();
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
                if (host.child && !host.endpoint && !host.retiring &&
                    GetTickCount64() - host.uiStartedAt >= UiStartupTimeoutMs)
                {
                    Log::Line(L"GPUI UI process did not signal readiness");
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
                host.firstSnapshotLogged_ = false;
                host.gpuiBridge_.ResetSessionReplayWindow();
                Log::Line(L"GPUI UI ready pid=" + std::to_wstring(pid));
                host.QueuePublish();
                return 1;
            }
            if (msg == Retire)
            {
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
                if (cds->dwData == GpuiCommandJsonId)
                {
                    DWORD senderPid{};
                    GetWindowThreadProcessId(senderHwnd, &senderPid);
                    if (!host.child || senderPid == 0 || senderPid != GetProcessId(host.child.get()))
                    {
                        return FALSE;
                    }
                    if (cds->cbData == 0 || cds->cbData > MiDisplay::GpuiIpc::kMaxGpuiIdentifyJsonBytes)
                    {
                        return FALSE;
                    }
                    return host.HandleGpuiCommand(
                        std::string_view(static_cast<const char*>(cds->lpData), cds->cbData)) ? TRUE : FALSE;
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

        // Build enriched SnapshotBuildInput + all 4 modular sections (arrangement, collaboration, audio, preferences)
        void RefreshAllBridgeModels(
            TrayProtocol::Snapshot const& snapshot,
            ArrangementStateDto& outArrangement,
            CollaborationStateDto& outCollaboration,
            AudioStateDto& outAudio)
        {
            uint64_t const sessionId = static_cast<uint64_t>(GetCurrentProcessId());
            auto inputOpt = BuildFromTraySnapshot(snapshot, sessionId);
            if (!inputOpt) return;

            auto const persistedMonitors = Config::LoadMonitors();
            auto const extPrefs = Config::LoadExternalDisplayPrefs();
            auto const manualInches = Config::LoadManualDiagonalInchesMap();
            auto const portHostOverrides = Config::LoadPortHostOverrides();
            auto const displayAliases = Config::LoadDisplayAliases();
            std::string const localHostId = state->LocalPeerHostId();
            DisplayNameOverrides names(localHostId);
            for (auto const& [key, name] : displayAliases) names.Add(key, name);
            auto const resolved = state->BuildResolvedPhysicalTopology();
            for (auto const& monitor : resolved.monitors) names.Bind(monitor);
            auto const allMonitorDetails = state->GetAllMonitorDetails();
            bool const canRebuild = state->CanRebuildDisplayTopology();
            bool const canProvision = BleProvisioner::BundledApkPath().has_value()
                || Adb::Binary().has_value();

            std::unordered_map<std::string, Config::MonitorProfile const*> profileById;
            for (auto const& p : persistedMonitors)
            {
                if (!p.id.empty()) profileById.emplace(p.id, &p);
            }
            std::unordered_map<int, AppState::MonitorDetailItem const*> detailBySlot;
            for (auto const& d : allMonitorDetails)
            {
                if (d.slotIndex >= 0) detailBySlot.emplace(d.slotIndex, &d);
            }
            std::unordered_map<std::wstring, DdcProtocol::ExternalDisplayPref const*> extPrefByKey;
            for (auto const& ep : extPrefs)
            {
                if (!ep.displayKey.empty()) extPrefByKey.emplace(Util::Utf8ToWide(ep.displayKey), &ep);
            }
            std::unordered_map<std::wstring, SystemDisplay::DisplayInfo const*> sysDispByKey;
            for (auto const& d : cachedDisplays_)
            {
                if (!d.stableKey.empty()) sysDispByKey.emplace(d.stableKey, &d);
            }

            // Rebuild transient choice lookup maps
            lanAddrByChoiceId_.clear();
            bleDeviceByChoiceId_.clear();
            std::vector<ToolChoiceDto> lanAddrChoices;
            for (auto const& ip : unassignedDiscoveredIps_)
            {
                uint32_t id = gpuiBridge_.IdTable().Intern("addr:" + ip);
                if (id != 0u)
                {
                    lanAddrByChoiceId_[id] = ip;
                    lanAddrChoices.push_back(ToolChoiceDto{ id, ip });
                }
            }
            std::vector<ToolChoiceDto> bleDevChoices;
            for (auto const& dev : discoveredBleDevices_)
            {
                std::string tokenKey = dev.deviceId.value_or(dev.AddressString());
                uint32_t id = gpuiBridge_.IdTable().Intern("ble:" + tokenKey);
                if (id != 0u)
                {
                    bleDeviceByChoiceId_[id] = dev;
                    std::string label = dev.DisplayName();
                    if (dev.deviceId && !dev.deviceId->empty()) label += " (" + *dev.deviceId + ")";
                    bleDevChoices.push_back(ToolChoiceDto{ id, std::move(label) });
                }
            }

            std::unordered_set<std::string> attachedProfileIds;
            for (auto& dto : inputOpt->displays)
            {
                dto.detail.rebuild = canRebuild;
                if (!dto.monitorId.empty()) attachedProfileIds.insert(dto.monitorId);

                std::wstring stableKeyW;
                if (dto.slotIndex >= 0 && dto.slotIndex < snapshot.monitorCount)
                {
                    stableKeyW = snapshot.monitors[dto.slotIndex].stableKey;
                    if (auto it = sysDispByKey.find(stableKeyW); it != sysDispByKey.end() && it->second->refreshRateHz > 0)
                    {
                        dto.hz = static_cast<uint32_t>(it->second->refreshRateHz);
                    }
                }
                else if (dto.builtin)
                {
                    for (auto const& d : cachedDisplays_)
                    {
                        if (d.isBuiltin)
                        {
                            if (d.refreshRateHz > 0)
                            {
                                dto.hz = static_cast<uint32_t>(d.refreshRateHz);
                            }
                            break;
                        }
                    }
                }
                else if (dto.slotIndex < 0
                    && dto.detail.kind == "display"
                    && dto.stableId.rfind("phys:", 0) == 0)
                {
                    stableKeyW = Util::Utf8ToWide(dto.stableId.substr(5));
                    if (auto it = sysDispByKey.find(stableKeyW); it != sysDispByKey.end() && it->second->refreshRateHz > 0)
                    {
                        dto.hz = static_cast<uint32_t>(it->second->refreshRateHz);
                    }
                }

                // 严格显示器托管：旋转 / 可旋转 / 精选分辨率 + 刷新率模式（仅本机在线活跃物理屏）
                if (dto.detail.kind == "display")
                {
                    SystemDisplay::DisplayInfo const* sysInfo = nullptr;
                    if (dto.builtin)
                    {
                        for (auto const& d : cachedDisplays_)
                        {
                            if (d.isBuiltin)
                            {
                                sysInfo = &d;
                                break;
                            }
                        }
                    }
                    else if (!stableKeyW.empty())
                    {
                        if (auto it = sysDispByKey.find(stableKeyW); it != sysDispByKey.end()) sysInfo = it->second;
                    }
                    if (sysInfo != nullptr)
                    {
                        dto.rotation = static_cast<uint16_t>(SystemDisplay::NormalizeRotation(sysInfo->rotationDegrees));
                        dto.canRotate = !dto.builtin && !dto.off;
                        if (!dto.off && !sysInfo->gdiDeviceName.empty())
                        {
                            auto const& modes = CachedDisplayModes(sysInfo->gdiDeviceName);
                            dto.modes.clear();
                            for (auto const& m : modes)
                            {
                                if (dto.modes.size() >= 24u) break;
                                DisplayModeOptionDto mo{};
                                mo.id = m.id;
                                mo.w = m.w;
                                mo.h = m.h;
                                mo.pxW = m.pxW;
                                mo.pxH = m.pxH;
                                mo.hidpi = m.hidpi;
                                mo.active = m.active;
                                for (uint16_t const rate : m.rates)
                                {
                                    if (mo.rates.size() >= 16u) break;
                                    mo.rates.push_back(rate);
                                }
                                dto.modes.push_back(std::move(mo));
                            }
                        }
                    }
                }

                std::string const stableKeyUtf8 = Util::WideToUtf8(stableKeyW);
                std::string const aliasKey = dto.builtin
                    ? std::string("builtin")
                    : (!stableKeyUtf8.empty() ? stableKeyUtf8 : dto.stableId);
                if (auto alias = names.FindLocal(aliasKey))
                {
                    dto.name = *alias;
                }
                else if (auto profile = profileById.find(dto.monitorId); profile != profileById.end())
                {
                    // Legacy smart profiles stored the user's name only on the
                    // profile. Pairing can also populate it with the hardware name.
                    auto const sys = sysDispByKey.find(stableKeyW);
                    auto const& name = profile->second->name;
                    if (sys != sysDispByKey.end() && !name.empty() && name != L"Redmi G Pro 27U"
                        && name != sys->second->friendlyName && name != sys->second->gdiDeviceName)
                    {
                        names.Add(stableKeyUtf8, Util::WideToUtf8(name));
                    }
                }

                if (dto.builtin) continue;

                AppState::MonitorDetailItem const* monDetail = nullptr;
                if (auto mdIt = detailBySlot.find(dto.slotIndex); mdIt != detailBySlot.end())
                {
                    monDetail = mdIt->second;
                }

                if (monDetail)
                {
                    dto.detail.status = Util::WideToUtf8(monDetail->statusSummary);
                    if (!dto.detail.smart || dto.isSmart)
                    {
                        dto.detail.picture = monDetail->pictureMode;
                        dto.detail.dimming = monDetail->localDimming;
                    }
                    dto.detail.hdr = dto.detail.hdr || monDetail->isHdrActive;
                    dto.detail.probing = monDetail->ddcProbing;
                    if (monDetail->supportsContrast)
                    {
                        dto.detail.contrast = std::clamp(monDetail->contrast, 0, 100);
                    }
                }

                if (dto.detail.smart)
                {
                    if (dto.isSmart && monDetail && dto.slotIndex >= 0 && dto.slotIndex < snapshot.monitorCount)
                    {
                        auto const& tab = snapshot.monitors[dto.slotIndex];
                        dto.ports.clear();
                        constexpr uint32_t kCodes[4] = { 29u, 23u, 24u, 30u };
                        constexpr const char* kNames[4] = { "DP", "HDMI 1", "HDMI 2", "USB-C" };
                        for (int j = 0; j < 4; ++j)
                        {
                            if ((tab.supportedInputsMask & (1u << j)) != 0u)
                            {
                                int const os = monDetail->portHostOs[static_cast<size_t>(j)];
                                int const host = (os == 1) ? 1 : (os == 2) ? 0 : -1;
                                dto.ports.push_back(PortDto{ kCodes[j], kNames[j], host });
                            }
                        }
                        dto.detail.tools.repair = monDetail->canRepairBleViaAdb;
                        dto.detail.tools.busy = monDetail->bleRepairing;
                        if (!monDetail->bleRepairMessage.empty())
                        {
                            dto.detail.tools.feedback = Util::WideToUtf8(monDetail->bleRepairMessage);
                        }
                    }

                    Config::MonitorProfile const* matchedProf = nullptr;
                    if (auto it = profileById.find(dto.monitorId); it != profileById.end())
                    {
                        matchedProf = it->second;
                    }
                    else if (!stableKeyW.empty())
                    {
                        for (auto const& p : persistedMonitors)
                        {
                            if (!p.linkedDisplayKey.empty()
                                && OffHostDisconnect::Detail::DisplayKeysEqual(p.linkedDisplayKey, stableKeyW))
                            {
                                matchedProf = &p;
                                break;
                            }
                        }
                    }
                    if (matchedProf != nullptr)
                    {
                        auto const& prof = *matchedProf;
                        dto.detail.tools.address = Util::WideToUtf8(prof.adbAddress);
                        dto.detail.tools.adb = prof.adbEnabled;
                        dto.detail.tools.ble = prof.bleEnabled;
                        ScreenIpBinding::BindableProfile bp{};
                        bp.bleEnabled = prof.bleEnabled;
                        bp.bleDeviceId = prof.bleDeviceId;
                        bp.bleToken = prof.bleToken;
                        bp.bleAddress = prof.bleAddress;
                        dto.detail.tools.paired = bp.HasPairedBleCredentials();
                        if (dto.detail.tools.paired)
                        {
                            dto.detail.tools.deviceId = prof.bleDeviceId;
                        }
                    }
                    if (!stableKeyW.empty())
                    {
                        if (auto inIt = manualInches.find(stableKeyW); inIt != manualInches.end())
                        {
                            dto.detail.tools.inches = MiDisplay::GpuiIpc::detail::FormatTenths(inIt->second);
                        }
                    }
                    dto.detail.tools.available = canProvision;
                    dto.detail.tools.scanning = lanScanning_;
                    dto.detail.tools.searching = bleDiscovering_;
                    dto.detail.tools.busy = dto.detail.tools.busy || bleProvisioningBusy_;
                    dto.detail.tools.addresses = lanAddrChoices;
                    dto.detail.tools.devices = bleDevChoices;
                    if (!toolFeedback_.empty() && dto.detail.tools.feedback.empty())
                    {
                        dto.detail.tools.feedback = toolFeedback_;
                    }
                }
                else
                {
                    // Non-smart external display (DDC/CI or SoftwareGamma / Alpha overlay)
                    dto.detail.ddc = true;
                    dto.detail.hasTools = true;
                    if (dto.slotIndex >= 0 && dto.slotIndex < snapshot.monitorCount)
                    {
                        auto const& tab = snapshot.monitors[dto.slotIndex];
                        switch (tab.controlTier)
                        {
                        case DisplayControlTier::Tier2Ddc:
                            dto.detail.tools.backend = "DDC/CI 硬件控制";
                            break;
                        case DisplayControlTier::Tier4AlphaOverlay:
                            dto.detail.tools.backend = "软件调光 · Alpha 遮罩";
                            break;
                        default:
                            dto.detail.tools.backend = "软件调光 · Gamma";
                            break;
                        }
                        dto.detail.tools.alpha = tab.forceAlphaOverlay;
                        if (auto epIt = extPrefByKey.find(stableKeyW); epIt != extPrefByKey.end())
                        {
                            dto.detail.tools.gamma = epIt->second->forceSoftwareGamma;
                        }
                        if (auto inIt = manualInches.find(stableKeyW); inIt != manualInches.end())
                        {
                            dto.detail.tools.inches = MiDisplay::GpuiIpc::detail::FormatTenths(inIt->second);
                        }

                        if (monDetail)
                        {
                            dto.detail.tools.peer = monDetail->canRelayPullBackToLocal;
                            if (monDetail->supportsDdcInput)
                            {
                                dto.ports.clear();
                                dto.detail.tools.ports.clear();
                                for (auto const& di : monDetail->ddcInputs)
                                {
                                    uint32_t const encoded = (static_cast<uint32_t>(di.vcpOpcode) << 16) | static_cast<uint32_t>(di.code);
                                    if (encoded == 0u) continue;
                                    int const host = di.isLocalAnchored ? 0 : (di.isPeerAnchored ? 1 : -1);
                                    std::string label = Util::WideToUtf8(di.label);
                                    dto.ports.push_back(PortDto{ encoded, label, host });
                                    dto.detail.tools.ports.push_back(ToolChoiceDto{
                                        encoded,
                                        di.isLocalAnchored ? (label + " · 本机") : label
                                    });
                                }
                                dto.input = monDetail->activeDdcInputEncoded;
                            }
                        }

                        std::vector<std::string> caps;
                        if (tab.controlTier == DisplayControlTier::Tier2Ddc) caps.push_back("硬件亮度");
                        else caps.push_back("软件亮度");
                        if (tab.supportsDdcContrast) caps.push_back("对比度");
                        if (tab.supportsDdcVolume) caps.push_back("扬声器音量");
                        if (tab.supportsDdcInput) caps.push_back("切源");
                        bool const blindWrite = monDetail
                            ? monDetail->ddcBlindWrite
                            : (dto.slotIndex == snapshot.selectedMonitor && snapshot.selectedDdcBlindWrite);
                        if (blindWrite) caps.push_back("仅写入模式");
                        std::string capsJoined;
                        for (size_t k = 0; k < caps.size(); ++k)
                        {
                            if (k > 0) capsJoined += " · ";
                            capsJoined += caps[k];
                        }
                        dto.detail.tools.capabilities = std::move(capsJoined);

                        // Candidate input codes for learning (exclude this monitor's local anchored port)
                        uint16_t const anchored = monDetail
                            ? monDetail->anchoredLocalInputCode
                            : ((dto.slotIndex == snapshot.selectedMonitor) ? snapshot.selectedAnchoredInputCode : 0u);
                        constexpr uint16_t kCandidates[] = { 0x0Fu, 0x10u, 0x11u, 0x12u, 0x19u, 0x1Bu, 0xD0u };
                        for (uint16_t code : kCandidates)
                        {
                            if (code == anchored) continue;
                            uint32_t const encoded = (static_cast<uint32_t>(DdcProtocol::kVcpInputSource) << 16) | code;
                            std::wstring lblW = DdcProtocol::StandardMccsInputLabel(code);
                            dto.detail.tools.candidates.push_back(ToolChoiceDto{
                                encoded,
                                Util::WideToUtf8(lblW) + " (" + DdcProtocol::Detail::FormatHexByte(code) + ")"
                            });
                        }
                    }
                    else if (!stableKeyW.empty())
                    {
                        dto.detail.tools.backend = "软件调光 · Gamma";
                        if (auto epIt = extPrefByKey.find(stableKeyW); epIt != extPrefByKey.end())
                        {
                            dto.detail.tools.gamma = epIt->second->forceSoftwareGamma;
                        }
                        if (auto inIt = manualInches.find(stableKeyW); inIt != manualInches.end())
                        {
                            dto.detail.tools.inches = MiDisplay::GpuiIpc::detail::FormatTenths(inIt->second);
                        }
                        for (int j = 0; j < snapshot.physicalDisplayCount && j < MaxMonitors; ++j)
                        {
                            auto const& pd = snapshot.physicalDisplays[j];
                            if (MiDisplay::GpuiIpc::detail::WidePrefixEquals(stableKeyW.c_str(), pd.stableKey, 96u))
                            {
                                dto.detail.tools.alpha = pd.forceAlphaOverlay;
                                if (pd.forceAlphaOverlay)
                                {
                                    dto.detail.tools.backend = "软件调光 · Alpha 遮罩";
                                }
                                else if (pd.controlTier == DisplayControlTier::Tier2Ddc)
                                {
                                    dto.detail.tools.backend = "DDC/CI 硬件控制";
                                }
                                break;
                            }
                        }
                    }
                    if (!toolFeedback_.empty() && dto.detail.tools.feedback.empty())
                    {
                        dto.detail.tools.feedback = toolFeedback_;
                    }
                }

                // Overlay user port-host overrides (0=Win, 1=Mac, -1=cleared) for both smart and DDC displays
                std::string const overrideKey = !stableKeyUtf8.empty() ? stableKeyUtf8 : dto.stableId;
                if (auto ovIt = portHostOverrides.find(overrideKey); ovIt != portHostOverrides.end())
                {
                    for (auto& port : dto.ports)
                    {
                        if (auto pIt = ovIt->second.find(port.code); pIt != ovIt->second.end())
                        {
                            port.host = pIt->second;
                        }
                    }
                }
            }

            // Collect offline smart monitor profiles not attached to any active physical display
            std::vector<DisplayDto> virtualDisplays;
            std::vector<DisplayDto> offlineProfiles;
            for (auto const& prof : persistedMonitors)
            {
                if (prof.id.empty() || attachedProfileIds.contains(prof.id)) continue;
                DisplayDto off{};
                off.stableId = "offline:" + prof.id;
                off.monitorId = prof.id;
                off.name = Util::WideToUtf8(prof.DisplayName());
                off.detail.kind = "offline";
                off.detail.smart = true;
                off.detail.hasTools = true;
                off.detail.status = "未连接视频线";
                off.detail.tools.address = Util::WideToUtf8(prof.adbAddress);
                off.detail.tools.adb = prof.adbEnabled;
                off.detail.tools.ble = prof.bleEnabled;
                ScreenIpBinding::BindableProfile bp{};
                bp.bleEnabled = prof.bleEnabled;
                bp.bleDeviceId = prof.bleDeviceId;
                bp.bleToken = prof.bleToken;
                bp.bleAddress = prof.bleAddress;
                off.detail.tools.paired = bp.HasPairedBleCredentials();
                if (off.detail.tools.paired)
                {
                    off.detail.tools.deviceId = prof.bleDeviceId;
                }
                off.detail.tools.available = canProvision;
                off.detail.tools.scanning = lanScanning_;
                off.detail.tools.searching = bleDiscovering_;
                off.detail.tools.busy = bleProvisioningBusy_;
                off.detail.tools.devices = bleDevChoices;
                if (!toolFeedback_.empty()) off.detail.tools.feedback = toolFeedback_;
                offlineProfiles.push_back(std::move(off));
            }

            auto catalogInput = BuildDisplayCatalogInput(std::move(*inputOpt), virtualDisplays, offlineProfiles);
            gpuiBridge_.UpdateState(catalogInput);

            // 2. Arrangement section
            std::vector<LayoutPlacementMm> placements;
            layoutMetaByKey_.clear();
            auto unifiedOpt = state->CurrentUnifiedLayout();
            if (unifiedOpt && !unifiedOpt->displays.empty())
            {
                placements.reserve(unifiedOpt->displays.size());
                for (auto const& d : unifiedOpt->displays)
                {
                    LayoutPlacementMm p{};
                    p.id = d.hostId + "|" + d.displayKey;
                    p.hostId = d.hostId;
                    p.name = d.name.empty() ? d.displayKey : d.name;
                    p.host = PhysicalTopology::Detail::IsMacOsTag(d.hostOs) ? 1u : 0u;
                    p.xMm = d.xMm;
                    p.yMm = d.yMm;
                    p.widthMm = (std::max)(1.0, d.widthMm);
                    p.heightMm = (std::max)(1.0, d.heightMm);
                    layoutMetaByKey_[p.id] = d;
                    placements.push_back(std::move(p));
                }
            }
            else if (snapshot.unifiedDisplayCount > 0)
            {
                int const uCount = (std::min)(snapshot.unifiedDisplayCount, MaxUnifiedDisplays);
                placements.reserve(static_cast<size_t>(uCount));
                for (int i = 0; i < uCount; ++i)
                {
                    auto const& src = snapshot.unifiedDisplays[i];
                    PeerProtocol::UnifiedDisplayPlacement meta{};
                    meta.hostId = BoundedAsciiString(src.hostId);
                    meta.hostOs = PeerProtocol::NormalizeOsTag(BoundedAsciiString(src.hostOs));
                    meta.hostName = Util::WideToUtf8(src.hostName);
                    meta.displayKey = BoundedAsciiString(src.displayKey);
                    meta.pnpId = BoundedAsciiString(src.pnpId);
                    meta.serialNumber = src.serialNumber;
                    meta.name = Util::WideToUtf8(src.title);
                    meta.isBuiltin = src.isBuiltin;
                    meta.isPrimary = src.isPrimary;
                    meta.rotationDegrees = src.rotationDegrees;
                    meta.widthMm = src.widthMm;
                    meta.heightMm = src.heightMm;
                    meta.logicalW = src.logicalW;
                    meta.logicalH = src.logicalH;
                    meta.xMm = src.xMm;
                    meta.yMm = src.yMm;

                    LayoutPlacementMm p{};
                    p.id = meta.hostId + "|" + meta.displayKey;
                    p.hostId = meta.hostId;
                    p.name = meta.name.empty() ? meta.displayKey : meta.name;
                    p.host = PhysicalTopology::Detail::IsMacOsTag(meta.hostOs) ? 1u : 0u;
                    p.xMm = meta.xMm;
                    p.yMm = meta.yMm;
                    p.widthMm = (std::max)(1.0, meta.widthMm);
                    p.heightMm = (std::max)(1.0, meta.heightMm);
                    layoutMetaByKey_[p.id] = std::move(meta);
                    placements.push_back(std::move(p));
                }
            }
            auto topologyDto = BuildTopologyDto(*state, snapshot, resolved, names);
            outArrangement = arrangementCtrl_.SyncFromHost(
                placements,
                state->IsLocalSeamWarpEnabled(),
                state->IsLocalSeamWarpRecommended(),
                state->IsScreenCalibrationActive(),
                state->IsScreenCalibrationInitiator(),
                state->CanStartScreenCalibration(),
                std::move(topologyDto));
            // Updating placements themselves would reset tile IDs and undo.
            for (auto& tile : outArrangement.tiles) names.ApplyToTile(tile.stableKey, tile.name);

            // 3. Collaboration section
            CollaborationHostSnapshot collabIn{};
            collabIn.scanning = snapshot.peerIsScanning;
            collabIn.status = Util::WideToUtf8(snapshot.peerErrorMessage);
            if (collabIn.status.empty()) collabIn.status = Util::WideToUtf8(snapshot.relayStatusMessage);
            collabIn.peerOwnerId = BoundedAsciiString(snapshot.peerHostId);

            if (snapshot.peerPaired || snapshot.peerStatus != PeerLinkStatus::Unpaired)
            {
                ActivePeerInput act{};
                act.hostId = BoundedAsciiString(snapshot.peerHostId);
                act.hostName = Util::WideToUtf8(snapshot.peerHostName);
                if (act.hostName.empty()) act.hostName = act.hostId;
                act.os = BoundedAsciiString(snapshot.peerOs);
                act.connected = snapshot.peerControlConnected;
                act.connecting = (snapshot.peerStatus == PeerLinkStatus::Connecting);
                if (snapshot.peerLocalTransport == PeerTransportKind::Wired || snapshot.peerIsWired)
                    act.transport = "ethernet";
                else if (snapshot.peerLocalTransport == PeerTransportKind::Wifi)
                    act.transport = "wifi";
                else
                    act.transport = "unknown";

                std::string ip = BoundedAsciiString(snapshot.peerActiveIp);
                if (snapshot.peerControlConnected)
                {
                    std::string meta;
                    if (!ip.empty()) meta = ip;
                    if (snapshot.peerRttMs >= 0)
                    {
                        if (!meta.empty()) meta += " · ";
                        meta += std::to_string(snapshot.peerRttMs) + " ms";
                    }
                    act.connectionMetadata = std::move(meta);
                }
                else
                {
                    act.statusText = (snapshot.peerStatus == PeerLinkStatus::Connecting) ? "正在连接…" : "未连接";
                }
                collabIn.active = std::move(act);
            }

            if (snapshot.hasPendingTrust)
            {
                PendingTrustInput pt{};
                pt.hostId = BoundedAsciiString(snapshot.pendingTrustHostId);
                pt.hostName = Util::WideToUtf8(snapshot.pendingTrustHostName);
                pt.ip = BoundedAsciiString(snapshot.pendingTrustIp);
                pt.os = BoundedAsciiString(snapshot.pendingTrustOs);
                pt.receivedAtMs = 1;
                collabIn.pendingTrust = std::move(pt);
            }

            int const tpCount = (std::min)(snapshot.trustedPeerCount, MaxTrustedPeers);
            for (int i = 0; i < tpCount; ++i)
            {
                auto const& t = snapshot.trustedPeers[i];
                TrustedSlotInput ts{};
                ts.hostId = BoundedAsciiString(t.hostId);
                ts.hostName = Util::WideToUtf8(t.hostName);
                ts.os = BoundedAsciiString(t.os);
                ts.isCurrent = t.isActive;
                collabIn.trusted.push_back(std::move(ts));
            }

            int const discCount = (std::min)(snapshot.peerDiscoveredCount, MaxPeerDiscoveredHosts);
            for (int i = 0; i < discCount; ++i)
            {
                auto const& d = snapshot.peerDiscovered[i];
                NearbyPeerInput np{};
                np.hostId = BoundedAsciiString(d.hostId);
                np.hostName = Util::WideToUtf8(d.hostName);
                np.os = BoundedAsciiString(d.os);
                np.directLinkLocal = d.isLinkLocal;
                np.wired = d.isWiredHint;
                collabIn.nearby.push_back(std::move(np));
            }

            if (snapshot.canRelayPullBackToLocal || snapshot.selectedHasPeerDdcMatch)
            {
                RelayDisplayInput rd{};
                rd.displayKey = "selected";
                rd.displayName = Util::WideToUtf8(snapshot.relayPullBackMonitorName);
                if (rd.displayName.empty()) rd.displayName = Util::WideToUtf8(snapshot.selectedName);
                rd.peerHostName = Util::WideToUtf8(snapshot.peerHostName);
                rd.canPullBack = snapshot.canRelayPullBackToLocal;
                rd.canPushToPeer = snapshot.selectedHasPeerDdcMatch
                    && snapshot.selectedPeerAnchoredInputCode != 0u
                    && !snapshot.selectedSoftDisconnected;
                collabIn.relay.push_back(std::move(rd));
            }

            auto const kvmCfg = Config::LoadSoftKvmConfig();
            collabIn.kvm.crossingActive = snapshot.kvmCrossingActive;
            collabIn.kvm.mouseSpeed = state->CrossMouseSpeedPercent();
            collabIn.kvm.sourceMouseSpeed = state->SourceMouseSpeedPercent();
            collabIn.kvm.cursorLockedOnPeer = snapshot.kvmCursorLockedOnPeer;
            collabIn.kvm.isPooled = (snapshot.kvmState == 2 || snapshot.kvmState == 3);
            collabIn.kvm.pollingHz = static_cast<uint32_t>((std::max)(0, snapshot.kvmPollingRateHz));
            collabIn.kvm.hotkeyDisplay = SoftKvm::FormatToggleHotkeyUtf8(snapshot.kvmToggleModMask, snapshot.kvmToggleVk);
            collabIn.kvm.autoFollowDisplaySwitch = kvmCfg.followFocusOnInputSwitch;
            collabIn.kvm.peerIsMac = PhysicalTopology::Detail::IsMacOsTag(BoundedAsciiString(snapshot.peerOs));
            collabIn.kvm.serviceInstalled = snapshot.kvmInputServiceInstalled;
            collabIn.kvm.serviceRunning = snapshot.kvmInputServiceRunning;
            collabIn.kvm.serviceConnected = snapshot.kvmInputServiceConnected;
            collabIn.kvm.serviceUpdateState = static_cast<int32_t>(snapshot.kvmInputServiceUpdateState);
            collabIn.kvm.serviceUipiBlockedHint = snapshot.kvmUipiBlockedHint;
            collabIn.kvm.serviceBusy = snapshot.kvmInputServiceBusy;

            collabIn.firewall.allowed = snapshot.kvmFirewallAllowed;
            collabIn.firewall.busy = snapshot.kvmFirewallBusy;

            auto const displayName = [](wchar_t const* label) {
                auto name = Util::WideToUtf8(label);
                auto slash = name.find_last_of("/\\");
                return slash == std::string::npos ? name : name.substr(slash + 1);
            };
            std::string const activePeerNameUtf8 = Util::WideToUtf8(snapshot.peerHostName);
            static auto const localClipboardName = Config::LocalComputerNameUtf8();
            collabIn.clipboardAndSharing.localName = localClipboardName;
            collabIn.clipboardAndSharing.syncEnabled = snapshot.clipboardSyncEnabled;
            collabIn.clipboardAndSharing.hasArmedRemoteFiles = snapshot.remoteFileArmed;
            collabIn.clipboardAndSharing.armedToken = "armed";
            collabIn.clipboardAndSharing.armedFirstName = displayName(snapshot.remoteFileName);
            collabIn.clipboardAndSharing.armedItemCount = static_cast<uint32_t>((std::max)(0, snapshot.remoteFileItemCount));
            collabIn.clipboardAndSharing.defaultDirectoryDisplay = Util::WideToUtf8(Config::DefaultPasteDirectory());

            for (auto const& h : state->GetClipboardHistorySummaries())
            {
                ClipboardHistorySummaryInput ci{};
                ci.historyId = h.id;
                ci.isImage = h.isImage;
                ci.textPreview = h.textPreview;
                ci.local = h.local;
                ci.armed = h.armed;
                ci.previewOnly = h.previewOnly;
                ci.kind = h.kind;
                ci.thumbnail = h.thumbnail;
                ci.stamp = h.receivedEpochSec;
                ci.peerName = h.local ? collabIn.clipboardAndSharing.localName
                    : (h.peerName.empty() ? activePeerNameUtf8 : h.peerName);
                ci.timeLabel = FormatLocalTimeHHMM(h.receivedEpochSec);
                collabIn.clipboardAndSharing.clipboardHistory.push_back(std::move(ci));
            }

            ObserveEngineTransferHistory(snapshot);

            for (auto const& entry : engineHistory_.ListTransfers(/*includeFinished=*/true))
            {
                FileTransferInput ft{};
                ft.transferId = std::to_string(entry.slotId);
                ft.stamp = entry.stampEpochSec;
                ft.isSending = entry.isSending;
                ft.phase = entry.phaseName;
                ft.percent = entry.percent;
                ft.titleWithCount = entry.title;
                ft.kind = entry.kind;
                ft.peerName = entry.peerName;
                ft.thumbnail = entry.thumbnail;
                if (!entry.isPreviousScope)
                {
                    ft.sizeSummary = FormatTransferSizeUtf8(entry.bytesDone, entry.totalBytes);
                    if (entry.bytesPerSec > 1.0) ft.speedText = Util::WideToUtf8(TransferHud::FormatSpeedW(entry.bytesPerSec));
                    if (entry.etaSeconds >= 0) ft.etaText = Util::WideToUtf8(TransferHud::FormatEtaW(entry.etaSeconds));
                    ft.failureReason = entry.failureReason;
                    ft.fallbackToDefault = entry.fallbackToDefault;
                    if (entry.fallbackToDefault)
                    {
                        ft.fallbackPathSummary = Util::WideToUtf8(
                            TransferHud::FormatFallbackPathSummaryW(Util::Utf8ToWide(entry.destDirUtf8)));
                    }
                    ft.canReveal = entry.canReveal;
                    if (MiDisplay::EngineHistory::IsTerminalTransferPhase(entry.phase))
                    {
                        ft.timeLabel = FormatLocalTimeHHMM(entry.stampEpochSec);
                    }
                }
                collabIn.clipboardAndSharing.transfers.push_back(std::move(ft));
            }

            outCollaboration = collabCtrl_.BuildState(collabIn, gpuiBridge_.IdTable());

            // 4. Audio section
            AudioHostSnapshot audioIn{};
            audioIn.routerViewMode = static_cast<int>(snapshot.audioViewMode);
            audioIn.showInPanel = snapshot.showAudioMixerInPanel;
            audioIn.autoSpeakerAec = snapshot.autoSpeakerAecEnabled;
            audioIn.aecCurrentlyActive = snapshot.aecCurrentlyActive;
            audioIn.captureVolumeKeys = capture;
            audioIn.volumeHookRunning = keys.Running();
            audioIn.virtualMicDeviceName = BoundedAsciiString(snapshot.localVirtualMicName);
            audioIn.focusedMicGlobalId = BoundedAsciiString(snapshot.focusedMicGlobalId);
            audioIn.micLevelPermille = static_cast<uint32_t>(snapshot.audioActiveMicLevelPermille);
            audioIn.micHint = BoundedAsciiString(snapshot.audioMicHint);

            int const hCount = (std::min)(snapshot.audioHostCount, MaxAudioHosts);
            std::vector<std::string> slotHostIds(static_cast<size_t>(hCount));
            std::string audioLocalHostId;
            for (int i = 0; i < hCount; ++i)
            {
                auto const& hs = snapshot.audioHosts[i];
                AudioHostInput hi{};
                hi.hostId = BoundedAsciiString(hs.hostId);
                slotHostIds[static_cast<size_t>(i)] = hi.hostId;
                if (hs.isLocal && audioLocalHostId.empty())
                {
                    audioLocalHostId = hi.hostId;
                }
                hi.name = BoundedAsciiString(hs.name);
                hi.osLabel = BoundedAsciiString(hs.osLabel);
                hi.isLocal = hs.isLocal;
                hi.isWindows = (hi.osLabel != "macOS");
                hi.volume = static_cast<uint32_t>(std::clamp(hs.volume, 1, 100));
                hi.muted = false;
                hi.receivesActiveMic = hs.receivesActiveMic;
                audioIn.hosts.push_back(std::move(hi));
            }

            std::string const focusedOutId = BoundedAsciiString(snapshot.audioFocusedOutputId);
            int const oCount = (std::min)(snapshot.audioOutputCount, MaxAudioOutputs);
            std::vector<AudioMixer::CollapsedMasterOutputCandidate> masterCandidates;
            masterCandidates.reserve(static_cast<size_t>((std::max)(oCount, 0)));
            for (int i = 0; i < oCount; ++i)
            {
                auto const& os = snapshot.audioOutputs[i];
                AudioOutputInput oi{};
                oi.globalId = BoundedAsciiString(os.globalId);
                oi.displayName = BoundedAsciiString(os.name);
                oi.kind = MapAudioOutputKind(os.kind);
                oi.online = os.online;
                oi.volume = static_cast<uint32_t>(std::clamp(os.volume, 0, 100));
                oi.muted = os.muted;
                oi.focused = (!focusedOutId.empty() && oi.globalId == focusedOutId);
                oi.suspendedByDisconnect = os.suspendedByDisconnect && (oi.kind == "headphones");
                oi.hostShortName = BoundedAsciiString(os.hostShortName);

                for (int h = 0; h < hCount; ++h)
                {
                    if ((os.routedHostsMask & (1u << h)) != 0u && !slotHostIds[static_cast<size_t>(h)].empty())
                    {
                        oi.routedHostIds.push_back(slotHostIds[static_cast<size_t>(h)]);
                        auto const& hs = snapshot.audioHosts[h];
                        uint32_t eff = os.muted
                            ? 0u
                            : static_cast<uint32_t>((std::clamp(hs.volume, 1, 100) * std::clamp(os.volume, 0, 100) + 50) / 100);
                        oi.effectiveVolumeByHostId.emplace_back(slotHostIds[static_cast<size_t>(h)], eff);
                    }
                }

                std::string const outHostId = BoundedAsciiString(os.hostId);
                AudioMixer::CollapsedMasterOutputCandidate cand{};
                cand.globalId = oi.globalId;
                cand.displayName = oi.displayName;
                cand.volume = oi.volume;
                cand.muted = oi.muted;
                cand.isOnline = oi.online;
                cand.isSuspendedByDisconnect = oi.suspendedByDisconnect;
                cand.hasEffectiveRoutes = !oi.routedHostIds.empty();
                cand.isFocused = oi.focused;
                cand.isDefaultSystemOutput = os.isDefaultSystemOutput;
                cand.isLocal = (!audioLocalHostId.empty() && outHostId == audioLocalHostId);
                oi.local = cand.isLocal;
                masterCandidates.push_back(std::move(cand));

                audioIn.outputs.push_back(std::move(oi));
            }
            auto const masterSummary = AudioMixer::SummarizeCollapsedMasterOutputs(masterCandidates);
            audioIn.masterTitle = masterSummary.title;
            audioIn.masterVolume = masterSummary.volume;
            audioIn.masterMuted = masterSummary.muted;

            int const mCount = (std::min)(snapshot.audioMicCount, MaxAudioMics);
            for (int i = 0; i < mCount; ++i)
            {
                auto const& ms = snapshot.audioMics[i];
                AudioMicInput mi{};
                mi.globalId = BoundedAsciiString(ms.globalId);
                mi.displayName = BoundedAsciiString(ms.name);
                mi.online = ms.online;
                mi.hostShortName = BoundedAsciiString(ms.hostShortName);
                mi.volume = static_cast<uint32_t>(std::clamp(ms.volume, 0, 100));
                mi.muted = ms.muted;
                if (ms.isActive)
                {
                    audioIn.activeMicGlobalId = mi.globalId;
                    audioIn.micVolume = mi.volume;
                    audioIn.micMuted = mi.muted;
                }
                audioIn.inputs.push_back(std::move(mi));
            }

            auto const audioSync = state->GetAudioSyncTelemetry();
            AudioSyncInput syncIn{};
            syncIn.backend = audioSync.backend;
            syncIn.mode = audioSync.mode;
            syncIn.codec = audioSync.codec;
            syncIn.secure = audioSync.secure;
            syncIn.clockSynced = audioSync.clockSynced;
            syncIn.clockOffsetUs = audioSync.clockOffsetUs;
            syncIn.syncErrorUs = audioSync.syncErrorUs;
            syncIn.calibration = audioCalibrationStatus_;
            syncIn.hint = BoundedAsciiString(snapshot.audioSyncHint);
            audioIn.sync = std::move(syncIn);

            outAudio = audioCtrl_.BuildState(audioIn, gpuiBridge_.IdTable());

            // 5. Preferences section
            PreferencesHostSnapshot prefsIn{};
            auto startupState = Startup::IsEnabled();
            prefsIn.login = startupState.value_or(false);
            prefsIn.approval = !startupState.has_value();

            auto const& hkCfg = state->HotkeyConfig();
            auto const regStatus = hotkeys.RegistrationStatus();
            auto const upBinding = hkCfg.Binding(Hotkeys::HotkeyAction::BrightnessUp);
            auto const downBinding = hkCfg.Binding(Hotkeys::HotkeyAction::BrightnessDown);
            bool const usingDefaultF14F15 = brightnessKeysEnabled_ && !upBinding.has_value() && !downBinding.has_value();
            bool const hasEffectiveUp = upBinding.has_value() || usingDefaultF14F15;
            bool const hasEffectiveDown = downBinding.has_value() || usingDefaultF14F15;
            prefsIn.brightnessEnabled = brightnessKeysEnabled_;
            prefsIn.brightnessHookActive = brightnessKeysEnabled_ && hotkeys.IsRunning()
                && (hasEffectiveUp || hasEffectiveDown)
                && (!hasEffectiveUp || regStatus[Hotkeys::HotkeyActionIndex(Hotkeys::HotkeyAction::BrightnessUp)])
                && (!hasEffectiveDown || regStatus[Hotkeys::HotkeyActionIndex(Hotkeys::HotkeyAction::BrightnessDown)]);
            prefsIn.brightnessUpKey = upBinding ? upBinding->DisplayStringUtf8() : std::string{};
            prefsIn.brightnessDownKey = downBinding ? downBinding->DisplayStringUtf8() : std::string{};

            switch (hkCfg.brightnessTarget.mode)
            {
            case Hotkeys::ControlTargetMode::CursorScreen: prefsIn.selectedBrightnessTargetKey = "cursor"; break;
            case Hotkeys::ControlTargetMode::SelectedMonitor: prefsIn.selectedBrightnessTargetKey = "selected"; break;
            case Hotkeys::ControlTargetMode::AllOnline: prefsIn.selectedBrightnessTargetKey = "all"; break;
            case Hotkeys::ControlTargetMode::FixedMonitor:
                prefsIn.selectedBrightnessTargetKey = "monitor:" + hkCfg.brightnessTarget.fixedMonitorId;
                break;
            }
            for (int i = 0; i < snapshot.monitorCount && i < MaxMonitors; ++i)
            {
                std::string mid = BoundedAsciiString(snapshot.monitors[i].id);
                if (mid.empty()) continue;
                prefsIn.monitorTargets.push_back(BrightnessTargetInput{
                    std::move(mid),
                    Util::WideToUtf8(snapshot.monitors[i].name)
                });
            }

            prefsIn.hudEnabled = hudEnabled_;
            prefsIn.filesNoticeEnabled = filesNoticeEnabled_;
            prefsIn.devicesNoticeEnabled = devicesNoticeEnabled_;
            prefsIn.inputService = collabIn.kvm.InputService();
            prefsIn.bluetoothRadioReady = bluetoothRadioReady_;
            prefsIn.firewallAllowed = snapshot.kvmFirewallAllowed;
            prefsIn.firewallChecking = snapshot.kvmFirewallBusy;
            prefsIn.debugLogging = MiDisplay::AppLogger::Shared().IsDebugEnabled();
            prefsIn.version = MIDISPLAY_VERSION_STR;
            prefsIn.logSizeText = MiDisplay::AppLogger::FormatByteSize(MiDisplay::AppLogger::Shared().TotalLogSizeBytes());
            prefsIn.feedback = prefsFeedback_;
            prefsIn.update = updateState_;

            auto const engDiag = state->GetEngineDiagnostics();
            EngineDiagnosticsInput eng{};
            eng.coreAbiVersion = engDiag.coreAbiVersion;
            eng.audioRustV3 = engDiag.audioRustV3;
            eng.kvmRustV3 = engDiag.kvmRustV3;
            eng.transferRustV3 = engDiag.transferRustV3;
            eng.transferProtocolV3 = engDiag.transferProtocolV3;
            eng.kvmPollingHz = engDiag.kvmPollingHz;
            eng.peerConnected = engDiag.peerConnected;
            eng.peerRttUs = engDiag.peerRttUs;
            prefsIn.engine = eng;

            (void)prefsCtrl_.BuildState(prefsIn, gpuiBridge_.IdTable());
        }

        bool DisplayNameTaken(uint32_t handle, std::string const& name) const
        {
            for (auto const& d : gpuiBridge_.Displays())
                if (d.key != handle && d.dto.online && d.dto.name == name) return true;
            for (auto const& [id, label] : topoNameById_)
            {
                auto screen = topoScreenByMonitorId_.find(id);
                auto key = screen != topoScreenByMonitorId_.end() && screen->second
                    ? screen->second : (kTopologyRenameFlag | id);
                if (key != handle && label == name) return true;
            }
            return false;
        }

        bool HandleGpuiCommand(std::string_view rawJson)
        {
            if (gpuiBridge_.Generation() == 0u)
            {
                auto snap = state->Snapshot();
                ArrangementStateDto a{};
                CollaborationStateDto c{};
                AudioStateDto au{};
                RefreshAllBridgeModels(snap, a, c, au);
            }

            // Host-synthesized screen rename (from GPUI event code 109) carries request == 0
            // so it never desynchronizes GPUI's monotonic request sequence counter.
            if (auto parsed = ParseCommandJson(rawJson);
                parsed && parsed->op == "profileName" && parsed->request == 0u)
            {
                if (parsed->version != kProtocolVersion ||
                    parsed->session != static_cast<uint64_t>(GetCurrentProcessId()) ||
                    parsed->generation != gpuiBridge_.Generation() || parsed->value || !parsed->text2.empty()) return false;
                if (parsed->key & kTopologyRenameFlag)
                {
                    if (gpuiBridge_.FindByKey(parsed->key)) return false;
                    auto const target = DetachedRenameTarget(parsed->key, topoMonitorKeyById_, topoScreenByMonitorId_,
                        state->BuildResolvedPhysicalTopology(), state->LocalPeerHostId());
                    auto const name = NormalizeDisplayName(parsed->text);
                    if (!target || !name || DisplayNameTaken(parsed->key, *name)) return false;
                    auto const& monitorKey = topoMonitorKeyById_.at(parsed->key & ~kTopologyRenameFlag);
                    if (monitorKey.starts_with("grp:"))
                        return state->RenameSharedDisplay(monitorKey, *name);
                    auto aliases = Config::LoadDisplayAliases();
                    target->Set(aliases, *name);
                    if (!Config::SaveDisplayAliases(aliases)) return false;
                    QueuePublish();
                    return true;
                }
                if (const auto* target = gpuiBridge_.FindByKey(parsed->key))
                {
                    DisplayTargetRef ref{};
                    ref.key = target->key;
                    ref.slotIndex = target->dto.slotIndex;
                    ref.stableId = target->dto.stableId;
                    ref.monitorId = target->dto.monitorId;
                    ref.kind = target->dto.detail.kind;
                    ref.builtin = target->dto.builtin;
                    ref.online = target->dto.online;
                    ref.off = target->dto.off;
                    ref.smart = target->dto.detail.smart;
                    ref.ddc = target->dto.detail.ddc;
                    bool const saved = HandleDisplayManagementOp(&ref, *parsed) == "ok";
                    QueuePublish();
                    return saved;
                }
                return false;
            }

            struct WindowsGpuiBackend final : IHostBackend
            {
                TrayHost& host;
                AppState& app;
                WindowsGpuiBackend(TrayHost& h, AppState& a) : host(h), app(a) {}

                bool SelectDisplay(int monitorSlot) override
                {
                    if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                    app.SelectMonitor(monitorSlot);
                    return true;
                }

                bool SetBrightness(int monitorSlot, int value) override
                {
                    if (monitorSlot < 0 || monitorSlot >= MaxMonitors || value < 0 || value > 100) return false;
                    bool handledRemotely = false;
                    if (!app.SetBrightnessForSlot(monitorSlot, value, &handledRemotely)) return false;
                    if (!handledRemotely)
                    {
                        app.PublishSliderBrightnessHud(monitorSlot, value);
                    }
                    return true;
                }

                bool SetBuiltinBrightness(int value) override
                {
                    if (value < 0 || value > 100) return false;
                    app.SetBuiltinBrightness(value);
                    app.PublishBuiltinBrightnessHud(value);
                    return true;
                }

                bool SwitchHardwareInput(uint32_t key, uint32_t source) override
                {
                    return app.SwitchHardwareInput(key, source);
                }

                bool CancelHardwareInput(uint32_t transaction) override
                {
                    return app.CancelHardwareInput(transaction);
                }

                bool SwitchInput(int monitorSlot, bool isSmart, uint32_t portCode) override
                {
                    if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                    app.SelectMonitor(monitorSlot);
                    if (app.SyncInputSwitch())
                    {
                        host.CommandFromUi(
                            Command::SwitchAllDisplaysInput,
                            static_cast<LPARAM>(portCode));
                    }
                    else
                    {
                        host.CommandFromUi(
                            isSmart ? Command::SwitchSource : Command::SwitchDdcInput,
                            static_cast<LPARAM>(portCode));
                    }
                    return true;
                }

                bool SetDisplayPower(int monitorSlot, bool powerOn) override
                {
                    if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                    auto current = app.Snapshot();
                    if (monitorSlot >= current.monitorCount) return false;
                    auto const& tab = current.monitors[monitorSlot];
                    bool const isOff = tab.isManualSoftDisconnected || tab.isAutoSoftDisconnected;
                    if (powerOn != isOff) return false;
                    if (!powerOn && !app.IsPeerControlConnected())
                    {
                        int activePhys = 0;
                        int const physCount = (std::min)(current.physicalDisplayCount, MaxMonitors);
                        for (int k = 0; k < physCount; ++k)
                        {
                            if (!current.physicalDisplays[k].isSoftDisconnected) ++activePhys;
                        }
                        if (activePhys < 2) return false;
                    }
                    if (tab.stableKey[0] != L'\0')
                    {
                        return app.SetDisplaySoftDisconnectedByKey(tab.stableKey, !powerOn)
                            == AppState::SoftDisconnectResult::Ok;
                    }
                    app.ToggleDisplaySoftDisconnect(monitorSlot);
                    return true;
                }

                bool RefreshDisplays() override
                {
                    host.RefreshCachedPhysicalDisplays();
                    app.Refresh();
                    return true;
                }

                bool WakeAllDisplays() override
                {
                    auto snap = app.Snapshot();
                    bool hadSoftDisconnected = false;
                    bool anyWoken = false;
                    std::vector<std::wstring> wokenKeys;
                    for (int j = snap.monitorCount - 1; j >= 0; --j)
                    {
                        auto current = app.Snapshot();
                        if (j < current.monitorCount &&
                            (current.monitors[j].isManualSoftDisconnected || current.monitors[j].isAutoSoftDisconnected) &&
                            std::memcmp(snap.monitors[j].id, current.monitors[j].id, sizeof(snap.monitors[j].id)) == 0)
                        {
                            hadSoftDisconnected = true;
                            if (current.monitors[j].stableKey[0] != L'\0')
                            {
                                wokenKeys.emplace_back(current.monitors[j].stableKey);
                            }
                            app.ToggleDisplaySoftDisconnect(j);
                            anyWoken = true;
                        }
                    }
                    auto afterMonitors = app.Snapshot();
                    for (int j = 0; j < afterMonitors.physicalDisplayCount; ++j)
                    {
                        auto const& pd = afterMonitors.physicalDisplays[j];
                        if (!pd.isSoftDisconnected || pd.stableKey[0] == L'\0')
                        {
                            continue;
                        }
                        std::wstring const key(pd.stableKey);
                        bool const alreadyWoken = std::any_of(
                            wokenKeys.begin(),
                            wokenKeys.end(),
                            [&](std::wstring const& k) {
                                return OffHostDisconnect::Detail::DisplayKeysEqual(k, key);
                            });
                        if (alreadyWoken)
                        {
                            continue;
                        }
                        hadSoftDisconnected = true;
                        wokenKeys.push_back(key);
                        if (app.SetDisplaySoftDisconnectedByKey(key, false) == AppState::SoftDisconnectResult::Ok)
                        {
                            anyWoken = true;
                        }
                    }
                    if (app.CanRebuildDisplayTopology())
                    {
                        app.RebuildDisplayTopology();
                        anyWoken = true;
                    }
                    return hadSoftDisconnected ? anyWoken : true;
                }

                std::string DispatchDisplayManagementCommand(
                    const DisplayTargetRef* target,
                    const CommandJson& cmd) override
                {
                    return host.HandleDisplayManagementOp(target, cmd);
                }

                std::string DispatchArrangementCommandResult(const CommandJson& cmd) override
                {
                    struct HostAdapter final : IArrangementHost
                    {
                        TrayHost& host;
                        AppState& app;
                        HostAdapter(TrayHost& h, AppState& a) : host(h), app(a) {}
                        std::string IdentifyAllScreens(std::vector<DisplayIdentify::Request> const& labels) override
                        {
                            return host.IdentifyWorkbench(labels);
                        }
                        bool SetLocalSeamWarp(bool enabled) override
                        {
                            app.SetLocalSeamWarpEnabled(enabled);
                            return true;
                        }
                        bool StartCalibration() override
                        {
                            app.SetScreenCalibration(true);
                            return true;
                        }
                        bool FinishCalibration() override
                        {
                            app.FinishScreenCalibration();
                            return true;
                        }
                        bool CancelCalibration() override
                        {
                            app.CancelScreenCalibration("user_cancel", true);
                            return true;
                        }
                        bool IsPeerConnected() const override { return app.IsPeerControlConnected(); }
                        std::string LocalHostId() const override { return app.LocalPeerHostId(); }
                        bool CanStartCalibration() const override { return app.CanStartScreenCalibration(); }
                        bool IsCalibrationActive() const override { return app.IsScreenCalibrationActive(); }
                        bool IsCalibrationInitiator() const override { return app.IsScreenCalibrationInitiator(); }
                        bool ApplyAndCommitLayout(
                            const std::vector<LayoutPlacementMm>& nextLayout,
                            bool applyLocalSystem,
                            bool /*broadcastToPeer*/) override
                        {
                            std::vector<PeerProtocol::UnifiedDisplayPlacement> edited;
                            edited.reserve(nextLayout.size());
                            for (auto const& p : nextLayout)
                            {
                                PeerProtocol::UnifiedDisplayPlacement d{};
                                if (auto it = host.layoutMetaByKey_.find(p.id); it != host.layoutMetaByKey_.end())
                                {
                                    d = it->second;
                                }
                                else
                                {
                                    d.hostId = p.hostId;
                                    d.hostOs = (p.host == 1u) ? "macos" : "windows";
                                    d.name = p.name;
                                    auto sep = p.id.find('|');
                                    d.displayKey = (sep != std::string::npos) ? p.id.substr(sep + 1) : p.id;
                                }
                                d.xMm = p.xMm;
                                d.yMm = p.yMm;
                                d.widthMm = p.widthMm;
                                d.heightMm = p.heightMm;
                                edited.push_back(std::move(d));
                            }
                            if (edited.empty()) return false;
                            app.ApplyCanvasUnifiedLayout(edited, applyLocalSystem);
                            return true;
                        }
                        bool TopologyMerge(uint32_t key, uint32_t value) override
                        {
                            if (value == 0u)
                            {
                                return app.HandlePhysicalTopologyMerge(key, {}, {});
                            }
                            auto itA = host.topoMonitorKeyById_.find(key);
                            auto itB = host.topoMonitorKeyById_.find(value);
                            if (itA == host.topoMonitorKeyById_.end() || itB == host.topoMonitorKeyById_.end())
                            {
                                return false;
                            }
                            return app.HandlePhysicalTopologyMerge(0u, itA->second, itB->second);
                        }
                        bool TopologySplit(uint32_t monitorId) override
                        {
                            auto it = host.topoMonitorKeyById_.find(monitorId);
                            if (it == host.topoMonitorKeyById_.end()) return false;
                            return app.HandlePhysicalTopologySplit(it->second);
                        }
                        bool TopologySeparate(uint32_t suspectGroupId) override
                        {
                            return app.HandlePhysicalTopologySeparate(suspectGroupId);
                        }
                        bool TopologyWire(uint32_t portId, uint32_t hostValue) override
                        {
                            auto it = host.topoPortRefById_.find(portId);
                            if (it == host.topoPortRefById_.end()) return false;
                            return app.HandlePhysicalTopologyWire(it->second.monitorKey, it->second.portId, hostValue);
                        }
                        bool TopologyActivate(uint32_t portId, bool& outProtected) override
                        {
                            outProtected = false;
                            return TopologyActivateEx(portId, 1u) == TopologyActivateResult::Ok;
                        }
                        TopologyActivateResult TopologyActivateEx(uint32_t portId, uint32_t mode) override
                        {
                            auto it = host.topoPortRefById_.find(portId);
                            if (it == host.topoPortRefById_.end()) return TopologyActivateResult::Denied;
                            bool switchUnavailable = false;
                            auto const outcome = app.HandlePhysicalTopologyActivate(
                                it->second.monitorKey,
                                it->second.portId,
                                mode,
                                &switchUnavailable);
                            if (outcome == AppState::PhysicalTopologyActivateOutcome::Applied
                                || outcome == AppState::PhysicalTopologyActivateOutcome::Protected)
                            {
                                return TopologyActivateResult::Ok;
                            }
                            if (switchUnavailable
                                || outcome == AppState::PhysicalTopologyActivateOutcome::SwitchUnavailable)
                            {
                                return TopologyActivateResult::SwitchUnavailable;
                            }
                            return TopologyActivateResult::Denied;
                        }
                        bool TopologyLight(uint32_t monitorId, uint32_t value) override
                        {
                            auto it = host.topoMonitorKeyById_.find(monitorId);
                            if (it == host.topoMonitorKeyById_.end()) return false;
                            return app.HandleTopologyLight(it->second, static_cast<int>(value));
                        }
                        bool TopologyPortLabel(uint32_t portId, uint32_t presetCode, std::string_view customText) override
                        {
                            auto it = host.topoPortRefById_.find(portId);
                            if (it == host.topoPortRefById_.end()) return false;
                            std::string label;
                            if (presetCode == 0u)
                            {
                                label = std::string(customText);
                            }
                            else
                            {
                                auto preset = PhysicalTopology::PresetPortLabel(presetCode);
                                if (!preset.has_value()) return false;
                                label = std::move(*preset);
                            }
                            if (label.empty()) return false;
                            return app.HandlePhysicalTopologyPortLabel(it->second.monitorKey, it->second.portId, label);
                        }
                        bool TopologyPortAdd(uint32_t monitorId, uint32_t presetCode) override
                        {
                            auto it = host.topoMonitorKeyById_.find(monitorId);
                            if (it == host.topoMonitorKeyById_.end()) return false;
                            return app.HandlePhysicalTopologyPortAdd(it->second, presetCode);
                        }
                        bool TopologyPortRemove(uint32_t portId) override
                        {
                            auto it = host.topoPortRefById_.find(portId);
                            if (it == host.topoPortRefById_.end()) return false;
                            return app.HandlePhysicalTopologyPortRemove(it->second.monitorKey, it->second.portId);
                        }
                    };
                    HostAdapter adapter{ host, app };
                    return host.arrangementCtrl_.HandleCommand(cmd, adapter);
                }

                std::string DispatchCollaborationCommandResult(const CommandJson& cmd) override
                {
                    // A scalar drag does not need a fresh inventory of displays,
                    // discovery results and transfers on every pointer event.
                    if (cmd.op == "peer.mouse_speed")
                    {
                        struct MouseSpeedAdapter final : ICollaborationBackend
                        {
                            AppState& app;
                            explicit MouseSpeedAdapter(AppState& a) : app(a) {}
                            bool SetCrossMouseSpeed(uint32_t percent) override { return app.SetCrossMouseSpeedPercent(percent); }
                        } adapter{ app };
                        return host.collabCtrl_.HandleCommand(cmd, adapter);
                    }
                    struct CollabAdapter final : ICollaborationBackend
                    {
                        TrayHost& host;
                        AppState& app;
                        TrayProtocol::Snapshot snap;
                        CollabAdapter(TrayHost& h, AppState& a, TrayProtocol::Snapshot s)
                            : host(h), app(a), snap(std::move(s)) {}

                        bool ScanPeers() override
                        {
                            app.RefreshSystemPermissionsAsync();
                            app.ScanPeersNow();
                            return true;
                        }
                        bool ConnectManualIp(std::string_view ip) override
                        {
                            std::string trimmed = TrimUtf8(ip);
                            if (trimmed.empty()) return false;
                            app.ConnectPeerByIp(trimmed);
                            return true;
                        }
                        bool AllowFirewallRules() override { app.AllowFirewallRules(); return true; }
                        bool ClearClipboardHistory() override { app.ClearClipboardHistory(); return true; }
                        bool ConnectNearbyPeer(std::string_view hostId) override
                        {
                            int const n = (std::min)(snap.peerDiscoveredCount, MaxPeerDiscoveredHosts);
                            for (int i = 0; i < n; ++i)
                            {
                                if (BoundedAsciiString(snap.peerDiscovered[i].hostId) == hostId)
                                {
                                    app.ConnectPeerByDiscoveredIndex(i);
                                    return true;
                                }
                            }
                            return false;
                        }
                        bool DisconnectActivePeer() override { app.UnpairPeer(); return true; }
                        bool ReconnectActivePeer() override
                        {
                            std::string ip = BoundedAsciiString(snap.peerActiveIp);
                            if (!ip.empty()) app.ConnectPeerByIp(ip);
                            else app.ScanPeersNow();
                            return true;
                        }
                        bool ApprovePendingTrust(std::string_view) override { app.RespondPendingPeerTrust(true); return true; }
                        bool RejectPendingTrust(std::string_view) override { app.RespondPendingPeerTrust(false); return true; }
                        bool ResumeTrustedSlot(std::string_view hostId) override
                        {
                            int const n = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                            for (int i = 0; i < n; ++i)
                            {
                                if (BoundedAsciiString(snap.trustedPeers[i].hostId) == hostId)
                                {
                                    app.SwitchToTrustedPeerSlot(i);
                                    return true;
                                }
                            }
                            return false;
                        }
                        bool ForgetTrustedSlot(std::string_view hostId) override
                        {
                            int const n = (std::min)(snap.trustedPeerCount, MaxTrustedPeers);
                            for (int i = 0; i < n; ++i)
                            {
                                if (BoundedAsciiString(snap.trustedPeers[i].hostId) == hostId)
                                {
                                    app.RemoveTrustedPeerSlot(i);
                                    return true;
                                }
                            }
                            return false;
                        }
                        bool PullRelayDisplay(std::string_view) override { app.RelayDdcBackToLocal(-1); return true; }
                        bool PushRelayDisplay(std::string_view) override
                        {
                            if (!snap.selectedHasPeerDdcMatch || snap.selectedPeerAnchoredInputCode == 0u)
                            {
                                return false;
                            }
                            app.SwitchDdcInput(DdcProtocol::DdcInputPortSpec::Standard(snap.selectedPeerAnchoredInputCode));
                            return true;
                        }
                        bool ToggleKvmCrossing() override { app.ToggleKvmCrossing(); return true; }
                        bool LockKvmCursor() override
                        {
                            if (!app.KvmCursorLockedOnPeer()) app.ToggleKvmCursorLock();
                            return true;
                        }
                        bool UnlockKvmCursor() override
                        {
                            if (app.KvmCursorLockedOnPeer()) app.ToggleKvmCursorLock();
                            return true;
                        }
                        bool ReclaimKvmCursor() override { app.ReclaimKvmCursor(); return true; }
                        bool ToggleAutoFollowDisplaySwitch() override
                        {
                            auto cfg = Config::LoadSoftKvmConfig();
                            cfg.followFocusOnInputSwitch = !cfg.followFocusOnInputSwitch;
                            if (!Config::SaveSoftKvmConfig(cfg)) return false;
                            app.ReloadSoftKvmConfig();
                            return true;
                        }
                        bool ResetKvmHotkey() override
                        {
                            auto cfg = Config::LoadSoftKvmConfig();
                            cfg.toggleModMask = SoftKvm::kDefaultToggleModMask;
                            cfg.toggleVk = SoftKvm::kDefaultToggleVk;
                            if (!Config::SaveSoftKvmConfig(cfg)) return false;
                            app.ReloadSoftKvmConfig();
                            return true;
                        }
                        bool StartOrApplyKvmHotkeyRecord(std::string_view spec) override
                        {
                            uint32_t win32Mods = 0u, vk = 0u;
                            if (!ParseHotkeySpec(spec, win32Mods, vk)) return false;
                            uint32_t const kvmMods = Win32ModsToSoftKvmMods(win32Mods);
                            if (!SoftKvm::ValidateToggleHotkey(kvmMods, static_cast<uint16_t>(vk))) return false;
                            auto cfg = Config::LoadSoftKvmConfig();
                            cfg.toggleModMask = kvmMods;
                            cfg.toggleVk = static_cast<uint16_t>(vk);
                            if (!Config::SaveSoftKvmConfig(cfg)) return false;
                            app.ReloadSoftKvmConfig();
                            return true;
                        }
                        bool StopKvmHotkeyRecord() override { return true; }
                        bool RequestOrUpdateInputService() override
                        {
                            if (snap.kvmInputServiceUpdateState >= 2) app.UpdateInputService();
                            else app.SetInputServiceEnabled(true);
                            return true;
                        }
                        bool RefreshInputService() override
                        {
                            app.RefreshSystemPermissionsAsync();
                            app.Refresh();
                            return true;
                        }
                        bool ToggleClipboardSync() override
                        {
                            app.SetClipboardSyncEnabled(!snap.clipboardSyncEnabled);
                            return true;
                        }
                        bool PasteArmedRemoteFiles() override { app.PasteRemoteFilesToDefault(); return true; }
                        bool DiscardArmedRemoteFiles() override { app.DismissRemoteFileIndex(); return true; }
                        bool OpenDefaultDirectory() override
                        {
                            ClipboardAndFileSync::OpenFolderAndSelectPath({}, Config::DefaultPasteDirectory());
                            return true;
                        }
                        bool ChooseDefaultDirectory(std::string_view path) override
                        {
                            std::string trimmed = TrimUtf8(path);
                            if (trimmed.empty()) return false;
                            if (!Config::SetDefaultPasteDirectory(Util::Utf8ToWide(trimmed))) return false;
                            app.ReloadClipboardSyncPrefs();
                            return true;
                        }
                        bool CopyClipboardHistory(uint32_t historyId) override
                        {
                            return app.CopyClipboardHistoryEntry(historyId);
                        }
                        static uint32_t ParseSlotId(std::string_view transferId) noexcept
                        {
                            uint64_t v = 0;
                            for (char ch : transferId)
                            {
                                if (ch < '0' || ch > '9') return 0u;
                                v = v * 10u + static_cast<uint64_t>(ch - '0');
                                if (v > 0xFFFFFFFFu) return 0u;
                            }
                            return static_cast<uint32_t>(v);
                        }
                        bool PauseTransfer(std::string_view transferId) override
                        {
                            app.PauseFileTransfer(ParseSlotId(transferId));
                            return true;
                        }
                        bool ResumeTransfer(std::string_view transferId) override
                        {
                            app.ResumeFileTransfer(ParseSlotId(transferId));
                            return true;
                        }
                        bool CancelTransfer(std::string_view transferId) override
                        {
                            app.CancelFileTransfer(ParseSlotId(transferId));
                            return true;
                        }
                        bool DismissTransfer(std::string_view transferId) override
                        {
                            (void)host.engineHistory_.DismissTransfer(transferId);
                            app.DismissTransferCapsule(ParseSlotId(transferId));
                            return true;
                        }
                        bool RevealTransfer(std::string_view transferId) override
                        {
                            auto paths = host.engineHistory_.FindRevealPaths(transferId);
                            if (!paths) return false;
                            ClipboardAndFileSync::OpenFolderAndSelectPath(
                                Util::Utf8ToWide(paths->first), Util::Utf8ToWide(paths->second));
                            return true;
                        }
                    };
                    CollabAdapter adapter{ host, app, app.Snapshot() };
                    return host.collabCtrl_.HandleCommand(cmd, adapter);
                }

                std::string DispatchAudioCommandResult(const CommandJson& cmd) override
                {
                    struct AudioAdapter final : IAudioBackend
                    {
                        TrayHost& host;
                        AppState& app;
                        AudioAdapter(TrayHost& h, AppState& a) : host(h), app(a) {}

                        static AudioMixerCommandPayload MakePayload(
                            AudioUiOp op, int val = 0, std::string_view t1 = {}, std::string_view t2 = {})
                        {
                            AudioMixerCommandPayload p{};
                            p.op = op;
                            p.value = val;
                            CopyAsciiSafe(p.targetId, sizeof(p.targetId), t1);
                            CopyAsciiSafe(p.secondaryId, sizeof(p.secondaryId), t2);
                            return p;
                        }

                        bool SetDialMode(bool dial) override
                        {
                            app.SetAudioRouterViewMode(dial ? 2 : 1);
                            return true;
                        }
                        bool SetAutoSpeakerAec(bool enabled) override
                        {
                            app.SetAutoSpeakerAec(enabled);
                            return true;
                        }
                        bool SetCaptureVolumeKeys(bool enabled) override
                        {
                            Config::SetCaptureVolumeKeys(enabled);
                            return host.SetCapture(enabled);
                        }
                        bool SetShowAudioMixerInPanel(bool visible) override
                        {
                            app.SetShowAudioMixerInPanel(visible);
                            return true;
                        }
                        bool RescanAudioDevices() override
                        {
                            app.RescanVirtualMic();
                            return true;
                        }
                        bool StartAcousticChirpCalibration(std::optional<std::string> outputGlobalId) override
                        {
                            std::string const target = outputGlobalId.value_or(std::string{});
                            if (!app.StartAcousticChirpCalibration(target))
                            {
                                host.audioCalibrationStatus_ = "failed";
                                host.QueuePublish();
                                return false;
                            }
                            host.audioCalibrationStatus_ = "running";
                            host.audioCalibrationStartedAt_ = GetTickCount64();
                            if (host.HostWindow())
                            {
                                SetTimer(host.HostWindow(), AudioCalibrateTimer, 150, nullptr);
                            }
                            host.QueuePublish();
                            return true;
                        }
                        bool DisconnectAllOutputRoutes(std::string const& outputGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::DisconnectAllOutputRoutes, 0, outputGlobalId));
                            return true;
                        }
                        bool ToggleMasterMute() override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleMasterOutputMute));
                            return true;
                        }
                        bool FocusOutput(std::string const& outputGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SelectFocusedOutput, 0, outputGlobalId));
                            return true;
                        }
                        bool FocusMic(std::string const& micGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SelectFocusedMic, 0, micGlobalId));
                            return true;
                        }
                        bool SelectActiveMic(std::string const& micGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SelectActiveMic, 0, micGlobalId));
                            return true;
                        }
                        bool ToggleOutputHostRoute(std::string const& outputGlobalId, std::string const& hostId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleOutputHostRoute, 0, outputGlobalId, hostId));
                            return true;
                        }
                        bool EnableOutputHostRoute(
                            std::string const& outputGlobalId,
                            std::string const& hostId,
                            bool unmuteHostIfMuted) override
                        {
                            if (unmuteHostIfMuted)
                            {
                                auto unmutePayload = MakePayload(AudioUiOp::ToggleHostMute, 0, hostId);
                                unmutePayload.suppressHud = true;
                                app.HandleAudioMixerCommand(unmutePayload);
                            }
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetOutputHostRoute, 1, outputGlobalId, hostId));
                            return true;
                        }
                        bool ToggleMicReceiver(std::string const& micGlobalId, std::string const& hostId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleMicReceiver, 0, micGlobalId, hostId));
                            return true;
                        }
                        bool SetHostVolume(std::string const& hostId, uint32_t volume) override
                        {
                            int const clamped = static_cast<int>(std::clamp(volume, 1u, 100u));
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetHostVolume, clamped, hostId));
                            return true;
                        }
                        bool ToggleHostMute(std::string const& hostId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleHostMute, 0, hostId));
                            return true;
                        }
                        bool SetOutputVolume(std::string const& outputGlobalId, uint32_t volume) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetOutputVolume, static_cast<int>(volume), outputGlobalId));
                            return true;
                        }
                        bool ToggleOutputMute(std::string const& outputGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleOutputMute, 0, outputGlobalId));
                            return true;
                        }
                        bool SetActiveMicVolume(std::string const& micGlobalId, uint32_t volume) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetMicVolume, static_cast<int>(volume), micGlobalId));
                            return true;
                        }
                        bool ToggleActiveMicMute(std::string const& micGlobalId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleMicMute, 0, micGlobalId));
                            return true;
                        }
                    };
                    AudioAdapter adapter{ host, app };
                    return host.audioCtrl_.HandleCommand(cmd, adapter);
                }

                std::string DispatchPreferencesCommandResult(const CommandJson& cmd) override
                {
                    if (cmd.op == "pref.cancelled")
                    {
                        return "ok";
                    }
                    struct PrefsAdapter final : IPreferencesBackend
                    {
                        TrayHost& host;
                        AppState& app;
                        PrefsAdapter(TrayHost& h, AppState& a) : host(h), app(a) {}

                        bool RefreshSystemStatus() override
                        {
                            host.RefreshBluetoothRadioAsync();
                            app.RefreshSystemPermissionsAsync();
                            app.Refresh();
                            return true;
                        }
                        bool SetLaunchAtLogin(bool enabled) override
                        {
                            return Startup::SetEnabled(enabled);
                        }
                        bool OpenStartupSettings() override
                        {
                            ShellExecuteW(nullptr, L"open", L"ms-settings:startupapps", nullptr, nullptr, SW_SHOWNORMAL);
                            return true;
                        }
                        bool SetCaptureBrightnessKeys(bool enabled) override
                        {
                            host.brightnessKeysEnabled_ = enabled;
                            WriteRegBool(kPrefBrightnessEnabledVal, enabled);
                            host.ApplyActiveHotkeys();
                            return true;
                        }
                        bool SetBrightnessTarget(std::string_view targetKey) override
                        {
                            auto cfg = app.HotkeyConfig();
                            if (targetKey == "cursor")
                            {
                                cfg.brightnessTarget.mode = Hotkeys::ControlTargetMode::CursorScreen;
                                cfg.brightnessTarget.fixedMonitorId.clear();
                            }
                            else if (targetKey == "selected")
                            {
                                cfg.brightnessTarget.mode = Hotkeys::ControlTargetMode::SelectedMonitor;
                                cfg.brightnessTarget.fixedMonitorId.clear();
                            }
                            else if (targetKey == "all")
                            {
                                cfg.brightnessTarget.mode = Hotkeys::ControlTargetMode::AllOnline;
                                cfg.brightnessTarget.fixedMonitorId.clear();
                            }
                            else if (targetKey.rfind("monitor:", 0) == 0)
                            {
                                cfg.brightnessTarget.mode = Hotkeys::ControlTargetMode::FixedMonitor;
                                cfg.brightnessTarget.fixedMonitorId = std::string(targetKey.substr(8u));
                            }
                            else
                            {
                                return false;
                            }
                            if (!Config::SaveHotkeys(cfg)) return false;
                            app.ReloadHotkeyConfig();
                            host.ApplyActiveHotkeys();
                            return true;
                        }
                        bool RecordBrightnessHotkey(bool isUp, std::string_view capturedSpec) override
                        {
                            uint32_t win32Mods = 0u, vk = 0u;
                            if (!ParseHotkeySpec(capturedSpec, win32Mods, vk))
                            {
                                host.prefsFeedback_ = "快捷键格式无效";
                                return false;
                            }
                            auto binding = Hotkeys::HotkeyBinding::MakeValid(vk, win32Mods);
                            if (!binding)
                            {
                                host.prefsFeedback_ = "不支持的快捷键组合";
                                return false;
                            }
                            if (IsOsReservedBrightnessHotkey(win32Mods, vk))
                            {
                                host.prefsFeedback_ = "该快捷键为系统保留组合，请选择其他快捷键";
                                return false;
                            }
                            auto const kvmCfg = Config::LoadSoftKvmConfig();
                            if (Win32ModsToSoftKvmMods(win32Mods) == kvmCfg.toggleModMask
                                && static_cast<uint16_t>(vk) == kvmCfg.toggleVk)
                            {
                                host.prefsFeedback_ = "与跨屏切换快捷键冲突，请选择其他快捷键";
                                return false;
                            }

                            auto const prevCfg = app.HotkeyConfig();
                            bool const prevEnabled = host.brightnessKeysEnabled_;
                            auto cfg = prevCfg;
                            auto const action = isUp
                                ? Hotkeys::HotkeyAction::BrightnessUp
                                : Hotkeys::HotkeyAction::BrightnessDown;
                            if (!cfg.SetBinding(action, binding))
                            {
                                host.prefsFeedback_ = "与已有亮度快捷键冲突";
                                return false;
                            }
                            if (!Config::SaveHotkeys(cfg))
                            {
                                host.prefsFeedback_ = "保存快捷键配置失败";
                                return false;
                            }
                            host.brightnessKeysEnabled_ = true;
                            WriteRegBool(kPrefBrightnessEnabledVal, true);
                            app.SetSoftKvmHotkeySuspended(false);
                            (void)host.hotkeys.Resume();
                            app.ReloadHotkeyConfig();
                            host.ApplyActiveHotkeys();

                            auto const reg = host.hotkeys.RegistrationStatus();
                            if (host.hotkeys.IsRunning() && !reg[Hotkeys::HotkeyActionIndex(action)])
                            {
                                Config::SaveHotkeys(prevCfg);
                                host.brightnessKeysEnabled_ = prevEnabled;
                                WriteRegBool(kPrefBrightnessEnabledVal, prevEnabled);
                                app.ReloadHotkeyConfig();
                                host.ApplyActiveHotkeys();
                                host.prefsFeedback_ = "快捷键已被其他应用占用，已恢复原绑定";
                                return false;
                            }
                            host.prefsFeedback_.clear();
                            return true;
                        }
                        bool ClearBrightnessHotkey(bool isUp) override
                        {
                            auto cfg = app.HotkeyConfig();
                            cfg.ClearBinding(isUp ? Hotkeys::HotkeyAction::BrightnessUp : Hotkeys::HotkeyAction::BrightnessDown);
                            if (!Config::SaveHotkeys(cfg)) return false;
                            app.ReloadHotkeyConfig();
                            host.ApplyActiveHotkeys();
                            return true;
                        }
                        bool SetHudEnabled(bool enabled) override
                        {
                            host.hudEnabled_ = enabled;
                            WriteRegBool(kPrefHudEnabledVal, enabled);
                            return true;
                        }
                        bool SetFilesNoticeEnabled(bool enabled) override
                        {
                            host.filesNoticeEnabled_ = enabled;
                            WriteRegBool(kPrefFilesNoticeVal, enabled);
                            return true;
                        }
                        bool SetDevicesNoticeEnabled(bool enabled) override
                        {
                            host.devicesNoticeEnabled_ = enabled;
                            WriteRegBool(kPrefDevicesNoticeVal, enabled);
                            return true;
                        }
                        bool ConfigureInputServiceAccess() override
                        {
                            if (app.Snapshot().kvmInputServiceUpdateState >= 2) app.UpdateInputService();
                            else app.SetInputServiceEnabled(true);
                            return true;
                        }
                        bool OpenBluetoothSettings() override
                        {
                            ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
                            return true;
                        }
                        bool AllowFirewallRules() override
                        {
                            app.AllowFirewallRules();
                            return true;
                        }
                        bool SetDebugLogging(bool enabled) override
                        {
                            return Config::SetDebugLoggingEnabled(enabled);
                        }
                        bool OpenLogsFolder() override
                        {
                            auto const dir = MiDisplay::AppLogger::Shared().LogDirectory();
                            std::error_code ec;
                            std::filesystem::create_directories(dir, ec);
                            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                            return true;
                        }
                        bool ExportCombinedLog(std::string_view targetPath) override
                        {
                            std::string trimmed = TrimUtf8(targetPath);
                            if (trimmed.empty()) return false;
                            std::filesystem::path dest(Util::Utf8ToWide(trimmed));
                            bool const ok = MiDisplay::AppLogger::Shared().ExportCombinedLog(
                                dest, app.BuildDiagnosticReportMarkdown());
                            host.prefsFeedback_ = ok ? "已导出诊断日志" : "导出诊断日志失败";
                            return ok;
                        }
                        bool ClearLogs() override
                        {
                            MiDisplay::AppLogger::Shared().ClearLogs();
                            app.OnDiagnosticLogsCleared();
                            host.prefsFeedback_ = "已清空诊断日志";
                            return true;
                        }
                        bool CheckForUpdates() override
                        {
                            host.StartUpdateCheck();
                            return true;
                        }
                        bool InstallAvailableUpdate() override
                        {
                            host.StartUpdateDownloadAndInstall();
                            return true;
                        }
                        bool CancelUpdateDownload() override
                        {
                            if (host.updateCancelFlag_) host.updateCancelFlag_->store(true);
                            return true;
                        }
                        bool PreviewHud() override
                        {
                            if (host.HostWindow()) KillTimer(host.HostWindow(), HudAutoHideTimer);
                            (void)host.prefsCtrl_.PresentLevel("亮度预览", 72, false, false, false, false, true);
                            if (host.HostWindow()) SetTimer(host.HostWindow(), HudAutoHideTimer, 1700, nullptr);
                            (void)host.SendSnapshot();
                            host.Show(View::PreviewHud);
                            return true;
                        }
                        bool PreviewNotice() override
                        {
                            if (host.HostWindow()) KillTimer(host.HostWindow(), NoticeAutoHideTimer);
                            host.prefsCtrl_.DismissBanner();
                            (void)host.SendSnapshot();
                            host.Show(View::Notice);
                            return true;
                        }
                    };
                    PrefsAdapter adapter{ host, app };
                    return host.prefsCtrl_.HandleCommand(cmd, adapter);
                }
            };

            WindowsGpuiBackend backend{ *this, *state };
            auto res = gpuiBridge_.HandleCommandJson(
                rawJson, backend, static_cast<uint64_t>(GetCurrentProcessId()));
            if (res.ack != 0u)
            {
                QueuePublish();
            }
            return true;
        }

        std::string HandleDisplayManagementOp(const DisplayTargetRef* target, const CommandJson& cmd)
        {
            if (cmd.op == "sync")
            {
                state->SetSyncInputSwitch(cmd.value == 1u);
                return "ok";
            }
            if (cmd.op == "swap")
            {
                state->SwapDisplayBindings();
                return "ok";
            }
            if (cmd.op == "rebuild")
            {
                return state->RebuildDisplayTopology() ? "ok" : "denied";
            }
            if (cmd.op == "report")
            {
                state->CopyDiagnosticReportToClipboard();
                return "copied";
            }
            if (cmd.op == "endDiscovery")
            {
                StopBleDiscovery();
                return "ok";
            }
            if (cmd.op == "permissions")
            {
                state->AllowFirewallRules();
                return "ok";
            }
            if (cmd.op == "restart")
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
                return "ok";
            }
            if (cmd.op == "scan")
            {
                if (lanScanning_) return "ok";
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
                return "ok";
            }

            if (!target) return "denied";

            // Resolve physical stableKey for target slot (or unpaired "phys:..." physical display) if available
            std::wstring stableKeyW;
            if (target->slotIndex >= 0 && target->slotIndex < MaxMonitors)
            {
                auto snap = state->Snapshot();
                if (target->slotIndex < snap.monitorCount)
                {
                    stableKeyW = snap.monitors[target->slotIndex].stableKey;
                }
            }
            else if (target->stableId.rfind("phys:", 0) == 0)
            {
                stableKeyW = Util::Utf8ToWide(target->stableId.substr(5));
            }

            // 严格显示器托管：GPUI 检查器直控旋转 / 分辨率模式 / 刷新率
            if (cmd.op == "rotation" || cmd.op == "displayMode" || cmd.op == "refreshRate")
            {
                if (target->off) return "denied";
                std::wstring physicalKey = stableKeyW;
                if (physicalKey.empty() && target->builtin)
                {
                    for (auto const& d : cachedDisplays_)
                    {
                        if (d.isBuiltin && !d.stableKey.empty())
                        {
                            physicalKey = d.stableKey;
                            break;
                        }
                    }
                }
                if (physicalKey.empty()) return "denied";
                bool applied = false;
                if (cmd.op == "rotation")
                {
                    if (target->builtin) return "denied";
                    applied = state->ApplyInspectorDisplayRotation(physicalKey, static_cast<int>(cmd.value));
                }
                else if (cmd.op == "displayMode")
                {
                    applied = state->ApplyInspectorDisplayMode(physicalKey, cmd.value);
                }
                else
                {
                    applied = state->ApplyInspectorDisplayRefreshRate(physicalKey, static_cast<int>(cmd.value));
                }
                RefreshCachedPhysicalDisplays();
                QueuePublish();
                return applied ? "ok" : "stale";
            }
            if (cmd.op == "picture")
            {
                if (target->slotIndex < 0) return "denied";
                state->SelectMonitor(target->slotIndex);
                state->SetPictureMode(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "dimming")
            {
                if (target->slotIndex < 0) return "denied";
                state->SelectMonitor(target->slotIndex);
                state->SetLocalDimming(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "contrast")
            {
                if (target->slotIndex < 0) return "denied";
                state->SelectMonitor(target->slotIndex);
                state->SetContrast(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "probe")
            {
                if (target->slotIndex < 0) return "denied";
                state->ReprobeDdc(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "identify")
            {
                if (target->off) return "denied";
                if (target->builtin)
                {
                    auto snap = state->Snapshot();
                    for (int i = 0; i < snap.physicalDisplayCount && i < MaxMonitors; ++i)
                    {
                        if (snap.physicalDisplays[i].isBuiltin && !snap.physicalDisplays[i].isSoftDisconnected)
                        {
                            state->IdentifyMonitor(100 + i);
                            return "ok";
                        }
                    }
                    return "denied";
                }
                if (target->slotIndex < 0)
                {
                    if (stableKeyW.empty()) return "denied";
                    auto snap = state->Snapshot();
                    for (int i = 0; i < snap.physicalDisplayCount && i < MaxMonitors; ++i)
                    {
                        if (MiDisplay::GpuiIpc::detail::WidePrefixEquals(
                                stableKeyW.c_str(), snap.physicalDisplays[i].stableKey, 96u))
                        {
                            if (snap.physicalDisplays[i].isSoftDisconnected) return "denied";
                            state->IdentifyMonitor(100 + i);
                            return "ok";
                        }
                    }
                    return "denied";
                }
                state->IdentifyMonitor(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "power")
            {
                if (cmd.value > 1u || target->builtin || stableKeyW.empty()) return "denied";
                bool const wantOn = (cmd.value == 1u);
                auto snap = state->Snapshot();
                int const physCount = (std::min)(snap.physicalDisplayCount, MaxMonitors);
                int activePhysCount = 0;
                for (int k = 0; k < physCount; ++k)
                {
                    if (!snap.physicalDisplays[k].isSoftDisconnected)
                    {
                        ++activePhysCount;
                    }
                }
                for (int i = 0; i < physCount; ++i)
                {
                    if (MiDisplay::GpuiIpc::detail::WidePrefixEquals(
                            stableKeyW.c_str(), snap.physicalDisplays[i].stableKey, 96u))
                    {
                        bool const isOff = snap.physicalDisplays[i].isSoftDisconnected;
                        if (wantOn != isOff) return "denied";
                        if (!wantOn && !state->IsPeerControlConnected() && activePhysCount < 2) return "protected";
                        auto const res = state->SetDisplaySoftDisconnectedByKey(stableKeyW, !wantOn);
                        if (res == AppState::SoftDisconnectResult::Ok) return "ok";
                        if (res == AppState::SoftDisconnectResult::Protected) return "protected";
                        return "denied";
                    }
                }
                if (wantOn)
                {
                    auto const res = state->SetDisplaySoftDisconnectedByKey(stableKeyW, false);
                    if (res == AppState::SoftDisconnectResult::Ok) return "ok";
                    if (state->CanRebuildDisplayTopology())
                    {
                        return state->RebuildDisplayTopology() ? "ok" : "denied";
                    }
                }
                return "denied";
            }
            if (cmd.op == "pull")
            {
                if (target->slotIndex < 0) return "denied";
                state->RelayDdcBackToLocal(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "repair")
            {
                if (target->slotIndex < 0) return "denied";
                state->SelectMonitor(target->slotIndex);
                state->RepairBleAuthViaAdb();
                return "ok";
            }

            if (cmd.op == "mac" || cmd.op == "win" || cmd.op == "auto")
            {
                std::string const overrideKey = !stableKeyW.empty()
                    ? Util::WideToUtf8(stableKeyW)
                    : target->stableId;
                if (overrideKey.empty()) return "denied";

                auto overrides = Config::LoadPortHostOverrides();
                if (cmd.op == "auto")
                {
                    overrides.erase(overrideKey);
                    Config::SavePortHostOverrides(overrides);
                }
                else
                {
                    int const desiredHost = (cmd.op == "mac") ? 1 : 0;
                    int prevHost = -1;
                    const auto* bound = gpuiBridge_.FindByKey(target->key);
                    if (bound)
                    {
                        for (auto const& p : bound->dto.ports)
                        {
                            if (p.code == cmd.value)
                            {
                                prevHost = p.host;
                                break;
                            }
                        }
                    }
                    auto& portMap = overrides[overrideKey];
                    if (bound && prevHost != desiredHost)
                    {
                        for (auto const& p : bound->dto.ports)
                        {
                            if (p.code != cmd.value && p.host == desiredHost)
                            {
                                // 自动互换冲突端口的归属标记；若当前端口原本未分配，则清空冲突端口标记
                                portMap[p.code] = (prevHost == 0 || prevHost == 1) ? prevHost : -1;
                            }
                        }
                    }
                    portMap[cmd.value] = desiredHost;
                    Config::SavePortHostOverrides(overrides);
                }

                if (!target->smart && !stableKeyW.empty())
                {
                    auto pref = Config::LoadExternalDisplayPref(stableKeyW);
                    pref.displayKey = Util::WideToUtf8(stableKeyW);
                    uint16_t const code16 = static_cast<uint16_t>(cmd.value & 0xFFFFu);
                    if (cmd.op == "win")
                    {
                        pref.anchoredLocalInputCode = code16;
                    }
                    else if (cmd.op == "auto")
                    {
                        pref.anchoredLocalInputCode.reset();
                    }
                    else if (cmd.op == "mac"
                        && pref.anchoredLocalInputCode.has_value()
                        && *pref.anchoredLocalInputCode == code16)
                    {
                        pref.anchoredLocalInputCode.reset();
                    }
                    Config::UpsertExternalDisplayPref(pref);
                    state->ReloadExternalDisplayPrefs();
                    return "ok";
                }
                if (target->smart && !target->monitorId.empty())
                {
                    auto monitors = Config::LoadMonitors();
                    for (auto& m : monitors)
                    {
                        if (m.id == target->monitorId)
                        {
                            if (cmd.op == "win")
                            {
                                m.lastKnownLocalPort = static_cast<int>(cmd.value);
                            }
                            else if (cmd.op == "auto")
                            {
                                m.lastKnownLocalPort.reset();
                            }
                            else if (cmd.op == "mac"
                                && m.lastKnownLocalPort.has_value()
                                && *m.lastKnownLocalPort == static_cast<int>(cmd.value))
                            {
                                m.lastKnownLocalPort.reset();
                            }
                            break;
                        }
                    }
                    Config::SaveMonitors(monitors);
                    state->Refresh();
                    return "ok";
                }
                QueuePublish();
                return "ok";
            }

            // DDC tools ops
            if (cmd.op == "backend" || cmd.op == "inches" || cmd.op == "portAdd"
                || cmd.op == "portEdit" || cmd.op == "portRemove" || cmd.op == "portReset"
                || cmd.op == "learn" || cmd.op == "savePort")
            {
                if (stableKeyW.empty()) return "denied";
                if (cmd.op == "backend")
                {
                    auto pref = Config::LoadExternalDisplayPref(stableKeyW);
                    pref.displayKey = Util::WideToUtf8(stableKeyW);
                    pref.forceSoftwareGamma = (cmd.value == 1u);
                    Config::UpsertExternalDisplayPref(pref);
                    Config::SetForceAlphaOverlay(stableKeyW, cmd.value == 2u);
                    state->ReloadExternalDisplayPrefs();
                    state->ReloadManualDisplaySizes();
                    return "ok";
                }
                if (cmd.op == "inches")
                {
                    std::string trimmed = TrimUtf8(cmd.text);
                    double inches = 0.0;
                    if (!trimmed.empty())
                    {
                        try { inches = std::stod(trimmed); }
                        catch (...) { return "denied"; }
                        if (!std::isfinite(inches) || inches < 5.0 || inches > 200.0) return "denied";
                    }
                    Config::SetManualDiagonalInches(stableKeyW, inches);
                    state->ReloadManualDisplaySizes();
                    return "ok";
                }
                if (cmd.op == "learn")
                {
                    if (target->slotIndex < 0) return "denied";
                    DdcProtocol::DdcInputPortSpec spec{};
                    spec.vcpOpcode = DecodeDdcInputCommandOpcode(static_cast<int>(cmd.value));
                    spec.value = DecodeDdcInputCommandCode(static_cast<int>(cmd.value));
                    if (!spec.IsValid()) return "denied";
                    state->SelectMonitor(target->slotIndex);
                    state->SwitchDdcInput(spec);
                    return "ok";
                }

                auto pref = Config::LoadExternalDisplayPref(stableKeyW);
                pref.displayKey = Util::WideToUtf8(stableKeyW);
                if (cmd.op == "portReset")
                {
                    pref.customInputPorts.clear();
                }
                else if (cmd.op == "portRemove")
                {
                    uint8_t const op = DecodeDdcInputCommandOpcode(static_cast<int>(cmd.value));
                    uint16_t const code = DecodeDdcInputCommandCode(static_cast<int>(cmd.value));
                    pref.customInputPorts.erase(
                        std::remove_if(pref.customInputPorts.begin(), pref.customInputPorts.end(),
                            [&](DdcProtocol::CustomInputPort const& cp) {
                                return cp.code == code && cp.vcpOpcode == op;
                            }),
                        pref.customInputPorts.end());
                }
                else if (cmd.op == "savePort")
                {
                    DdcProtocol::DdcInputPortSpec spec{};
                    spec.vcpOpcode = DecodeDdcInputCommandOpcode(static_cast<int>(cmd.value));
                    spec.value = DecodeDdcInputCommandCode(static_cast<int>(cmd.value));
                    if (!spec.IsValid()) return "denied";
                    std::string label = Util::WideToUtf8(DdcProtocol::StandardMccsInputLabel(spec));
                    bool updated = false;
                    for (auto& cp : pref.customInputPorts)
                    {
                        if (cp.code == spec.value && cp.vcpOpcode == spec.vcpOpcode)
                        {
                            cp.labelUtf8 = label;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) pref.customInputPorts.push_back(DdcProtocol::CustomInputPort::FromSpec(spec, label));
                }
                else if (cmd.op == "portEdit")
                {
                    std::string label = TrimUtf8(cmd.text);
                    if (label.empty()) return "denied";
                    uint8_t const op = DecodeDdcInputCommandOpcode(static_cast<int>(cmd.value));
                    uint16_t const code = DecodeDdcInputCommandCode(static_cast<int>(cmd.value));
                    bool updated = false;
                    for (auto& cp : pref.customInputPorts)
                    {
                        if (cp.code == code && cp.vcpOpcode == op)
                        {
                            cp.labelUtf8 = label;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated)
                    {
                        pref.customInputPorts.push_back(DdcProtocol::CustomInputPort{ code, label, op });
                    }
                }
                else if (cmd.op == "portAdd")
                {
                    std::string raw = TrimUtf8(cmd.text);
                    if (raw.empty()) return "denied";
                    std::string label;
                    std::string codePart = raw;
                    if (auto sep = raw.find('='); sep != std::string::npos)
                    {
                        label = TrimUtf8(raw.substr(0, sep));
                        codePart = TrimUtf8(raw.substr(sep + 1));
                    }
                    else if (auto sp = raw.find(' '); sp != std::string::npos)
                    {
                        codePart = TrimUtf8(raw.substr(0, sp));
                        label = TrimUtf8(raw.substr(sp + 1));
                    }
                    auto parsedCode = DdcProtocol::Detail::ParseFlexibleU16Token(codePart);
                    if (!parsedCode || !DdcProtocol::IsValidInputPortValue(*parsedCode)) return "denied";
                    if (label.empty()) label = Util::WideToUtf8(DdcProtocol::StandardMccsInputLabel(*parsedCode));
                    pref.customInputPorts.push_back(
                        DdcProtocol::CustomInputPort{ *parsedCode, label, DdcProtocol::kVcpInputSource });
                }
                Config::UpsertExternalDisplayPref(pref);
                state->ReloadExternalDisplayPrefs();
                return "ok";
            }

            // Smart monitor profile tools ops
            auto monitors = Config::LoadMonitors();
            auto findProfile = [&]() -> Config::MonitorProfile* {
                for (auto& m : monitors)
                {
                    if (!target->monitorId.empty() && m.id == target->monitorId) return &m;
                }
                if (!stableKeyW.empty())
                {
                    for (auto& m : monitors)
                    {
                        if (!m.linkedDisplayKey.empty()
                            && OffHostDisconnect::Detail::DisplayKeysEqual(m.linkedDisplayKey, stableKeyW))
                        {
                            return &m;
                        }
                    }
                }
                return nullptr;
            };

            if (cmd.op == "profileName")
            {
                auto const normalized = NormalizeDisplayName(cmd.text);
                if (!normalized) return "denied";
                auto const& nextName = *normalized;
                if (DisplayNameTaken(target->key, nextName)) return "denied";
                // Both the online and peer-owned editors address the same persisted
                // group. Never pick a monitor by its model, name or slot order.
                std::string monitorKey;
                for (auto const& [id, screen] : topoScreenByMonitorId_)
                {
                    if (!screen || screen != target->key) continue;
                    auto const it = topoMonitorKeyById_.find(id);
                    if (it == topoMonitorKeyById_.end() || !monitorKey.empty()) return "denied";
                    monitorKey = it->second;
                }
                if (monitorKey.starts_with("grp:"))
                    return state->RenameSharedDisplay(monitorKey, nextName) ? "ok" : "denied";
                std::string const stableKeyUtf8 = Util::WideToUtf8(stableKeyW);
                std::string const aliasKey = target->builtin
                    ? std::string("builtin")
                    : (!stableKeyUtf8.empty() ? stableKeyUtf8 : target->stableId);
                auto saveAlias = [&](std::string const& key) {
                    auto aliases = Config::LoadDisplayAliases();
                    DisplayAliasTarget binding{ {}, key };
                    // Once the real local handle returns, an online rename
                    // supersedes any earlier topology-only label for this panel.
                    if (!monitorKey.empty()) binding.topologyKey = "topology:" + monitorKey;
                    binding.Set(aliases, nextName);
                    return Config::SaveDisplayAliases(aliases);
                };

                if (auto* prof = findProfile())
                {
                    // Keep the stable endpoint alias available even if this
                    // smart display later appears only on the other host.
                    auto const previous = prof->name;
                    prof->name = Util::Utf8ToWide(nextName);
                    if (!Config::SaveMonitors(monitors)) return "denied";
                    auto const key = stableKeyUtf8.empty() ? Util::WideToUtf8(prof->linkedDisplayKey) : stableKeyUtf8;
                    if (!key.empty() && !saveAlias(key))
                    {
                        prof->name = previous;
                        if (!Config::SaveMonitors(monitors)) state->DeviceChanged();
                        return "denied";
                    }
                    state->DeviceChanged();
                    return "ok";
                }
                if (aliasKey.empty() || !saveAlias(aliasKey)) return "denied";
                QueuePublish();
                return "ok";
            }
            if (cmd.op == "forget")
            {
                auto before = monitors.size();
                monitors.erase(
                    std::remove_if(monitors.begin(), monitors.end(),
                        [&](Config::MonitorProfile const& m) { return m.id == target->monitorId; }),
                    monitors.end());
                if (monitors.size() == before) return "denied";
                Config::SaveMonitors(monitors);
                state->DeviceChanged();
                return "ok";
            }
            if (cmd.op == "adb")
            {
                if (auto* prof = findProfile())
                {
                    prof->adbEnabled = (cmd.value == 1u);
                    Config::SaveMonitors(monitors);
                    state->DeviceChanged();
                    return "ok";
                }
                return "denied";
            }
            if (cmd.op == "ble")
            {
                if (auto* prof = findProfile())
                {
                    prof->bleEnabled = (cmd.value == 1u);
                    Config::SaveMonitors(monitors);
                    state->DeviceChanged();
                    return "ok";
                }
                return "denied";
            }
            if (cmd.op == "address")
            {
                auto normalized = Config::Normalize(Util::Utf8ToWide(TrimUtf8(cmd.text)));
                if (!normalized) return "denied";
                if (auto* prof = findProfile())
                {
                    explicitlyUnboundIps_.erase(Util::WideToUtf8(*normalized));
                    prof->adbAddress = *normalized;
                    prof->adbEnabled = true;
                    Config::SaveMonitors(monitors);
                    state->DeviceChanged();
                    return "ok";
                }
                if (!stableKeyW.empty())
                {
                    RefreshCachedPhysicalDisplays();
                    std::string const normalizedUtf8 = Util::WideToUtf8(*normalized);
                    explicitlyUnboundIps_.erase(normalizedUtf8);
                    auto rec = ScreenIpBinding::BindIpToScreen(
                        stableKeyW,
                        normalizedUtf8,
                        cachedDisplays_,
                        ToBindableProfiles(monitors),
                        unassignedDiscoveredIps_,
                        &Config::GenerateId);
                    unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                    if (rec.changed)
                    {
                        Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                        state->DeviceChanged();
                        toolFeedback_ = "已绑定地址，正在探测 ADB 连接…";
                        auto weak = weak_from_this();
                        std::thread([queue = callbacks, weak, a = *normalized]() {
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
                        return "ok";
                    }
                }
                return "denied";
            }
            if (cmd.op == "test")
            {
                auto* prof = findProfile();
                if (!prof) return "denied";
                auto addr = prof->NormalizedAdbAddress();
                if (!addr) return "denied";
                toolFeedback_ = "正在测试 ADB 连接…";
                QueuePublish();
                auto weak = weak_from_this();
                std::thread([queue = callbacks, weak, a = *addr]() {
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
                return "ok";
            }
            if (cmd.op == "bind")
            {
                auto it = lanAddrByChoiceId_.find(cmd.value);
                if (it == lanAddrByChoiceId_.end() || stableKeyW.empty()) return "denied";
                RefreshCachedPhysicalDisplays();
                explicitlyUnboundIps_.erase(it->second);
                auto rec = ScreenIpBinding::BindIpToScreen(
                    stableKeyW,
                    it->second,
                    cachedDisplays_,
                    ToBindableProfiles(monitors),
                    unassignedDiscoveredIps_,
                    &Config::GenerateId);
                unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                if (!rec.changed) return "denied";
                Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                state->DeviceChanged();
                return "ok";
            }
            if (cmd.op == "move")
            {
                const auto* srcBound = gpuiBridge_.FindByKey(cmd.value);
                if (!srcBound || srcBound->dto.slotIndex < 0 || stableKeyW.empty()) return "denied";
                auto snap = state->Snapshot();
                if (srcBound->dto.slotIndex >= snap.monitorCount) return "denied";
                std::wstring fromKeyW(snap.monitors[srcBound->dto.slotIndex].stableKey);
                if (fromKeyW.empty()) return "denied";
                RefreshCachedPhysicalDisplays();
                auto rec = ScreenIpBinding::MoveOrSwapScreenBinding(
                    fromKeyW,
                    stableKeyW,
                    cachedDisplays_,
                    ToBindableProfiles(monitors),
                    unassignedDiscoveredIps_);
                if (!rec.changed) return "denied";
                Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                state->DeviceChanged();
                return "ok";
            }
            if (cmd.op == "unbind")
            {
                if (stableKeyW.empty()) return "denied";
                RefreshCachedPhysicalDisplays();
                auto res = ScreenIpBinding::UnbindScreenIp(
                    stableKeyW,
                    cachedDisplays_,
                    ToBindableProfiles(monitors),
                    unassignedDiscoveredIps_);
                if (!res.state.changed) return "denied";
                if (res.unboundIp) explicitlyUnboundIps_.insert(*res.unboundIp);
                unassignedDiscoveredIps_ = std::move(res.state.unassignedIps);
                Config::SaveMonitors(FromBindableProfiles(res.state.profiles, monitors));
                state->DeviceChanged();
                return "ok";
            }
            if (cmd.op == "discover")
            {
                if (bleDiscovering_) StopBleDiscovery();
                else StartBleDiscovery();
                return "ok";
            }
            if (cmd.op == "pair")
            {
                auto* prof = findProfile();
                if (!prof && (!target->smart || stableKeyW.empty())) return "denied";
                auto ensureProfile = [&]() -> Config::MonitorProfile& {
                    if (prof) return *prof;
                    for (auto& m : monitors)
                    {
                        if (m.linkedDisplayKey == stableKeyW)
                        {
                            prof = &m;
                            return *prof;
                        }
                    }
                    Config::MonitorProfile created{};
                    created.id = Config::GenerateId();
                    created.linkedDisplayKey = stableKeyW;
                    created.adbEnabled = false;
                    created.bleEnabled = true;
                    std::wstring displayName = L"Redmi G Pro 27U";
                    if (auto const* bound = gpuiBridge_.FindByKey(target->key);
                        bound && !bound->dto.name.empty())
                    {
                        displayName = Util::Utf8ToWide(bound->dto.name);
                    }
                    else
                    {
                        auto snap = state->Snapshot();
                        int const physCount = (std::min)(snap.physicalDisplayCount, MaxMonitors);
                        for (int i = 0; i < physCount; ++i)
                        {
                            if (MiDisplay::GpuiIpc::detail::WidePrefixEquals(
                                    stableKeyW.c_str(), snap.physicalDisplays[i].stableKey, 96u)
                                && snap.physicalDisplays[i].title[0] != L'\0')
                            {
                                displayName = snap.physicalDisplays[i].title;
                                break;
                            }
                        }
                    }
                    created.name = std::move(displayName);
                    monitors.push_back(std::move(created));
                    prof = &monitors.back();
                    return *prof;
                };
                if (cmd.value != 0u)
                {
                    auto it = bleDeviceByChoiceId_.find(cmd.value);
                    if (it == bleDeviceByChoiceId_.end()) return "denied";
                    std::string incomingToken = TrimUtf8(cmd.text2);
                    std::string const existingToken = prof ? TrimUtf8(prof->bleToken) : std::string{};
                    bool const hasValidSavedToken = !existingToken.empty()
                        && existingToken != BleProtocol::kDefaultBleToken
                        && BleProtocol::IsValidToken(existingToken);
                    if (!incomingToken.empty())
                    {
                        if (!BleProtocol::IsValidToken(incomingToken))
                        {
                            SecureZeroMemory(incomingToken.data(), incomingToken.size());
                            toolFeedback_ = "蓝牙配对失败：Token 格式无效";
                            QueuePublish();
                            return "denied";
                        }
                    }
                    else if (!hasValidSavedToken)
                    {
                        toolFeedback_ = "蓝牙配对失败：请先输入有效的蓝牙配对 Token";
                        QueuePublish();
                        return "denied";
                    }
                    auto& targetProf = ensureProfile();
                    if (!incomingToken.empty())
                    {
                        targetProf.bleToken = incomingToken;
                        SecureZeroMemory(incomingToken.data(), incomingToken.size());
                    }
                    if (it->second.deviceId) targetProf.bleDeviceId = *it->second.deviceId;
                    targetProf.bleAddress = it->second.AddressString();
                    targetProf.bleEnabled = true;
                    Config::SaveMonitors(monitors);
                    StopBleDiscovery();
                    state->DeviceChanged();
                    return "ok";
                }
                std::string devId = TrimUtf8(cmd.text);
                std::string token = TrimUtf8(cmd.text2);
                bool const tokenOk = !token.empty() && BleProtocol::IsValidToken(token);
                if (!tokenOk)
                {
                    if (!token.empty()) SecureZeroMemory(token.data(), token.size());
                    toolFeedback_ = "蓝牙配对失败：Token 为空或格式无效";
                    QueuePublish();
                    return "denied";
                }
                auto& targetProf = ensureProfile();
                if (auto normId = BleProtocol::NormalizeDeviceId(devId)) targetProf.bleDeviceId = *normId;
                else if (!devId.empty()) targetProf.bleDeviceId = devId;
                targetProf.bleToken = token;
                targetProf.bleEnabled = true;
                SecureZeroMemory(token.data(), token.size());
                Config::SaveMonitors(monitors);
                state->DeviceChanged();
                return "ok";
            }
            if (cmd.op == "deploy")
            {
                auto* prof = findProfile();
                if (!prof) return "denied";
                auto addr = prof->NormalizedAdbAddress();
                if (!addr) return "denied";
                if (bleProvisioningBusy_) return "ok";
                bleProvisioningBusy_ = true;
                std::string const monId = prof->id;
                std::string const existingToken = prof->bleToken;
                toolFeedback_ = "正在部署蓝牙服务…";
                QueuePublish();
                auto weak = weak_from_this();
                std::thread([queue = callbacks, weak, a = *addr, monId, existingToken]() {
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
                return "ok";
            }

            return "denied";
        }

        void StartUpdateCheck()
        {
            if (PreferencesController::IsUpdateBusy(updateState_.phase)) return;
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
            if (!latestRelease_ || PreferencesController::IsUpdateBusy(updateState_.phase)) return;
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
                    auto err = MiDisplay::Updater::LaunchSilentUpgradeAndExit(
                        dl.installerPath,
                        [weak]() {
                            if (auto s = weak.lock(); s && s->state) s->state->PrepareForShutdown();
                        });
                    if (!err.ok())
                    {
                        self->updateState_.phase = UpdatePhase::Failed;
                        self->updateState_.errorMessage = err.message.empty() ? "启动安装程序失败" : err.message;
                        self->QueuePublish();
                    }
                });
            }).detach();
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
                if (value != 0)
                {
                    hotkeys.Suspend();
                    if (state) state->SetSoftKvmHotkeySuspended(true);
                }
                else
                {
                    if (state) state->SetSoftKvmHotkeySuspended(false);
                    LogHotkeyStatus(hotkeys.Resume());
                }
                break;
            case Command::ReloadHotkeys:
                state->ReloadHotkeyConfig();
                ApplyActiveHotkeys();
                keys.SetCaptureEnabled(capture);
                if (state) state->SetCaptureVolumeKeys(capture);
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
                if (state) state->SetCaptureVolumeKeys(capture);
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
            // Publish messages coalesce and headless --daemon skips GUI SendSnapshot entirely.
            // Always update the engine-owned transfer archive + thumbnail requests here.
            ObserveEngineTransferHistory(snap);
            if (!daemonMode_)
            {
                UpdateTransferCapsule(snap);
                UpdateBannersFromSnapshot(snap);
                if (snap.hasPendingTrust && !lastSnapshotPendingTrust)
                {
                    Show(View::SettingsSynergy);
                }
            }
            SyncAudioMicLevelTimer();
            QueuePublish();
        }

        bool IsAudioUiVisible() const
        {
            if (!child || !endpoint) return false;
            DWORD const uiPid = GetProcessId(child.get());
            if (uiPid == 0u) return false;
            struct Probe
            {
                DWORD pid{ 0u };
                bool visible{ false };
            } probe{ uiPid, false };
            EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
                auto* p = reinterpret_cast<Probe*>(lp);
                if (!IsWindowVisible(hwnd)) return TRUE;
                DWORD wPid = 0u;
                GetWindowThreadProcessId(hwnd, &wPid);
                if (wPid != p->pid) return TRUE;
                wchar_t title[64]{};
                int const n = GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
                if (n > 0)
                {
                    std::wstring_view const sv(title, static_cast<size_t>(n));
                    if (sv == L"MiDisplay Panel" || sv == L"MiDisplay")
                    {
                        p->visible = true;
                        return FALSE;
                    }
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&probe));
            return probe.visible;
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
                    QueuePublish();
                }
            }
            else if (lastPublishedAudioMicLevel_ != 0u)
            {
                lastPublishedAudioMicLevel_ = 0u;
                QueuePublish();
            }
        }

        void QueuePublish()
        {
            if (endpoint && !publishQueued && HostWindow())
                publishQueued = PostMessageW(HostWindow(), PublishState, 0, 0) != FALSE;
        }

        bool SendSnapshot()
        {
            if (!endpoint) return false;
            auto snapshot = state->Snapshot();
            if (snapshot.hasPendingTrust && !lastSnapshotPendingTrust && child)
            {
                AllowSetForegroundWindow(GetProcessId(child.get()));
            }
            lastSnapshotPendingTrust = snapshot.hasPendingTrust;

            ArrangementStateDto arrDto{};
            CollaborationStateDto collabDto{};
            AudioStateDto audioDto{};
            RefreshAllBridgeModels(snapshot, arrDto, collabDto, audioDto);
            if (gpuiBridge_.Generation() == 0u)
            {
                Log::Line(L"GPUI JSON snapshot build failed: invalid TrayProtocol::Snapshot bounds");
                return false;
            }

            SnapshotSections sections{};
            sections.collaboration = collabCtrl_.BindLastState();
            sections.audio = [&](JsonWriter& w, SnapshotTrimLevel) {
                return SerializeAudioSection(w, audioDto, &gpuiBridge_.IdTable());
            };
            sections.layout = [&](JsonWriter& w, SnapshotTrimLevel) {
                return SerializeArrangementSection(w, arrDto, &gpuiBridge_.IdTable());
            };
            sections.preferences = prefsCtrl_.BindLastState();
            auto const hardware = state->GetHardwareInputs();
            if (!hardware.panels.empty() || hardware.busy || !hardware.status.empty())
            {
                sections.hardware = [&](JsonWriter& w) { WriteHardwareInputs(w, hardware); };
            }

            auto json = gpuiBridge_.BuildSnapshotJson(sections);
            if (!json)
            {
                Log::Line(L"GPUI JSON snapshot exceeded 128 KiB limit; refusing to send truncated frame");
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
                reinterpret_cast<WPARAM>(HostWindow()),
                reinterpret_cast<LPARAM>(&data),
                SMTO_ABORTIFHUNG,
                150,
                &result) != FALSE && result != 0;
            if (delivered)
            {
                lastPublishedAudioMicLevel_ = snapshot.audioActiveMicLevelPermille;
                gpuiBridge_.ClearPendingAck();
                if (!firstSnapshotLogged_)
                {
                    firstSnapshotLogged_ = true;
                    Log::Line(L"GPUI snapshot delivered");
                }
            }
            return delivered;
        }

        bool StopUi(DWORD exitCode)
        {
            if (!TerminateProcess(child.get(), exitCode) && WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0)
                return false;
            retiring = true;
            endpoint = nullptr;
            if (HWND const wnd = HostWindow())
            {
                KillTimer(wnd, PublishRetryTimer);
                SetTimer(wnd, UiExitTimer, 50, nullptr);
            }
            return true;
        }

        void CollectUi()
        {
            if (!child || WaitForSingleObject(child.get(), 0) != WAIT_OBJECT_0) return;
            DWORD status{};
            if (GetExitCodeProcess(child.get(), &status))
            {
                Log::Line(L"GPUI UI exit pid=" + std::to_wstring(GetProcessId(child.get())) +
                    L" status=" + std::to_wstring(status) + L" ready=" + std::to_wstring(int(childReady)));
            }
            bool wasReady = childReady;
            bool livedLongEnough = GetTickCount64() - uiStartedAt >= UiResidentMinUptimeMs;
            child.close();
            childReady = false;
            endpoint = nullptr;
            if (HWND const wnd = HostWindow())
            {
                KillTimer(wnd, PublishRetryTimer);
                KillTimer(wnd, UiExitTimer);
            }
            SyncAudioMicLevelTimer();
            state->CancelDrags();
            if (!retiring) pendingViews.clear();
            retiring = false;
            if (!daemonMode_ && (!pendingViews.empty() || (wasReady && livedLongEnough)) && !StartUi()) pendingViews.clear();
        }

        bool Deliver(View view)
        {
            if (view != View::Hud && view != View::PreviewHud && view != View::Notice)
                AllowSetForegroundWindow(GetProcessId(child.get()));
            if (!PostMessageW(endpoint, Present, static_cast<WPARAM>(view), serial + 1)) return false;
            ++serial;
            return true;
        }

        bool StartUi()
        {
            if (daemonMode_) return false;
            wchar_t path[32768]{};
            auto length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
            if (!length || length >= std::size(path)) return false;
            std::wstring childPath(path, length);
            auto slash = childPath.find_last_of(L"\\/");
            if (slash == std::wstring::npos) return false;
            childPath.resize(slash + 1);
            childPath += L"MiDisplayUI.exe";
            if (wcscpy_s(path, std::size(path), childPath.c_str()) != 0) return false;

            std::wstring args = L"\"" + childPath + L"\" --gpui " + std::to_wstring(GetCurrentProcessId())
                + L" " + std::to_wstring(reinterpret_cast<uintptr_t>(HostWindow()));

            STARTUPINFOW startup{ sizeof(startup) };
            PROCESS_INFORMATION info{};
            if (!CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
            {
                Log::Line(L"Unable to start GPUI UI process: " + std::to_wstring(GetLastError()));
                return false;
            }
            CloseHandle(info.hThread);
            child.attach(info.hProcess);
            Log::Line(L"GPUI UI started pid=" + std::to_wstring(info.dwProcessId));
            uiStartedAt = GetTickCount64();
            childReady = false;
            firstSnapshotLogged_ = false;
            return true;
        }

        void Show(View view)
        {
            if (daemonMode_) return;
            CollectUi();
            if (!child && !StartUi()) return;
            if (view != View::Hud || pendingViews.empty() || pendingViews.back() != view)
                pendingViews.push_back(view);
            if (view == View::Panel || view == View::Settings || view == View::SettingsAudio)
            {
                audioMicUiShowGraceUntil_ = GetTickCount64() + 600u;
                SyncAudioMicLevelTimer();
            }
            else if (view == View::TogglePanel)
            {
                audioMicUiShowGraceUntil_ = IsAudioUiVisible() ? 0u : (GetTickCount64() + 600u);
                SyncAudioMicLevelTimer();
            }
            QueuePublish();
        }

        TrayIcon tray;
        std::shared_ptr<CallbackQueue> callbacks = std::make_shared<CallbackQueue>();
        std::shared_ptr<AppState> state;
        AudioAwareVolumeKeys keys;
        GlobalHotkeys hotkeys;

        // 5 modular GPUI IPC bridges/controllers
        DisplayBridge gpuiBridge_;
        ArrangementController arrangementCtrl_;
        CollaborationController collabCtrl_;
        AudioController audioCtrl_;
        PreferencesController prefsCtrl_;

        // Lazy native overlays (D2D/DWrite stay unloaded during idle!)
        std::unique_ptr<TransferHud::TransferCapsuleHud> transferCapsule_;
        std::unique_ptr<VolumeHud> nativeHud_;
        std::unique_ptr<VolumeHud> identifyHud_;

        struct TopoPortRef
        {
            std::string monitorKey;
            std::string portId;
            std::string label;
        };

        uint32_t InternTopoMonitorId(std::string const& stableKey)
        {
            if (auto it = topoMonitorHandles_.find(stableKey); it != topoMonitorHandles_.end())
            {
                return it->second;
            }
            if (nextTopoId_ == 0u) nextTopoId_ = 1u;
            uint32_t const allocated = nextTopoId_++;
            topoMonitorHandles_[stableKey] = allocated;
            return allocated;
        }

        uint32_t InternTopoPortId(std::string const& monitorKey, std::string const& portId)
        {
            std::string const composite = monitorKey + "#" + portId;
            if (auto it = topoPortHandles_.find(composite); it != topoPortHandles_.end())
            {
                return it->second;
            }
            if (nextTopoId_ == 0u) nextTopoId_ = 1u;
            uint32_t const allocated = nextTopoId_++;
            topoPortHandles_[composite] = allocated;
            return allocated;
        }

        TopologyStateDto BuildTopologyDto(AppState& app, TrayProtocol::Snapshot const& snapshot,
            PhysicalTopology::ResolvedPhysicalTopology const& resolved, DisplayNameOverrides& names)
        {
            auto const localHostId = app.LocalPeerHostId();
            app.PruneStaleUndoMergeGroupId(resolved);
            auto const lastMergedGroupId = app.LastMergedTopologyGroupId();
            TopologyStateDto out{};
            out.suspectCount = resolved.suspectCount;
            out.undoMergeId = 0u;

            auto asciiKeyMatches = [](std::string_view fullKey, std::string_view slotKey) -> bool {
                constexpr size_t kTruncatedSlotKeyLen = 95u;
                std::string_view lhs = fullKey;
                if (slotKey.size() == kTruncatedSlotKeyLen && fullKey.size() > kTruncatedSlotKeyLen)
                {
                    lhs = fullKey.substr(0, kTruncatedSlotKeyLen);
                }
                if (lhs.size() != slotKey.size()) return false;
                for (size_t idx = 0; idx < lhs.size(); ++idx)
                {
                    char ca = lhs[idx];
                    char cb = slotKey[idx];
                    if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
                    if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
                    if (ca != cb) return false;
                }
                return true;
            };
            auto const& boundDisplays = gpuiBridge_.Displays();
            auto resolveDisplayKey = [&](PhysicalTopology::ResolvedPhysicalMonitor const& mon) -> uint32_t {
                if (mon.localDisplayKey.empty())
                {
                    return 0u;
                }
                for (auto const& d : boundDisplays)
                {
                    if (d.key == 0u) continue;
                    if (mon.builtin)
                    {
                        if (d.dto.builtin)
                        {
                            return d.key;
                        }
                        continue;
                    }
                    if (d.dto.builtin) continue;
                    if (d.dto.detail.kind == "virtual" || d.dto.detail.kind == "offline") continue;

                    if (d.dto.slotIndex >= 0 && d.dto.slotIndex < snapshot.monitorCount)
                    {
                        std::string const slotKey = Util::WideToUtf8(snapshot.monitors[d.dto.slotIndex].stableKey);
                        if (!slotKey.empty() && asciiKeyMatches(mon.localDisplayKey, slotKey))
                        {
                            return d.key;
                        }
                    }
                    if (d.dto.stableId.rfind("phys:", 0) == 0)
                    {
                        std::string_view const physKey = std::string_view(d.dto.stableId).substr(5);
                        if (!physKey.empty() && asciiKeyMatches(mon.localDisplayKey, physKey))
                        {
                            return d.key;
                        }
                    }
                    else if (d.dto.stableId.rfind("slot:", 0) != 0)
                    {
                        size_t const colonPos = d.dto.stableId.find(':');
                        if (colonPos != std::string::npos && colonPos + 1 < d.dto.stableId.size())
                        {
                            std::string_view const afterColon = std::string_view(d.dto.stableId).substr(colonPos + 1);
                            if (!afterColon.empty() && asciiKeyMatches(mon.localDisplayKey, afterColon))
                            {
                                return d.key;
                            }
                        }
                    }
                }
                return 0u;
            };

            std::unordered_map<uint32_t, std::string> monKeyById;
            std::unordered_map<uint32_t, std::string> nameById;
            std::unordered_map<uint32_t, uint32_t> screenByMonitorId;
            std::unordered_map<uint32_t, TopoPortRef> portRefById;
            std::unordered_set<std::string> activeMonKeys;
            std::unordered_set<std::string> activePortKeys;

            size_t const monCount = (std::min)(resolved.monitors.size(), kMaxTopologyMonitors);
            out.monitors.reserve(monCount);
            for (size_t i = 0; i < monCount; ++i)
            {
                auto const& m = resolved.monitors[i];
                activeMonKeys.insert(m.stableKey);
                uint32_t const monId = InternTopoMonitorId(m.stableKey);
                monKeyById[monId] = m.stableKey;
                if (m.merged && lastMergedGroupId.has_value() && m.groupId.has_value()
                    && *m.groupId == *lastMergedGroupId)
                {
                    out.undoMergeId = monId;
                }

                TopoMonitorDto md{};
                md.id = monId;
                md.name = names.MonitorName(m.endpointKeys, m.builtin, m.name);
                nameById[monId] = md.name;
                md.pnp = m.pnp;
                md.week = m.week;
                md.year = m.year;
                md.mmW = m.mmW;
                md.mmH = m.mmH;
                md.pxW = m.pxW;
                md.pxH = m.pxH;
                md.portrait = m.portrait;
                md.builtin = m.builtin;
                md.merged = m.merged;
                md.needsActiveChoice = m.needsActiveChoice;
                md.suspectGroup = m.suspectGroup;
                md.suspectHint = m.suspectHint;
                md.hz = m.hz;
                md.displayKey = resolveDisplayKey(m);
                screenByMonitorId[monId] = md.displayKey;
                md.off = m.off;
                md.offline = m.offline;
                md.activeOnLocal = m.activeOnLocal;
                md.connectedLocally = DisplayIdentify::Participates(m, localHostId);
                md.hardwareSwitchKind = std::string(PhysicalTopology::HardwareSwitchKindToString(m.hardwareSwitchKind));
                md.needsSmartPairing = m.needsSmartPairing;
                md.remoteLight = m.remoteLight;
                md.desktopUm = ResolveDesktopFrame(m, layoutMetaByKey_);

                size_t const portCount = (std::min)(m.ports.size(), kMaxTopologyPortsPerMonitor);
                md.ports.reserve(portCount);
                for (size_t j = 0; j < portCount; ++j)
                {
                    auto const& p = m.ports[j];
                    std::string const composite = m.stableKey + "#" + p.portId;
                    activePortKeys.insert(composite);
                    uint32_t const pId = InternTopoPortId(m.stableKey, p.portId);
                    portRefById[pId] = TopoPortRef{ m.stableKey, p.portId, p.label };

                    TopoPortDto pd{};
                    pd.id = pId;
                    pd.label = p.label;
                    pd.kind = p.kind;
                    pd.host = p.host;
                    pd.confirmed = p.confirmed;
                    pd.active = p.active;
                    pd.detected = p.detected;
                    pd.canActivate = p.canActivate;
                    md.ports.push_back(std::move(pd));
                }
                out.monitors.push_back(std::move(md));
            }

            topoMonitorKeyById_ = std::move(monKeyById);
            topoNameById_ = std::move(nameById);
            topoScreenByMonitorId_ = std::move(screenByMonitorId);
            topoPortRefById_ = std::move(portRefById);
            if (topoMonitorHandles_.size() > activeMonKeys.size() + 64u)
            {
                for (auto it = topoMonitorHandles_.begin(); it != topoMonitorHandles_.end(); )
                {
                    if (!activeMonKeys.contains(it->first)) it = topoMonitorHandles_.erase(it);
                    else ++it;
                }
            }
            if (topoPortHandles_.size() > activePortKeys.size() + 128u)
            {
                for (auto it = topoPortHandles_.begin(); it != topoPortHandles_.end(); )
                {
                    if (!activePortKeys.contains(it->first)) it = topoPortHandles_.erase(it);
                    else ++it;
                }
            }

            size_t const hostCount = (std::min)(resolved.hosts.size(), kMaxTopologyHosts);
            out.hosts.reserve(hostCount);
            for (size_t i = 0; i < hostCount; ++i)
            {
                auto const& h = resolved.hosts[i];
                out.hosts.push_back(TopoHostDto{ h.id, h.name, h.local, h.online });
            }
            return out;
        }

        // Transient host state for tools, dialogs, banners, and updates
        uint32_t nextTopoId_{ 1u };
        std::unordered_map<std::string, uint32_t> topoMonitorHandles_;
        std::unordered_map<std::string, uint32_t> topoPortHandles_;
        std::unordered_map<uint32_t, std::string> topoMonitorKeyById_;
        std::unordered_map<uint32_t, std::string> topoNameById_;
        std::unordered_map<uint32_t, uint32_t> topoScreenByMonitorId_;
        std::unordered_map<uint32_t, TopoPortRef> topoPortRefById_;
        std::vector<SystemDisplay::DisplayInfo> cachedDisplays_;
        mutable std::unordered_map<std::wstring, std::vector<SystemDisplay::DisplayModeOption>> displayModeCacheByGdi_;
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayPlacement> layoutMetaByKey_;
        MiDisplay::EngineHistory::TransferAndClipboardHistoryStore engineHistory_;
        static constexpr size_t kMaxLayoutUndoDepth = 20u;
        std::vector<std::vector<PeerProtocol::UnifiedDisplayPlacement>> layoutUndoStack_;

        std::vector<std::string> unassignedDiscoveredIps_;
        std::unordered_set<std::string> explicitlyUnboundIps_;
        std::unordered_map<uint32_t, std::string> lanAddrByChoiceId_;
        bool lanScanning_{ false };

        std::unique_ptr<BleManager> bleDiscoveryManager_;
        std::vector<BleProtocol::DiscoveredBleDevice> discoveredBleDevices_;
        std::unordered_map<uint32_t, BleProtocol::DiscoveredBleDevice> bleDeviceByChoiceId_;
        bool bleDiscovering_{ false };
        bool bleProvisioningBusy_{ false };
        std::string toolFeedback_;

        std::string audioCalibrationStatus_{ "idle" };
        ULONGLONG audioCalibrationStartedAt_{ 0 };
        bool audioMicLevelTimerActive_{ false };
        uint16_t lastPublishedAudioMicLevel_{ 0u };
        ULONGLONG audioMicUiShowGraceUntil_{ 0u };

        bool brightnessKeysEnabled_{ false };
        bool hudEnabled_{ true };
        bool filesNoticeEnabled_{ true };
        bool devicesNoticeEnabled_{ true };
        bool sessionLocked_{ false };
        bool wtsRegistered_{ false };
        std::atomic<bool> btProbeInFlight_{ false };
        bool bluetoothRadioReady_{ false };
        std::string prefsFeedback_;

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
        bool childReady{};
        bool firstSnapshotLogged_{ false };
        bool snapshotDelayed{};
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
