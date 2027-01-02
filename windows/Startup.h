#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace Startup
{
    // nullopt means Windows denied the read or the registration is malformed.
    std::optional<bool> IsEnabled();
    bool SetEnabled(bool enabled);

    // Build canonical HKCU\...\Run\MiDisplay command: "<exePath>" --login (Spec §5.3).
    std::wstring BuildRunCommand(std::wstring_view exePath);

    // Pure helper: returns true when an existing Run value points to sibling legacy MiDisplay.exe
    // or to currentExePath without --login (never matches a portable copy in another directory).
    bool ShouldMigrateRunCommand(std::wstring_view existingCommand, std::wstring_view currentExePath);

    // Idempotently migrates an existing same-directory Run\MiDisplay entry to "<midisplayd.exe>" --login.
    // Returns true if the registry entry was updated, false if absent, already canonical, or owned elsewhere.
    bool MigrateLegacyRunEntryIfNeeded();
}
