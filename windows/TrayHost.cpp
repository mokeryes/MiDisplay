#include "pch.h"

#include "Adb.h"
#include "AppLogger.h"
#include "AppState.h"
#include "AudioOutputMonitor.h"
#include "BleClient.h"
#include "BleProtocol.h"
#include "ClipboardAndFileSync.h"
#include "Config.h"
#include "Crash.h"
#include "DdcProtocol.h"
#include "Device.h"
#include "GlobalHotkeys.h"
#include "LanScanner.h"
#include "Log.h"
#include "RustAudioSyncBridge.h"
#include "ScreenIpBinding.h"
#include "SoftKvmEngine.h"
#include "SoftKvmProtocol.h"
#include "Startup.h"
#include "SystemDisplay.h"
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
#include "ipc_protocol.hpp"

#include <commctrl.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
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
    constexpr ULONGLONG UiStartupTimeoutMs = 15000;
    constexpr ULONGLONG UiResidentMinUptimeMs = 5000;

    constexpr wchar_t kPrefsRegPath[] = L"Software\\Wuhan\\MiDisplay";
    constexpr wchar_t kPrefHudEnabledVal[] = L"GpuiHudEnabled";
    constexpr wchar_t kPrefFilesNoticeVal[] = L"GpuiFilesNoticeEnabled";
    constexpr wchar_t kPrefDevicesNoticeVal[] = L"GpuiDevicesNoticeEnabled";
    constexpr wchar_t kPrefBrightnessEnabledVal[] = L"GpuiBrightnessKeysEnabled";

    bool ReadRegBool(wchar_t const* valueName, bool defaultValue) noexcept
    {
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
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kPrefsRegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        {
            return;
        }
        DWORD dw = value ? 1u : 0u;
        RegSetValueExW(key, valueName, 0, REG_DWORD, reinterpret_cast<BYTE const*>(&dw), sizeof(dw));
        RegCloseKey(key);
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

    void CopyAsciiSafe(char* dst, size_t cap, std::string_view src) noexcept
    {
        if (!dst || cap == 0) return;
        size_t const n = (std::min)(cap - 1u, src.size());
        if (n > 0) std::memcpy(dst, src.data(), n);
        dst[n] = '\0';
    }

    bool WriteUtf8ToSystemClipboard(std::string_view utf8)
    {
        std::wstring wide = Util::Utf8ToWide(utf8);
        if (wide.empty()) return false;
        if (!OpenClipboard(nullptr)) return false;
        EmptyClipboard();
        size_t const bytes = (wide.size() + 1u) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!mem)
        {
            CloseClipboard();
            return false;
        }
        if (void* ptr = GlobalLock(mem))
        {
            std::memcpy(ptr, wide.c_str(), bytes);
            GlobalUnlock(mem);
        }
        if (!SetClipboardData(CF_UNICODETEXT, mem))
        {
            GlobalFree(mem);
            CloseClipboard();
            return false;
        }
        CloseClipboard();
        return true;
    }

    std::optional<std::string> ReadUtf8FromSystemClipboard()
    {
        if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return std::nullopt;
        if (!OpenClipboard(nullptr)) return std::nullopt;
        std::optional<std::string> out;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        {
            if (auto const* wide = static_cast<wchar_t const*>(GlobalLock(h)))
            {
                size_t len = wcsnlen(wide, 65536u);
                if (len > 0)
                {
                    out = Util::WideToUtf8(std::wstring_view(wide, len));
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        return out;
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
            hudEnabled_ = ReadRegBool(kPrefHudEnabledVal, true);
            filesNoticeEnabled_ = ReadRegBool(kPrefFilesNoticeVal, true);
            devicesNoticeEnabled_ = ReadRegBool(kPrefDevicesNoticeVal, true);

            // Native Win32 tray context menu (no WinUI context menu handler)
            if (!tray.Install([this] { Show(View::TogglePanel); }, [this](int command) {
                switch (command)
                {
                case 1: Show(View::Panel); break;
                case 2: state->Refresh(); break;
                case 3: Show(View::Settings); break;
                case 4: PostQuitMessage(0); break;
                case 5: state->ToggleKvmCrossing(); break;
                case 6: state->ToggleKvmCursorLock(); break;
                case 7: state->FinishScreenCalibration(); break;
                }
            })) return 1;

            if (!SetWindowSubclass(tray.Window(), WindowProc, 1, reinterpret_cast<DWORD_PTR>(this))) return 1;
            wtsRegistered_ = WTSRegisterSessionNotification(tray.Window(), NOTIFY_FOR_THIS_SESSION) != FALSE;

            callbacks->window = tray.Window();
            state = std::make_shared<AppState>([queue = callbacks](auto callback) { queue->Post(std::move(callback)); });
            state->AddChangeHandler([this] { Changed(); });
            state->OnHudFeedback = [this] { HandleHudFeedback(); };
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
            Config::DebugLoggingEnabled();

            if (!Config::HasCaptureVolumeKeysPreference()) Config::SetCaptureVolumeKeys(true);
            if (Config::EffectiveCaptureVolumeKeys() && !SetCapture(true))
                Log::Line(L"Volume key listener could not start");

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
            Changed();

            SetTimer(tray.Window(), PollTimer, 10000, nullptr);
            if (!state->Configured()) SetTimer(tray.Window(), FirstRunTimer, 800, nullptr);
            state->Refresh();
            Log::Line(L"tray installed");

            // Pre-start resident GPUI frontend (`MiDisplayUI.exe`) hidden for 0ms instant open.
            if (!StartUi()) Log::Line(L"Resident GPUI process could not be pre-started");

            if (PreviewEnabled(L"MIDISPLAY_NO_AUTO_HIDE") || PreviewEnabled(L"MONITORSWITCH_NO_AUTO_HIDE"))
                Show(View::Panel);
            if (PreviewEnabled(L"MIDISPLAY_PREVIEW_SETTINGS") || PreviewEnabled(L"MONITORSWITCH_PREVIEW_SETTINGS"))
                Show(View::Settings);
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

            updateCancelFlag_.store(true);
            StopBleDiscovery();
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

            callbacks->Close();
            if (tray.Window())
            {
                if (wtsRegistered_)
                {
                    WTSUnRegisterSessionNotification(tray.Window());
                    wtsRegistered_ = false;
                }
                RemoveWindowSubclass(tray.Window(), WindowProc, 1);
            }
            tray.Remove();
            if (child)
            {
                TerminateProcess(child.get(), 0);
                WaitForSingleObject(child.get(), 300);
                child.close();
            }

            std::thread([] {
                Sleep(1500);
                TerminateProcess(GetCurrentProcess(), 0);
            }).detach();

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

        static double UptimeSec() noexcept
        {
            return static_cast<double>(GetTickCount64()) / 1000.0;
        }

        void RefreshCachedPhysicalDisplays()
        {
            cachedDisplays_ = SystemDisplay::EnumerateActiveDisplays();
        }

        void RefreshBluetoothRadioAsync()
        {
            if (btProbeInFlight_.exchange(true)) return;
            std::thread([queue = callbacks, this]() {
                bool const ready = ProbeBluetoothRadioReady();
                queue->Post([this, ready]() {
                    btProbeInFlight_.store(false);
                    if (bluetoothRadioReady_ != ready)
                    {
                        bluetoothRadioReady_ = ready;
                        QueuePublish();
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
                bleDiscoveryManager_ = std::make_unique<BleManager>();
                bleDiscoveryManager_->OnDiscoveryUpdate =
                    [queue = callbacks, this](std::vector<BleProtocol::DiscoveredBleDevice> const& devices) {
                        queue->Post([this, devices]() {
                            discoveredBleDevices_ = devices;
                            QueuePublish();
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
                transferCapsule_ = std::make_unique<TransferHud::TransferCapsuleHud>();
                transferCapsule_->OnPause = [this](uint32_t slotId) {
                    if (state) state->PauseFileTransfer(slotId);
                };
                transferCapsule_->OnResume = [this](uint32_t slotId) {
                    if (state) state->ResumeFileTransfer(slotId);
                };
                transferCapsule_->OnCancel = [this](uint32_t slotId) {
                    if (state) state->CancelFileTransfer(slotId);
                };
                transferCapsule_->OnDismiss = [this](uint32_t slotId) {
                    if (state) state->DismissTransferCapsule(slotId);
                };
                transferCapsule_->OnOpenFolder = [](uint32_t, std::wstring const& firstPath, std::wstring const& destDir) {
                    ClipboardAndFileSync::OpenFolderAndSelectPath(firstPath, destDir);
                };
                transferCapsule_->OnOpenMainWindow = [this] {
                    Show(View::SettingsSynergy);
                };
            }

            transferCapsule_->UpdateStack(items);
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
                if (!nativeHud_) nativeHud_ = std::make_unique<VolumeHud>();
                nativeHud_->ShowDisplayIdentify(
                    snap.hudScreenIndex,
                    snap.hudHeadline,
                    snap.hudSubtitle,
                    snap.hudBadge,
                    snap.hudIsPortrait,
                    targetRect);
                break;

            case HudMode::DisplayIdentifyAll:
            {
                if (!nativeHud_) nativeHud_ = std::make_unique<VolumeHud>();
                int const count = (std::min)(snap.physicalDisplayCount, TrayProtocol::MaxMonitors);
                for (int i = 0; i < count; ++i)
                {
                    auto const& slot = snap.physicalDisplays[i];
                    wchar_t const* slotBadge = slot.isBuiltin
                        ? L"内置屏"
                        : (slot.boundMonitorName[0] != L'\0'
                            ? slot.boundMonitorName
                            : (slot.isPrimary ? L"主屏幕" : L"外接屏"));
                    nativeHud_->ShowDisplayIdentify(
                        i + 1,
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
                if (prefsCtrl_.PresentLevel(
                        label,
                        pct,
                        isVolume,
                        isVolume && snap.hudMuted,
                        snap.screenCalibrationActive,
                        sessionLocked_,
                        hudEnabled_))
                {
                    QueuePublish();
                    Show(View::Hud);
                }
                break;
            }

            case HudMode::InputSwitch:
            {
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
                    QueuePublish();
                    Show(View::Notice);
                }
                break;
            }
            }
        }

        void UpdateBannersFromSnapshot(TrayProtocol::Snapshot const& snap)
        {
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
                        Show(View::Notice);
                    }
                }
            }

            if (!snap.screenCalibrationActive && lastCalibrationActive_)
            {
                if (prefsCtrl_.FlushDeferredBanner(UptimeSec(), sessionLocked_))
                {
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
            if (msg == WM_CLIPBOARDUPDATE)
            {
                if (host.state)
                {
                    host.state->HandleClipboardUpdate();
                    auto snap = host.state->Snapshot();
                    if (snap.clipboardSyncEnabled)
                    {
                        std::string owner = BoundedAsciiString(snap.peerHostId);
                        std::string peerName = Util::WideToUtf8(snap.peerHostName);
                        if (auto text = ReadUtf8FromSystemClipboard(); text && !text->empty())
                        {
                            auto const nowSec = static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::system_clock::now().time_since_epoch()).count());
                            host.clipHistoryStore_.RecordText(*text, owner, peerName, nowSec);
                        }
                    }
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
                    if (cds->cbData == 0 || cds->cbData > MiDisplay::GpuiIpc::kMaxGpuiCommandJsonBytes)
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
            bool const canRebuild = state->CanRebuildDisplayTopology();
            bool const apkAvailable = BleProvisioner::BundledApkPath().has_value();

            std::unordered_map<std::string, Config::MonitorProfile const*> profileById;
            for (auto const& p : persistedMonitors)
            {
                if (!p.id.empty()) profileById.emplace(p.id, &p);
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

                // Enrich refresh rate (Hz) from cached SystemDisplay enumeration
                if (dto.slotIndex >= 0 && dto.slotIndex < snapshot.monitorCount)
                {
                    std::wstring stableKeyW(snapshot.monitors[dto.slotIndex].stableKey);
                    if (auto it = sysDispByKey.find(stableKeyW); it != sysDispByKey.end())
                    {
                        dto.hz = static_cast<uint32_t>((std::max)(0, it->second->refreshRateHz));
                    }
                }
                else if (dto.builtin)
                {
                    for (auto const& d : cachedDisplays_)
                    {
                        if (d.isBuiltin)
                        {
                            dto.hz = static_cast<uint32_t>((std::max)(0, d.refreshRateHz));
                            break;
                        }
                    }
                }

                if (dto.builtin) continue;

                if (dto.detail.smart)
                {
                    if (auto it = profileById.find(dto.monitorId); it != profileById.end())
                    {
                        auto const& prof = *it->second;
                        dto.detail.tools.address = Util::WideToUtf8(prof.adbAddress);
                        dto.detail.tools.adb = prof.adbEnabled;
                        dto.detail.tools.ble = prof.bleEnabled;
                        ScreenIpBinding::BindableProfile bp{};
                        bp.bleEnabled = prof.bleEnabled;
                        bp.bleDeviceId = prof.bleDeviceId;
                        bp.bleToken = prof.bleToken;
                        bp.bleAddress = prof.bleAddress;
                        dto.detail.tools.paired = bp.HasPairedBleCredentials();
                    }
                    dto.detail.tools.available = apkAvailable;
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
                        std::wstring stableKeyW(tab.stableKey);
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

                        std::vector<std::string> caps;
                        if (tab.controlTier == DisplayControlTier::Tier2Ddc) caps.push_back("硬件亮度");
                        else caps.push_back("软件亮度");
                        if (tab.supportsDdcContrast) caps.push_back("对比度");
                        if (tab.supportsDdcVolume) caps.push_back("扬声器音量");
                        if (tab.supportsDdcInput) caps.push_back("切源");
                        if (dto.slotIndex == snapshot.selectedMonitor && snapshot.selectedDdcBlindWrite)
                            caps.push_back("仅写入模式");
                        std::string capsJoined;
                        for (size_t k = 0; k < caps.size(); ++k)
                        {
                            if (k > 0) capsJoined += " · ";
                            capsJoined += caps[k];
                        }
                        dto.detail.tools.capabilities = std::move(capsJoined);

                        // Candidate input codes for learning (exclude local anchored port)
                        uint16_t const anchored = (dto.slotIndex == snapshot.selectedMonitor)
                            ? snapshot.selectedAnchoredInputCode
                            : 0u;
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
                    if (!toolFeedback_.empty() && dto.detail.tools.feedback.empty())
                    {
                        dto.detail.tools.feedback = toolFeedback_;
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
                off.detail.tools.available = apkAvailable;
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
            std::string const localHostId = state->LocalPeerHostId();
            if (unifiedOpt && !unifiedOpt->displays.empty())
            {
                placements.reserve(unifiedOpt->displays.size());
                for (auto const& d : unifiedOpt->displays)
                {
                    LayoutPlacementMm p{};
                    p.id = d.hostId + "|" + d.displayKey;
                    p.hostId = d.hostId;
                    p.name = d.name.empty() ? d.displayKey : d.name;
                    p.host = (PeerProtocol::NormalizeOsTag(d.hostOs) == "mac") ? 1u : 0u;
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
                    p.host = (meta.hostOs == "mac") ? 1u : 0u;
                    p.xMm = meta.xMm;
                    p.yMm = meta.yMm;
                    p.widthMm = (std::max)(1.0, meta.widthMm);
                    p.heightMm = (std::max)(1.0, meta.heightMm);
                    layoutMetaByKey_[p.id] = std::move(meta);
                    placements.push_back(std::move(p));
                }
            }
            outArrangement = arrangementCtrl_.SyncFromHost(
                placements,
                state->IsLocalSeamWarpEnabled(),
                state->IsLocalSeamWarpRecommended(),
                state->IsScreenCalibrationActive(),
                state->IsScreenCalibrationInitiator(),
                state->CanStartScreenCalibration());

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
                rd.canPushToPeer = false;
                collabIn.relay.push_back(std::move(rd));
            }

            auto const kvmCfg = Config::LoadSoftKvmConfig();
            collabIn.kvm.crossingActive = snapshot.kvmCrossingActive;
            collabIn.kvm.cursorLockedOnPeer = snapshot.kvmCursorLockedOnPeer;
            collabIn.kvm.isPooled = (snapshot.kvmState == 2 || snapshot.kvmState == 3);
            collabIn.kvm.pollingHz = static_cast<uint32_t>((std::max)(0, snapshot.kvmPollingRateHz));
            collabIn.kvm.hotkeyDisplay = SoftKvm::FormatToggleHotkeyUtf8(snapshot.kvmToggleModMask, snapshot.kvmToggleVk);
            collabIn.kvm.autoFollowDisplaySwitch = kvmCfg.followFocusOnInputSwitch;
            collabIn.kvm.peerIsMac = (PeerProtocol::NormalizeOsTag(BoundedAsciiString(snapshot.peerOs)) == "mac");
            collabIn.kvm.serviceInstalled = snapshot.kvmInputServiceInstalled;
            collabIn.kvm.serviceRunning = snapshot.kvmInputServiceRunning;
            collabIn.kvm.serviceConnected = snapshot.kvmInputServiceConnected;
            collabIn.kvm.serviceUpdateState = static_cast<int32_t>(snapshot.kvmInputServiceUpdateState);
            collabIn.kvm.serviceUipiBlockedHint = snapshot.kvmUipiBlockedHint;
            collabIn.kvm.serviceBusy = snapshot.kvmInputServiceBusy;

            collabIn.firewall.allowed = snapshot.kvmFirewallAllowed;
            collabIn.firewall.busy = snapshot.kvmFirewallBusy;

            collabIn.clipboardAndSharing.syncEnabled = snapshot.clipboardSyncEnabled;
            collabIn.clipboardAndSharing.hasArmedRemoteFiles = snapshot.remoteFileArmed;
            collabIn.clipboardAndSharing.armedToken = "armed";
            collabIn.clipboardAndSharing.armedFirstName = Util::WideToUtf8(snapshot.remoteFileName);
            collabIn.clipboardAndSharing.armedItemCount = static_cast<uint32_t>((std::max)(0, snapshot.remoteFileItemCount));
            collabIn.clipboardAndSharing.defaultDirectoryDisplay = Util::WideToUtf8(Config::DefaultPasteDirectory());

            clipHistoryStore_.SyncOwner(collabIn.peerOwnerId, snapshot.clipboardSyncEnabled);
            for (auto const& h : clipHistoryStore_.Summaries())
            {
                ClipboardHistorySummaryInput ci{};
                ci.historyId = h.id;
                ci.isImage = h.isImage;
                ci.textPreview = h.textPreview;
                ci.peerName = h.peerName;
                collabIn.clipboardAndSharing.clipboardHistory.push_back(std::move(ci));
            }

            transferPathsById_.clear();
            int const trCount = (std::min)(snapshot.transferCount, MaxTransferSlots);
            for (int i = 0; i < trCount; ++i)
            {
                auto const& s = snapshot.transfers[i];
                FileTransferInput ft{};
                ft.transferId = std::to_string(s.slotId != 0u ? s.slotId : static_cast<uint32_t>(i + 1));
                ft.titleWithCount = Util::WideToUtf8(s.headline);
                if (ft.titleWithCount.empty()) ft.titleWithCount = "文件传输";
                ft.isSending = (s.direction == 1);
                ft.sizeSummary = FormatTransferSizeUtf8(s.bytesDone, s.totalBytes);
                switch (s.phase)
                {
                case 1: ft.phase = "active"; break;
                case 2: ft.phase = "completed"; break;
                case 3: ft.phase = "failed"; break;
                case 4: ft.phase = "cancelled"; break;
                case 5: ft.phase = "paused"; break;
                default: ft.phase = "preparing"; break;
                }
                ft.percent = std::clamp(s.percent, 0, 100);
                if (s.bytesPerSec > 1.0) ft.speedText = Util::WideToUtf8(TransferHud::FormatSpeedW(s.bytesPerSec));
                if (s.etaSeconds >= 0) ft.etaText = Util::WideToUtf8(TransferHud::FormatEtaW(s.etaSeconds));
                ft.failureReason = Util::WideToUtf8(s.error);
                ft.fallbackToDefault = s.isDropFallback;
                if (s.isDropFallback)
                {
                    ft.fallbackPathSummary = Util::WideToUtf8(TransferHud::FormatFallbackPathSummaryW(s.destDir));
                }
                ft.canReveal = (s.firstPath[0] != L'\0' || s.destDir[0] != L'\0');
                transferPathsById_[ft.transferId] = { std::wstring(s.firstPath), std::wstring(s.destDir) };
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

            int const hCount = (std::min)(snapshot.audioHostCount, MaxAudioHosts);
            std::vector<std::string> slotHostIds(static_cast<size_t>(hCount));
            for (int i = 0; i < hCount; ++i)
            {
                auto const& hs = snapshot.audioHosts[i];
                AudioHostInput hi{};
                hi.hostId = BoundedAsciiString(hs.hostId);
                slotHostIds[static_cast<size_t>(i)] = hi.hostId;
                hi.name = BoundedAsciiString(hs.name);
                hi.osLabel = BoundedAsciiString(hs.osLabel);
                hi.isLocal = hs.isLocal;
                hi.isWindows = (hi.osLabel != "macOS");
                hi.volume = static_cast<uint32_t>(std::clamp(hs.volume, 0, 100));
                hi.muted = hs.muted;
                hi.receivesActiveMic = hs.receivesActiveMic;
                audioIn.hosts.push_back(std::move(hi));
            }

            std::string const focusedOutId = BoundedAsciiString(snapshot.audioFocusedOutputId);
            int const oCount = (std::min)(snapshot.audioOutputCount, MaxAudioOutputs);
            int routedOutputCount = 0;
            bool masterSet = false;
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
                oi.suspendedByDisconnect = os.suspendedByDisconnect;
                oi.hostShortName = BoundedAsciiString(os.hostShortName);

                for (int h = 0; h < hCount; ++h)
                {
                    if ((os.routedHostsMask & (1u << h)) != 0u && !slotHostIds[static_cast<size_t>(h)].empty())
                    {
                        oi.routedHostIds.push_back(slotHostIds[static_cast<size_t>(h)]);
                        auto const& hs = snapshot.audioHosts[h];
                        uint32_t eff = (hs.muted || os.muted)
                            ? 0u
                            : static_cast<uint32_t>((std::clamp(hs.volume, 0, 100) * std::clamp(os.volume, 0, 100) + 50) / 100);
                        oi.effectiveVolumeByHostId.emplace_back(slotHostIds[static_cast<size_t>(h)], eff);
                    }
                }
                if (!oi.routedHostIds.empty()) ++routedOutputCount;

                if (os.online && (!masterSet || oi.focused || os.isDefaultSystemOutput))
                {
                    audioIn.masterTitle = oi.displayName;
                    audioIn.masterVolume = oi.volume;
                    audioIn.masterMuted = oi.muted;
                    masterSet = true;
                }
                audioIn.outputs.push_back(std::move(oi));
            }

            int const mCount = (std::min)(snapshot.audioMicCount, MaxAudioMics);
            for (int i = 0; i < mCount; ++i)
            {
                auto const& ms = snapshot.audioMics[i];
                AudioMicInput mi{};
                mi.globalId = BoundedAsciiString(ms.globalId);
                mi.displayName = BoundedAsciiString(ms.name);
                mi.online = ms.online;
                mi.hostShortName = BoundedAsciiString(ms.hostShortName);
                if (ms.isActive)
                {
                    audioIn.activeMicGlobalId = mi.globalId;
                    audioIn.micVolume = static_cast<uint32_t>(std::clamp(ms.volume, 0, 100));
                    audioIn.micMuted = ms.muted;
                }
                audioIn.inputs.push_back(std::move(mi));
            }

            AudioSyncInput syncIn{};
            bool const audioRustV3 =
                (AudioMixer::ResolveAudioEngineBackendFromEnv() == AudioMixer::AudioEngineBackend::RustSyncV3);
            syncIn.backend = audioRustV3 ? "rustSyncV3" : "legacy";
            syncIn.mode = (routedOutputCount >= 2 || (snapshot.peerControlConnected && routedOutputCount >= 1))
                ? "sync"
                : (routedOutputCount == 1 ? "solo" : "bypass");
            syncIn.codec = (snapshot.peerControlConnected && routedOutputCount >= 1) ? "pcm16" : "idle";
            syncIn.secure = snapshot.peerControlConnected;
            syncIn.clockSynced = snapshot.peerControlConnected && snapshot.peerRttMs >= 0;
            syncIn.clockOffsetUs = 0;
            syncIn.syncErrorUs = 0;
            syncIn.calibration = audioCalibrationStatus_;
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
            prefsIn.brightnessEnabled = brightnessKeysEnabled_;
            prefsIn.brightnessHookActive = brightnessKeysEnabled_ && hotkeys.IsRunning()
                && (!upBinding.has_value() || regStatus[Hotkeys::HotkeyActionIndex(Hotkeys::HotkeyAction::BrightnessUp)])
                && (!downBinding.has_value() || regStatus[Hotkeys::HotkeyActionIndex(Hotkeys::HotkeyAction::BrightnessDown)]);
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
            prefsIn.inputServiceAccess = snapshot.kvmInputServiceConnected || snapshot.kvmInputServiceRunning;
            prefsIn.bluetoothRadioReady = bluetoothRadioReady_;
            prefsIn.firewallAllowed = snapshot.kvmFirewallAllowed;
            prefsIn.firewallChecking = snapshot.kvmFirewallBusy;
            prefsIn.debugLogging = MiDisplay::AppLogger::Shared().IsDebugEnabled();
            prefsIn.version = MIDISPLAY_VERSION_STR;
            prefsIn.logSizeText = MiDisplay::AppLogger::FormatByteSize(MiDisplay::AppLogger::Shared().TotalLogSizeBytes());
            prefsIn.feedback = prefsFeedback_;
            prefsIn.update = updateState_;

            EngineDiagnosticsInput eng{};
            eng.coreAbiVersion = md_core_abi_version();
            eng.audioRustV3 = audioRustV3;
            eng.kvmRustV3 = state->KvmEngineV3Enabled();
            eng.transferRustV3 = true;
            eng.transferProtocolV3 = snapshot.peerControlConnected;
            eng.kvmPollingHz = static_cast<uint32_t>((std::max)(0, snapshot.kvmPollingRateHz));
            eng.peerConnected = snapshot.peerControlConnected;
            eng.peerRttUs = (snapshot.peerControlConnected && snapshot.peerRttMs >= 0)
                ? (snapshot.peerRttMs * 1000)
                : -1;
            prefsIn.engine = eng;

            (void)prefsCtrl_.BuildState(prefsIn, gpuiBridge_.IdTable());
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

            // Host-synthesized online screen rename (from GPUI event code 109) carries request == 0
            // so it never desynchronizes GPUI's monotonic request sequence counter.
            if (auto parsed = ParseCommandJson(rawJson);
                parsed && parsed->op == "profileName" && parsed->request == 0u &&
                parsed->version == kProtocolVersion &&
                parsed->session == static_cast<uint64_t>(GetCurrentProcessId()) &&
                parsed->generation == gpuiBridge_.Generation())
            {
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
                    (void)HandleDisplayManagementOp(&ref, *parsed);
                    QueuePublish();
                    return true;
                }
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
                    app.SelectMonitor(monitorSlot);
                    app.SetBacklight(value);
                    return true;
                }

                bool SetBuiltinBrightness(int value) override
                {
                    if (value < 0 || value > 100) return false;
                    app.SetBuiltinBrightness(value);
                    return true;
                }

                bool SwitchInput(int monitorSlot, bool isSmart, uint32_t portCode) override
                {
                    if (monitorSlot < 0 || monitorSlot >= MaxMonitors) return false;
                    app.SelectMonitor(monitorSlot);
                    host.CommandFromUi(
                        isSmart ? Command::SwitchSource : Command::SwitchDdcInput,
                        static_cast<LPARAM>(portCode));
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
                    for (int j = snap.monitorCount - 1; j >= 0; --j)
                    {
                        auto current = app.Snapshot();
                        if (j < current.monitorCount &&
                            (current.monitors[j].isManualSoftDisconnected || current.monitors[j].isAutoSoftDisconnected) &&
                            std::memcmp(snap.monitors[j].id, current.monitors[j].id, sizeof(snap.monitors[j].id)) == 0)
                        {
                            app.ToggleDisplaySoftDisconnect(j);
                        }
                    }
                    return true;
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
                        bool IdentifyAllScreens() override
                        {
                            auto snap = app.Snapshot();
                            if (!host.nativeHud_) host.nativeHud_ = std::make_unique<VolumeHud>();
                            int const count = (std::min)(snap.physicalDisplayCount, MaxMonitors);
                            for (int i = 0; i < count; ++i)
                            {
                                auto const& slot = snap.physicalDisplays[i];
                                wchar_t const* badge = slot.isBuiltin
                                    ? L"内置屏"
                                    : (slot.boundMonitorName[0] != L'\0'
                                        ? slot.boundMonitorName
                                        : (slot.isPrimary ? L"主屏幕" : L"外接屏"));
                                host.nativeHud_->ShowDisplayIdentify(
                                    i + 1,
                                    slot.title[0] != L'\0' ? slot.title : L"显示器",
                                    slot.subtitle,
                                    badge,
                                    slot.isPortrait,
                                    &slot.bounds);
                            }
                            return count > 0;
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
                    };
                    HostAdapter adapter{ host, app };
                    return host.arrangementCtrl_.HandleCommand(cmd, adapter);
                }

                std::string DispatchCollaborationCommandResult(const CommandJson& cmd) override
                {
                    struct CollabAdapter final : ICollaborationBackend
                    {
                        TrayHost& host;
                        AppState& app;
                        TrayProtocol::Snapshot snap;
                        CollabAdapter(TrayHost& h, AppState& a, TrayProtocol::Snapshot s)
                            : host(h), app(a), snap(std::move(s)) {}

                        bool ScanPeers() override { app.ScanPeersNow(); return true; }
                        bool ConnectManualIp(std::string_view ip) override
                        {
                            std::string trimmed = TrimUtf8(ip);
                            if (trimmed.empty()) return false;
                            app.ConnectPeerByIp(trimmed);
                            return true;
                        }
                        bool AllowFirewallRules() override { app.AllowFirewallRules(); return true; }
                        bool ClearClipboardHistory() override { host.clipHistoryStore_.Clear(); return true; }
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
                        bool PushRelayDisplay(std::string_view) override { return false; }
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
                        bool RefreshInputService() override { app.Refresh(); return true; }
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
                            auto payload = host.clipHistoryStore_.FindPayload(historyId);
                            if (!payload || payload->isImage || payload->utf8Text.empty()) return false;
                            return WriteUtf8ToSystemClipboard(payload->utf8Text);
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
                            app.DismissTransferCapsule(ParseSlotId(transferId));
                            return true;
                        }
                        bool RevealTransfer(std::string_view transferId) override
                        {
                            auto it = host.transferPathsById_.find(std::string(transferId));
                            if (it == host.transferPathsById_.end()) return false;
                            ClipboardAndFileSync::OpenFolderAndSelectPath(it->second.first, it->second.second);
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
                        bool StartAcousticChirpCalibration(std::optional<std::string>) override
                        {
                            host.audioCalibrationStatus_ = "running";
                            host.QueuePublish();
                            std::thread([queue = host.callbacks, &host = this->host]() {
                                Sleep(600);
                                queue->Post([&host]() {
                                    host.audioCalibrationStatus_ = "ok:+0.0ms";
                                    host.QueuePublish();
                                });
                            }).detach();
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
                                app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleHostMute, 0, hostId));
                            }
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetOutputHostRoute, 1, outputGlobalId, hostId));
                            return true;
                        }
                        bool ToggleMicReceiver(std::string const&, std::string const& hostId) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::ToggleMicReceiver, 0, hostId));
                            return true;
                        }
                        bool SetHostVolume(std::string const& hostId, uint32_t volume) override
                        {
                            app.HandleAudioMixerCommand(MakePayload(AudioUiOp::SetHostVolume, static_cast<int>(volume), hostId));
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
                            if (!ParseHotkeySpec(capturedSpec, win32Mods, vk)) return false;
                            auto binding = Hotkeys::HotkeyBinding::MakeValid(vk, win32Mods);
                            if (!binding) return false;
                            auto cfg = app.HotkeyConfig();
                            auto const action = isUp
                                ? Hotkeys::HotkeyAction::BrightnessUp
                                : Hotkeys::HotkeyAction::BrightnessDown;
                            if (!cfg.SetBinding(action, binding)) return false;
                            if (!Config::SaveHotkeys(cfg)) return false;
                            host.brightnessKeysEnabled_ = true;
                            WriteRegBool(kPrefBrightnessEnabledVal, true);
                            app.ReloadHotkeyConfig();
                            host.ApplyActiveHotkeys();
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
                            app.SetInputServiceEnabled(true);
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
                            host.updateCancelFlag_.store(true);
                            return true;
                        }
                        bool PreviewHud() override
                        {
                            host.Show(View::PreviewHud);
                            return true;
                        }
                        bool PreviewNotice() override
                        {
                            if (host.prefsCtrl_.NotifyBanner(
                                    0u,
                                    "文件传输完成",
                                    "这是 MiDisplay 通知横幅预览",
                                    6u,
                                    0u,
                                    UptimeSec(),
                                    false,
                                    false,
                                    true,
                                    true))
                            {
                                host.QueuePublish();
                                host.Show(View::Notice);
                            }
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
                std::thread([queue = callbacks, this]() {
                    Adb::RestartServer();
                    queue->Post([this]() {
                        toolFeedback_ = "ADB 服务已重启";
                        if (state) state->Refresh();
                        QueuePublish();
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
                std::thread([queue = callbacks, this]() {
                    auto foundW = LanScanner::ScanAdbMonitors();
                    std::vector<std::string> foundUtf8;
                    foundUtf8.reserve(foundW.size());
                    for (auto const& w : foundW) foundUtf8.push_back(Util::WideToUtf8(w));
                    queue->Post([this, found = std::move(foundUtf8)]() {
                        lanScanning_ = false;
                        RefreshCachedPhysicalDisplays();
                        auto prev = Config::LoadMonitors();
                        auto rec = ScreenIpBinding::ReconcileDiscoveredIps(
                            found,
                            cachedDisplays_,
                            ToBindableProfiles(prev),
                            unassignedDiscoveredIps_,
                            explicitlyUnboundIps_,
                            &Config::GenerateId);
                        unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                        if (rec.changed)
                        {
                            Config::SaveMonitors(FromBindableProfiles(rec.profiles, prev));
                            if (state) state->DeviceChanged();
                        }
                        toolFeedback_ = found.empty()
                            ? "未发现局域网 ADB 显示器"
                            : ("发现 " + std::to_string(found.size()) + " 台设备");
                        QueuePublish();
                    });
                }).detach();
                return "ok";
            }

            if (!target) return "denied";

            if (cmd.op == "picture")
            {
                state->SelectMonitor(target->slotIndex);
                state->SetPictureMode(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "dimming")
            {
                state->SelectMonitor(target->slotIndex);
                state->SetLocalDimming(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "contrast")
            {
                state->SelectMonitor(target->slotIndex);
                state->SetContrast(static_cast<int>(cmd.value));
                return "ok";
            }
            if (cmd.op == "probe")
            {
                state->ReprobeDdc(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "identify")
            {
                if (target->builtin)
                {
                    auto snap = state->Snapshot();
                    for (int i = 0; i < snap.physicalDisplayCount && i < MaxMonitors; ++i)
                    {
                        if (snap.physicalDisplays[i].isBuiltin)
                        {
                            state->IdentifyMonitor(100 + i);
                            return "ok";
                        }
                    }
                    return "denied";
                }
                state->IdentifyMonitor(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "pull")
            {
                state->RelayDdcBackToLocal(target->slotIndex);
                return "ok";
            }
            if (cmd.op == "repair")
            {
                state->SelectMonitor(target->slotIndex);
                state->RepairBleAuthViaAdb();
                return "ok";
            }

            // Resolve physical stableKey for target slot if available
            std::wstring stableKeyW;
            if (target->slotIndex >= 0 && target->slotIndex < MaxMonitors)
            {
                auto snap = state->Snapshot();
                if (target->slotIndex < snap.monitorCount)
                {
                    stableKeyW = snap.monitors[target->slotIndex].stableKey;
                }
            }

            if (cmd.op == "mac" || cmd.op == "win" || cmd.op == "auto")
            {
                if (!target->smart && !stableKeyW.empty())
                {
                    auto pref = Config::LoadExternalDisplayPref(stableKeyW);
                    pref.displayKey = Util::WideToUtf8(stableKeyW);
                    if (cmd.op == "win") pref.anchoredLocalInputCode = static_cast<uint16_t>(cmd.value & 0xFFFFu);
                    else if (cmd.op == "auto") pref.anchoredLocalInputCode.reset();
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
                            if (cmd.op == "win") m.lastKnownLocalPort = static_cast<int>(cmd.value);
                            else if (cmd.op == "auto") m.lastKnownLocalPort.reset();
                            break;
                        }
                    }
                    Config::SaveMonitors(monitors);
                    state->Refresh();
                    return "ok";
                }
                return "denied";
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
                return nullptr;
            };

            if (cmd.op == "profileName")
            {
                std::string nextName = TrimUtf8(cmd.text);
                if (nextName.empty()) return "denied";
                if (auto* prof = findProfile())
                {
                    prof->name = Util::Utf8ToWide(nextName);
                    Config::SaveMonitors(monitors);
                    state->DeviceChanged();
                    return "ok";
                }
                return "denied";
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
                    prof->adbAddress = *normalized;
                    prof->adbEnabled = true;
                    Config::SaveMonitors(monitors);
                    state->DeviceChanged();
                    return "ok";
                }
                if (!stableKeyW.empty())
                {
                    RefreshCachedPhysicalDisplays();
                    auto rec = ScreenIpBinding::BindIpToScreen(
                        stableKeyW,
                        Util::WideToUtf8(*normalized),
                        cachedDisplays_,
                        ToBindableProfiles(monitors),
                        unassignedDiscoveredIps_,
                        &Config::GenerateId);
                    unassignedDiscoveredIps_ = std::move(rec.unassignedIps);
                    if (rec.changed)
                    {
                        Config::SaveMonitors(FromBindableProfiles(rec.profiles, monitors));
                        state->DeviceChanged();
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
                std::thread([queue = callbacks, this, a = *addr]() {
                    auto res = Adb::Probe(a);
                    queue->Post([this, res]() {
                        if (res.online)
                        {
                            toolFeedback_ = "ADB 连接正常"
                                + (res.latencyMs ? (" · " + std::to_string(*res.latencyMs) + " ms") : std::string{});
                        }
                        else
                        {
                            std::string err = Util::WideToUtf8(res.errorDetail);
                            toolFeedback_ = err.empty() ? "ADB 连接失败" : ("ADB 连接失败：" + err);
                        }
                        QueuePublish();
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
                if (!prof) return "denied";
                if (cmd.value != 0u)
                {
                    auto it = bleDeviceByChoiceId_.find(cmd.value);
                    if (it == bleDeviceByChoiceId_.end()) return "denied";
                    if (it->second.deviceId) prof->bleDeviceId = *it->second.deviceId;
                    prof->bleAddress = it->second.AddressString();
                    if (!cmd.text2.empty() && BleProtocol::IsValidToken(cmd.text2))
                    {
                        prof->bleToken = cmd.text2;
                    }
                    prof->bleEnabled = true;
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
                    return "denied";
                }
                if (auto normId = BleProtocol::NormalizeDeviceId(devId)) prof->bleDeviceId = *normId;
                else if (!devId.empty()) prof->bleDeviceId = devId;
                prof->bleToken = token;
                prof->bleEnabled = true;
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
                std::thread([queue = callbacks, this, a = *addr, monId, existingToken]() {
                    auto outcome = BleProvisioner::ProvisionViaAdb(a, existingToken,
                        [queue, this](std::wstring const& msg) {
                            queue->Post([this, m = Util::WideToUtf8(msg)]() {
                                toolFeedback_ = m;
                                QueuePublish();
                            });
                        });
                    queue->Post([this, monId, outcome = std::move(outcome)]() {
                        bleProvisioningBusy_ = false;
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
                            toolFeedback_ = "蓝牙服务部署完成";
                            if (state) state->DeviceChanged();
                        }
                        else
                        {
                            toolFeedback_ = Util::WideToUtf8(outcome.errorMessage);
                            if (toolFeedback_.empty()) toolFeedback_ = "蓝牙服务部署失败";
                        }
                        QueuePublish();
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
            std::thread([queue = callbacks, this]() {
                auto outcome = MiDisplay::Updater::CheckForUpdates(MIDISPLAY_VERSION_STR);
                queue->Post([this, outcome = std::move(outcome)]() {
                    if (!outcome.error.ok())
                    {
                        updateState_.phase = UpdatePhase::Failed;
                        updateState_.errorMessage = outcome.error.message.empty()
                            ? "检查更新失败"
                            : outcome.error.message;
                    }
                    else if (outcome.result.status == MiDisplay::Updater::UpdateStatus::Available)
                    {
                        latestRelease_ = outcome.result.release;
                        updateState_.phase = UpdatePhase::Available;
                        updateState_.version = outcome.result.release.version.ToString();
                        updateState_.progress = 0.0;
                        updateState_.errorMessage.clear();
                    }
                    else
                    {
                        latestRelease_.reset();
                        updateState_.phase = UpdatePhase::UpToDate;
                        updateState_.version = MIDISPLAY_VERSION_STR;
                        updateState_.errorMessage.clear();
                    }
                    QueuePublish();
                });
            }).detach();
        }

        void StartUpdateDownloadAndInstall()
        {
            if (!latestRelease_ || PreferencesController::IsUpdateBusy(updateState_.phase)) return;
            updateCancelFlag_.store(false);
            auto release = *latestRelease_;
            updateState_.phase = UpdatePhase::Downloading;
            updateState_.version = release.version.ToString();
            updateState_.progress = 0.0;
            updateState_.errorMessage.clear();
            QueuePublish();

            std::thread([queue = callbacks, this, release]() {
                auto dl = MiDisplay::Updater::DownloadAndVerifyUpdate(
                    release,
                    updateCancelFlag_,
                    [queue, this](std::uint64_t done, std::uint64_t total, int pct) {
                        double frac = (pct >= 0)
                            ? (static_cast<double>(pct) / 100.0)
                            : (total > 0 ? static_cast<double>(done) / static_cast<double>(total) : 0.0);
                        queue->Post([this, frac]() {
                            if (updateState_.phase == UpdatePhase::Downloading)
                            {
                                updateState_.progress = std::clamp(frac, 0.0, 1.0);
                                QueuePublish();
                            }
                        });
                    });
                queue->Post([this, dl = std::move(dl)]() {
                    if (!dl.ok())
                    {
                        if (dl.error.code == MiDisplay::Updater::UpdateErrorCode::Cancelled)
                        {
                            updateState_.phase = UpdatePhase::Available;
                            updateState_.progress = 0.0;
                        }
                        else
                        {
                            updateState_.phase = UpdatePhase::Failed;
                            updateState_.errorMessage = dl.error.message.empty()
                                ? "下载或校验失败"
                                : dl.error.message;
                        }
                        QueuePublish();
                        return;
                    }
                    updateState_.phase = UpdatePhase::Installing;
                    QueuePublish();
                    auto err = MiDisplay::Updater::LaunchSilentUpgradeAndExit(
                        dl.installerPath,
                        [this]() {
                            if (state) state->PrepareForShutdown();
                        });
                    if (!err.ok())
                    {
                        updateState_.phase = UpdatePhase::Failed;
                        updateState_.errorMessage = err.message.empty() ? "启动安装程序失败" : err.message;
                        QueuePublish();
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
                if (value != 0) hotkeys.Suspend();
                else LogHotkeyStatus(hotkeys.Resume());
                break;
            case Command::ReloadHotkeys:
                state->ReloadHotkeyConfig();
                ApplyActiveHotkeys();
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

        void ApplyActiveHotkeys()
        {
            auto cfg = StripInputSwitchHotkeys(state->HotkeyConfig());
            if (!brightnessKeysEnabled_)
            {
                cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessUp);
                cfg.ClearBinding(Hotkeys::HotkeyAction::BrightnessDown);
            }
            LogHotkeyStatus(hotkeys.ApplyConfig(cfg));
        }

        void StartHotkeys()
        {
            GlobalHotkeyCallbacks callbacksTable;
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

            auto snap = state->Snapshot();
            UpdateTransferCapsule(snap);
            UpdateBannersFromSnapshot(snap);
            if (snap.hasPendingTrust && !lastSnapshotPendingTrust)
            {
                Show(View::SettingsSynergy);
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
                reinterpret_cast<WPARAM>(tray.Window()),
                reinterpret_cast<LPARAM>(&data),
                SMTO_ABORTIFHUNG,
                150,
                &result) != FALSE && result != 0;
            if (delivered)
            {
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
            KillTimer(tray.Window(), PublishRetryTimer);
            SetTimer(tray.Window(), UiExitTimer, 50, nullptr);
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
            KillTimer(tray.Window(), PublishRetryTimer);
            KillTimer(tray.Window(), UiExitTimer);
            state->CancelDrags();
            if (!retiring) pendingViews.clear();
            retiring = false;
            if ((!pendingViews.empty() || (wasReady && livedLongEnough)) && !StartUi()) pendingViews.clear();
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
                + L" " + std::to_wstring(reinterpret_cast<uintptr_t>(tray.Window()));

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
            CollectUi();
            if (!child && !StartUi()) return;
            if (view != View::Hud || pendingViews.empty() || pendingViews.back() != view)
                pendingViews.push_back(view);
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

        // Transient host state for tools, dialogs, banners, and updates
        std::vector<SystemDisplay::DisplayInfo> cachedDisplays_;
        std::unordered_map<std::string, PeerProtocol::UnifiedDisplayPlacement> layoutMetaByKey_;
        std::unordered_map<std::string, std::pair<std::wstring, std::wstring>> transferPathsById_;
        ClipboardAndFileSync::ClipboardHistoryStore clipHistoryStore_;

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
        std::atomic<bool> updateCancelFlag_{ false };

        bool lastPeerControlConnected_{ false };
        bool lastCalibrationActive_{ false };
        std::unordered_set<uint32_t> notifiedCompletedTransfers_;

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
