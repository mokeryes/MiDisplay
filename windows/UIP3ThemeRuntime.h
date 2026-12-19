#pragma once

// WinUI 3 Theme Runtime for P3 Shell (used ONLY inside the --ui process).
// NEVER include this header in TrayHost.cpp!
// Strictly read-only on startup: ZERO registry writes, in-memory preview override only.
//
// Static compatibility target: MSVC /std:c++20 /EHsc /permissive- /utf-8 /W4.

#ifdef _WIN32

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
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

class UIP3ThemeRuntime
{
public:
    explicit UIP3ThemeRuntime(UITransition::Policy const& policy = {})
        : m_policy(policy)
        , m_coordinator(DetectWindowsEnvironment(), nullptr)
    {
        LoadBundledThemesNextToExecutable();

        // Strictly read-only: NEVER write to Registry in P3.
        m_persistedRecord = UITransition::ThemePreferences::Read();

        std::wstring const envThemeId = ReadEnvString(L"MIDISPLAY_UI_THEME_ID");
        std::wstring const envAppearance = ReadEnvString(L"MIDISPLAY_UI_APPEARANCE");
        m_previewOverride = UIP3Shell::ResolvePreviewOverride(envThemeId, envAppearance, m_policy);

        ApplyInitialSelectionInMemory();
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
        m_coordinator.UpdateEnvironment(next);
        return true;
    }

    void BeginInteraction()
    {
        m_coordinator.SetInteractionActive(true);
    }

    void EndInteraction()
    {
        m_coordinator.SetInteractionActive(false);
    }

    bool IsInteractionActive() const noexcept
    {
        return m_coordinator.IsInteractionActive();
    }

    UIP3Shell::ThemeCenterSkeletonState BuildSkeletonState(
        UIP3Shell::ModuleVisibilityPrefs const& prefs) const
    {
        UIP3Shell::ThemePreviewOverride effective{};
        effective.themeId = ActiveThemeId();
        effective.appearance = ActiveAppearance();
        effective.isPreviewInjected = m_previewOverride.isPreviewInjected;
        return UIP3Shell::ThemeCenterSkeletonState::Create(effective, prefs);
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

    UITransition::Policy m_policy{};
    UITheme::Coordinator m_coordinator;
    std::optional<UITransition::ThemeRecord> m_persistedRecord{};
    UIP3Shell::ThemePreviewOverride m_previewOverride{};
    std::wstring m_themesDirectory;
    int m_loadedBundlePackCount{ 0 };
};

#endif // _WIN32
