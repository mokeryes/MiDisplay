#pragma once

// WinUI 3 Theme Runtime for P3 Shell (used ONLY inside the --ui process).
// NEVER include this header in TrayHost.cpp!
// Strictly read-only on startup: ZERO registry writes, in-memory preview override only.
//
// Static compatibility target: MSVC /std:c++20 /EHsc /permissive- /utf-8 /W4.

#ifdef _WIN32

#include "TrayProtocol.h"
#include "UIP3ShellModel.h"
#include "UIThemeEngine.h"
#include "UIThemeRecord.h"
#include "UIThemeWinAdapter.h"
#include "UITransition.h"
#include "UiTheme.h"
#include "Util.h"

#include <dwmapi.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class UIP3ThemeRuntime
{
public:
    struct PrepareResult
    {
        uint64_t sessionId{ 0 };
        uint64_t sequence{ 0 };
        bool ok{ false };
        bool waitingSafePoint{ false };
        std::string errorCategory{};
    };

    explicit UIP3ThemeRuntime(UITransition::Policy const& policy = {})
        : m_policy(policy)
        , m_coordinator(DetectWindowsEnvironment(), nullptr)
    {
        m_catalogDefs.emplace("liquid-glass", UITheme::BuiltinLiquidGlassDefinition());
        m_catalogDefs.emplace("hybrid-neumorphism", UITheme::BuiltinHybridNeumorphismDefinition());

        LoadBundledThemesNextToExecutable();

        // Strictly read-only: NEVER write to Registry from the UI process (TrayHost owns writes).
        m_persistedRecord = UITransition::ThemePreferences::Read();

        std::wstring const envThemeId = ReadEnvString(L"MIDISPLAY_UI_THEME_ID");
        std::wstring const envAppearance = ReadEnvString(L"MIDISPLAY_UI_APPEARANCE");
        m_previewOverride = UIP3Shell::ResolvePreviewOverride(envThemeId, envAppearance, m_policy);

        ApplyInitialSelectionInMemory();

        UIP3Shell::ThemePreviewOverride initOv{};
        initOv.themeId = ActiveThemeId();
        initOv.appearance = ActiveAppearance();
        initOv.isPreviewInjected = m_previewOverride.isPreviewInjected;
        m_centerState = UIP3Shell::ThemeCenterSkeletonState::Create(
            initOv, {}, /*protocolSupportsLiveTheme=*/false, m_previewOverride.isPreviewInjected);
    }

    ~UIP3ThemeRuntime()
    {
        m_observers.clear();
        m_onSafePointReached = nullptr;
    }

    UIP3ThemeRuntime(UIP3ThemeRuntime const&) = delete;
    UIP3ThemeRuntime& operator=(UIP3ThemeRuntime const&) = delete;

    UITheme::ThemeSnapshot const& Snapshot() const noexcept
    {
        return m_coordinator.Active();
    }

    UITheme::Environment const& Environment() const noexcept
    {
        return m_coordinator.CurrentEnvironment();
    }

    UiPalette Palette() const
    {
        return UIThemeWin::ToUiPalette(Snapshot());
    }

    std::wstring ActiveThemeId() const
    {
        return Util::Utf8ToWide(Snapshot().themeId);
    }

    std::wstring ActiveThemeDisplayName() const
    {
        auto const& id = Snapshot().themeId;
        if (id == "liquid-glass")
        {
            return L"Liquid Glass";
        }
        if (id == "hybrid-neumorphism")
        {
            return L"Hybrid Neumorphism";
        }
        return Util::Utf8ToWide(id);
    }

    UITheme::AppearanceMode ActiveAppearance() const noexcept
    {
        return m_coordinator.Selection().appearance;
    }

    bool IsPreviewOverrideActive() const noexcept
    {
        return m_previewOverride.isPreviewInjected;
    }

    UIP3Shell::ThemePreviewOverride const& PreviewOverride() const noexcept
    {
        return m_previewOverride;
    }

    int LoadedBundlePackCount() const noexcept
    {
        return m_loadedBundlePackCount;
    }

    bool RefreshEnvironment()
    {
        UITheme::Environment const next = DetectWindowsEnvironment();
        if (next == m_coordinator.CurrentEnvironment())
        {
            return false;
        }
        uint64_t const beforeSeq = m_coordinator.Active().sequence;
        m_coordinator.UpdateEnvironment(next);
        return m_coordinator.Active().sequence != beforeSeq;
    }

    // Reference-counted & named-token safe-point guard (COMPONENTS.md §4.2, TH06).
    void BeginInteraction(std::string_view token = {})
    {
        m_coordinator.BeginInteraction(token);
    }

    void EndInteraction(std::string_view token = {})
    {
        bool const wasActive = m_coordinator.IsInteractionActive();
        uint64_t const beforeSeq = m_coordinator.Active().sequence;
        auto const outcome = m_coordinator.EndInteraction(token);
        bool const nowActive = m_coordinator.IsInteractionActive();
        if ((outcome.has_value() && outcome->status == UITheme::SwitchStatus::Committed)
            || m_coordinator.Active().sequence != beforeSeq)
        {
            NotifyThemeObservers();
        }
        if (wasActive && !nowActive && m_onSafePointReached)
        {
            m_onSafePointReached();
        }
    }

    void ClearAllInteractions()
    {
        bool const wasActive = m_coordinator.IsInteractionActive();
        uint64_t const beforeSeq = m_coordinator.Active().sequence;
        auto const outcome = m_coordinator.ClearAllInteractions();
        if ((outcome.has_value() && outcome->status == UITheme::SwitchStatus::Committed)
            || m_coordinator.Active().sequence != beforeSeq)
        {
            NotifyThemeObservers();
        }
        if (wasActive && !m_coordinator.IsInteractionActive() && m_onSafePointReached)
        {
            m_onSafePointReached();
        }
    }

    bool IsInteractionActive() const noexcept
    {
        return m_coordinator.IsInteractionActive();
    }

    void SetOnSafePointReached(std::function<void()> cb)
    {
        m_onSafePointReached = std::move(cb);
    }

    uint64_t AddObserver(std::function<void()> cb)
    {
        if (!cb) return 0;
        uint64_t const token = ++m_nextObserverToken;
        m_observers.emplace(token, std::move(cb));
        return token;
    }

    void RemoveObserver(uint64_t token)
    {
        if (token == 0) return;
        m_observers.erase(token);
    }

    void ClearObservers()
    {
        m_observers.clear();
    }

    void NotifyThemeObservers()
    {
        if (m_notifyingObservers) return;
        m_notifyingObservers = true;
        struct Guard { bool& flag; ~Guard() { flag = false; } } guard{ m_notifyingObservers };

        // Snapshot (token) order per D10 to prevent re-entrancy or invalidated iterators.
        std::vector<uint64_t> tokens;
        tokens.reserve(m_observers.size());
        for (auto const& [tok, _] : m_observers)
        {
            tokens.push_back(tok);
        }
        for (uint64_t tok : tokens)
        {
            auto it = m_observers.find(tok);
            if (it == m_observers.end() || !it->second) continue;
            auto cb = it->second;
            cb();
        }
    }

    // Isolated preview (zero persistence, zero IPC, independent preview sequence).
    bool OpenPreview(std::string_view themeId, UITheme::ResolvedMode mode)
    {
        if (!m_coordinator.OpenPreview(themeId, mode))
        {
            return false;
        }
        std::wstring const tidW = Util::Utf8ToWide(std::string(themeId));
        std::wstring verW = L"1.0.0";
        if (auto const& pv = m_coordinator.Preview(); pv.has_value())
        {
            verW = Util::Utf8ToWide(pv->snapshot.version.ToString());
        }
        return m_centerState.OpenPreview(tidW, mode, {}, verW);
    }

    bool SetPreviewMode(UITheme::ResolvedMode mode)
    {
        if (!m_coordinator.SetPreviewMode(mode))
        {
            return false;
        }
        m_centerState.SetPreviewMode(mode);
        return true;
    }

    void ClosePreview()
    {
        m_coordinator.ClosePreview();
        m_centerState.ClosePreview();
    }

    std::optional<UITheme::ThemeSnapshot> PreviewSnapshot() const
    {
        if (auto const& pv = m_coordinator.Preview(); pv.has_value())
        {
            return pv->snapshot;
        }
        return std::nullopt;
    }

    bool HasActivePreview() const noexcept
    {
        return m_coordinator.Preview().has_value() && m_centerState.previewState.isOpen;
    }

    UITheme::ThemeSnapshot ResolveCatalogPreviewSnapshot(
        std::string_view themeId,
        UITheme::ResolvedMode mode) const
    {
        auto const app = (mode == UITheme::ResolvedMode::Dark)
            ? UITheme::AppearanceMode::Dark
            : UITheme::AppearanceMode::Light;
        if (auto it = m_catalogDefs.find(themeId); it != m_catalogDefs.end())
        {
            return UITheme::Resolve(it->second, app, Environment(), 0u);
        }
        return Snapshot();
    }

    // Authoritative TrayHost ThemePhasePayload handlers (P5).
    void HandleHostSync(TrayProtocol::ThemePhasePayload const& p)
    {
        m_hostSessionId = p.sessionId;
        m_hostSequence = p.sequence;
        m_hostSynced = true;
        bool const liveAllowed = (p.flags & TrayProtocol::ThemePhaseFlagLiveSwitchingAllowed) != 0u;
        bool const isFallback = (p.flags & TrayProtocol::ThemePhaseFlagIsRestoreFallback) != 0u;
        m_waitingHostSafePoint = (p.flags & TrayProtocol::ThemePhaseFlagWaitingHostSafePoint) != 0u;
        m_liveSwitchingAllowed = liveAllowed && !m_previewOverride.isPreviewInjected;
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();

        std::string const themeId = TrayProtocol::ReadUtf8Fixed(p.themeId);
        auto const appOpt = UITheme::AppearanceModeFromString(TrayProtocol::DecodeThemeAppearanceCode(p.appearance));
        UITheme::AppearanceMode const app = appOpt.value_or(UITheme::AppearanceMode::System);

        if (!m_previewOverride.isPreviewInjected)
        {
            m_coordinator.CancelPending();
            if (isFallback && !m_coordinator.HasTheme(themeId))
            {
                m_coordinator.ActivateMinimalFallback();
            }
            else if (m_coordinator.HasTheme(themeId))
            {
                m_coordinator.Apply(UITheme::ThemeSelection{ themeId, app });
            }
        }

        m_centerState.OnAuthoritativeSync(
            p.sequence,
            ActiveThemeId(),
            ActiveAppearance(),
            liveAllowed,
            m_previewOverride.isPreviewInjected);

        std::string const noticeUtf8 = TrayProtocol::ReadUtf8Fixed(p.messageUtf8);
        m_centerState.SetStartupFallbackNotice(Util::Utf8ToWide(noticeUtf8));

        NotifyThemeObservers();
    }

    PrepareResult HandleHostPrepare(TrayProtocol::ThemePhasePayload const& p)
    {
        if (m_hostSessionId != 0 && p.sessionId != m_hostSessionId)
        {
            return PrepareResult{ p.sessionId, p.sequence, false, false, "stale_session" };
        }
        m_hostSessionId = p.sessionId;
        m_waitingHostSafePoint = (p.flags & TrayProtocol::ThemePhaseFlagWaitingHostSafePoint) != 0u;

        std::string const themeId = TrayProtocol::ReadUtf8Fixed(p.themeId);
        std::string const version = TrayProtocol::ReadUtf8Fixed(p.version);
        auto const appOpt = UITheme::AppearanceModeFromString(TrayProtocol::DecodeThemeAppearanceCode(p.appearance));
        if (!appOpt.has_value())
        {
            return PrepareResult{ p.sessionId, p.sequence, false, false, "invalid_appearance" };
        }
        if (!m_coordinator.HasTheme(themeId))
        {
            return PrepareResult{ p.sessionId, p.sequence, false, false, "theme_not_found" };
        }

        m_centerState.pendingThemeId = Util::Utf8ToWide(themeId);
        m_centerState.pendingAppearance = *appOpt;
        m_centerState.isPreparing = true;
        m_centerState.isWaitingSafePoint = false;
        m_centerState.canCancelPending = true;
        m_centerState.deferredMessage.clear();
        m_centerState.lastError.clear();
        m_centerState.retryThemeId.clear();

        if (IsInteractionActive())
        {
            m_deferredPrepare = DeferredPrepare{ p.sessionId, p.sequence, themeId, version, *appOpt };
            m_preparedCandidate.reset();
            m_centerState.MarkWaitingSafePoint();
            NotifyThemeObservers();
            return PrepareResult{ p.sessionId, p.sequence, true, true, {} };
        }

        m_deferredPrepare.reset();
        auto const prep = m_coordinator.PrepareSwitch(UITheme::ThemeSelection{ themeId, *appOpt });
        if (!prep.ok)
        {
            m_preparedCandidate.reset();
            return PrepareResult{
                p.sessionId,
                p.sequence,
                false,
                false,
                prep.error ? prep.error->category : "prepare_failed"
            };
        }

        m_preparedCandidate = DeferredPrepare{ p.sessionId, p.sequence, themeId, version, *appOpt };
        if (m_waitingHostSafePoint)
        {
            m_centerState.MarkWaitingSafePoint();
        }
        NotifyThemeObservers();
        return PrepareResult{ p.sessionId, p.sequence, true, false, {} };
    }

    std::optional<PrepareResult> CompleteDeferredPrepareIfReady()
    {
        if (!m_deferredPrepare.has_value() || IsInteractionActive())
        {
            return std::nullopt;
        }
        DeferredPrepare dp = std::move(*m_deferredPrepare);
        m_deferredPrepare.reset();

        auto const prep = m_coordinator.PrepareSwitch(UITheme::ThemeSelection{ dp.themeId, dp.appearance });
        if (!prep.ok)
        {
            m_preparedCandidate.reset();
            return PrepareResult{
                dp.sessionId,
                dp.sequence,
                false,
                false,
                prep.error ? prep.error->category : "prepare_failed"
            };
        }

        m_preparedCandidate = dp;
        if (!m_waitingHostSafePoint)
        {
            m_centerState.isWaitingSafePoint = false;
            m_centerState.deferredMessage.clear();
        }
        NotifyThemeObservers();
        return PrepareResult{ dp.sessionId, dp.sequence, true, false, {} };
    }

    bool HandleHostCommit(TrayProtocol::ThemePhasePayload const& p)
    {
        if (m_hostSessionId != 0 && p.sessionId != m_hostSessionId)
        {
            return false;
        }
        if (IsInteractionActive())
        {
            return false;
        }

        m_hostSessionId = p.sessionId;
        m_hostSequence = p.sequence;
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();
        m_waitingHostSafePoint = false;

        std::string const themeId = TrayProtocol::ReadUtf8Fixed(p.themeId);
        auto const appOpt = UITheme::AppearanceModeFromString(TrayProtocol::DecodeThemeAppearanceCode(p.appearance));
        if (!appOpt.has_value() || !m_coordinator.HasTheme(themeId))
        {
            return false;
        }

        UITheme::SwitchOutcome outcome{};
        if (auto const& pend = m_coordinator.Pending();
            pend.has_value()
            && pend->selection.themeId == themeId
            && pend->selection.appearance == *appOpt)
        {
            outcome = m_coordinator.CommitPrepared(pend->sequence);
        }
        else
        {
            m_coordinator.CancelPending();
            outcome = m_coordinator.Apply(UITheme::ThemeSelection{ themeId, *appOpt });
        }

        if (outcome.status != UITheme::SwitchStatus::Committed && outcome.status != UITheme::SwitchStatus::NoOp)
        {
            return false;
        }

        // Do not emit "applied" announcement yet; wait for Host Confirmed(persisted=true) per TH12.
        m_centerState.OnSwitchConfirmed(p.sequence, Util::Utf8ToWide(themeId), *appOpt, /*persisted=*/false);
        NotifyThemeObservers();
        return true;
    }

    void HandleHostConfirmed(TrayProtocol::ThemePhasePayload const& p)
    {
        if (m_hostSessionId != 0 && p.sessionId != m_hostSessionId) return;
        m_hostSessionId = p.sessionId;
        m_hostSequence = (std::max)(m_hostSequence, p.sequence);
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();
        m_waitingHostSafePoint = false;

        std::string const themeId = TrayProtocol::ReadUtf8Fixed(p.themeId);
        auto const appOpt = UITheme::AppearanceModeFromString(TrayProtocol::DecodeThemeAppearanceCode(p.appearance));
        UITheme::AppearanceMode const app = appOpt.value_or(UITheme::AppearanceMode::System);
        bool const persisted = (p.flags & TrayProtocol::ThemePhaseFlagPersisted) != 0u;

        m_coordinator.CancelPending();
        if (!m_previewOverride.isPreviewInjected
            && !IsInteractionActive()
            && m_coordinator.HasTheme(themeId)
            && (m_coordinator.Active().themeId != themeId || m_coordinator.Selection().appearance != app))
        {
            m_coordinator.Apply(UITheme::ThemeSelection{ themeId, app });
        }

        m_centerState.OnSwitchConfirmed(p.sequence, Util::Utf8ToWide(themeId), app, persisted);
        NotifyThemeObservers();
    }

    void HandleHostRollback(TrayProtocol::ThemePhasePayload const& p)
    {
        if (m_hostSessionId != 0 && p.sessionId != m_hostSessionId) return;
        m_hostSessionId = p.sessionId;
        m_hostSequence = (std::max)(m_hostSequence, p.sequence);
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();
        m_waitingHostSafePoint = false;

        std::wstring const failedTargetId = !m_centerState.pendingThemeId.empty()
            ? m_centerState.pendingThemeId
            : Util::Utf8ToWide(TrayProtocol::ReadUtf8Fixed(p.themeId));

        std::string const themeId = TrayProtocol::ReadUtf8Fixed(p.themeId);
        auto const appOpt = UITheme::AppearanceModeFromString(TrayProtocol::DecodeThemeAppearanceCode(p.appearance));
        UITheme::AppearanceMode const app = appOpt.value_or(UITheme::AppearanceMode::System);
        bool const isFallback = (p.flags & TrayProtocol::ThemePhaseFlagIsRestoreFallback) != 0u;

        m_coordinator.CancelPending();
        if (!m_previewOverride.isPreviewInjected && !IsInteractionActive())
        {
            if (isFallback && !m_coordinator.HasTheme(themeId))
            {
                m_coordinator.ActivateMinimalFallback();
            }
            else if (m_coordinator.HasTheme(themeId))
            {
                m_coordinator.Apply(UITheme::ThemeSelection{ themeId, app });
            }
        }

        m_centerState.activeThemeId = ActiveThemeId();
        m_centerState.activeAppearance = ActiveAppearance();

        std::string const msgUtf8 = TrayProtocol::ReadUtf8Fixed(p.messageUtf8);
        std::wstring errText = Util::Utf8ToWide(msgUtf8);
        if (errText.empty())
        {
            errText = L"\u4E3B\u9898\u5207\u6362\u672A\u5B8C\u6210\uFF0C\u5DF2\u4FDD\u6301\u5F53\u524D\u4E3B\u9898"; // 主题切换未完成，已保持当前主题
        }
        m_centerState.OnSwitchFailed(failedTargetId, std::move(errText));
        NotifyThemeObservers();
    }

    bool IsHostSynced() const noexcept { return m_hostSynced; }

    bool IsLiveSwitchingEnabled() const noexcept
    {
        return m_hostSynced && m_liveSwitchingAllowed && !m_previewOverride.isPreviewInjected;
    }

    uint64_t HostSessionId() const noexcept { return m_hostSessionId; }

    bool HasPendingThemeSwitch() const noexcept
    {
        return m_centerState.isPreparing
            || m_centerState.isWaitingSafePoint
            || !m_centerState.pendingThemeId.empty()
            || m_deferredPrepare.has_value();
    }

    uint64_t AnnouncementSequence() const noexcept { return m_centerState.announcementSequence; }

    std::wstring const& AnnouncementText() const noexcept { return m_centerState.announcementText; }

    bool PrepareOptimisticRequest(std::wstring_view themeId, UITheme::AppearanceMode appearance)
    {
        m_centerState.SetLiveSwitchingHandshake(m_hostSynced && m_liveSwitchingAllowed, m_previewOverride.isPreviewInjected);
        return m_centerState.RequestApplyTheme(themeId, appearance);
    }

    bool PrepareOptimisticRestoreDefault()
    {
        m_centerState.SetLiveSwitchingHandshake(m_hostSynced && m_liveSwitchingAllowed, m_previewOverride.isPreviewInjected);
        return m_centerState.RequestRestoreDefault();
    }

    void FailOptimisticRequest(std::wstring_view failedThemeId, std::wstring errorText)
    {
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();
        m_coordinator.CancelPending();
        m_centerState.OnSwitchFailed(failedThemeId, std::move(errorText));
        NotifyThemeObservers();
    }

    bool PrepareOptimisticCancel()
    {
        m_deferredPrepare.reset();
        m_preparedCandidate.reset();
        m_coordinator.CancelPending();
        return m_centerState.CancelPendingSwitch();
    }

    UIP3Shell::ThemeCenterSkeletonState BuildThemeCenterState(
        UIP3Shell::ModuleVisibilityPrefs const& prefs) const
    {
        UIP3Shell::ThemeCenterSkeletonState state = m_centerState;
        state.liveSwitchingEnabled = IsLiveSwitchingEnabled();
        state.registryWritePermitted = false;
        state.activeThemeId = ActiveThemeId();
        state.activeAppearance = ActiveAppearance();
        state.isPreviewInjected = m_previewOverride.isPreviewInjected;
        state.moduleVisibility = prefs;
        state.RefreshCanRestoreDefault();
        return state;
    }

    UIP3Shell::ThemeCenterSkeletonState BuildSkeletonState(
        UIP3Shell::ModuleVisibilityPrefs const& prefs) const
    {
        return BuildThemeCenterState(prefs);
    }

    static UITheme::Environment DetectWindowsEnvironment()
    {
        UITheme::Environment env{};
        env.systemMode = Ui::SystemUsesLightTheme()
            ? UITheme::ResolvedMode::Light
            : UITheme::ResolvedMode::Dark;
        env.highContrast = Ui::SystemHighContrast();
        env.reduceTransparency = DetectReduceTransparency();
        env.reduceMotion = DetectReduceMotion();
        env.supportsGlass = DetectDwmGlassSupport();
        env.fontScale = 1.0;

        try
        {
            winrt::Windows::UI::ViewManagement::UISettings uiSettings;
            auto const bg = uiSettings.GetColorValue(
                winrt::Windows::UI::ViewManagement::UIColorType::Background);
            double const luma = 0.2126 * static_cast<double>(bg.R)
                + 0.7152 * static_cast<double>(bg.G)
                + 0.0722 * static_cast<double>(bg.B);
            env.systemMode = (luma < 128.0)
                ? UITheme::ResolvedMode::Dark
                : UITheme::ResolvedMode::Light;

            if (!uiSettings.AnimationsEnabled())
            {
                env.reduceMotion = true;
            }

            double const scale = uiSettings.TextScaleFactor();
            if (std::isfinite(scale) && scale > 0.0)
            {
                env.fontScale = (std::max)(0.8, (std::min)(2.0, scale));
            }
        }
        catch (...)
        {
            // WinRT UISettings unavailable in headless/restricted session; keep Win32 fallback.
        }

        try
        {
            winrt::Windows::UI::ViewManagement::AccessibilitySettings a11y;
            if (a11y.HighContrast())
            {
                env.highContrast = true;
            }
        }
        catch (...)
        {
        }

        return env;
    }

private:
    static std::wstring ReadEnvString(wchar_t const* name)
    {
        wchar_t buffer[128]{};
        DWORD const len = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
        if (len == 0 || len >= std::size(buffer))
        {
            return {};
        }
        return Util::Trim(std::wstring(buffer, len));
    }

    static bool DetectReduceTransparency() noexcept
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
            return enableTransparency == 0;
        }
        return false;
    }

    static bool DetectReduceMotion() noexcept
    {
        BOOL clientAnimations = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &clientAnimations, 0) != FALSE)
        {
            return clientAnimations == FALSE;
        }
        return false;
    }

    static bool DetectDwmGlassSupport() noexcept
    {
        BOOL compositionEnabled = TRUE;
        if (SUCCEEDED(DwmIsCompositionEnabled(&compositionEnabled)))
        {
            return compositionEnabled != FALSE;
        }
        return true;
    }

    void LoadBundledThemesNextToExecutable()
    {
        m_themesDirectory = Util::JoinPath(Util::ExeDirectory(), L"themes");
        std::error_code ec;
        std::filesystem::path const root(m_themesDirectory);
        if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec))
        {
            return;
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

            // liquid-glass baseline is compiled in; allow bundled updates for hybrid-neumorphism / extras.
            if (validated.definition->id != "liquid-glass")
            {
                if (m_coordinator.RegisterThemeDefinition(*validated.definition))
                {
                    m_catalogDefs[validated.definition->id] = *validated.definition;
                    ++m_loadedBundlePackCount;
                }
            }
            else
            {
                ++m_loadedBundlePackCount;
            }
        }
    }

    void ApplyInitialSelectionInMemory()
    {
        // Priority 1: explicit P3 preview override env vars / policy.candidate (in-memory only).
        if (m_previewOverride.isPreviewInjected)
        {
            std::string const themeId = Util::WideToUtf8(m_previewOverride.themeId);
            if (m_coordinator.HasTheme(themeId))
            {
                m_coordinator.Apply(UITheme::ThemeSelection{ themeId, m_previewOverride.appearance });
                return;
            }
        }

        // Priority 2: read-only persisted ThemeRecord if valid and available in catalog.
        if (m_persistedRecord.has_value())
        {
            std::string const savedId = Util::WideToUtf8(m_persistedRecord->active.themeId);
            auto const savedApp = UIP3Shell::ParseKnownAppearance(m_persistedRecord->active.appearance);
            if (m_coordinator.HasTheme(savedId))
            {
                m_coordinator.Apply(UITheme::ThemeSelection{
                    savedId,
                    savedApp.value_or(UITheme::AppearanceMode::System)
                });
                return;
            }
        }

        // Default: built-in liquid-glass + system.
        m_coordinator.Apply(UITheme::ThemeSelection{ "liquid-glass", UITheme::AppearanceMode::System });
    }

    struct DeferredPrepare
    {
        uint64_t sessionId{ 0 };
        uint64_t sequence{ 0 };
        std::string themeId;
        std::string version;
        UITheme::AppearanceMode appearance{ UITheme::AppearanceMode::System };
    };

    UITransition::Policy m_policy{};
    UITheme::Coordinator m_coordinator;
    std::map<std::string, UITheme::ThemeDefinition, std::less<>> m_catalogDefs;
    std::optional<UITransition::ThemeRecord> m_persistedRecord{};
    UIP3Shell::ThemePreviewOverride m_previewOverride{};
    std::wstring m_themesDirectory;
    int m_loadedBundlePackCount{ 0 };

    uint64_t m_hostSessionId{ 0 };
    uint64_t m_hostSequence{ 0 };
    bool m_hostSynced{ false };
    bool m_liveSwitchingAllowed{ false };
    bool m_waitingHostSafePoint{ false };
    std::optional<DeferredPrepare> m_deferredPrepare{};
    std::optional<DeferredPrepare> m_preparedCandidate{};
    UIP3Shell::ThemeCenterSkeletonState m_centerState{};

    std::function<void()> m_onSafePointReached;
    std::map<uint64_t, std::function<void()>> m_observers;
    uint64_t m_nextObserverToken{ 0 };
    bool m_notifyingObservers{ false };
};

#endif // _WIN32
