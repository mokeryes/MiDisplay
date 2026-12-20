#include "pch.h"
#include "UIP4SystemSettingsPages.h"

#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <winrt/Microsoft.UI.Dispatching.h>

#include "AppLogger.h"
#include "Config.h"
#include "HotkeyConfig.h"
#include "Log.h"
#include "Startup.h"
#include "UIBaseComponents.h"
#include "UIThemeWinAdapter.h"
#include "Updater.h"
#include "Util.h"
#include "Version.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Dispatching;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace
{
    namespace P4A = UIP4AudioSettings;
    namespace TP = TrayProtocol;

    double EffectiveFontScale(UITheme::ThemeSnapshot const& snap) noexcept
    {
        return (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
            ? snap.environment.fontScale
            : 1.0;
    }

    std::string BrightnessTargetModeToId(Hotkeys::ControlTargetMode mode)
    {
        switch (mode)
        {
        case Hotkeys::ControlTargetMode::CursorScreen:    return "cursor";
        case Hotkeys::ControlTargetMode::SelectedMonitor: return "selected";
        case Hotkeys::ControlTargetMode::AllOnline:       return "all";
        case Hotkeys::ControlTargetMode::FixedMonitor:    return "fixed";
        }
        return "cursor";
    }

    Hotkeys::ControlTargetMode ParseBrightnessTargetModeId(std::string const& id) noexcept
    {
        if (id == "selected") return Hotkeys::ControlTargetMode::SelectedMonitor;
        if (id == "all")      return Hotkeys::ControlTargetMode::AllOnline;
        return Hotkeys::ControlTargetMode::CursorScreen;
    }

    std::wstring TruncateReleaseNotesText(std::string const& notesUtf8)
    {
        std::wstring wide = Util::Utf8ToWide(notesUtf8);
        std::wstring clean;
        clean.reserve(wide.size());
        bool lastSpace = false;
        for (wchar_t ch : wide)
        {
            if (ch == L'\r' || ch == L'\n' || ch == L'\t')
            {
                if (!lastSpace && !clean.empty())
                {
                    clean.push_back(L' ');
                    lastSpace = true;
                }
            }
            else
            {
                clean.push_back(ch);
                lastSpace = (ch == L' ');
            }
            if (clean.size() >= 220u)
            {
                clean += L"\u2026";
                break;
            }
        }
        return clean;
    }

    void OpenExternalUrl(std::wstring const& url)
    {
        if (url.empty()) return;
        ::ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    struct SaveDialogResult
    {
        enum class Kind : uint8_t { Saved = 0, Cancelled, Error };
        Kind kind{ Kind::Cancelled };
        std::wstring path{};
        std::wstring error{};
    };

    SaveDialogResult ShowNativeLogSaveDialog(HWND ownerHwnd)
    {
        SaveDialogResult res{};
        HRESULT const hrInit = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        bool const needUninit = SUCCEEDED(hrInit);

        auto cleanup = [needUninit]() {
            if (needUninit) ::CoUninitialize();
        };

        Microsoft::WRL::ComPtr<IFileSaveDialog> dialog;
        HRESULT hr = ::CoCreateInstance(
            CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
        if (FAILED(hr) || !dialog)
        {
            res.kind = SaveDialogResult::Kind::Error;
            res.error = L"\u65E0\u6CD5\u521D\u59CB\u5316\u7CFB\u7EDF\u4FDD\u5B58\u5BF9\u8BDD\u6846";
            cleanup();
            return res;
        }

        static constexpr COMDLG_FILTERSPEC kFilters[] = {
            { L"\u8BCA\u65AD\u65E5\u5FD7\u6587\u4EF6 (*.log)", L"*.log" },
            { L"\u6587\u672C\u6587\u4EF6 (*.txt)", L"*.txt" },
            { L"\u6240\u6709\u6587\u4EF6 (*.*)", L"*.*" }
        };
        dialog->SetFileTypes(static_cast<UINT>(std::size(kFilters)), kFilters);
        dialog->SetFileTypeIndex(1);
        dialog->SetDefaultExtension(L"log");
        dialog->SetFileName(L"MiDisplay-Diagnostics.log");
        dialog->SetTitle(L"\u5BFC\u51FA MiDisplay \u8BCA\u65AD\u65E5\u5FD7");

        DWORD options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options)))
        {
            dialog->SetOptions(options | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
        }

        hr = dialog->Show(ownerHwnd);
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        {
            res.kind = SaveDialogResult::Kind::Cancelled;
            cleanup();
            return res;
        }
        if (FAILED(hr))
        {
            res.kind = SaveDialogResult::Kind::Error;
            res.error = L"\u6253\u5F00\u4FDD\u5B58\u5BF9\u8BDD\u6846\u5931\u8D25";
            cleanup();
            return res;
        }

        Microsoft::WRL::ComPtr<IShellItem> item;
        hr = dialog->GetResult(&item);
        if (FAILED(hr) || !item)
        {
            res.kind = SaveDialogResult::Kind::Error;
            res.error = L"\u672A\u80FD\u83B7\u53D6\u6240\u9009\u4FDD\u5B58\u8DEF\u5F84";
            cleanup();
            return res;
        }

        PWSTR rawPath = nullptr;
        hr = item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath);
        if (FAILED(hr) || !rawPath)
        {
            res.kind = SaveDialogResult::Kind::Error;
            res.error = L"\u6240\u9009\u4F4D\u7F6E\u4E0D\u662F\u6709\u6548\u7684\u672C\u5730\u6587\u4EF6\u8DEF\u5F84";
            cleanup();
            return res;
        }

        res.kind = SaveDialogResult::Kind::Saved;
        res.path = rawPath;
        ::CoTaskMemFree(rawPath);
        cleanup();
        return res;
    }

    UITheme::SemanticTone FirewallTone(P4A::FirewallPermissionStatus st) noexcept
    {
        switch (st)
        {
        case P4A::FirewallPermissionStatus::Allowed:        return UITheme::SemanticTone::Positive;
        case P4A::FirewallPermissionStatus::Busy:           return UITheme::SemanticTone::Warning;
        case P4A::FirewallPermissionStatus::DeniedOrFailed: return UITheme::SemanticTone::Error;
        case P4A::FirewallPermissionStatus::NotAllowed:
        default:                                            return UITheme::SemanticTone::Neutral;
        }
    }

    std::wstring FirewallStatusLabel(P4A::FirewallPermissionStatus st)
    {
        switch (st)
        {
        case P4A::FirewallPermissionStatus::Allowed:        return L"\u5DF2\u653E\u884C";
        case P4A::FirewallPermissionStatus::Busy:           return L"\u914D\u7F6E\u4E2D\u2026";
        case P4A::FirewallPermissionStatus::DeniedOrFailed: return L"\u672A\u6388\u6743\u6216\u5931\u8D25";
        case P4A::FirewallPermissionStatus::NotAllowed:
        default:                                            return L"\u672A\u653E\u884C";
        }
    }

    UITheme::SemanticTone InputSvcTone(P4A::InputServicePermissionStatus st) noexcept
    {
        switch (st)
        {
        case P4A::InputServicePermissionStatus::Ready:               return UITheme::SemanticTone::Positive;
        case P4A::InputServicePermissionStatus::Busy:
        case P4A::InputServicePermissionStatus::UpdateAvailable:
        case P4A::InputServicePermissionStatus::InstalledStopped:
        case P4A::InputServicePermissionStatus::RunningDisconnected: return UITheme::SemanticTone::Warning;
        case P4A::InputServicePermissionStatus::UpdateRequired:
        case P4A::InputServicePermissionStatus::UipiBlocked:
        case P4A::InputServicePermissionStatus::DeniedOrFailed:      return UITheme::SemanticTone::Error;
        case P4A::InputServicePermissionStatus::NotInstalled:
        default:                                                     return UITheme::SemanticTone::Neutral;
        }
    }

    std::wstring InputSvcStatusLabel(P4A::InputServicePermissionStatus st)
    {
        switch (st)
        {
        case P4A::InputServicePermissionStatus::Ready:               return L"\u5DF2\u5C31\u7EEA";
        case P4A::InputServicePermissionStatus::Busy:                return L"\u5904\u7406\u4E2D\u2026";
        case P4A::InputServicePermissionStatus::UpdateAvailable:     return L"\u53EF\u66F4\u65B0";
        case P4A::InputServicePermissionStatus::UpdateRequired:      return L"\u9700\u5F3A\u5236\u66F4\u65B0";
        case P4A::InputServicePermissionStatus::InstalledStopped:    return L"\u5DF2\u5B89\u88C5\u672A\u8FD0\u884C";
        case P4A::InputServicePermissionStatus::RunningDisconnected: return L"\u8FD0\u884C\u4E2D\u672A\u8FDE\u63A5";
        case P4A::InputServicePermissionStatus::UipiBlocked:         return L"UIPI \u6743\u9650\u53D7\u9650";
        case P4A::InputServicePermissionStatus::DeniedOrFailed:      return L"\u672A\u6388\u6743\u6216\u5931\u8D25";
        case P4A::InputServicePermissionStatus::NotInstalled:
        default:                                                     return L"\u672A\u5B89\u88C5";
        }
    }
} // namespace

// =============================================================================
// 1. UIP4StartupPage (Page::Startup, System-02, S02; NO macOS S03 Dock toggle)
// =============================================================================

struct UIP4StartupPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    P4A::WindowsStartupPrefsModel model{};
    bool startupReadFailed{ false };

    Border cardHost{ nullptr };
    Border errorNoticeHost{ nullptr };

    std::unique_ptr<UIBase::Base01Group> group;
    std::unique_ptr<UIBase::Base04ToggleControl> loginToggle;
    std::unique_ptr<UIBase::Base04ToggleControl> elevatedToggle;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::optional<UIBase::Base10InlineNotice> errorNotice;
    std::wstring lastErrorSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    void RequeryOsStartupState()
    {
        auto const readback = Startup::IsEnabled();
        if (!readback.has_value())
        {
            startupReadFailed = true;
            model.ApplyLaunchAtLoginResult(
                false,
                model.launchAtLoginConfirmed,
                L"\u65E0\u6CD5\u8BFB\u53D6 Windows \u5F00\u673A\u81EA\u542F\u6CE8\u518C\u8868\u72B6\u6001\uFF0C\u8BF7\u68C0\u67E5\u6743\u9650\u540E\u91CD\u65B0\u68C0\u67E5\u3002");
        }
        else
        {
            startupReadFailed = false;
            model.SyncFromSystem(*readback, state);
            if (!model.lastWriteFailed) model.errorMessage.clear();
        }
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();
        RequeryOsStartupState();

        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(8.0);

        // S02: Launch at login (authoritative OS readback after write)
        loginToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, model.launchAtLoginConfirmed, false);
        loginToggle->SetAccessibleName(L"\u767B\u5F55\u65F6\u81EA\u52A8\u542F\u52A8 MiDisplay");
        loginToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            model.RequestLaunchAtLogin(desired);
            bool const writeOk = Startup::SetEnabled(desired);
            auto const readback = Startup::IsEnabled();
            bool const confirmed = readback.value_or(model.launchAtLoginConfirmed);
            bool const effectiveOk = writeOk && readback.has_value() && (*readback == desired);
            model.ApplyLaunchAtLoginResult(
                effectiveOk,
                confirmed,
                effectiveOk
                    ? std::wstring{}
                    : L"\u65E0\u6CD5\u66F4\u6539\u5F00\u673A\u81EA\u542F\u8BBE\u7F6E\uFF08\u53EF\u80FD\u88AB\u7CFB\u7EDF\u7B56\u7565\u6216\u5B89\u5168\u8F6F\u4EF6\u62E6\u622A\uFF09\uFF0C\u5DF2\u56DE\u8BFB\u7CFB\u7EDF\u771F\u5B9E\u72B6\u6001\u3002");
            startupReadFailed = !readback.has_value();
            if (loginToggle)
            {
                loginToggle->SetConfirmedValue(model.launchAtLoginConfirmed, true, false, model.lastWriteFailed);
            }
            RefreshErrorNotice();
        });

        UIBase::Base03RowOptions loginRow{};
        loginRow.title = L"\u767B\u5F55\u65F6\u81EA\u52A8\u542F\u52A8";
        loginRow.summary = L"\u5199\u5165\u540E\u5B9E\u65F6\u56DE\u8BFB Windows \u542F\u52A8\u9879\u4F5C\u4E3A\u6743\u5A01\u72B6\u6001";
        loginRow.iconGlyph = L"\uE7E8";
        loginRow.mode = UIBase::Base03Mode::ReadOnly;
        loginRow.showSeparator = true;
        loginRow.trailingControl = loginToggle->Root();
        rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(loginRow)));
        body.Children().Append(rows.back().Root());

        // Windows-specific: Elevated HighestAvailable startup task
        elevatedToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, state.kvmElevatedTaskInstalled, false);
        elevatedToggle->SetAccessibleName(L"\u514D UAC \u63D0\u5347\u6743\u9650\u542F\u52A8\u4EFB\u52A1");
        elevatedToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            model.RequestElevatedTask(desired);
            if (elevatedToggle) elevatedToggle->SetConfirmedValue(model.elevatedTaskInstalled, true, true, false);
            if (callbacks.postCommand)
            {
                callbacks.postCommand(TP::Command::SetElevatedStartupTask, desired ? 1 : 0);
            }
        });

        UIBase::Base03RowOptions elevRow{};
        elevRow.title = L"\u63D0\u5347\u6743\u9650\u542F\u52A8\u4EFB\u52A1 (Windows)";
        elevRow.summary = L"\u901A\u8FC7\u8BA1\u5212\u4EFB\u52A1\u4EE5\u6700\u9AD8\u6743\u9650\u9759\u9ED8\u542F\u52A8\uFF0C\u907F\u514D\u6BCF\u6B21\u5F39\u51FA UAC\uFF08\u9700\u7BA1\u7406\u5458\u6388\u6743\uFF09";
        elevRow.iconGlyph = L"\uE72E";
        elevRow.mode = UIBase::Base03Mode::ReadOnly;
        elevRow.trailingControl = elevatedToggle->Root();
        rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(elevRow)));
        body.Children().Append(rows.back().Root());

        errorNoticeHost = Border();
        errorNoticeHost.Visibility(Visibility::Collapsed);
        body.Children().Append(errorNoticeHost);

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u542F\u52A8\u4E0E\u884C\u4E3A";
        grpOpts.subtitle = L"Windows \u542F\u52A8\u9879\u4E0E\u63D0\u5347\u6743\u9650\u8BA1\u5212\u4EFB\u52A1";
        group = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

        cardHost = Border();
        cardHost.Child(group->Root());
        root.Children().Append(cardHost);
    }

    void RefreshErrorNotice()
    {
        auto const& snap = themeRuntime.Snapshot();
        bool const show = model.lastWriteFailed || startupReadFailed;
        std::wstring const sig = (show ? L"1|" : L"0|") + model.errorMessage + L"|" + std::to_wstring(snap.sequence);
        if (sig == lastErrorSig) return;
        lastErrorSig = sig;
        errorNoticeHost.Child(nullptr);
        errorNotice.reset();
        if (!show)
        {
            errorNoticeHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions opts{};
        opts.kind = UIBase::Base10NoticeKind::Recoverable;
        opts.title = L"\u542F\u52A8\u9879\u72B6\u6001\u5F02\u5E38";
        opts.reason = model.errorMessage;
        opts.actionLabel = L"\u91CD\u65B0\u68C0\u67E5";
        opts.onAction = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            model.lastWriteFailed = false;
            model.errorMessage.clear();
            RequeryOsStartupState();
            Sync(true);
        };
        errorNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
        errorNoticeHost.Child(errorNotice->Root());
        errorNoticeHost.Visibility(Visibility::Visible);
    }

    void Sync(bool force)
    {
        if (force) RequeryOsStartupState();
        model.elevatedTaskInstalled = state.kvmElevatedTaskInstalled;
        model.elevatedTaskPending = false;
        if (loginToggle)
        {
            loginToggle->SetConfirmedValue(model.launchAtLoginConfirmed, true, false, model.lastWriteFailed);
        }
        if (elevatedToggle)
        {
            elevatedToggle->SetConfirmedValue(model.elevatedTaskInstalled, true, false, false);
        }
        RefreshErrorNotice();
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (group) group->ApplySnapshot(snap);
        if (loginToggle) loginToggle->ApplySnapshot(snap);
        if (elevatedToggle) elevatedToggle->ApplySnapshot(snap);
        for (auto& r : rows) r.ApplySnapshot(snap);
        lastErrorSig.clear();
        RefreshErrorNotice();
    }
};

UIP4StartupPage::UIP4StartupPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4StartupPage::~UIP4StartupPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4StartupPage::Present(bool force)
{
    if (m_impl) m_impl->Sync(force);
}

void UIP4StartupPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

// =============================================================================
// 2. UIP4KeysPage (Page::Keys, System-03, S04 / S05 / S06)
// =============================================================================

struct UIP4KeysPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    P4A::BrightnessHotkeyRecorderGuard guard{};
    bool hotkeysSuspended{ false };

    Border targetHost{ nullptr };
    Border recorderHost{ nullptr };
    Border screenOffHost{ nullptr };
    Border linksHost{ nullptr };

    std::unique_ptr<UIBase::Base01Group> targetGroup;
    std::unique_ptr<UIBase::Base05OptionGroup> targetModeGroup;
    Border fixedTargetNoticeHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> fixedTargetNotice;

    std::unique_ptr<UIBase::Base01Group> recorderGroup;
    std::unique_ptr<UIBase::Base08ShortcutRecorder> upRecorder;
    std::unique_ptr<UIBase::Base08ShortcutRecorder> downRecorder;

    std::unique_ptr<UIBase::Base01Group> screenOffGroup;
    std::vector<UIBase::Base03SettingsRow> screenOffRows;

    std::unique_ptr<UIBase::Base01Group> linksGroup;
    std::vector<UIBase::Base03SettingsRow> linkRows;

    std::wstring lastFixedNoticeSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
        , guard(Config::LoadHotkeys())
    {}

    void SetHotkeysSuspended(bool suspend)
    {
        if (hotkeysSuspended == suspend) return;
        hotkeysSuspended = suspend;
        if (suspend)
        {
            themeRuntime.BeginInteraction("keys.hotkey.recording");
        }
        else
        {
            themeRuntime.EndInteraction("keys.hotkey.recording");
        }
        if (callbacks.syncCommand)
        {
            callbacks.syncCommand(TP::Command::SetHotkeysSuspended, suspend ? 1 : 0);
        }
        else if (callbacks.postCommand)
        {
            callbacks.postCommand(TP::Command::SetHotkeysSuspended, suspend ? 1 : 0);
        }
    }

    UIBase::Base08ShortcutRecorder* RecorderForAction(Hotkeys::HotkeyAction action) noexcept
    {
        if (action == Hotkeys::HotkeyAction::BrightnessUp) return upRecorder.get();
        if (action == Hotkeys::HotkeyAction::BrightnessDown) return downRecorder.get();
        return nullptr;
    }

    std::wstring BindingText(Hotkeys::HotkeyAction action) const
    {
        auto b = guard.Config().Binding(action);
        return (b.has_value() && b->IsValid()) ? b->DisplayStringW() : std::wstring{};
    }

    bool ProbeSystemRegisterHotKey(Hotkeys::HotkeyAction action, Hotkeys::HotkeyBinding const& binding, std::wstring& errOut)
    {
        HWND const hwnd = callbacks.ownerHwndProvider ? callbacks.ownerHwndProvider() : nullptr;
        if (!hwnd) return true;
        constexpr int kProbeId = 0x7FFD;
        UINT probeMods = static_cast<UINT>(binding.modifiers & Hotkeys::kAllowedModifiersMask);
        if (Hotkeys::ShouldUseNoRepeat(action)) probeMods |= MOD_NOREPEAT;
        ::SetLastError(0);
        if (::RegisterHotKey(hwnd, kProbeId, probeMods, static_cast<UINT>(binding.vk)) == FALSE)
        {
            DWORD const err = ::GetLastError();
            if (binding.vk == (Hotkeys::kVkF1 + 11u) && binding.modifiers == 0u)
            {
                errOut = L"\u5355\u952E F12 \u88AB Windows \u7CFB\u7EDF\u8C03\u8BD5\u5668\u4FDD\u7559\uFF0C\u8BF7\u6539\u7528\u5176\u4ED6\u529F\u80FD\u952E\u6216\u642D\u914D\u4FEE\u9970\u952E\u3002";
            }
            else if (err == ERROR_HOTKEY_ALREADY_REGISTERED)
            {
                errOut = L"\u5FEB\u6377\u952E " + binding.DisplayStringW() + L" \u5DF2\u88AB\u7CFB\u7EDF\u6216\u5176\u4ED6\u8F6F\u4EF6\u5360\u7528\u3002";
            }
            else
            {
                errOut = L"\u7CFB\u7EDF\u6CE8\u518C\u5FEB\u6377\u952E\u5931\u8D25\uFF08\u9519\u8BEF\u7801 " + std::to_wstring(err) + L"\uFF09\u3002";
            }
            return false;
        }
        ::UnregisterHotKey(hwnd, kProbeId);
        return true;
    }

    void HandleCapturedBrightnessHotkey(Hotkeys::HotkeyAction action, uint32_t vk, uint32_t softKvmMods)
    {
        uint32_t const win32Mods = P4A::ConvertSoftKvmModToHotkeyMod(softKvmMods);
        if (!guard.IsRecording() || guard.ActiveAction() != action)
        {
            guard.BeginRecording(action);
        }

        Hotkeys::HotkeyBinding const candidate(vk, win32Mods);
        auto const prevConfig = guard.Config();
        auto const prevBinding = prevConfig.Binding(action);
        bool const isSameBinding = prevBinding.has_value() && (*prevBinding == candidate);

        auto const err = guard.CommitCandidate(candidate, state.kvmToggleModMask, state.kvmToggleVk);
        if (err != P4A::BrightnessHotkeyError::None)
        {
            std::wstring const errMsg = guard.ErrorMessage();
            (void)guard.HandleEscape(false);
            SetHotkeysSuspended(false);
            if (auto* rec = RecorderForAction(action))
            {
                rec->SetShortcut(BindingText(action));
                rec->SetConflict(errMsg);
            }
            return;
        }

        // Re-binding the exact same key skips RegisterHotKey probe to avoid false self-conflict.
        if (!isSameBinding)
        {
            std::wstring regErr;
            if (!ProbeSystemRegisterHotKey(action, candidate, regErr))
            {
                guard = P4A::BrightnessHotkeyRecorderGuard(prevConfig);
                guard.RecordRegistrationFailure(action, regErr);
                SetHotkeysSuspended(false);
                if (auto* rec = RecorderForAction(action))
                {
                    rec->SetShortcut(BindingText(action));
                    rec->SetConflict(guard.ErrorMessage());
                }
                return;
            }
        }

        Config::SaveHotkeys(guard.Config());
        SetHotkeysSuspended(false);
        if (callbacks.postCommand)
        {
            callbacks.postCommand(TP::Command::ReloadHotkeys, 0);
        }
        if (auto* rec = RecorderForAction(action))
        {
            rec->SetConflict(L"");
            rec->SetShortcut(BindingText(action));
        }
    }

    void ClearBrightnessHotkey(Hotkeys::HotkeyAction action)
    {
        CancelRecording();
        if (guard.BeginRecording(action))
        {
            (void)guard.CommitCandidate(std::nullopt, state.kvmToggleModMask, state.kvmToggleVk);
        }
        Config::SaveHotkeys(guard.Config());
        SetHotkeysSuspended(false);
        if (callbacks.postCommand)
        {
            callbacks.postCommand(TP::Command::ReloadHotkeys, 0);
        }
        if (auto* rec = RecorderForAction(action))
        {
            rec->SetConflict(L"");
            rec->SetShortcut(L"");
        }
    }

    void CancelRecording()
    {
        if (!guard.IsRecording())
        {
            SetHotkeysSuspended(false);
            return;
        }
        auto const active = guard.ActiveAction();
        (void)guard.HandleEscape(false);
        if (upRecorder) upRecorder->CancelRecording();
        if (downRecorder) downRecorder->CancelRecording();
        if (active.has_value())
        {
            if (auto* rec = RecorderForAction(*active))
            {
                rec->SetShortcut(BindingText(*active));
            }
        }
        SetHotkeysSuspended(false);
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();

        // 1. S04: Brightness target mode
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(8.0);

            UIBase::Base05OptionGroupOptions opts{};
            opts.selectionMode = UIBase::Base05SelectionMode::Single;
            opts.accessibleName = L"\u4EAE\u5EA6\u5FEB\u6377\u952E\u63A7\u5236\u76EE\u6807";
            opts.items = {
                { "cursor",   std::wstring(P4A::BrightnessTargetModeLabel(Hotkeys::ControlTargetMode::CursorScreen)),    true, L"\u8DDF\u968F\u9F20\u6807\u6240\u5728\u5C4F\u5E55" },
                { "selected", std::wstring(P4A::BrightnessTargetModeLabel(Hotkeys::ControlTargetMode::SelectedMonitor)), true, L"\u8DDF\u968F\u9762\u677F\u5F53\u524D\u9009\u4E2D" },
                { "all",      std::wstring(P4A::BrightnessTargetModeLabel(Hotkeys::ControlTargetMode::AllOnline)),       true, L"\u5168\u90E8\u5728\u7EBF\u5C4F\u5E55\u540C\u6B65" }
            };
            auto const curMode = guard.Config().brightnessTarget.mode;
            if (curMode != Hotkeys::ControlTargetMode::FixedMonitor)
            {
                opts.selectedIds = { BrightnessTargetModeToId(curMode) };
            }
            opts.onSelectionRequested = [this, alive = aliveFlag](std::string const& id, bool desired) {
                if (!alive || !*alive || !desired) return;
                CancelRecording();
                auto cfg = Config::LoadHotkeys();
                auto const nextMode = ParseBrightnessTargetModeId(id);
                cfg.brightnessTarget.mode = nextMode;
                cfg.volumeTarget.mode = nextMode;
                Config::SaveHotkeys(cfg);
                guard = P4A::BrightnessHotkeyRecorderGuard(cfg);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ReloadHotkeys, 0);
                }
                RefreshFixedTargetNotice();
            };
            targetModeGroup = std::make_unique<UIBase::Base05OptionGroup>(
                UIBase::CreateBase05OptionGroup(snap, std::move(opts)));
            body.Children().Append(targetModeGroup->Root());

            fixedTargetNoticeHost = Border();
            fixedTargetNoticeHost.Visibility(Visibility::Collapsed);
            body.Children().Append(fixedTargetNoticeHost);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u4EAE\u5EA6\u952E\u63A7\u5236\u76EE\u6807";
            grpOpts.subtitle = L"\u9009\u62E9\u5168\u5C40\u4EAE\u5EA6\u5FEB\u6377\u952E\u4F5C\u7528\u7684\u76EE\u6807\u663E\u793A\u5668\u7B56\u7565";
            targetGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            targetHost = Border();
            targetHost.Child(targetGroup->Root());
            root.Children().Append(targetHost);
        }

        // 2. S05: Brightness Up / Down Hotkey Recorders (Windows-only, isolated from K02)
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            auto makeRecorder = [&](Hotkeys::HotkeyAction action, std::wstring const& label) {
                UIBase::Base08ShortcutOptions rOpts{};
                rOpts.label = label;
                rOpts.currentShortcut = BindingText(action);
                rOpts.clearable = true;
                rOpts.accessibleName = label + L"\u5FEB\u6377\u952E\u5F55\u5236";
                rOpts.onRecordingChanged = [this, alive = aliveFlag, action](bool recording) {
                    if (!alive || !*alive) return;
                    if (recording)
                    {
                        // Cancel the other brightness recorder if active
                        auto const other = (action == Hotkeys::HotkeyAction::BrightnessUp)
                            ? Hotkeys::HotkeyAction::BrightnessDown
                            : Hotkeys::HotkeyAction::BrightnessUp;
                        if (auto* otherRec = RecorderForAction(other)) otherRec->CancelRecording();
                        guard.BeginRecording(action);
                        if (auto* selfRec = RecorderForAction(action)) selfRec->SetConflict(L"");
                        SetHotkeysSuspended(true);
                    }
                    else
                    {
                        if (guard.IsRecording() && guard.ActiveAction() == action)
                        {
                            (void)guard.HandleEscape(false);
                            SetHotkeysSuspended(false);
                        }
                    }
                };
                rOpts.onShortcutCaptured = [this, alive = aliveFlag, action](uint32_t vk, uint32_t mods) {
                    if (!alive || !*alive) return;
                    HandleCapturedBrightnessHotkey(action, vk, mods);
                };
                rOpts.onCleared = [this, alive = aliveFlag, action] {
                    if (!alive || !*alive) return;
                    ClearBrightnessHotkey(action);
                };
                return std::make_unique<UIBase::Base08ShortcutRecorder>(
                    UIBase::CreateBase08ShortcutRecorder(snap, std::move(rOpts)));
            };

            upRecorder = makeRecorder(Hotkeys::HotkeyAction::BrightnessUp, L"\u4EAE\u5EA6\u589E\u52A0");
            downRecorder = makeRecorder(Hotkeys::HotkeyAction::BrightnessDown, L"\u4EAE\u5EA6\u51CF\u5C11");
            body.Children().Append(upRecorder->Root());
            body.Children().Append(downRecorder->Root());

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u4EAE\u5EA6\u5FEB\u6377\u952E\u5F55\u5236 (Windows)";
            grpOpts.subtitle = L"\u4E0E\u8DE8\u5C4F\u952E\u9F20\u70ED\u952E (K02) \u5B8C\u5168\u9694\u79BB\uFF1B\u5355\u6B21 Esc \u53D6\u6D88\u5F55\u5236\u4FDD\u7559\u65E7\u503C\uFF0C\u4E0D\u622A\u65AD\u4E09\u8FDE Esc \u7D27\u6025\u6536\u56DE";
            recorderGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            recorderHost = Border();
            recorderHost.Child(recorderGroup->Root());
            root.Children().Append(recorderHost);
        }

        // 3. S06: Hold-to-Screen-Off Rule Reference Card
        {
            P4A::ScreenOffConstraintSpec const spec{};
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(4.0);

            UIBase::Base03RowOptions ruleRow{};
            ruleRow.title = L"\u957F\u6309\u8F6F\u7184\u5C4F\u89C4\u5219";
            ruleRow.summary = std::wstring(spec.summary);
            ruleRow.iconGlyph = L"\uE706";
            ruleRow.mode = UIBase::Base03Mode::ReadOnly;
            screenOffRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(ruleRow)));
            body.Children().Append(screenOffRows.back().Root());

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u4EAE\u5EA6\u952E\u957F\u6309\u8F6F\u7184\u5C4F\uFF08S06\uFF09";
            screenOffGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            screenOffHost = Border();
            screenOffHost.Child(screenOffGroup->Root());
            root.Children().Append(screenOffHost);
        }

        // 4. Direct links to Page::Kvm (K02) and Page::IO (A14)
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(4.0);

            UIBase::Base03RowOptions kvmLink{};
            kvmLink.title = L"\u8DE8\u5C4F\u952E\u9F20\u5207\u6362\u5FEB\u6377\u952E (K02)";
            kvmLink.summary = L"\u524D\u5F80\u300C\u952E\u9F20\u5171\u4EAB\u300D\u9875\u914D\u7F6E\u8DE8\u5C4F\u5F00\u5173\u70ED\u952E\u4E0E\u6309\u952E\u6620\u5C04";
            kvmLink.iconGlyph = L"\uE8AB";
            kvmLink.mode = UIBase::Base03Mode::Navigable;
            kvmLink.showChevron = true;
            kvmLink.showSeparator = true;
            kvmLink.onActivate = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                CancelRecording();
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Kvm);
            };
            linkRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(kvmLink)));
            body.Children().Append(linkRows.back().Root());

            UIBase::Base03RowOptions volLink{};
            volLink.title = L"\u952E\u76D8\u97F3\u91CF\u952E\u63A5\u7BA1 (A14)";
            volLink.summary = L"\u524D\u5F80\u300C\u8F93\u5165\u4E0E\u8F93\u51FA\u300D\u9875\u7BA1\u7406\u7CFB\u7EDF\u97F3\u91CF\u952E\u63A5\u7BA1\u5F00\u5173";
            volLink.iconGlyph = L"\uE767";
            volLink.mode = UIBase::Base03Mode::Navigable;
            volLink.showChevron = true;
            volLink.onActivate = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                CancelRecording();
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::IO);
            };
            linkRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(volLink)));
            body.Children().Append(linkRows.back().Root());

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u76F8\u5173\u5FEB\u6377\u952E\u5165\u53E3";
            linksGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            linksHost = Border();
            linksHost.Child(linksGroup->Root());
            root.Children().Append(linksHost);
        }
    }

    void RefreshFixedTargetNotice()
    {
        auto const& snap = themeRuntime.Snapshot();
        std::vector<std::string> onlineIds;
        int const mCount = std::clamp(state.monitorCount, 0, TP::MaxMonitors);
        for (int i = 0; i < mCount; ++i)
        {
            auto const& tab = state.monitors[i];
            if (tab.online && !tab.isAutoSoftDisconnected && !tab.isManualSoftDisconnected && tab.id[0] != '\0')
            {
                onlineIds.push_back(P4A::Detail::StringFromBuffer(tab.id));
            }
        }
        auto const res = P4A::ResolveBrightnessTarget(guard.Config().brightnessTarget, onlineIds);
        bool const show = (res.mode == Hotkeys::ControlTargetMode::FixedMonitor);
        std::wstring const sig = (show ? L"1|" : L"0|")
            + (res.isTargetOffline ? L"off|" : L"on|")
            + Util::Utf8ToWide(res.configuredMonitorId)
            + L"|" + std::to_wstring(snap.sequence);
        if (sig == lastFixedNoticeSig) return;
        lastFixedNoticeSig = sig;

        fixedTargetNoticeHost.Child(nullptr);
        fixedTargetNotice.reset();
        if (!show)
        {
            fixedTargetNoticeHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions opts{};
        opts.kind = res.isTargetOffline ? UIBase::Base10NoticeKind::Offline : UIBase::Base10NoticeKind::Empty;
        opts.title = res.isTargetOffline
            ? L"\u56FA\u5B9A\u76EE\u6807\u663E\u793A\u5668\u5F53\u524D\u79BB\u7EBF"
            : L"\u5DF2\u914D\u7F6E\u56FA\u5B9A\u76EE\u6807\u663E\u793A\u5668";
        opts.reason = L"\u5DF2\u4FDD\u7559\u539F\u56FA\u5B9A\u76EE\u6807\u914D\u7F6E\uFF0C\u4E0D\u4F1A\u9759\u9ED8\u56DE\u843D\u5230\u5176\u4ED6\u5C4F\u5E55\uFF1B\u4F60\u53EF\u5728\u4E0A\u65B9\u663E\u5F0F\u5207\u6362\u6A21\u5F0F\u3002";
        fixedTargetNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
        fixedTargetNoticeHost.Child(fixedTargetNotice->Root());
        fixedTargetNoticeHost.Visibility(Visibility::Visible);
    }

    void Sync(bool /*force*/)
    {
        if (!guard.IsRecording())
        {
            auto const cfg = Config::LoadHotkeys();
            guard = P4A::BrightnessHotkeyRecorderGuard(cfg);
            if (targetModeGroup)
            {
                if (cfg.brightnessTarget.mode != Hotkeys::ControlTargetMode::FixedMonitor)
                {
                    targetModeGroup->SetSelectedIds({ BrightnessTargetModeToId(cfg.brightnessTarget.mode) });
                }
                else
                {
                    targetModeGroup->SetSelectedIds({});
                }
            }
            if (upRecorder) upRecorder->SetShortcut(BindingText(Hotkeys::HotkeyAction::BrightnessUp));
            if (downRecorder) downRecorder->SetShortcut(BindingText(Hotkeys::HotkeyAction::BrightnessDown));
        }
        RefreshFixedTargetNotice();
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (targetGroup) targetGroup->ApplySnapshot(snap);
        if (targetModeGroup) targetModeGroup->ApplySnapshot(snap);
        if (recorderGroup) recorderGroup->ApplySnapshot(snap);
        if (upRecorder) upRecorder->ApplySnapshot(snap);
        if (downRecorder) downRecorder->ApplySnapshot(snap);
        if (screenOffGroup) screenOffGroup->ApplySnapshot(snap);
        for (auto& r : screenOffRows) r.ApplySnapshot(snap);
        if (linksGroup) linksGroup->ApplySnapshot(snap);
        for (auto& r : linkRows) r.ApplySnapshot(snap);
        lastFixedNoticeSig.clear();
        RefreshFixedTargetNotice();
    }
};

UIP4KeysPage::UIP4KeysPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4KeysPage::~UIP4KeysPage()
{
    if (m_alive) *m_alive = false;
    if (m_impl)
    {
        m_impl->CancelRecording();
    }
}

void UIP4KeysPage::Present(bool force)
{
    if (m_impl) m_impl->Sync(force);
}

void UIP4KeysPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

bool UIP4KeysPage::IsRecording() const
{
    return m_impl && m_impl->guard.IsRecording();
}

bool UIP4KeysPage::HandlePreviewKeyDown(uint16_t vk, uint32_t softKvmModMask, bool isAutoRepeat)
{
    if (!m_impl || !m_impl->guard.IsRecording()) return false;
    if (isAutoRepeat) return true;
    if (vk == Hotkeys::kVkEscape)
    {
        m_impl->CancelRecording();
        return true;
    }
    auto const action = m_impl->guard.ActiveAction();
    if (!action.has_value()) return false;
    if (UIBase::Detail::IsModifierVk(vk)) return true;
    m_impl->HandleCapturedBrightnessHotkey(*action, vk, softKvmModMask);
    return true;
}

void UIP4KeysPage::CancelRecordingIfActive()
{
    if (m_impl) m_impl->CancelRecording();
}

// =============================================================================
// 3. UIP4PermissionsPage (Page::Permissions, System-01, G04 — Windows N08 + K06)
// =============================================================================

struct UIP4PermissionsPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    // Track user-initiated UAC requests so cancellation/denial never reports success!
    bool awaitingFirewallResult{ false };
    bool wasFirewallBusy{ false };
    bool firewallDeniedOrFailed{ false };
    bool awaitingServiceResult{ false };
    bool wasServiceBusy{ false };
    bool serviceDeniedOrFailed{ false };
    std::wstring lastErrorMessage{};

    Border firewallHost{ nullptr };
    Border inputServiceHost{ nullptr };

    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::wstring lastSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    void BuildRoot(StackPanel const& root)
    {
        firewallHost = Border();
        root.Children().Append(firewallHost);

        inputServiceHost = Border();
        root.Children().Append(inputServiceHost);
    }

    void ReconcilePendingUacOutcomes()
    {
        if (awaitingFirewallResult)
        {
            if (state.kvmFirewallBusy)
            {
                wasFirewallBusy = true;
            }
            else if (state.kvmFirewallAllowed)
            {
                awaitingFirewallResult = false;
                wasFirewallBusy = false;
                firewallDeniedOrFailed = false;
                if (!serviceDeniedOrFailed) lastErrorMessage.clear();
            }
            else if (wasFirewallBusy)
            {
                awaitingFirewallResult = false;
                wasFirewallBusy = false;
                firewallDeniedOrFailed = true;
                lastErrorMessage = L"\u9632\u706B\u5899\u653E\u884C\u672A\u5B8C\u6210\uFF08UAC \u6388\u6743\u5DF2\u53D6\u6D88\u6216\u62D2\u7EDD\uFF09\u3002";
            }
        }
        else if (state.kvmFirewallAllowed)
        {
            firewallDeniedOrFailed = false;
        }

        if (awaitingServiceResult)
        {
            if (state.kvmInputServiceBusy)
            {
                wasServiceBusy = true;
            }
            else if (state.kvmInputServiceInstalled && state.kvmInputServiceRunning && state.kvmInputServiceConnected)
            {
                awaitingServiceResult = false;
                wasServiceBusy = false;
                serviceDeniedOrFailed = false;
                if (!firewallDeniedOrFailed) lastErrorMessage.clear();
            }
            else if (wasServiceBusy)
            {
                awaitingServiceResult = false;
                wasServiceBusy = false;
                serviceDeniedOrFailed = true;
                lastErrorMessage = L"\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u64CD\u4F5C\u672A\u5B8C\u6210\uFF08UAC \u6388\u6743\u5DF2\u53D6\u6D88\u6216\u62D2\u7EDD\uFF09\u3002";
            }
        }
        else if (state.kvmInputServiceInstalled && state.kvmInputServiceRunning && state.kvmInputServiceConnected)
        {
            serviceDeniedOrFailed = false;
        }
    }

    void Rebuild(bool force)
    {
        ReconcilePendingUacOutcomes();

        auto const& snap = themeRuntime.Snapshot();
        auto const view = P4A::ProjectWindowsPermissions(
            state, firewallDeniedOrFailed, serviceDeniedOrFailed, lastErrorMessage);

        std::wstring const sig = std::to_wstring(snap.sequence)
            + L"|" + std::to_wstring(static_cast<int>(view.firewallStatus))
            + L"|" + std::to_wstring(static_cast<int>(view.inputServiceStatus))
            + L"|" + (view.inputServiceUiAccess ? L"1" : L"0")
            + L"|" + (view.processElevated ? L"1" : L"0")
            + L"|" + std::to_wstring(view.inputServiceUpdateState)
            + L"|" + view.errorMessage;
        if (!force && sig == lastSig) return;
        lastSig = sig;

        firewallHost.Child(nullptr);
        inputServiceHost.Child(nullptr);
        groups.clear();
        buttons.clear();
        readouts.clear();
        notices.clear();

        // 1. Windows Firewall Collaborative Ports (N08)
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            UIBase::Base09ReadoutOptions ro{};
            ro.label = L"\u9632\u706B\u5899\u534F\u540C\u7AEF\u53E3\u72B6\u6001";
            ro.value = FirewallStatusLabel(view.firewallStatus);
            ro.reason = L"\u653E\u884C\u7AEF\u53E3\uFF1A" + view.firewallPortsLabel;
            ro.tone = FirewallTone(view.firewallStatus);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            body.Children().Append(readouts.back().Root());

            if (view.firewallStatus == P4A::FirewallPermissionStatus::DeniedOrFailed)
            {
                UIBase::Base10NoticeOptions warn{};
                warn.kind = UIBase::Base10NoticeKind::Recoverable;
                warn.title = L"\u672A\u83B7\u5F97\u9632\u706B\u5899\u6388\u6743";
                warn.reason = view.errorMessage.empty()
                    ? L"\u53D6\u6D88\u6216\u62D2\u7EDD UAC \u540E\u4E0D\u4F1A\u5199\u5165\u89C4\u5219\uFF0C\u53EF\u968F\u65F6\u91CD\u8BD5\u3002"
                    : view.errorMessage;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(warn)));
                body.Children().Append(notices.back().Root());
            }

            StackPanel btnRow;
            btnRow.Orientation(Orientation::Horizontal);
            btnRow.Spacing(8.0);

            UIBase::Base02ButtonOptions allowBtn{};
            allowBtn.label = view.firewallBusy
                ? L"\u914D\u7F6E\u4E2D\u2026"
                : (view.firewallAllowed ? L"\u91CD\u65B0\u6821\u9A8C\u9632\u706B\u5899\u89C4\u5219" : L"\u4E00\u952E\u653E\u884C\u9632\u706B\u5899\u7AEF\u53E3");
            allowBtn.variant = view.firewallAllowed ? UIBase::Base02Variant::Outlined : UIBase::Base02Variant::Prominent;
            allowBtn.busy = view.firewallBusy;
            allowBtn.enabled = !view.firewallBusy;
            allowBtn.minHeight = 32.0;
            allowBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                awaitingFirewallResult = true;
                wasFirewallBusy = false;
                firewallDeniedOrFailed = false;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::AllowFirewallRules, 0);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(allowBtn)));
            btnRow.Children().Append(buttons.back().Root());

            UIBase::Base02ButtonOptions peerBtn{};
            peerBtn.label = L"\u524D\u5F80\u8BBE\u5907\u4E0E\u8FDE\u63A5";
            peerBtn.variant = UIBase::Base02Variant::Outlined;
            peerBtn.minHeight = 32.0;
            peerBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Peer);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(peerBtn)));
            btnRow.Children().Append(buttons.back().Root());
            body.Children().Append(btnRow);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"Windows \u9632\u706B\u5899\u534F\u540C\u7AEF\u53E3 (N08)";
            grpOpts.subtitle = L"\u4E0E\u300C\u8BBE\u5907\u4E0E\u8FDE\u63A5\u300D\u9875\u5171\u4EAB\u540C\u6E90\u72B6\u6001\u5FEB\u7167\uFF0C\u4EC5\u6309\u9700\u7533\u8BF7\u6388\u6743";
            groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
            firewallHost.Child(groups.back().Root());
        }

        // 2. Elevated Input Service MiDisplayInputService (K06)
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            std::wstring svcReason = view.processElevated
                ? L"\u5F53\u524D\u8FDB\u7A0B\u5DF2\u63D0\u5347\u6743\u9650"
                : L"\u6807\u51C6\u6743\u9650\u8FD0\u884C";
            if (view.inputServiceUiAccess) svcReason += L" \u00B7 UIAccess \u5DF2\u5C31\u7EEA";
            if (view.uipiBlockedHint) svcReason += L" \u00B7 \u68C0\u6D4B\u5230 UIPI \u6743\u9650\u963B\u65AD";

            UIBase::Base09ReadoutOptions ro{};
            ro.label = L"\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\uFF08MiDisplayInputService\uFF09";
            ro.value = InputSvcStatusLabel(view.inputServiceStatus);
            ro.reason = svcReason;
            ro.tone = InputSvcTone(view.inputServiceStatus);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
            body.Children().Append(readouts.back().Root());

            if (view.inputServiceStatus == P4A::InputServicePermissionStatus::DeniedOrFailed ||
                view.inputServiceStatus == P4A::InputServicePermissionStatus::UipiBlocked ||
                view.inputServiceStatus == P4A::InputServicePermissionStatus::UpdateRequired)
            {
                UIBase::Base10NoticeOptions warn{};
                warn.kind = UIBase::Base10NoticeKind::Recoverable;
                warn.title = InputSvcStatusLabel(view.inputServiceStatus);
                warn.reason = !view.errorMessage.empty()
                    ? view.errorMessage
                    : L"\u9700\u8981\u5B89\u88C5\u6216\u66F4\u65B0\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\u4EE5\u5728 UAC / \u8BBE\u5907\u7BA1\u7406\u5668\u7B49\u7BA1\u7406\u5458\u7A97\u53E3\u4E2D\u4FDD\u6301\u8DE8\u5C4F\u952E\u9F20\u53EF\u7528\u3002";
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(warn)));
                body.Children().Append(notices.back().Root());
            }

            StackPanel btnRow;
            btnRow.Orientation(Orientation::Horizontal);
            btnRow.Spacing(8.0);

            bool const active = view.inputServiceInstalled && view.inputServiceRunning && view.inputServiceConnected;
            int const nextVal = active ? 0 : 1;
            UIBase::Base02ButtonOptions toggleBtn{};
            toggleBtn.label = view.inputServiceBusy
                ? L"\u5904\u7406\u4E2D\u2026"
                : (active ? L"\u505C\u7528\u8F93\u5165\u670D\u52A1" : L"\u542F\u7528\u8F93\u5165\u670D\u52A1");
            toggleBtn.variant = active ? UIBase::Base02Variant::Outlined : UIBase::Base02Variant::Prominent;
            toggleBtn.busy = view.inputServiceBusy;
            toggleBtn.enabled = !view.inputServiceBusy;
            toggleBtn.minHeight = 32.0;
            toggleBtn.onClick = [this, alive = aliveFlag, nextVal] {
                if (!alive || !*alive) return;
                awaitingServiceResult = (nextVal == 1);
                wasServiceBusy = false;
                serviceDeniedOrFailed = false;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetInputServiceEnabled, nextVal);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(toggleBtn)));
            btnRow.Children().Append(buttons.back().Root());

            if (view.inputServiceUpdateState == 2u || view.inputServiceUpdateState == 3u)
            {
                UIBase::Base02ButtonOptions updBtn{};
                updBtn.label = (view.inputServiceUpdateState == 3u) ? L"\u7ACB\u5373\u66F4\u65B0\u670D\u52A1" : L"\u66F4\u65B0\u670D\u52A1";
                updBtn.variant = UIBase::Base02Variant::Prominent;
                updBtn.enabled = !view.inputServiceBusy;
                updBtn.minHeight = 32.0;
                updBtn.onClick = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    awaitingServiceResult = true;
                    wasServiceBusy = false;
                    serviceDeniedOrFailed = false;
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::UpdateInputService, 0);
                    }
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(updBtn)));
                btnRow.Children().Append(buttons.back().Root());
            }

            UIBase::Base02ButtonOptions kvmBtn{};
            kvmBtn.label = L"\u524D\u5F80\u952E\u9F20\u5171\u4EAB";
            kvmBtn.variant = UIBase::Base02Variant::Outlined;
            kvmBtn.minHeight = 32.0;
            kvmBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Kvm);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(kvmBtn)));
            btnRow.Children().Append(buttons.back().Root());
            body.Children().Append(btnRow);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u63D0\u5347\u6743\u9650\u8F93\u5165\u670D\u52A1 (K06)";
            grpOpts.subtitle = L"\u4E0E\u300C\u952E\u9F20\u5171\u4EAB\u300D\u9875\u5171\u4EAB\u540C\u6E90\u72B6\u6001\u5FEB\u7167\uFF1B\u62D2\u7EDD UAC \u7EDD\u4E0D\u62A5\u544A\u6210\u529F";
            groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
            inputServiceHost.Child(groups.back().Root());
        }
    }
};

UIP4PermissionsPage::UIP4PermissionsPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4PermissionsPage::~UIP4PermissionsPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4PermissionsPage::Present(bool force)
{
    if (m_impl) m_impl->Rebuild(force);
}

void UIP4PermissionsPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->Rebuild(true);
}

// =============================================================================
// 4. UIP4UpdatesPage (Page::Updates, System-04, S08 / S09; NO macOS S10 modal)
// =============================================================================

struct UIP4UpdatesPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;
    DispatcherQueue dispatcher{ nullptr };

    P4A::WindowsUpdateFlowModel model{ MIDISPLAY_VERSION_WSTR };
    MiDisplay::Updater::ReleaseAssetInfo availableRelease{};
    std::shared_ptr<std::atomic<bool>> cancelFlag;
    uint64_t downloadedBytes{ 0 };
    uint64_t totalBytes{ 0 };

    Border cardHost{ nullptr };
    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::vector<UIBase::Base11ProgressIndicator> progressBars;
    std::vector<TextBlock> texts;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s)
        , themeRuntime(tr)
        , callbacks(std::move(cbs))
        , aliveFlag(std::move(a))
        , dispatcher(DispatcherQueue::GetForCurrentThread())
    {}

    ~Impl()
    {
        if (cancelFlag) cancelFlag->store(true);
    }

    void BuildRoot(StackPanel const& root)
    {
        cardHost = Border();
        root.Children().Append(cardHost);
        Rebuild();
    }

    void StartCheck()
    {
        auto const ph = model.Phase();
        if (ph == P4A::UpdatePhase::Checking || ph == P4A::UpdatePhase::Downloading
            || ph == P4A::UpdatePhase::Verifying || ph == P4A::UpdatePhase::Installing)
        {
            return;
        }
        model.BeginCheck();
        Rebuild();

        auto alive = aliveFlag;
        auto dq = dispatcher;
        std::string const currentVer = MIDISPLAY_VERSION_STR;
        std::thread([this, alive, dq, currentVer] {
            auto outcome = MiDisplay::Updater::CheckForUpdates(currentVer);
            if (!dq) return;
            dq.TryEnqueue([this, alive, outcome = std::move(outcome)] {
                if (!alive || !*alive) return;
                if (!outcome.error.ok())
                {
                    model.Fail(outcome.error.message.empty()
                        ? L"\u68C0\u67E5\u66F4\u65B0\u5931\u8D25\uFF0C\u8BF7\u68C0\u67E5\u7F51\u7EDC\u8FDE\u63A5\u6216\u7A0D\u540E\u91CD\u8BD5\u3002"
                        : Util::Utf8ToWide(outcome.error.message));
                }
                else if (outcome.result.status == MiDisplay::Updater::UpdateStatus::Available)
                {
                    availableRelease = outcome.result.release;
                    std::wstring const verW = Util::Utf8ToWide(availableRelease.version.ToString());
                    std::wstring const notesW = TruncateReleaseNotesText(availableRelease.releaseNotes);
                    std::wstring const urlW = Util::Utf8ToWide(availableRelease.releasePageUrl);
                    model.FinishAvailable(verW, notesW, urlW);
                }
                else
                {
                    model.FinishUpToDate();
                }
                Rebuild();
            });
        }).detach();
    }

    void StartDownloadAndInstall()
    {
        if (!model.BeginDownload()) return;
        cancelFlag = std::make_shared<std::atomic<bool>>(false);
        downloadedBytes = 0;
        totalBytes = availableRelease.installerSize;
        Rebuild();

        auto alive = aliveFlag;
        auto dq = dispatcher;
        auto token = cancelFlag;
        auto releaseInfo = availableRelease;
        auto lastPct = std::make_shared<std::atomic<int>>(-1);

        std::thread([this, alive, dq, token, releaseInfo, lastPct] {
            auto outcome = MiDisplay::Updater::DownloadAndVerifyUpdate(
                releaseInfo,
                *token,
                [this, alive, dq, lastPct](uint64_t dl, uint64_t tot, int pct) {
                    int const clamped = (pct < 0) ? 0 : std::clamp(pct, 0, 100);
                    int const prev = lastPct->exchange(clamped);
                    if (prev == clamped && clamped < 100) return;
                    if (!dq) return;
                    dq.TryEnqueue([this, alive, dl, tot, clamped] {
                        if (!alive || !*alive) return;
                        if (model.Phase() != P4A::UpdatePhase::Downloading
                            && model.Phase() != P4A::UpdatePhase::Verifying)
                        {
                            return;
                        }
                        downloadedBytes = dl;
                        totalBytes = tot;
                        model.UpdateDownloadProgress(clamped * 10);
                        // 100% downloaded transitions into Verifying (NOT verified yet; hides Cancel button)
                        if (clamped >= 100 && model.Phase() == P4A::UpdatePhase::Downloading)
                        {
                            model.BeginVerifying();
                        }
                        Rebuild();
                    });
                });

            if (!dq) return;
            dq.TryEnqueue([this, alive, outcome = std::move(outcome)] {
                if (!alive || !*alive) return;
                cancelFlag.reset();

                if (!outcome.ok())
                {
                    if (outcome.error.code == MiDisplay::Updater::UpdateErrorCode::Cancelled)
                    {
                        (void)model.CancelDownload();
                    }
                    else
                    {
                        model.Fail(outcome.error.message.empty()
                            ? L"\u66F4\u65B0\u5305\u4E0B\u8F7D\u6216 SHA-256 \u6821\u9A8C\u5931\u8D25\u3002"
                            : Util::Utf8ToWide(outcome.error.message));
                    }
                    Rebuild();
                    return;
                }

                if (model.Phase() == P4A::UpdatePhase::Downloading)
                {
                    model.BeginVerifying();
                }
                model.BeginInstalling();
                Rebuild();

                auto launchErr = MiDisplay::Updater::LaunchSilentUpgradeAndExit(
                    outcome.installerPath,
                    [this, alive] {
                        if (!alive || !*alive) return;
                        if (callbacks.onExitForUpgrade) callbacks.onExitForUpgrade();
                    });
                if (!launchErr.ok())
                {
                    model.Fail(
                        launchErr.message.empty()
                            ? L"\u65E0\u6CD5\u542F\u52A8\u9759\u9ED8\u8986\u76D6\u5B89\u88C5\u7A0B\u5E8F\uFF0C\u8BF7\u524D\u5F80 GitHub Releases \u624B\u52A8\u4E0B\u8F7D\u3002"
                            : Util::Utf8ToWide(launchErr.message),
                        /*isInstallerLaunchFailure=*/true);
                    Rebuild();
                }
            });
        }).detach();
    }

    void Rebuild()
    {
        auto const& snap = themeRuntime.Snapshot();
        double const scale = EffectiveFontScale(snap);
        cardHost.Child(nullptr);
        groups.clear();
        buttons.clear();
        readouts.clear();
        notices.clear();
        progressBars.clear();
        texts.clear();

        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        auto const phase = model.Phase();
        bool const busy = (phase == P4A::UpdatePhase::Checking
            || phase == P4A::UpdatePhase::Downloading
            || phase == P4A::UpdatePhase::Verifying
            || phase == P4A::UpdatePhase::Installing);

        UIBase::Base09ReadoutOptions verRo{};
        verRo.label = L"\u5F53\u524D\u7248\u672C";
        verRo.value = L"v" + model.CurrentVersion();
        verRo.reason = L"\u514D\u5378\u8F7D\u8986\u76D6\u5347\u7EA7\uFF1ASHA-256 \u5F3A\u6821\u9A8C\uFF0C\u5B89\u88C5\u524D\u4F18\u96C5\u6062\u590D\u8F6F\u65AD\u5F00\u5C4F\u5E55\u5E76\u81EA\u52A8\u91CD\u542F";
        verRo.tone = (phase == P4A::UpdatePhase::UpToDate)
            ? UITheme::SemanticTone::Positive
            : UITheme::SemanticTone::Neutral;
        readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(verRo)));
        body.Children().Append(readouts.back().Root());

        // Check button
        UIBase::Base02ButtonOptions checkBtn{};
        checkBtn.label = (phase == P4A::UpdatePhase::Checking) ? L"\u68C0\u67E5\u4E2D\u2026" : L"\u68C0\u67E5\u66F4\u65B0";
        checkBtn.leadingGlyph = L"\uE895";
        checkBtn.variant = UIBase::Base02Variant::Outlined;
        checkBtn.busy = (phase == P4A::UpdatePhase::Checking);
        checkBtn.enabled = !busy;
        checkBtn.minHeight = 32.0;
        checkBtn.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            StartCheck();
        };
        buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(checkBtn)));
        body.Children().Append(buttons.back().Root());

        // Phase-specific detail panel
        switch (phase)
        {
        case P4A::UpdatePhase::Idle:
            break;

        case P4A::UpdatePhase::Checking:
        {
            UIBase::Base10NoticeOptions note{};
            note.kind = UIBase::Base10NoticeKind::Loading;
            note.title = L"\u6B63\u5728\u68C0\u67E5 GitHub Releases \u6700\u65B0\u7248\u672C\u2026";
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(note)));
            body.Children().Append(notices.back().Root());
            break;
        }

        case P4A::UpdatePhase::UpToDate:
        {
            UIBase::Base09ReadoutOptions okRo{};
            okRo.label = L"\u66F4\u65B0\u72B6\u6001";
            okRo.value = L"\u5F53\u524D\u5DF2\u662F\u6700\u65B0\u7248\u672C";
            okRo.tone = UITheme::SemanticTone::Positive;
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(okRo)));
            body.Children().Append(readouts.back().Root());
            break;
        }

        case P4A::UpdatePhase::Available:
        {
            TextBlock availTitle;
            availTitle.Text(winrt::hstring(L"\u53D1\u73B0\u65B0\u7248\u672C v" + model.AvailableVersion()));
            UIThemeWin::ApplyFontSpec(availTitle, snap.tokens.typeSection, scale);
            availTitle.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
            texts.push_back(availTitle);
            body.Children().Append(availTitle);

            if (!model.ReleaseNotes().empty())
            {
                TextBlock notesTb;
                notesTb.Text(winrt::hstring(model.ReleaseNotes()));
                notesTb.TextWrapping(TextWrapping::Wrap);
                UIThemeWin::ApplyFontSpec(notesTb, snap.tokens.typeCaption, scale);
                notesTb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                texts.push_back(notesTb);
                body.Children().Append(notesTb);
            }

            StackPanel btnRow;
            btnRow.Orientation(Orientation::Horizontal);
            btnRow.Spacing(8.0);

            UIBase::Base02ButtonOptions dlBtn{};
            dlBtn.label = L"\u4E0B\u8F7D\u5E76\u5B89\u88C5 v" + model.AvailableVersion();
            dlBtn.leadingGlyph = L"\uE896";
            dlBtn.variant = UIBase::Base02Variant::Prominent;
            dlBtn.minHeight = 32.0;
            dlBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                StartDownloadAndInstall();
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(dlBtn)));
            btnRow.Children().Append(buttons.back().Root());

            std::wstring const url = model.ManualDownloadUrl();
            UIBase::Base02ButtonOptions notesBtn{};
            notesBtn.label = L"\u67E5\u770B\u53D1\u5E03\u8BF4\u660E";
            notesBtn.variant = UIBase::Base02Variant::Outlined;
            notesBtn.minHeight = 32.0;
            notesBtn.onClick = [alive = aliveFlag, url] {
                if (!alive || !*alive) return;
                OpenExternalUrl(url);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(notesBtn)));
            btnRow.Children().Append(buttons.back().Root());
            body.Children().Append(btnRow);
            break;
        }

        case P4A::UpdatePhase::Downloading:
        {
            UIBase::Base11ProgressOptions prog{};
            prog.label = L"\u6B63\u5728\u4E0B\u8F7D v" + model.AvailableVersion();
            if (totalBytes > 0)
            {
                prog.stage = UIBase::Base11Stage::Determinate;
                prog.completed = static_cast<double>(downloadedBytes);
                prog.total = static_cast<double>(totalBytes);
                prog.detail = P4A::FormatLogSize(downloadedBytes) + L" / " + P4A::FormatLogSize(totalBytes);
            }
            else
            {
                prog.stage = UIBase::Base11Stage::Indeterminate;
                prog.detail = P4A::FormatLogSize(downloadedBytes);
            }
            progressBars.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(prog)));
            body.Children().Append(progressBars.back().Root());

            if (model.CanCancel())
            {
                UIBase::Base02ButtonOptions cancelBtn{};
                cancelBtn.label = L"\u53D6\u6D88\u4E0B\u8F7D";
                cancelBtn.variant = UIBase::Base02Variant::Outlined;
                cancelBtn.minHeight = 30.0;
                cancelBtn.onClick = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    if (cancelFlag) cancelFlag->store(true);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(cancelBtn)));
                body.Children().Append(buttons.back().Root());
            }
            break;
        }

        case P4A::UpdatePhase::Verifying:
        {
            // Verifying SHA-256: Cancel button MUST remain hidden!
            UIBase::Base11ProgressOptions prog{};
            prog.label = L"\u6B63\u5728\u6821\u9A8C v" + model.AvailableVersion() + L" \u5B89\u88C5\u5305 SHA-256 \u5B8C\u6574\u6027";
            prog.stage = UIBase::Base11Stage::Verifying;
            prog.detail = L"\u6821\u9A8C\u9636\u6BB5\u4E0D\u53EF\u53D6\u6D88\uFF0C\u8BF7\u7A0D\u5019\u2026";
            progressBars.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(prog)));
            body.Children().Append(progressBars.back().Root());
            break;
        }

        case P4A::UpdatePhase::Installing:
        {
            // Installing: Cancel button MUST remain hidden!
            UIBase::Base11ProgressOptions prog{};
            prog.label = L"\u6821\u9A8C\u901A\u8FC7\uFF0C\u6B63\u5728\u542F\u52A8 v" + model.AvailableVersion() + L" \u9759\u9ED8\u8986\u76D6\u5347\u7EA7";
            prog.stage = UIBase::Base11Stage::Indeterminate;
            prog.detail = L"\u5373\u5C06\u4F18\u96C5\u9000\u51FA\u5E76\u6062\u590D\u8F6F\u65AD\u5F00\u5C4F\u5E55\uFF0C\u5B89\u88C5\u5B8C\u6210\u540E\u81EA\u52A8\u91CD\u542F\u3002";
            progressBars.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(prog)));
            body.Children().Append(progressBars.back().Root());
            break;
        }

        case P4A::UpdatePhase::Failed:
        {
            UIBase::Base10NoticeOptions err{};
            err.kind = UIBase::Base10NoticeKind::Recoverable;
            err.title = model.InstallerLaunchFailed()
                ? L"\u5B89\u88C5\u5668\u542F\u52A8\u5931\u8D25"
                : L"\u66F4\u65B0\u5931\u8D25";
            err.reason = model.ErrorMessage();
            err.actionLabel = L"\u91CD\u8BD5";
            err.onAction = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (!model.AvailableVersion().empty()) StartDownloadAndInstall();
                else StartCheck();
            };
            notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(err)));
            body.Children().Append(notices.back().Root());

            if (model.ShowsManualDownloadLink())
            {
                std::wstring const url = model.ManualDownloadUrl();
                UIBase::Base02ButtonOptions manBtn{};
                manBtn.label = L"\u524D\u5F80 GitHub Releases \u624B\u52A8\u4E0B\u8F7D";
                manBtn.leadingGlyph = L"\uE8A7";
                manBtn.variant = UIBase::Base02Variant::Outlined;
                manBtn.minHeight = 30.0;
                manBtn.onClick = [alive = aliveFlag, url] {
                    if (!alive || !*alive) return;
                    OpenExternalUrl(url);
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(manBtn)));
                body.Children().Append(buttons.back().Root());
            }
            break;
        }
        }

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u8F6F\u4EF6\u66F4\u65B0";
        grpOpts.subtitle = L"\u4E0B\u8F7D\u8FDB\u5EA6\u4E0E SHA-256 \u6821\u9A8C\u4E25\u683C\u5206\u9636\u6BB5\u5C55\u793A\uFF0C\u8FDB\u5EA6\u6761\u4FDD\u6301\u7EAF\u5E73\u9762\u65E0\u9634\u5F71";
        groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        cardHost.Child(groups.back().Root());
    }
};

UIP4UpdatesPage::UIP4UpdatesPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4UpdatesPage::~UIP4UpdatesPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4UpdatesPage::Present(bool force)
{
    if (m_impl && force) m_impl->Rebuild();
}

void UIP4UpdatesPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->Rebuild();
}

// =============================================================================
// 5. UIP4LogsPage (Page::Logs, System-05, S11 Logs vs D27 Compatibility Report)
// =============================================================================

struct UIP4LogsPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    P4A::WindowsDiagnosticsModel model{};

    Border logsCardHost{ nullptr };
    Border compatCardHost{ nullptr };

    std::unique_ptr<UIBase::Base01Group> logsGroup;
    std::optional<UIBase::Base09StatusReadout> logSizeReadout;
    std::unique_ptr<UIBase::Base04ToggleControl> verboseToggle;
    std::optional<UIBase::Base03SettingsRow> verboseRow;
    std::unique_ptr<UIBase::Base02Button> openDirBtn;
    std::unique_ptr<UIBase::Base02Button> exportBtn;
    std::optional<UIBase::Base12ConfirmTrigger> clearConfirm;
    Border logFeedbackHost{ nullptr };
    std::optional<UIBase::Base10InlineNotice> logFeedbackNotice;

    std::vector<UIBase::Base01Group> compatGroups;
    std::vector<UIBase::Base02Button> compatButtons;
    std::vector<UIBase::Base09StatusReadout> compatReadouts;
    std::wstring lastCompatSig;
    std::wstring lastFeedbackSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
        , model(MiDisplay::AppLogger::Shared().TotalLogSizeBytes(), Config::DebugLoggingEnabled())
    {}

    bool HasActiveClearConfirmation() const
    {
        if (!clearConfirm) return false;
        auto root = clearConfirm->Root();
        if (!root) return false;
        auto children = root.Children();
        uint32_t const count = children.Size();
        if (count == 0u) return false;
        if (auto strip = children.GetAt(count - 1u).try_as<Border>())
        {
            return strip.Visibility() == Visibility::Visible;
        }
        return false;
    }

    void CancelClearConfirmation()
    {
        if (!HasActiveClearConfirmation()) return;
        clearConfirm->SetTargetStale(true);
        clearConfirm->SetTargetStale(false);
        model.CancelClearLogs();
        RefreshFeedbackNotice();
    }

    void RefreshLogSize()
    {
        model.SetLogBytes(MiDisplay::AppLogger::Shared().TotalLogSizeBytes());
        if (logSizeReadout)
        {
            logSizeReadout->Update(
                model.FormattedLogSize(),
                L"",
                UIBase::Base09Credibility::Normal,
                L"\u6700\u591A\u4FDD\u7559 10.0 MB\uFF08\u81EA\u52A8\u8F6E\u8F6C\u8131\u654F\uFF0C\u4E0E D27 \u517C\u5BB9\u62A5\u544A\u72EC\u7ACB\uFF09",
                UITheme::SemanticTone::Neutral);
        }
    }

    void RefreshFeedbackNotice()
    {
        auto const& snap = themeRuntime.Snapshot();
        std::wstring title;
        std::wstring reason;
        UIBase::Base10NoticeKind kind = UIBase::Base10NoticeKind::Empty;
        bool show = false;

        if (model.LastExportOutcome() == P4A::LogExportOutcome::Exported)
        {
            show = true;
            kind = UIBase::Base10NoticeKind::Empty;
            title = L"\u5DF2\u5BFC\u51FA\u8131\u654F\u8BCA\u65AD\u65E5\u5FD7";
            reason = model.LastExportPath();
        }
        else if (model.LastExportOutcome() == P4A::LogExportOutcome::Cancelled)
        {
            show = true;
            kind = UIBase::Base10NoticeKind::Empty;
            title = L"\u5DF2\u53D6\u6D88\u5BFC\u51FA";
            reason = L"\u672A\u5199\u5165\u65B0\u6587\u4EF6\uFF0C\u539F\u65E5\u5FD7\u4FDD\u6301\u4E0D\u53D8\u3002";
        }
        else if (model.LastExportOutcome() == P4A::LogExportOutcome::Failed)
        {
            show = true;
            kind = UIBase::Base10NoticeKind::Recoverable;
            title = L"\u5BFC\u51FA\u8BCA\u65AD\u65E5\u5FD7\u5931\u8D25";
            reason = model.LastExportError();
        }
        else if (model.CurrentClearState() == P4A::ClearLogsState::Cleared)
        {
            show = true;
            kind = UIBase::Base10NoticeKind::Empty;
            title = L"\u8BCA\u65AD\u65E5\u5FD7\u5DF2\u6E05\u7A7A";
            reason = L"\u5F53\u524D\u65E5\u5FD7\u4F53\u79EF 0 KB\u3002";
        }

        std::wstring const sig = (show ? L"1|" : L"0|") + title + L"|" + reason + L"|" + std::to_wstring(snap.sequence);
        if (sig == lastFeedbackSig) return;
        lastFeedbackSig = sig;

        logFeedbackHost.Child(nullptr);
        logFeedbackNotice.reset();
        if (!show)
        {
            logFeedbackHost.Visibility(Visibility::Collapsed);
            return;
        }
        UIBase::Base10NoticeOptions opts{};
        opts.kind = kind;
        opts.title = title;
        opts.reason = reason;
        logFeedbackNotice = UIBase::CreateBase10InlineNotice(snap, std::move(opts));
        logFeedbackHost.Child(logFeedbackNotice->Root());
        logFeedbackHost.Visibility(Visibility::Visible);
    }

    void ExportLogs()
    {
        HWND const owner = callbacks.ownerHwndProvider ? callbacks.ownerHwndProvider() : nullptr;
        auto const dlg = ShowNativeLogSaveDialog(owner);
        if (dlg.kind == SaveDialogResult::Kind::Cancelled)
        {
            model.RecordExportCancelled();
            RefreshFeedbackNotice();
            return;
        }
        if (dlg.kind == SaveDialogResult::Kind::Error || dlg.path.empty())
        {
            model.RecordExportFailed(dlg.error.empty()
                ? L"\u65E0\u6CD5\u9009\u62E9\u5BFC\u51FA\u8DEF\u5F84\u3002"
                : dlg.error);
            RefreshFeedbackNotice();
            return;
        }

        std::ostringstream header;
        header << "App: MiDisplay Windows v" << MIDISPLAY_VERSION_STR << "\n";
        header << "DebugLogging: " << (Config::DebugLoggingEnabled() ? "on" : "off") << "\n";
        header << "ConfiguredMonitors: " << state.monitorCount << "\n";
        header << "PhysicalDisplays: " << state.physicalDisplayCount << "\n";
        std::string const runtimeSummary = MiDisplay::AppLogger::Shared().ReadRuntimeDiagnosticSummary();
        if (!runtimeSummary.empty())
        {
            header << "--- TrayRuntimeState ---\n" << runtimeSummary;
            if (runtimeSummary.back() != '\n') header << "\n";
        }

        bool const ok = MiDisplay::AppLogger::Shared().ExportCombinedLog(
            std::filesystem::path(dlg.path), header.str());
        if (ok)
        {
            model.RecordExported(dlg.path);
        }
        else
        {
            model.RecordExportFailed(L"\u5199\u5165\u65E5\u5FD7\u6587\u4EF6\u5931\u8D25\uFF0C\u8BF7\u786E\u8BA4\u76EE\u6807\u76EE\u5F55\u53EF\u5199\u3002");
        }
        RefreshLogSize();
        RefreshFeedbackNotice();
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();

        // Card 1: S11 Diagnostic Logs
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            UIBase::Base09ReadoutOptions sizeRo{};
            sizeRo.label = L"\u5F53\u524D\u65E5\u5FD7\u4F53\u79EF";
            sizeRo.value = model.FormattedLogSize();
            sizeRo.reason = L"\u6700\u591A\u4FDD\u7559 10.0 MB\uFF08\u81EA\u52A8\u8F6E\u8F6C\u8131\u654F\uFF09";
            logSizeReadout = UIBase::CreateBase09StatusReadout(snap, std::move(sizeRo));
            body.Children().Append(logSizeReadout->Root());

            verboseToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, model.VerboseLoggingEnabled(), false);
            verboseToggle->SetAccessibleName(L"\u8BB0\u5F55\u8BE6\u7EC6\u8C03\u8BD5\u65E5\u5FD7");
            verboseToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                if (!alive || !*alive) return;
                Config::SetDebugLoggingEnabled(desired);
                model.SetVerboseLogging(desired);
                if (verboseToggle) verboseToggle->SetConfirmedValue(desired, true);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetDebugLogging, desired ? 1 : 0);
                }
            });

            UIBase::Base03RowOptions vRow{};
            vRow.title = L"\u8BE6\u7EC6\u8C03\u8BD5\u65E5\u5FD7";
            vRow.summary = L"\u5F00\u542F\u540E\u8BB0\u5F55\u66F4\u8BE6\u7EC6\u7684\u8FDE\u63A5\u4E0E\u8C03\u5149\u65E5\u5FD7\uFF0C\u654F\u611F\u5BC6\u94A5\u4ECD\u81EA\u52A8\u8131\u654F";
            vRow.iconGlyph = L"\uE9D9";
            vRow.mode = UIBase::Base03Mode::ReadOnly;
            vRow.trailingControl = verboseToggle->Root();
            verboseRow = UIBase::CreateBase03SettingsRow(snap, std::move(vRow));
            body.Children().Append(verboseRow->Root());

            StackPanel actionRow;
            actionRow.Orientation(Orientation::Horizontal);
            actionRow.Spacing(8.0);

            UIBase::Base02ButtonOptions openOpts{};
            openOpts.label = L"\u6253\u5F00\u65E5\u5FD7\u76EE\u5F55";
            openOpts.leadingGlyph = L"\uE8B7";
            openOpts.variant = UIBase::Base02Variant::Outlined;
            openOpts.minHeight = 32.0;
            openOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                model.RequestOpenLogDirectory();
                auto const dir = MiDisplay::AppLogger::Shared().LogDirectory();
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                ::ShellExecuteW(nullptr, L"open", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            };
            openDirBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(openOpts)));
            actionRow.Children().Append(openDirBtn->Root());

            UIBase::Base02ButtonOptions expOpts{};
            expOpts.label = L"\u5BFC\u51FA\u8BCA\u65AD\u65E5\u5FD7";
            expOpts.leadingGlyph = L"\uE74E";
            expOpts.variant = UIBase::Base02Variant::Standard;
            expOpts.minHeight = 32.0;
            expOpts.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                ExportLogs();
            };
            exportBtn = std::make_unique<UIBase::Base02Button>(
                UIBase::CreateBase02ActionButton(snap, std::move(expOpts)));
            actionRow.Children().Append(exportBtn->Root());
            body.Children().Append(actionRow);

            // Base-12 destructive 2-step confirmation for clearing logs (cancel leaves logs intact!)
            UIBase::Base12ConfirmOptions clrOpts{};
            clrOpts.title = L"\u6E05\u7A7A\u672C\u5730\u8BCA\u65AD\u65E5\u5FD7";
            clrOpts.impactDescription = L"\u5C06\u5220\u9664\u5F53\u524D\u65E5\u5FD7\u4E0E\u5168\u90E8\u5386\u53F2\u8F6E\u8F6C\u5907\u4EFD\uFF0C\u4E0D\u5F71\u54CD\u4EFB\u4F55\u8BBE\u5907\u914D\u7F6E\u3002";
            clrOpts.triggerLabel = L"\u6E05\u7A7A\u65E5\u5FD7";
            clrOpts.confirmLabel = L"\u786E\u8BA4\u6E05\u7A7A";
            clrOpts.cancelLabel = L"\u53D6\u6D88";
            clrOpts.isDestructive = true;
            clrOpts.requireInlineConfirm = true;
            clrOpts.accessibleName = L"\u6E05\u7A7A\u672C\u5730\u8BCA\u65AD\u65E5\u5FD7";
            clrOpts.onConfirmed = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                model.RequestClearLogs();
                MiDisplay::AppLogger::Shared().ClearLogs();
                Log::Clear();
                (void)model.ConfirmClearLogs();
                RefreshLogSize();
                RefreshFeedbackNotice();
            };
            clrOpts.onCancelled = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                model.CancelClearLogs();
                RefreshFeedbackNotice();
            };
            clearConfirm = UIBase::CreateBase12ConfirmTrigger(snap, std::move(clrOpts));
            body.Children().Append(clearConfirm->Root());

            logFeedbackHost = Border();
            logFeedbackHost.Visibility(Visibility::Collapsed);
            body.Children().Append(logFeedbackHost);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u8BCA\u65AD\u65E5\u5FD7 (S11)";
            grpOpts.subtitle = L"\u672C\u5730\u8FD0\u884C\u65E5\u5FD7\u6587\u4EF6\u7BA1\u7406\u4E0E\u5BFC\u51FA";
            logsGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            logsCardHost = Border();
            logsCardHost.Child(logsGroup->Root());
            root.Children().Append(logsCardHost);
        }

        // Card 2: D27 Compatibility Report (Display-11, strictly separated from S11 logs)
        compatCardHost = Border();
        root.Children().Append(compatCardHost);
        RebuildCompatCard(true);
    }

    void RebuildCompatCard(bool force)
    {
        auto const& snap = themeRuntime.Snapshot();
        std::wstring const feedback = UITransition::Text(state.diagnosticFeedback);
        std::wstring const sig = std::to_wstring(snap.sequence) + L"|" + feedback;
        if (!force && sig == lastCompatSig) return;
        lastCompatSig = sig;

        compatCardHost.Child(nullptr);
        compatGroups.clear();
        compatButtons.clear();
        compatReadouts.clear();

        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        UIBase::Base09ReadoutOptions ro{};
        ro.label = L"\u517C\u5BB9\u62A5\u544A\u72B6\u6001 (D27)";
        ro.value = feedback.empty() ? L"\u5C31\u7EEA" : feedback;
        ro.reason = L"\u4EC5\u5305\u542B\u8131\u654F\u540E\u7684\u663E\u793A\u5668\u4E0E\u97F3\u9891\u80FD\u529B\u6458\u8981\uFF08\u4E0D\u542B IP\u3001\u4E3B\u673A\u540D\u3001\u7528\u6237\u540D\u3001\u5E8F\u5217\u53F7\u4E0E\u672C\u5730\u8DEF\u5F84\uFF09\uFF0C\u4E0E\u4E0A\u65B9 S11 \u65E5\u5FD7\u6587\u4EF6\u5B8C\u5168\u72EC\u7ACB\u3002";
        ro.tone = feedback.empty() ? UITheme::SemanticTone::Neutral : UITheme::SemanticTone::Positive;
        compatReadouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
        body.Children().Append(compatReadouts.back().Root());

        StackPanel btnRow;
        btnRow.Orientation(Orientation::Horizontal);
        btnRow.Spacing(8.0);

        UIBase::Base02ButtonOptions copyBtn{};
        copyBtn.label = L"\u590D\u5236\u517C\u5BB9\u62A5\u544A";
        copyBtn.leadingGlyph = L"\uE8C8";
        copyBtn.variant = UIBase::Base02Variant::Prominent;
        copyBtn.minHeight = 32.0;
        copyBtn.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            model.RecordCompatibilityReportD27(
                P4A::DiagnosticActionKind::CopyCompatibilityReportD27, true, L"\u5DF2\u8BF7\u6C42\u590D\u5236\u517C\u5BB9\u62A5\u544A");
            if (callbacks.postCommand)
            {
                callbacks.postCommand(TP::Command::CopyDiagnosticReport, 0);
            }
        };
        compatButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(copyBtn)));
        btnRow.Children().Append(compatButtons.back().Root());

        UIBase::Base02ButtonOptions fileBtn{};
        fileBtn.label = L"\u5BFC\u51FA\u517C\u5BB9\u62A5\u544A";
        fileBtn.leadingGlyph = L"\uE74E";
        fileBtn.variant = UIBase::Base02Variant::Outlined;
        fileBtn.minHeight = 32.0;
        fileBtn.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            model.RecordCompatibilityReportD27(
                P4A::DiagnosticActionKind::ExportCompatibilityReportD27, true, L"\u5DF2\u8BF7\u6C42\u5BFC\u51FA\u517C\u5BB9\u62A5\u544A");
            if (callbacks.postCommand)
            {
                callbacks.postCommand(TP::Command::CopyDiagnosticReport, 1);
            }
        };
        compatButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(fileBtn)));
        btnRow.Children().Append(compatButtons.back().Root());

        UIBase::Base02ButtonOptions dispBtn{};
        dispBtn.label = L"\u524D\u5F80\u663E\u793A\u5668\u8BE6\u60C5";
        dispBtn.variant = UIBase::Base02Variant::Outlined;
        dispBtn.minHeight = 32.0;
        dispBtn.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (callbacks.openPage) callbacks.openPage(UITransition::Page::Display);
        };
        compatButtons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(dispBtn)));
        btnRow.Children().Append(compatButtons.back().Root());
        body.Children().Append(btnRow);

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u8131\u654F\u517C\u5BB9\u62A5\u544A (D27 / Display-11)";
        grpOpts.subtitle = L"\u7528\u4E8E\u53CD\u9988\u663E\u793A\u5668 DDC / \u97F3\u9891\u517C\u5BB9\u6027\uFF0C\u4E0E\u8BCA\u65AD\u65E5\u5FD7\u5206\u5361\u5C55\u793A";
        compatGroups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        compatCardHost.Child(compatGroups.back().Root());
    }

    void Sync(bool force)
    {
        RefreshLogSize();
        bool const dbg = Config::DebugLoggingEnabled();
        model.SetVerboseLogging(dbg);
        if (verboseToggle) verboseToggle->SetConfirmedValue(dbg, true);
        RebuildCompatCard(force);
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (logsGroup) logsGroup->ApplySnapshot(snap);
        if (logSizeReadout) logSizeReadout->ApplySnapshot(snap);
        if (verboseToggle) verboseToggle->ApplySnapshot(snap);
        if (verboseRow) verboseRow->ApplySnapshot(snap);
        if (openDirBtn) openDirBtn->ApplySnapshot(snap);
        if (exportBtn) exportBtn->ApplySnapshot(snap);
        if (clearConfirm) clearConfirm->ApplySnapshot(snap);
        lastFeedbackSig.clear();
        RefreshFeedbackNotice();
        RebuildCompatCard(true);
    }
};

UIP4LogsPage::UIP4LogsPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4LogsPage::~UIP4LogsPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4LogsPage::Present(bool force)
{
    if (m_impl) m_impl->Sync(force);
}

void UIP4LogsPage::ApplyThemeVisuals()
{
    if (m_impl) m_impl->ApplyTheme();
}

bool UIP4LogsPage::HasActiveInteraction() const
{
    return m_impl && m_impl->HasActiveClearConfirmation();
}

void UIP4LogsPage::CancelActiveInteractions()
{
    if (m_impl) m_impl->CancelClearConfirmation();
}
