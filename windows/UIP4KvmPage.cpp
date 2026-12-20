#include "pch.h"
#include "UIP4KvmPage.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Config.h"
#include "HotkeyConfig.h"
#include "SoftKvmProtocol.h"
#include "UIBaseComponents.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace
{
    namespace P4 = UIP4LinkKvmTransfer;
    namespace TP = TrayProtocol;

    void AddCol(Grid const& grid, GridUnitType unit, double value)
    {
        ColumnDefinition def;
        def.Width(GridLength{ value, unit });
        grid.ColumnDefinitions().Append(def);
    }

    // Format KvmHotkeySpec using SoftKvm/P4b modifier convention (Ctrl=1, Alt=2, Shift=4, Win=8).
    std::wstring FormatKvmHotkey(P4::KvmHotkeySpec const& spec)
    {
        std::wstring result;
        auto append = [&result](std::wstring_view token) {
            if (!result.empty()) result += L" + ";
            result += token;
        };
        uint32_t const mods = spec.modMask & P4::kModMask;
        if ((mods & P4::kModCtrl) != 0u)  append(L"Ctrl");
        if ((mods & P4::kModAlt) != 0u)   append(L"Alt");
        if ((mods & P4::kModShift) != 0u) append(L"Shift");
        if ((mods & P4::kModWin) != 0u)   append(L"Win");
        append(Hotkeys::HotkeyBinding::KeyNameW(spec.vk));
        return result;
    }

    // Convert global HotkeyConfig bindings (Win32 MOD_ALT=1, MOD_CONTROL=2) into P4 KvmHotkeySpec list.
    std::vector<P4::KvmHotkeySpec> CollectExistingGlobalHotkeys()
    {
        std::vector<P4::KvmHotkeySpec> out;
        auto const cfg = Config::LoadHotkeys();
        for (auto action : Hotkeys::kAllHotkeyActions)
        {
            auto binding = cfg.Binding(action);
            if (!binding.has_value() || !binding->IsValid()) continue;
            uint32_t kvmMod = 0u;
            if ((binding->modifiers & Hotkeys::kModControl) != 0u) kvmMod |= P4::kModCtrl;
            if ((binding->modifiers & Hotkeys::kModAlt) != 0u)     kvmMod |= P4::kModAlt;
            if ((binding->modifiers & Hotkeys::kModShift) != 0u)   kvmMod |= P4::kModShift;
            if ((binding->modifiers & Hotkeys::kModWin) != 0u)     kvmMod |= P4::kModWin;
            out.push_back(P4::KvmHotkeySpec{ kvmMod, static_cast<uint16_t>(binding->vk) });
        }
        return out;
    }

    std::wstring DescribeHotkeyError(P4::HotkeyValidationError err)
    {
        switch (err)
        {
        case P4::HotkeyValidationError::None:
            return {};
        case P4::HotkeyValidationError::EmptyKey:
            return L"\u672A\u8BC6\u522B\u5230\u6709\u6548\u6309\u952E\uFF0C\u8BF7\u91CD\u65B0\u6309\u4E0B\u7EC4\u5408\u952E\u3002";
        case P4::HotkeyValidationError::ModifierOnly:
            return L"\u4E0D\u80FD\u4EC5\u4F7F\u7528\u4FEE\u9970\u952E\uFF0C\u8BF7\u642D\u914D\u4E3B\u6309\u952E\u3002";
        case P4::HotkeyValidationError::BareEscapeForbidden:
            return L"\u5355\u72EC Esc \u4FDD\u7559\u7528\u4E8E\u53D6\u6D88\u5F55\u5236\u4E0E\u4E09\u8FDE\u6309\u7D27\u6025\u6536\u56DE\uFF0C\u4E0D\u53EF\u7ED1\u5B9A\u3002";
        case P4::HotkeyValidationError::MissingModifier:
            return L"\u5FC5\u987B\u81F3\u5C11\u5305\u542B Ctrl / Alt / Shift / Win \u4E4B\u4E00\u3002";
        case P4::HotkeyValidationError::SystemReserved:
            return L"\u8BE5\u7EC4\u5408\u952E\u4E3A\u7CFB\u7EDF\u4FDD\u7559\u5FEB\u6377\u952E\uFF0C\u8BF7\u6362\u7528\u5176\u4ED6\u7EC4\u5408\u3002";
        case P4::HotkeyValidationError::ConflictWithExisting:
            return L"\u4E0E\u5DF2\u914D\u7F6E\u7684\u5168\u5C40\u5FEB\u6377\u952E\u51B2\u7A81\uFF0C\u8BF7\u9009\u62E9\u5176\u4ED6\u7EC4\u5408\u952E\u3002";
        }
        return L"\u5FEB\u6377\u952E\u65E0\u6548\u3002";
    }

    std::wstring SessionModeLabel(P4::KvmSessionMode mode)
    {
        switch (mode)
        {
        case P4::KvmSessionMode::NoPeer:              return L"\u65E0\u5BF9\u7AEF\u4E3B\u673A"; // 无对端主机
        case P4::KvmSessionMode::Disabled:            return L"\u4F1A\u8BDD\u5DF2\u5173\u95ED"; // 会话已关闭
        case P4::KvmSessionMode::Open:                return L"\u5DF2\u5F00\u542F\u5F00\u653E"; // 已开启开放
        case P4::KvmSessionMode::LockedCurrentScreen: return L"\u5DF2\u9501\u5B9A\u5F53\u524D\u5C4F"; // 已锁定当前屏
        case P4::KvmSessionMode::Reclaimed:           return L"\u5DF2\u7D27\u6025\u6536\u56DE"; // 已紧急收回
        }
        return L"\u672A\u77E5";
    }

    std::wstring SessionModeDetail(P4::KvmSessionMode mode, std::wstring const& peerHostName)
    {
        std::wstring const host = peerHostName.empty()
            ? std::wstring(L"\u5BF9\u7AEF\u4E3B\u673A")
            : peerHostName;
        switch (mode)
        {
        case P4::KvmSessionMode::NoPeer:
            return L"\u8BF7\u5148\u5728\u300C\u8BBE\u5907\u4E0E\u8FDE\u63A5\u300D\u4E0E\u5BF9\u7AEF\u4E3B\u673A\u5EFA\u7ACB\u534F\u540C\u8FDE\u63A5\u3002";
        case P4::KvmSessionMode::Disabled:
            return L"\u8DE8\u5C4F\u952E\u9F20\u5F53\u524D\u5904\u4E8E\u5173\u95ED\u72B6\u6001\uFF0C\u53EF\u70B9\u51FB\u5F00\u542F\u6216\u6309\u5FEB\u6377\u952E\u5207\u6362\u3002";
        case P4::KvmSessionMode::Open:
            return L"\u5149\u6807\u53EF\u7ECF\u7531\u5C4F\u5E55\u63A5\u7F1D\u81EA\u7531\u7A7F\u8D8A\u81F3 " + host + L"\u3002";
        case P4::KvmSessionMode::LockedCurrentScreen:
            return L"\u5171\u4EAB\u5149\u6807\u5DF2\u9501\u5B9A\u5728\u5F53\u524D\u7126\u70B9\u5C4F\u5E55\uFF0C\u9632\u6B62\u8BEF\u89E6\u8DE8\u5C4F\u3002";
        case P4::KvmSessionMode::Reclaimed:
            return L"\u5DF2\u901A\u8FC7\u7D27\u6025\u6536\u56DE\u5C06\u63A7\u5236\u6743\u6536\u56DE\u672C\u673A\uFF0C\u70B9\u51FB\u300C\u6062\u590D\u8DE8\u5C4F\u300D\u53EF\u91CD\u65B0\u542F\u7528\u3002";
        }
        return {};
    }

    UITheme::SemanticTone SessionModeTone(P4::KvmSessionMode mode) noexcept
    {
        switch (mode)
        {
        case P4::KvmSessionMode::Open:                return UITheme::SemanticTone::Positive;
        case P4::KvmSessionMode::LockedCurrentScreen:
        case P4::KvmSessionMode::Reclaimed:           return UITheme::SemanticTone::Warning;
        case P4::KvmSessionMode::NoPeer:
        case P4::KvmSessionMode::Disabled:
        default:                                      return UITheme::SemanticTone::Neutral;
        }
    }

    UITheme::SemanticTone ServiceStatusTone(P4::InputServiceStatus st) noexcept
    {
        switch (st)
        {
        case P4::InputServiceStatus::Available:           return UITheme::SemanticTone::Positive;
        case P4::InputServiceStatus::UpdateAvailable:
        case P4::InputServiceStatus::InstalledStopped:
        case P4::InputServiceStatus::RunningDisconnected:
        case P4::InputServiceStatus::Busy:                return UITheme::SemanticTone::Warning;
        case P4::InputServiceStatus::UpdateRequired:
        case P4::InputServiceStatus::UipiBlocked:         return UITheme::SemanticTone::Error;
        case P4::InputServiceStatus::NotInstalled:
        default:                                          return UITheme::SemanticTone::Neutral;
        }
    }
} // namespace

struct UIP4KvmPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    // Section hosts
    Border sessionHost{ nullptr };
    Border hotkeyAndPrefsHost{ nullptr };
    Border keyMappingHost{ nullptr };
    Border inputServiceHost{ nullptr };
    Border emergencyGuideHost{ nullptr };

    // Persistent hotkey recorder & toggles (never rebuilt while recording or toggling)
    std::unique_ptr<UIBase::Base01Group> hotkeyPrefsGroup;
    std::unique_ptr<UIBase::Base08ShortcutRecorder> shortcutRecorder;
    std::unique_ptr<UIBase::Base04ToggleControl> swapCmdCtrlToggle;
    std::unique_ptr<UIBase::Base04ToggleControl> followFocusToggle;
    std::vector<UIBase::Base03SettingsRow> persistentRows;

    P4::KvmHotkeyRecorderMachine recorderMachine{ P4::kDefaultKvmToggleHotkey };
    bool hotkeysSuspended{ false };
    bool emergencyReclaimedHint{ false };
    bool wasCrossingActive{ false };
    std::wstring lastPeerHostId;

    // Dynamic section owned widgets
    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::vector<TextBlock> texts;

    std::wstring lastSessionSig;
    std::wstring lastMappingSig;
    std::wstring lastServiceSig;
    std::wstring lastGuideSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    void SetHotkeysSuspended(bool suspend)
    {
        if (hotkeysSuspended == suspend) return;
        hotkeysSuspended = suspend;
        if (suspend)
        {
            themeRuntime.BeginInteraction("kvm.hotkey.recording");
        }
        else
        {
            themeRuntime.EndInteraction("kvm.hotkey.recording");
        }
        if (callbacks.postCommand)
        {
            callbacks.postCommand(TP::Command::SetHotkeysSuspended, suspend ? 1 : 0);
        }
    }

    void SaveHotkeyToConfig(P4::KvmHotkeySpec const& spec)
    {
        auto cfg = Config::LoadSoftKvmConfig();
        cfg.toggleModMask = spec.modMask & P4::kModMask;
        cfg.toggleVk = spec.vk;
        SoftKvm::NormalizeToggleHotkey(cfg);
        Config::SaveSoftKvmConfig(cfg);
        if (callbacks.postCommand)
        {
            callbacks.postCommand(TP::Command::ReloadSoftKvmConfig, 0);
        }
    }

    void HandleCapturedHotkey(uint16_t vk, uint32_t modMask)
    {
        SetHotkeysSuspended(false);
        auto const existing = CollectExistingGlobalHotkeys();
        P4::KvmHotkeySpec const candidate{ modMask, vk };
        auto const err = recorderMachine.CommitCandidate(candidate, existing);
        if (err != P4::HotkeyValidationError::None)
        {
            if (shortcutRecorder)
            {
                shortcutRecorder->SetShortcut(FormatKvmHotkey(recorderMachine.Committed()));
                shortcutRecorder->SetConflict(DescribeHotkeyError(err));
            }
            return;
        }
        auto const committed = recorderMachine.Committed();
        SaveHotkeyToConfig(committed);
        if (shortcutRecorder)
        {
            shortcutRecorder->SetConflict(L"");
            shortcutRecorder->SetShortcut(FormatKvmHotkey(committed));
        }
    }

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();

        sessionHost = Border();
        root.Children().Append(sessionHost);

        // Persistent Hotkey Recorder + Compatibility & Focus-Follow card (K02 / K05 / Peer-05)
        {
            auto cfg = Config::LoadSoftKvmConfig();
            SoftKvm::NormalizeToggleHotkey(cfg);
            recorderMachine = P4::KvmHotkeyRecorderMachine(P4::KvmHotkeySpec{ cfg.toggleModMask, cfg.toggleVk });

            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            UIBase::Base08ShortcutOptions recOpts{};
            recOpts.label = L"\u8DE8\u5C4F\u5F00\u5173\u5FEB\u6377\u952E"; // 跨屏开关快捷键
            recOpts.currentShortcut = FormatKvmHotkey(recorderMachine.Committed());
            recOpts.defaultShortcut = FormatKvmHotkey(P4::kDefaultKvmToggleHotkey);
            recOpts.clearable = false;
            recOpts.accessibleName = L"\u8DE8\u5C4F\u952E\u9F20\u5F00\u5173\u5FEB\u6377\u952E\u5F55\u5236";
            recOpts.onRecordingChanged = [this, alive = aliveFlag](bool recording) {
                if (!alive || !*alive) return;
                if (recording)
                {
                    recorderMachine.BeginRecording();
                    if (shortcutRecorder) shortcutRecorder->SetConflict(L"");
                    SetHotkeysSuspended(true);
                }
                else
                {
                    if (recorderMachine.IsRecording())
                    {
                        (void)recorderMachine.HandleEscape(false);
                    }
                    SetHotkeysSuspended(false);
                }
            };
            recOpts.onShortcutCaptured = [this, alive = aliveFlag](uint32_t vk, uint32_t mods) {
                if (!alive || !*alive) return;
                HandleCapturedHotkey(static_cast<uint16_t>(vk), mods);
            };
            recOpts.onRestored = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                SetHotkeysSuspended(false);
                recorderMachine.RestoreDefault();
                auto const defSpec = recorderMachine.Committed();
                SaveHotkeyToConfig(defSpec);
                if (shortcutRecorder)
                {
                    shortcutRecorder->SetConflict(L"");
                    shortcutRecorder->SetShortcut(FormatKvmHotkey(defSpec));
                }
            };
            shortcutRecorder = std::make_unique<UIBase::Base08ShortcutRecorder>(
                UIBase::CreateBase08ShortcutRecorder(snap, std::move(recOpts)));
            body.Children().Append(shortcutRecorder->Root());

            // K04 compatibility switch: swapCmdCtrl (when talking to macOS)
            swapCmdCtrlToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, cfg.swapCmdCtrl, false);
            swapCmdCtrlToggle->SetAccessibleName(L"\u8DE8\u7CFB\u7EDF\u4E92\u6362 Win \u4E0E Alt \u4FEE\u9970\u952E");
            swapCmdCtrlToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                if (!alive || !*alive) return;
                auto nextCfg = Config::LoadSoftKvmConfig();
                nextCfg.swapCmdCtrl = desired;
                Config::SaveSoftKvmConfig(nextCfg);
                if (swapCmdCtrlToggle) swapCmdCtrlToggle->SetConfirmedValue(desired, true);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ReloadSoftKvmConfig, 0);
                }
            });

            UIBase::Base03RowOptions swapRow{};
            swapRow.title = L"\u8DE8\u7CFB\u7EDF\u4E92\u6362 Command / Option \u6620\u5C04";
            swapRow.summary = L"\u8FDE\u63A5 macOS \u5BF9\u7AEF\u65F6\u81EA\u52A8\u4E92\u6362\u4E3B\u526F\u4FEE\u9970\u952E\u4EE5\u8D34\u5408\u7CFB\u7EDF\u4E60\u60EF";
            swapRow.iconGlyph = L"\uE765";
            swapRow.mode = UIBase::Base03Mode::ReadOnly;
            swapRow.showSeparator = true;
            swapRow.trailingControl = swapCmdCtrlToggle->Root();
            persistentRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(swapRow)));
            body.Children().Append(persistentRows.back().Root());

            // K05: followFocusOnInputSwitch (explicitly independent from D08 syncInputSwitch)
            followFocusToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, cfg.followFocusOnInputSwitch, false);
            followFocusToggle->SetAccessibleName(L"\u5207\u6362\u663E\u793A\u5668\u8F93\u5165\u6E90\u65F6\u8DDF\u968F\u5207\u6362\u952E\u9F20\u7126\u70B9");
            followFocusToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
                if (!alive || !*alive) return;
                auto nextCfg = Config::LoadSoftKvmConfig();
                nextCfg.followFocusOnInputSwitch = desired;
                Config::SaveSoftKvmConfig(nextCfg);
                if (followFocusToggle) followFocusToggle->SetConfirmedValue(desired, true);
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ReloadSoftKvmConfig, 0);
                }
            });

            UIBase::Base03RowOptions followRow{};
            followRow.title = L"\u5207\u6E90\u8DDF\u968F\u7126\u70B9"; // 切源跟随焦点
            followRow.summary = L"\u5207\u6362\u5171\u4EAB\u663E\u793A\u5668\u8F93\u5165\u6E90\u65F6\u81EA\u52A8\u5C06\u952E\u9F20\u7126\u70B9\u8DDF\u968F\u81F3\u76EE\u6807\u4E3B\u673A\uFF08\u72EC\u7ACB\u4E8E\u300C\u591A\u5C4F\u540C\u6B65\u5207\u6E90\u300D\uFF09";
            followRow.iconGlyph = L"\uE8AB";
            followRow.mode = UIBase::Base03Mode::ReadOnly;
            followRow.trailingControl = followFocusToggle->Root();
            persistentRows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(followRow)));
            body.Children().Append(persistentRows.back().Root());

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u5FEB\u6377\u952E\u4E0E\u8DE8\u5C4F\u884C\u4E3A"; // 快捷键与跨屏行为
            grpOpts.subtitle = L"\u5F55\u5236\u65F6\u5355\u6B21 Esc \u4EC5\u53D6\u6D88\u5F55\u5236\u4E0D\u5173\u95ED\u7A97\u53E3\uFF1B\u4E09\u8FDE\u6309 Esc \u59CB\u7EC8\u4F18\u5148\u7D27\u6025\u6536\u56DE";
            hotkeyPrefsGroup = std::make_unique<UIBase::Base01Group>(
                UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

            hotkeyAndPrefsHost = Border();
            hotkeyAndPrefsHost.Child(hotkeyPrefsGroup->Root());
            root.Children().Append(hotkeyAndPrefsHost);
        }

        keyMappingHost = Border();
        root.Children().Append(keyMappingHost);

        inputServiceHost = Border();
        root.Children().Append(inputServiceHost);

        emergencyGuideHost = Border();
        root.Children().Append(emergencyGuideHost);
    }

    void SyncPersistentPrefsFromConfig()
    {
        auto cfg = Config::LoadSoftKvmConfig();
        SoftKvm::NormalizeToggleHotkey(cfg);
        if (!recorderMachine.IsRecording())
        {
            P4::KvmHotkeySpec const liveSpec{ cfg.toggleModMask, cfg.toggleVk };
            if (liveSpec != recorderMachine.Committed())
            {
                recorderMachine = P4::KvmHotkeyRecorderMachine(liveSpec);
                if (shortcutRecorder)
                {
                    shortcutRecorder->SetShortcut(FormatKvmHotkey(liveSpec));
                }
            }
        }
        if (swapCmdCtrlToggle) swapCmdCtrlToggle->SetConfirmedValue(cfg.swapCmdCtrl, true);
        if (followFocusToggle) followFocusToggle->SetConfirmedValue(cfg.followFocusOnInputSwitch, true);
    }

    void RebuildSections(bool force)
    {
        // Reconcile emergencyReclaimedHint on peer change / disconnect / session re-open
        std::wstring const currentHostId = P4::Detail::Utf8BufferToWide(state.peerHostId);
        if (!state.peerControlConnected || currentHostId != lastPeerHostId)
        {
            emergencyReclaimedHint = false;
            lastPeerHostId = currentHostId;
        }
        else if (!wasCrossingActive && state.kvmCrossingActive)
        {
            emergencyReclaimedHint = false;
        }
        wasCrossingActive = state.kvmCrossingActive;

        SyncPersistentPrefsFromConfig();

        auto const& snap = themeRuntime.Snapshot();
        bool const effectiveReclaimed = callbacks.getKvmEmergencyReclaimed
            ? callbacks.getKvmEmergencyReclaimed()
            : emergencyReclaimedHint;
        auto const mode = P4::ResolveKvmSessionMode(state, effectiveReclaimed);
        auto const diag = P4::ProjectInputServiceDiagnostic(state);
        std::wstring const peerOs = P4::Detail::Utf8BufferToWide(state.peerOs);
        std::wstring const peerName = UITransition::Text(state.peerHostName);

        std::wstring const seqStr = std::to_wstring(snap.sequence);
        std::wstring const sessSig = seqStr
            + L"|" + std::to_wstring(static_cast<int>(mode))
            + L"|" + peerName
            + L"|" + std::to_wstring(state.kvmPollingRateHz);
        std::wstring const mapSig = seqStr + L"|" + peerOs;
        std::wstring const svcSig = seqStr
            + L"|" + std::to_wstring(static_cast<int>(diag.status))
            + L"|" + (diag.isInstalled ? L"1" : L"0")
            + L"|" + (diag.isRunning ? L"1" : L"0")
            + L"|" + (diag.isConnected ? L"1" : L"0")
            + L"|" + (diag.hasUiAccess ? L"1" : L"0")
            + L"|" + (diag.canUpdate ? L"1" : L"0");
        std::wstring const guideSig = seqStr;

        if (!force
            && sessSig == lastSessionSig
            && mapSig == lastMappingSig
            && svcSig == lastServiceSig
            && guideSig == lastGuideSig)
        {
            return;
        }

        lastSessionSig = sessSig;
        lastMappingSig = mapSig;
        lastServiceSig = svcSig;
        lastGuideSig = guideSig;

        sessionHost.Child(nullptr);
        keyMappingHost.Child(nullptr);
        inputServiceHost.Child(nullptr);
        emergencyGuideHost.Child(nullptr);

        groups.clear();
        buttons.clear();
        rows.clear();
        readouts.clear();
        notices.clear();
        texts.clear();

        double const scale = (std::isfinite(snap.environment.fontScale) && snap.environment.fontScale > 0.0)
            ? snap.environment.fontScale : 1.0;

        // =====================================================================
        // 1. Cross-Screen Session 5-State Control Card (K01 / Peer-04)
        // =====================================================================
        {
            StackPanel body;
            body.Orientation(Orientation::Vertical);
            body.Spacing(10.0);

            std::wstring reason = SessionModeDetail(mode, peerName);
            if (state.kvmPollingRateHz > 0 && state.peerControlConnected)
            {
                reason += L" \u00B7 \u5F53\u524D\u56DE\u62A5\u7387 " + std::to_wstring(state.kvmPollingRateHz) + L" Hz";
            }

            UIBase::Base09ReadoutOptions modeReadout{};
            modeReadout.label = L"\u8DE8\u5C4F\u4F1A\u8BDD\u72B6\u6001"; // 跨屏会话状态
            modeReadout.value = SessionModeLabel(mode);
            modeReadout.reason = reason;
            modeReadout.tone = SessionModeTone(mode);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(modeReadout)));
            body.Children().Append(readouts.back().Root());

            StackPanel actionRow;
            actionRow.Orientation(Orientation::Horizontal);
            actionRow.Spacing(8.0);

            bool const isActive = (mode == P4::KvmSessionMode::Open || mode == P4::KvmSessionMode::LockedCurrentScreen);
            bool const canStartOrStop = (mode != P4::KvmSessionMode::NoPeer);
            std::wstring toggleLabel = L"\u5F00\u542F\u8DE8\u5C4F"; // 开启跨屏
            if (mode == P4::KvmSessionMode::Reclaimed)
            {
                toggleLabel = L"\u6062\u590D\u8DE8\u5C4F"; // 恢复跨屏
            }
            else if (isActive)
            {
                toggleLabel = L"\u5173\u95ED\u8DE8\u5C4F"; // 关闭跨屏
            }

            UIBase::Base02ButtonOptions toggleBtn{};
            toggleBtn.label = toggleLabel;
            toggleBtn.variant = isActive ? UIBase::Base02Variant::Standard : UIBase::Base02Variant::Prominent;
            toggleBtn.selected = isActive;
            toggleBtn.enabled = canStartOrStop;
            toggleBtn.minHeight = 32.0;
            toggleBtn.accessibleName = toggleLabel;
            toggleBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                emergencyReclaimedHint = false;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ToggleKvmCrossing, 0);
                }
                RebuildSections(true);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(toggleBtn)));
            actionRow.Children().Append(buttons.back().Root());

            // Lock/Unlock current screen: enabled ONLY in Open / LockedCurrentScreen
            bool const canLock = P4::CanToggleCursorLock(mode);
            bool const isLocked = (mode == P4::KvmSessionMode::LockedCurrentScreen);
            UIBase::Base02ButtonOptions lockBtn{};
            lockBtn.label = isLocked
                ? L"\u89E3\u9501\u5F53\u524D\u5C4F"  // 解锁当前屏
                : L"\u9501\u5B9A\u5F53\u524D\u5C4F"; // 锁定当前屏
            lockBtn.variant = UIBase::Base02Variant::Outlined;
            lockBtn.selected = isLocked;
            lockBtn.enabled = canLock;
            lockBtn.minHeight = 32.0;
            lockBtn.accessibleName = lockBtn.label;
            lockBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ToggleSoftKvmCursorLock, 0);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(lockBtn)));
            actionRow.Children().Append(buttons.back().Root());

            // Local emergency reclaim button
            UIBase::Base02ButtonOptions reclaimBtn{};
            reclaimBtn.label = L"\u7D27\u6025\u6536\u56DE"; // 紧急收回
            reclaimBtn.variant = UIBase::Base02Variant::Destructive;
            reclaimBtn.enabled = isActive;
            reclaimBtn.minHeight = 32.0;
            reclaimBtn.accessibleName = L"\u672C\u5730\u7D27\u6025\u6536\u56DE\u952E\u9F20\u63A7\u5236\u6743";
            reclaimBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                emergencyReclaimedHint = true;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::ReclaimKvmCursor, 0);
                }
                RebuildSections(true);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(reclaimBtn)));
            actionRow.Children().Append(buttons.back().Root());

            body.Children().Append(actionRow);

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u8DE8\u5C4F\u952E\u9F20\u4F1A\u8BDD"; // 跨屏键鼠会话
            grpOpts.subtitle = L"\u72EC\u7ACB\u4E94\u6001\uFF1A\u65E0\u5BF9\u7AEF / \u5DF2\u5173\u95ED / \u5DF2\u5F00\u542F\u5F00\u653E / \u9501\u5B9A\u5F53\u524D\u5C4F / \u5DF2\u7D27\u6025\u6536\u56DE";
            groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
            sessionHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 2. Read-Only Key Mapping Reference Table (K04 / Peer-05)
        // =====================================================================
        {
            auto const mapRows = P4::BuildKeyMappingRows(peerOs);
            StackPanel tableBody;
            tableBody.Orientation(Orientation::Vertical);
            tableBody.Spacing(6.0);

            Grid headerRow;
            AddCol(headerRow, GridUnitType::Star, 1.0);
            AddCol(headerRow, GridUnitType::Star, 1.2);
            AddCol(headerRow, GridUnitType::Star, 2.0);
            headerRow.ColumnSpacing(8.0);

            auto makeColHeader = [&](wchar_t const* text, int col) {
                TextBlock tb;
                tb.Text(text);
                UIThemeWin::ApplyFontSpec(tb, snap.tokens.typeCaption, scale);
                tb.FontWeight(UIThemeWin::ToFontWeight(600));
                tb.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                Grid::SetColumn(tb, col);
                texts.push_back(tb);
                headerRow.Children().Append(tb);
            };
            makeColHeader(L"\u672C\u673A\u6309\u952E (Windows)", 0);
            makeColHeader(L"\u5BF9\u7AEF\u6620\u5C04", 1);
            makeColHeader(L"\u8BF4\u660E\uFF08\u53EA\u8BFB\uFF09", 2);
            tableBody.Children().Append(headerRow);

            for (size_t i = 0; i < mapRows.size(); ++i)
            {
                auto const& r = mapRows[i];
                Border rowCard;
                rowCard.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.tile")));
                rowCard.BorderBrush(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
                rowCard.BorderThickness(UIThemeWin::ToThickness(1.0));
                rowCard.CornerRadius(UIThemeWin::ToCornerRadius(8.0));
                rowCard.Padding(UIThemeWin::ToThickness(10.0, 6.0, 10.0, 6.0));

                Grid rowGrid;
                AddCol(rowGrid, GridUnitType::Star, 1.0);
                AddCol(rowGrid, GridUnitType::Star, 1.2);
                AddCol(rowGrid, GridUnitType::Star, 2.0);
                rowGrid.ColumnSpacing(8.0);

                TextBlock c0;
                c0.Text(winrt::hstring(r.localKey));
                c0.FontFamily(UIThemeWin::ToFontFamily(UITheme::FontFamily::Mono));
                c0.FontSize((std::max)(12.0, 12.0 * scale));
                c0.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
                Grid::SetColumn(c0, 0);
                texts.push_back(c0);
                rowGrid.Children().Append(c0);

                TextBlock c1;
                c1.Text(winrt::hstring(r.remoteKey));
                c1.FontFamily(UIThemeWin::ToFontFamily(UITheme::FontFamily::Mono));
                c1.FontSize((std::max)(12.0, 12.0 * scale));
                c1.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.ink")));
                Grid::SetColumn(c1, 1);
                texts.push_back(c1);
                rowGrid.Children().Append(c1);

                TextBlock c2;
                c2.Text(winrt::hstring(r.note));
                c2.TextWrapping(TextWrapping::Wrap);
                UIThemeWin::ApplyFontSpec(c2, snap.tokens.typeCaption, scale);
                c2.Foreground(UIThemeWin::ToBrush(snap.tokens.Color("color.secondary")));
                Grid::SetColumn(c2, 2);
                texts.push_back(c2);
                rowGrid.Children().Append(c2);

                rowCard.Child(rowGrid);
                tableBody.Children().Append(rowCard);
            }

            UIBase::Base01GroupOptions mapGrpOpts{};
            mapGrpOpts.title = L"\u6309\u952E\u6620\u5C04\u8BF4\u660E\uFF08\u53EA\u8BFB\uFF09";
            mapGrpOpts.subtitle = peerOs.empty()
                ? std::wstring(L"\u5F53\u524D\u6309\u540C\u6784 Windows \u89C4\u5219\u5C55\u793A\uFF0C\u8FDE\u63A5 macOS \u540E\u81EA\u52A8\u5207\u6362\u4E3A\u8DE8\u7CFB\u7EDF\u6620\u5C04\u8868")
                : (L"\u5F53\u524D\u5BF9\u7AEF\u7CFB\u7EDF\uFF1A" + peerOs + L" \u00B7 \u6620\u5C04\u8868\u4E3A\u53EA\u8BFB\u8BF4\u660E");
            groups.push_back(UIBase::CreateBase01Group(snap, tableBody, std::move(mapGrpOpts)));
            keyMappingHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 3. Elevated Input Service 8-State Diagnostic & Repair (K06 / Peer-06)
        // =====================================================================
        {
            StackPanel svcBody;
            svcBody.Orientation(Orientation::Vertical);
            svcBody.Spacing(10.0);

            std::wstring detail = diag.actionHint;
            if (diag.hasUiAccess)
            {
                detail += L" \u00B7 UIAccess \u5DF2\u5C31\u7EEA";
            }

            UIBase::Base09ReadoutOptions svcReadout{};
            svcReadout.label = L"\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1\uFF08MiDisplayInputService\uFF09";
            svcReadout.value = diag.statusLabel;
            svcReadout.reason = detail;
            svcReadout.tone = ServiceStatusTone(diag.status);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(svcReadout)));
            svcBody.Children().Append(readouts.back().Root());

            if (diag.status == P4::InputServiceStatus::UipiBlocked ||
                diag.status == P4::InputServiceStatus::UpdateRequired)
            {
                UIBase::Base10NoticeOptions warn{};
                warn.kind = UIBase::Base10NoticeKind::Recoverable;
                warn.title = diag.statusLabel;
                warn.reason = diag.actionHint;
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(warn)));
                svcBody.Children().Append(notices.back().Root());
            }

            StackPanel svcActions;
            svcActions.Orientation(Orientation::Horizontal);
            svcActions.Spacing(8.0);

            bool const serviceActive = diag.isInstalled && diag.isRunning && diag.isConnected;
            UIBase::Base02ButtonOptions enableBtn{};
            enableBtn.label = diag.isBusy
                ? L"\u5904\u7406\u4E2D\u2026"
                : (serviceActive
                    ? L"\u505C\u7528\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1"
                    : L"\u542F\u7528\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1");
            enableBtn.variant = serviceActive ? UIBase::Base02Variant::Outlined : UIBase::Base02Variant::Prominent;
            enableBtn.enabled = !diag.isBusy;
            enableBtn.busy = diag.isBusy;
            enableBtn.minHeight = 32.0;
            enableBtn.accessibleName = enableBtn.label;
            int const nextEnableVal = serviceActive ? 0 : 1;
            enableBtn.onClick = [this, alive = aliveFlag, nextEnableVal] {
                if (!alive || !*alive) return;
                if (callbacks.postCommand)
                {
                    callbacks.postCommand(TP::Command::SetInputServiceEnabled, nextEnableVal);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(enableBtn)));
            svcActions.Children().Append(buttons.back().Root());

            if (diag.canUpdate)
            {
                UIBase::Base02ButtonOptions updBtn{};
                updBtn.label = (diag.status == P4::InputServiceStatus::UpdateRequired)
                    ? L"\u7ACB\u5373\u66F4\u65B0\u670D\u52A1"
                    : L"\u66F4\u65B0\u670D\u52A1";
                updBtn.variant = (diag.status == P4::InputServiceStatus::UpdateRequired)
                    ? UIBase::Base02Variant::Prominent
                    : UIBase::Base02Variant::Standard;
                updBtn.enabled = !diag.isBusy;
                updBtn.minHeight = 32.0;
                updBtn.accessibleName = L"\u66F4\u65B0\u7CFB\u7EDF\u8F93\u5165\u670D\u52A1";
                updBtn.onClick = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::UpdateInputService, 0);
                    }
                };
                buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(updBtn)));
                svcActions.Children().Append(buttons.back().Root());
            }

            svcBody.Children().Append(svcActions);

            UIBase::Base01GroupOptions svcGrpOpts{};
            svcGrpOpts.title = L"\u9AD8\u6743\u9650\u8F93\u5165\u670D\u52A1\u8BCA\u65AD"; // 高权限输入服务诊断
            svcGrpOpts.subtitle = L"\u72EC\u7ACB\u4E8E\u5BF9\u7AEF\u914D\u5BF9\u72B6\u6001\uFF0C\u7528\u4E8E\u5728\u8BBE\u5907\u7BA1\u7406\u5668\u3001UAC \u4E0E\u7BA1\u7406\u5458\u7A97\u53E3\u4E2D\u4FDD\u6301\u8DE8\u5C4F\u952E\u9F20\u53EF\u7528";
            groups.push_back(UIBase::CreateBase01Group(snap, svcBody, std::move(svcGrpOpts)));
            inputServiceHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 4. Emergency Reclaim & Edge Feedback Reference (K07 / K08)
        // =====================================================================
        {
            StackPanel guideBody;
            guideBody.Orientation(Orientation::Vertical);
            guideBody.Spacing(6.0);

            UIBase::Base03RowOptions escRow{};
            escRow.title = L"\u5168\u5C40\u7D27\u6025\u6536\u56DE\uFF1A800ms \u5185\u4E09\u6B21\u72EC\u7ACB\u8FDE\u6309 Esc";
            escRow.summary = L"\u957F\u6309\u81EA\u52A8\u91CD\u590D\u4E0D\u8BEF\u89E6\uFF0C\u65E0\u8BBA\u662F\u5426\u5904\u4E8E\u5FEB\u6377\u952E\u5F55\u5236\u6216\u5F39\u5C42\u4E2D\u5747\u4F18\u5148\u6536\u56DE\u952E\u9F20\u63A7\u5236\u6743\u3002";
            escRow.iconGlyph = L"\uE7BA";
            escRow.mode = UIBase::Base03Mode::ReadOnly;
            escRow.showSeparator = true;
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(escRow)));
            guideBody.Children().Append(rows.back().Root());

            UIBase::Base03RowOptions edgeRow{};
            edgeRow.title = L"\u8FD1\u8FB9\u8F89\u5149\u4E0E\u8DE8\u673A\u62D6\u62FD\u968F\u884C\u5FBD\u6807";
            edgeRow.summary = L"\u70B9\u51FB\u7A7F\u900F\uFF08WS_EX_TRANSPARENT | WS_EX_NOACTIVATE\uFF09\uFF0C\u4EC5\u5728\u5149\u6807\u903C\u8FD1\u53EF\u7A7F\u8D8A\u63A5\u7F1D\u6216\u62D6\u62FD\u6587\u4EF6\u65F6\u6309\u9700\u663E\u793A\uFF0C\u4E0D\u62A2\u7126\u70B9\u4E14\u4E0D\u62E6\u622A OLE \u62D6\u653E\u3002";
            edgeRow.iconGlyph = L"\uE8B0";
            edgeRow.mode = UIBase::Base03Mode::ReadOnly;
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(edgeRow)));
            guideBody.Children().Append(rows.back().Root());

            UIBase::Base01GroupOptions guideGrpOpts{};
            guideGrpOpts.title = L"\u7D27\u6025\u6536\u56DE\u4E0E\u8FB9\u7F18\u53CD\u9988\u8BF4\u660E";
            groups.push_back(UIBase::CreateBase01Group(snap, guideBody, std::move(guideGrpOpts)));
            emergencyGuideHost.Child(groups.back().Root());
        }
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (hotkeyPrefsGroup) hotkeyPrefsGroup->ApplySnapshot(snap);
        if (shortcutRecorder) shortcutRecorder->ApplySnapshot(snap);
        if (swapCmdCtrlToggle) swapCmdCtrlToggle->ApplySnapshot(snap);
        if (followFocusToggle) followFocusToggle->ApplySnapshot(snap);
        for (auto& r : persistentRows) r.ApplySnapshot(snap);
        RebuildSections(true);
    }
};

UIP4KvmPage::UIP4KvmPage(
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

UIP4KvmPage::~UIP4KvmPage()
{
    if (m_alive) *m_alive = false;
    if (m_impl)
    {
        m_impl->recorderMachine.CancelOnPageLeave();
        m_impl->SetHotkeysSuspended(false);
    }
}

void UIP4KvmPage::Present(bool force)
{
    if (!m_impl) return;
    m_impl->RebuildSections(force);
}

void UIP4KvmPage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}

bool UIP4KvmPage::IsRecordingHotkey() const
{
    return m_impl && m_impl->recorderMachine.IsRecording();
}

bool UIP4KvmPage::HandleRecorderKeyDown(uint16_t vk, uint32_t modMask, bool isAutoRepeat)
{
    if (!m_impl || !m_impl->recorderMachine.IsRecording()) return false;
    if (isAutoRepeat) return true;
    if (vk == P4::kVkEscape)
    {
        CancelRecording();
        return true;
    }
    if (P4::Detail::IsModifierVirtualKey(vk)) return true;
    m_impl->HandleCapturedHotkey(vk, modMask);
    return true;
}

void UIP4KvmPage::CancelRecording()
{
    if (!m_impl) return;
    bool const wasRecording = m_impl->recorderMachine.IsRecording();
    m_impl->recorderMachine.CancelOnPageLeave();
    if (m_impl->shortcutRecorder)
    {
        m_impl->shortcutRecorder->CancelRecording();
        m_impl->shortcutRecorder->SetShortcut(FormatKvmHotkey(m_impl->recorderMachine.Committed()));
    }
    m_impl->SetHotkeysSuspended(false);
    if (wasRecording)
    {
        m_impl->RebuildSections(true);
    }
}

void UIP4KvmPage::MarkEmergencyReclaimed()
{
    if (!m_impl) return;
    CancelRecording();
    m_impl->emergencyReclaimedHint = true;
    m_impl->RebuildSections(true);
}
